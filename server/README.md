# Duobeacon Google Find Hub sidecar

Adds Google's Find Hub network as a second source next to Apple Find My.
The tag broadcasts both advertisements (firmware side); this half fetches
and decrypts the Google reports on the server and serves them to the
existing UI, which merges, dedupes and badges Apple/Google per sighting.

## Architecture

```
Android phones ──> Google Find Hub ──> google_fetcher.py --fetch (5 min timer)
                                            │  GoogleFindMyTools (pinned)
                                            ▼
                              /var/lib/duobeacon/google/cache.json
                                            │
browser ──HTTPS+basic auth──> Caddy /google ──> 127.0.0.1:6181 (google_fetcher.py)
                                            │
                              duobeacon-ui merges with Apple /api reports
```

- `google_fetcher.py` — one stdlib-only file, three modes:
  - HTTP service on `127.0.0.1:6181`, `GET /google` returns the cache:
    `{"reports":[{"lat","lon","accuracy","timestamp","source":"google"}],
      "status", "last_fetch", "last_announce", "error"}`
  - `--fetch` — one locate round via GoogleFindMyTools, decrypts, merges
    into the cache atomically (14 days kept, max 500 reports).
  - `--announce` — re-announces the custom tracker's advertisements
    (`refresh_custom_trackers`). Upstream announces ~4 days at a time
    (`max_truncated_eid_seconds_server = 4*24h`), so the timer runs
    every 3 days.
- Timers: fetch every 5 min, announce every 3 days (`Persistent=true`,
  so a reboot/downtime does not skip the announce window).
- Before registration everything still runs: fetch/announce exit 0,
  `/google` returns `status:"not_registered"` with empty reports, and
  the UI shows a subtle "Google Find Hub: not set up yet".

## Why an adapter (upstream API reality)

GoogleFindMyTools (leonboe1, pinned commit
`660be5395702ff7f1a6174f4ec4c865a57c7b527`) is an interactive CLI, not a
library:

- `main.py` → `list_devices()` prompts for a tracker number or `r`.
- `get_location_data_for_device()` blocks forever waiting for an FCM push.
- `decrypt_location_response_locations()` only **prints** locations.

`google_fetcher.py` therefore reuses the documented building blocks:
`request_device_list()` + `parse_device_list_protobuf()` +
`get_canonic_ids()` to find the tracker, `FcmReceiver` +
`create_location_request()` + `nova_request()` with a 90 s timeout for
the locate round-trip, and `retrieve_identity_key()` / `is_mcu_tracker()`
plus the same decrypt calls, replicating the print-only decrypt function
but returning data. Semantic (named-place) reports have no coordinates
and are skipped. Tracker choice: the single custom (MCU) tracker; if
there are several, set `/var/lib/duobeacon/google/tracker.json` to
`{"name_contains": "..."}` or `{"canonic_id": "..."}` (0600).

Uncertainties, honestly: this has not yet run against a live registered
tracker. The protobuf fields, FCM flow and decrypt path are taken
directly from the pinned upstream code, but Google can change server
behaviour, `accuracy` units are assumed to be metres (as upstream
presents them), and auth tokens may expire in ways that need a fresh
registration run. Failures land in the cache `error` field and the
journal, never as a crash loop; old reports stay visible.

## Secrets

| Path | Mode | What |
|---|---|---|
| `/var/lib/duobeacon/google/` | 0700 | secret directory |
| `/var/lib/duobeacon/google/secrets.json` | 0600 | GoogleFindMyTools auth cache (aas_token, shared_key, owner_key, fcm_credentials, username) |
| `/var/lib/duobeacon/google/cache.json` | 0600 | decrypted reports cache |
| `/var/lib/duobeacon/google/tracker.json` | 0600 | optional tracker selector |
| `/opt/duobeacon/google-findmy-tools/Auth/secrets.json` | symlink | upstream expects it here; points at the secret dir |

Rules enforced in code:

- Fetch/announce refuse to import upstream code unless `aas_token` and
  `shared_key` are already cached — those are exactly the values whose
  absence makes upstream open Chrome / prompt on stdin. The server
  therefore never starts an interactive login.
- Secret values are never logged; upstream stdout is discarded during
  fetch/announce; error strings are truncated exception summaries.
- Units run with `StandardInput=null`, `NoNewPrivileges`, `PrivateTmp`.
  They run as root to match the existing config service and to read the
  0600 secrets; the HTTP half binds localhost only and Caddy puts the
  same basic auth in front as `/api` and `/config` (hash read from the
  existing Caddyfile at deploy time, never hardcoded).

## Registration (Sunny runs this himself, on his own PC)

Google secrets only ever come from Sunny's own Google account login.
Nothing here invents or handles his password.

1. Prereq on the Google account: Find My Device network enabled on an
   Android phone signed into the same account (Settings > Google >
   All services > Find My Device > Find your offline devices >
   "With network in all areas"). Without this, upstream reports
   "Your encryption data is locked on your device".
2. On a PC with up-to-date Chrome + Python:
   ```bash
   git clone https://github.com/leonboe1/GoogleFindMyTools.git
   cd GoogleFindMyTools
   git checkout 660be5395702ff7f1a6174f4ec4c865a57c7b527
   python -m venv venv && source venv/bin/activate   # Windows: venv\Scripts\activate
   pip install -r requirements.txt
   python main.py
   ```
   First run opens Chrome: Sunny logs into his Google account himself.
   It may ask twice (account token, then the E2EE shared-key login).
3. When the device list appears, press `r` to register the ESP32
   tracker. It prints the **Advertisement Key** (hex) once — that goes
   into the hybrid firmware build, it is not shown again.
4. Press Enter / run `python main.py` again and pick the new tracker
   once, to confirm locations decrypt and to make sure `shared_key` and
   `owner_key` are cached.
5. Copy `Auth/secrets.json` from the PC to the server as
   `/var/lib/duobeacon/google/secrets.json`, mode 0600. Easiest: paste
   its contents in the Lightsail browser SSH terminal:
   ```bash
   sudo tee /var/lib/duobeacon/google/secrets.json >/dev/null   # paste, Ctrl-D
   sudo chmod 600 /var/lib/duobeacon/google/secrets.json
   sudo systemctl start duobeacon-google-fetch.service
   curl -s http://127.0.0.1:6181/google
   ```
   Never send secrets.json through chat, email or this repo.
6. Keep a private backup of secrets.json + the advertisement key with
   the Apple devices.json backup. Losing them means re-registering
   (new advertisement key, reflash).

## Deploy

`deploy-google.sh` (repo root of esp32-airtag) is idempotent: installs
git/python3-venv if missing, clones GoogleFindMyTools pinned to the
commit above into `/opt/duobeacon/google-findmy-tools`, builds
`/opt/duobeacon/venv` (upstream requirements minus `frida`, which the
fetch path never imports), installs fetcher + units, enables timers,
adds the Caddy `@google` route behind the existing basic-auth hash
(backup first, `caddy validate`, restore on failure), and verifies
`https://tag.example.com/google` returns 401 unauthenticated.

## Failure modes

| Symptom | Meaning / fix |
|---|---|
| `status:"not_registered"` | secrets.json missing/incomplete; do the registration above |
| `status:"error"`, timeout | no Google reports recently, or FCM push did not arrive; next 5-min run retries |
| `status:"error"`, auth/no data | tokens expired or account issue; re-run `main.py` on the PC and re-copy secrets.json |
| reports stop after ~4 days | announce timer not running: `systemctl list-timers duobeacon-google-announce.timer`, check `last_announce` in `/google` |
| multiple custom trackers error | set `tracker.json` selector |
| UI shows "not available on server yet" | deploy-google.sh not run yet, or Caddy route missing; Apple side keeps working |

Logs: `journalctl -u duobeacon-google-fetch -u duobeacon-google-announce -u duobeacon-google`.
