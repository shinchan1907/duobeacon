#!/usr/bin/env python3
"""Duobeacon Google Find Hub sidecar.

Three modes, one file, stdlib only for the HTTP half:

  google_fetcher.py              HTTP service on 127.0.0.1:6181
                                 GET /google -> cached reports as JSON
  google_fetcher.py --fetch      fetch + decrypt reports via the vendored
                                 GoogleFindMyTools checkout, merge into cache
  google_fetcher.py --announce   re-announce custom tracker advertisements
                                 (upstream requires this roughly every 4 days)

Secrets come only from Sunny's own GoogleFindMyTools registration
(Auth/secrets.json, symlinked to /var/lib/duobeacon/google/secrets.json).
If the cached auth values needed for headless operation are absent this
program reports status "not_registered", writes an empty cache and exits 0.
It never starts the interactive Chrome login flow: upstream code that would
prompt or open Chrome is only reached when 'aas_token' and 'shared_key'
are already cached, which is exactly the state a completed registration
on Sunny's own PC leaves behind. Secret values are never logged; upstream
stdout is discarded during fetch/announce for the same reason.

Environment overrides (used by tests, defaults are the server paths):
  SUNNYTAG_GOOGLE_CACHE           cache JSON path
  SUNNYTAG_GOOGLE_SECRETS         secrets.json path
  SUNNYTAG_GOOGLE_TRACKER_CONFIG  optional {"canonic_id": ...} /
                                  {"name_contains": ...} selector file
  SUNNYTAG_GOOGLE_TOOLS           GoogleFindMyTools checkout path
  SUNNYTAG_GOOGLE_TIMEOUT         FCM wait timeout seconds (default 90)
"""

import argparse
import contextlib
import datetime
import fcntl
import io
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CACHE_PATH = os.environ.get(
    "SUNNYTAG_GOOGLE_CACHE", "/var/lib/duobeacon/google/cache.json")
SECRETS_PATH = os.environ.get(
    "SUNNYTAG_GOOGLE_SECRETS", "/var/lib/duobeacon/google/secrets.json")
TRACKER_CONFIG_PATH = os.environ.get(
    "SUNNYTAG_GOOGLE_TRACKER_CONFIG", "/var/lib/duobeacon/google/tracker.json")
TOOLS_PATH = os.environ.get(
    "SUNNYTAG_GOOGLE_TOOLS", "/opt/duobeacon/google-findmy-tools")
FETCH_TIMEOUT = int(os.environ.get("SUNNYTAG_GOOGLE_TIMEOUT", "90"))
MAX_REPORT_AGE_DAYS = 14
MAX_REPORTS = 500

# Cached values a finished registration leaves in secrets.json. Without
# 'aas_token' upstream opens Chrome to log in; without 'shared_key' it
# prompts on stdin and opens Chrome. Both must exist before we import or
# call any upstream code on a headless server.
REQUIRED_SECRET_KEYS = ("aas_token", "shared_key")


def now_iso():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(
        timespec="seconds").replace("+00:00", "Z")


def epoch_to_iso(epoch):
    return datetime.datetime.fromtimestamp(
        epoch, datetime.timezone.utc).isoformat(
            timespec="seconds").replace("+00:00", "Z")


def secrets_ready():
    """True only if headless operation is possible. Never returns values."""
    try:
        with open(SECRETS_PATH, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError):
        return False
    return isinstance(data, dict) and all(data.get(k) for k in REQUIRED_SECRET_KEYS)


def empty_payload(status, error=None):
    return {"reports": [], "status": status, "last_fetch": None,
            "last_announce": None, "error": error}


def read_cache():
    try:
        with open(CACHE_PATH, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or not isinstance(data.get("reports"), list):
        return None
    data.setdefault("status", "ok")
    data.setdefault("last_fetch", None)
    data.setdefault("last_announce", None)
    data.setdefault("error", None)
    return data


def current_payload():
    cache = read_cache()
    if cache is not None:
        return cache
    if not secrets_ready():
        return empty_payload("not_registered")
    return empty_payload("no_data")


def write_cache(payload):
    directory = os.path.dirname(CACHE_PATH) or "."
    os.makedirs(directory, exist_ok=True)
    tmp = CACHE_PATH + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(payload, fh)
        fh.flush()
        os.fsync(fh.fileno())
    os.chmod(tmp, 0o600)
    os.replace(tmp, CACHE_PATH)


def merge_reports(old_reports, new_reports):
    """Dedupe by (timestamp, rounded coords), prune old, newest first."""
    cutoff = time.time() - MAX_REPORT_AGE_DAYS * 86400
    merged = {}
    for report in list(old_reports) + list(new_reports):
        try:
            epoch = datetime.datetime.fromisoformat(
                str(report["timestamp"]).replace("Z", "+00:00")).timestamp()
            lat, lon = float(report["lat"]), float(report["lon"])
        except (KeyError, TypeError, ValueError):
            continue
        if epoch < cutoff or not (-90 <= lat <= 90 and -180 <= lon <= 180):
            continue
        key = (int(epoch), round(lat, 4), round(lon, 4))
        merged[key] = {
            "lat": lat,
            "lon": lon,
            "accuracy": report.get("accuracy"),
            "timestamp": epoch_to_iso(epoch),
            "source": "google",
        }
    reports = sorted(merged.values(),
                     key=lambda r: r["timestamp"], reverse=True)
    return reports[:MAX_REPORTS]


@contextlib.contextmanager
def fetch_lock():
    """Serialize --fetch and --announce so they never race on secrets/cache."""
    directory = os.path.dirname(CACHE_PATH) or "."
    os.makedirs(directory, exist_ok=True)
    lock_path = os.path.join(directory, "google.lock")
    fh = open(lock_path, "w")
    try:
        try:
            fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            yield False
            return
        yield True
    finally:
        fh.close()


def sanitize_error(exc):
    msg = f"{type(exc).__name__}: {exc}".strip()
    return msg[:300] if msg else type(exc).__name__


# ---------------------------------------------------------------------------
# Adapter over GoogleFindMyTools.
#
# Upstream is an interactive CLI, not a library:
#   * main.py -> NovaApi.ListDevices.nbe_list_devices.list_devices()
#     prompts for a tracker number or 'r' (register).
#   * get_location_data_for_device() waits forever for an FCM push and
#     decrypt_location_response_locations() only PRINTS locations.
# So this adapter reuses the documented building blocks instead:
#   request_device_list() + parse_device_list_protobuf() + get_canonic_ids()
#   refresh_custom_trackers(device_list)          (the re-announce step)
#   FcmReceiver + create_location_request() + nova_request()
#   retrieve_identity_key() / is_mcu_tracker() + FMDNCrypto decrypt /
#   decrypt_aes_gcm(), replicating decrypt_location_response_locations()
#   but returning data instead of printing it.
# Pinned upstream commit is recorded in deploy-google.sh / README.md.
# ---------------------------------------------------------------------------

def _load_upstream():
    if TOOLS_PATH not in sys.path:
        sys.path.insert(0, TOOLS_PATH)
    # Upstream modules resolve Auth/secrets.json relative to their own
    # package directory; deploy-google.sh symlinks that path to
    # SECRETS_PATH, so no upstream code is patched.
    os.chdir(TOOLS_PATH)


def _device_list():
    from NovaApi.ListDevices.nbe_list_devices import request_device_list
    from ProtoDecoders.decoder import parse_device_list_protobuf

    result_hex = request_device_list()
    if not result_hex:
        raise RuntimeError("device list request returned no data "
                           "(auth may have expired; re-register)")
    return parse_device_list_protobuf(result_hex)


def _select_tracker(device_list):
    """Return (canonic_id, name). Prefer the custom MCU tracker."""
    from NovaApi.ExecuteAction.LocateTracker.decrypt_locations import (
        is_mcu_tracker)
    from ProtoDecoders.decoder import get_canonic_ids

    selector = {}
    try:
        with open(TRACKER_CONFIG_PATH, "r", encoding="utf-8") as fh:
            selector = json.load(fh)
    except (OSError, ValueError):
        selector = {}

    # Map canonic id -> is_mcu, mirroring get_canonic_ids() traversal.
    from ProtoDecoders import DeviceUpdate_pb2
    mcu_by_id = {}
    for device in device_list.deviceMetadata:
        if device.identifierInformation.type == DeviceUpdate_pb2.IDENTIFIER_ANDROID:
            ids = device.identifierInformation.phoneInformation.canonicIds.canonicId
        else:
            ids = device.identifierInformation.canonicIds.canonicId
        is_mcu = is_mcu_tracker(device.information.deviceRegistration)
        for canonic in ids:
            mcu_by_id[canonic.id] = is_mcu

    candidates = get_canonic_ids(device_list)  # [(name, canonic_id), ...]
    if not candidates:
        raise RuntimeError("no trackers on this Google account")

    wanted_id = selector.get("canonic_id")
    if wanted_id:
        for name, canonic_id in candidates:
            if canonic_id == wanted_id:
                return canonic_id, name
        raise RuntimeError("tracker.json canonic_id not found on account")

    wanted_name = (selector.get("name_contains") or "").lower()
    if wanted_name:
        matches = [(n, c) for n, c in candidates if wanted_name in n.lower()]
        if len(matches) == 1:
            return matches[0][1], matches[0][0]
        raise RuntimeError(
            f"tracker.json name_contains matched {len(matches)} trackers")

    mcu = [(n, c) for n, c in candidates if mcu_by_id.get(c)]
    if len(mcu) == 1:
        return mcu[0][1], mcu[0][0]
    if len(mcu) > 1:
        names = ", ".join(sorted(n for n, _ in mcu))
        raise RuntimeError(
            f"multiple custom trackers ({names}); set name_contains or "
            "canonic_id in tracker.json")
    if len(candidates) == 1:
        return candidates[0][1], candidates[0][0]
    names = ", ".join(sorted(n for n, _ in candidates))
    raise RuntimeError(
        f"no custom tracker found and multiple devices ({names}); "
        "set name_contains or canonic_id in tracker.json")


def _decrypt_reports(device_update):
    """decrypt_location_response_locations(), returning report dicts.

    Semantic (named-place) reports carry no coordinates and are skipped.
    """
    import hashlib

    from FMDNCrypto.foreign_tracker_cryptor import decrypt
    from KeyBackup.cloud_key_decryptor import decrypt_aes_gcm
    from NovaApi.ExecuteAction.LocateTracker.decrypt_locations import (
        is_mcu_tracker, retrieve_identity_key)
    from ProtoDecoders import Common_pb2, DeviceUpdate_pb2

    registration = device_update.deviceMetadata.information.deviceRegistration
    identity_key = retrieve_identity_key(registration)
    is_mcu = is_mcu_tracker(registration)
    locations = (device_update.deviceMetadata.information
                 .locationInformation.reports
                 .recentLocationAndNetworkLocations)

    pairs = list(zip(locations.networkLocations,
                     locations.networkLocationTimestamps))
    if locations.HasField("recentLocation"):
        pairs.append((locations.recentLocation,
                      locations.recentLocationTimestamp))

    reports = []
    for loc, when in pairs:
        if loc.status == Common_pb2.Status.SEMANTIC:
            continue
        encrypted = loc.geoLocation.encryptedReport.encryptedLocation
        public_key_random = loc.geoLocation.encryptedReport.publicKeyRandom
        if public_key_random == b"":  # own report
            key_hash = hashlib.sha256(identity_key).digest()
            plain = decrypt_aes_gcm(key_hash, encrypted)
        else:
            offset = 0 if is_mcu else loc.geoLocation.deviceTimeOffset
            plain = decrypt(identity_key, encrypted, public_key_random, offset)
        proto_loc = DeviceUpdate_pb2.Location()
        proto_loc.ParseFromString(plain)
        accuracy = loc.geoLocation.accuracy
        reports.append({
            "lat": proto_loc.latitude / 1e7,
            "lon": proto_loc.longitude / 1e7,
            "accuracy": accuracy if accuracy else None,
            "timestamp": epoch_to_iso(int(when.seconds)),
            "source": "google",
        })
    return reports


def _fetch_reports_upstream():
    """One locate round-trip. Raises on failure, returns report dicts."""
    from Auth.fcm_receiver import FcmReceiver
    from NovaApi.ExecuteAction.LocateTracker.location_request import (
        create_location_request)
    from NovaApi.nova_request import nova_request
    from NovaApi.scopes import NOVA_ACTION_API_SCOPE
    from NovaApi.util import generate_random_uuid
    from ProtoDecoders.decoder import parse_device_update_protobuf

    device_list = _device_list()
    canonic_id, _name = _select_tracker(device_list)

    result = {}
    request_uuid = generate_random_uuid()

    def handle(response_hex):
        update = parse_device_update_protobuf(response_hex)
        if update.fcmMetadata.requestUuid == request_uuid:
            result["update"] = update

    receiver = FcmReceiver()
    fcm_token = receiver.register_for_location_updates(handle)
    try:
        hex_payload = create_location_request(canonic_id, fcm_token,
                                              request_uuid)
        nova_request(NOVA_ACTION_API_SCOPE, hex_payload)
        deadline = time.time() + FETCH_TIMEOUT
        while "update" not in result and time.time() < deadline:
            time.sleep(0.2)
    finally:
        try:
            receiver.stop_listening()
        except Exception:
            pass
    if "update" not in result:
        raise TimeoutError(
            f"no location response within {FETCH_TIMEOUT}s "
            "(tag may have no recent Google reports)")
    return _decrypt_reports(result["update"])


def _announce_upstream():
    from SpotApi.UploadPrecomputedPublicKeyIds.upload_precomputed_public_key_ids import (
        refresh_custom_trackers)

    refresh_custom_trackers(_device_list())


def run_fetch():
    if not secrets_ready():
        payload = read_cache() or empty_payload("not_registered")
        payload["status"] = "not_registered"
        payload["error"] = None
        write_cache(payload)
        print("google fetch: not_registered (no cached auth), skipping")
        return 0
    with fetch_lock() as locked:
        if not locked:
            print("google fetch: another run in progress, skipping")
            return 0
        cache = read_cache() or empty_payload("no_data")
        try:
            _load_upstream()
            # Discard upstream stdout: it is a chatty CLI and must never
            # leak auth material into the journal.
            with contextlib.redirect_stdout(io.StringIO()):
                new_reports = _fetch_reports_upstream()
        except BaseException as exc:  # upstream calls exit(1) on bad keys
            if isinstance(exc, KeyboardInterrupt):
                raise
            cache["status"] = "error"
            cache["error"] = sanitize_error(exc)
            cache["reports"] = merge_reports(cache["reports"], [])
            write_cache(cache)
            print(f"google fetch failed: {cache['error']}", file=sys.stderr)
            return 1
        finally:
            _harden_secrets_file()
        cache["reports"] = merge_reports(cache["reports"], new_reports)
        cache["status"] = "ok"
        cache["error"] = None
        cache["last_fetch"] = now_iso()
        write_cache(cache)
        print(f"google fetch ok: {len(new_reports)} new, "
              f"{len(cache['reports'])} cached")
        return 0


def run_announce():
    if not secrets_ready():
        print("google announce: not_registered (no cached auth), skipping")
        return 0
    with fetch_lock() as locked:
        if not locked:
            print("google announce: another run in progress, skipping")
            return 0
        cache = read_cache() or empty_payload("no_data")
        try:
            _load_upstream()
            with contextlib.redirect_stdout(io.StringIO()):
                _announce_upstream()
        except BaseException as exc:
            if isinstance(exc, KeyboardInterrupt):
                raise
            cache["status"] = "error"
            cache["error"] = "announce: " + sanitize_error(exc)
            write_cache(cache)
            print(f"google announce failed: {cache['error']}",
                  file=sys.stderr)
            return 1
        finally:
            _harden_secrets_file()
        cache["last_announce"] = now_iso()
        if cache["status"] in ("no_data", "not_registered"):
            cache["status"] = "ok"
            cache["error"] = None
        write_cache(cache)
        print("google announce ok")
        return 0


def _harden_secrets_file():
    # Upstream rewrites secrets.json in place; keep it owner-only.
    try:
        os.chmod(SECRETS_PATH, 0o600)
    except OSError:
        pass


# ---------------------------------------------------------------------------
# HTTP service (stdlib only; reads the cache file, never touches Google)
# ---------------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    def _send_json(self, code, payload):
        body = json.dumps(payload).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path in ("/google", "/google/"):
            self._send_json(200, current_payload())
        else:
            self._send_json(404, {"error": "not found"})

    do_HEAD = do_GET

    def log_message(self, *args):
        pass


def serve(host, port):
    server = ThreadingHTTPServer((host, port), Handler)
    print(f"google sidecar listening on {host}:{port}", flush=True)
    server.serve_forever()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--fetch", action="store_true",
                       help="fetch + decrypt reports into the cache")
    group.add_argument("--announce", action="store_true",
                       help="re-announce custom tracker advertisements")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=6181)
    args = parser.parse_args(argv)
    if args.fetch:
        return run_fetch()
    if args.announce:
        return run_announce()
    serve(args.host, args.port)
    return 0


if __name__ == "__main__":
    sys.exit(main())
