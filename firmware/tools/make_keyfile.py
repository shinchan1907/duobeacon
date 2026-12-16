#!/usr/bin/env python3
"""Build / inspect the hybrid tracker's combined keyfile.

The combined keyfile keeps the legacy macless-haystack Apple prefix
byte-for-byte ([count][count x 28-byte public keys]) and appends a
30-byte trailer carrying the Google Find Hub EID (20 bytes):

    offset  size  field
    ------  ----  ------------------------------------------------
    0       1     Apple key count N (0 = Google-only)
    1       28*N  Apple public keys (only the first is used)
    1+28N   4     magic "STHY"
    +4      1     format version (1)
    +5      1     flags (bit 0: EID present; other bits must be 0)
    +6      1     EID length (20)
    +7      1     reserved (0)
    +8      20    Google EID / advertisement key
    +28     2     CRC-16/CCITT-FALSE of the 28 trailer bytes before
                  it, big-endian

Because the Apple prefix is untouched, the old firmware-fast15 also
works with a combined keyfile (it ignores the trailer), and the
hybrid firmware works with an old Apple-only keyfile (Apple-only
mode). The EID comes from registering the tracker with Google
(google-findmy-tools main.py, press 'r'); this tool never invents
one and never sees any private key.

Examples:
    # combine existing Apple keyfile + EID hex from registration
    python make_keyfile.py build --apple duobeacon_keyfile \\
        --eid-hex <40 hex chars> --out combined_keyfile

    # EID from a file (raw 20 bytes, or hex text)
    python make_keyfile.py build --apple duobeacon_keyfile \\
        --eid-file eid.txt --out combined_keyfile

    # Google-only keyfile (no Apple key)
    python make_keyfile.py build --eid-hex <40 hex chars> \\
        --out google_only_keyfile

    # inspect any keyfile (legacy, combined, or Google-only)
    python make_keyfile.py inspect combined_keyfile
"""
import argparse
import sys

APPLE_KEY_LEN = 28
EID_LEN = 20
MAX_APPLE_KEYS = 32
MAGIC = b"STHY"
VERSION = 1
FLAG_EID = 0x01
TRAILER_LEN = 30


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


def parse(data: bytes) -> dict:
    """Mirror of keyfile_parse() in src/payloads.c. Raises ValueError
    with a plain-language reason on structural problems; a bad
    trailer is reported, not raised, matching the firmware's
    fail-safe-to-Apple-only behaviour."""
    if not data:
        raise ValueError("file is empty")
    count = data[0]
    if count > MAX_APPLE_KEYS:
        raise ValueError(
            f"Apple key count byte is {count} (> {MAX_APPLE_KEYS}); "
            "not a keyfile, or an erased partition dump")
    apple_bytes = 1 + count * APPLE_KEY_LEN
    if len(data) < apple_bytes:
        raise ValueError(
            f"truncated: count says {count} Apple key(s) "
            f"({apple_bytes} bytes) but file is {len(data)} bytes")
    info = {
        "apple_key_count": count,
        "apple_key": data[1:1 + APPLE_KEY_LEN] if count >= 1 else None,
        "eid": None,
        "trailer_status": "none (legacy Apple-only file)",
    }
    trailer = data[apple_bytes:]
    if not trailer or all(b == 0xFF for b in trailer) \
            or all(b == 0x00 for b in trailer):
        return info
    if len(trailer) < 4 or trailer[:4] != MAGIC:
        info["trailer_status"] = "BAD MAGIC (firmware: Apple-only)"
        return info
    if len(trailer) < TRAILER_LEN:
        info["trailer_status"] = "TRUNCATED trailer (firmware: Apple-only)"
        return info
    version, flags, eid_len, reserved = trailer[4], trailer[5], trailer[6], trailer[7]
    if version != VERSION:
        info["trailer_status"] = f"BAD VERSION {version} (firmware: Apple-only)"
        return info
    if flags & ~FLAG_EID or reserved != 0:
        info["trailer_status"] = "BAD FLAGS/reserved (firmware: Apple-only)"
        return info
    if eid_len != EID_LEN:
        info["trailer_status"] = f"BAD EID LENGTH {eid_len} (firmware: Apple-only)"
        return info
    stored_crc = int.from_bytes(trailer[28:30], "big")
    if crc16_ccitt(trailer[:28]) != stored_crc:
        info["trailer_status"] = "BAD CRC (firmware: Apple-only)"
        return info
    if not flags & FLAG_EID:
        info["trailer_status"] = "valid trailer, no EID flag set"
        return info
    eid = trailer[8:8 + EID_LEN]
    if all(b == 0xFF for b in eid) or all(b == 0x00 for b in eid):
        info["trailer_status"] = "BAD EID (all 00/FF) (firmware: Apple-only)"
        return info
    info["eid"] = eid
    info["trailer_status"] = "ok"
    return info


def build_trailer(eid: bytes) -> bytes:
    if len(eid) != EID_LEN:
        raise ValueError(f"EID must be {EID_LEN} bytes, got {len(eid)}")
    if all(b == 0xFF for b in eid) or all(b == 0x00 for b in eid):
        raise ValueError("EID is all 00/FF; that is not a real EID")
    body = MAGIC + bytes([VERSION, FLAG_EID, EID_LEN, 0]) + eid
    return body + crc16_ccitt(body).to_bytes(2, "big")


def read_eid(args) -> bytes:
    if args.eid_hex:
        text = args.eid_hex.strip().replace(" ", "").replace("0x", "")
        try:
            return bytes.fromhex(text)
        except ValueError:
            raise ValueError("--eid-hex is not valid hex")
    raw = open(args.eid_file, "rb").read()
    if len(raw) == EID_LEN:
        return raw
    text = raw.decode("ascii", "strict").strip().replace(" ", "") \
        .replace("0x", "").replace("\n", "")
    try:
        return bytes.fromhex(text)
    except (ValueError, UnicodeDecodeError):
        raise ValueError(
            "EID file is neither 20 raw bytes nor 40 hex characters")


def cmd_build(args) -> int:
    if args.apple:
        prefix = open(args.apple, "rb").read()
        info = parse(prefix)  # validates count/truncation
        keep = 1 + info["apple_key_count"] * APPLE_KEY_LEN
        if info["trailer_status"] not in (
                "none (legacy Apple-only file)", "ok"):
            print(f"warning: input trailer: {info['trailer_status']}; "
                  "it will be replaced", file=sys.stderr)
        prefix = prefix[:keep]  # drop any old trailer/padding
    else:
        prefix = b"\x00"  # count 0 = Google-only
    combined = prefix + build_trailer(read_eid(args))
    with open(args.out, "wb") as f:
        f.write(combined)
    print(f"wrote {args.out}: {len(combined)} bytes "
          f"({prefix[0]} Apple key(s) + Google EID trailer)")
    return 0


def cmd_inspect(args) -> int:
    data = open(args.keyfile, "rb").read()
    info = parse(data)
    print(f"file: {args.keyfile} ({len(data)} bytes)")
    print(f"apple_key_count: {info['apple_key_count']}")
    if info["apple_key"]:
        print(f"apple_key[0] (public): {info['apple_key'].hex()}")
    print(f"trailer: {info['trailer_status']}")
    if info["eid"]:
        print(f"google_eid: {info['eid'].hex()}")
    mode = ("hybrid (Apple + Google)" if info["apple_key"] and info["eid"]
            else "Apple-only" if info["apple_key"]
            else "Google-only" if info["eid"] else "no usable identity")
    print(f"firmware mode with this file: {mode}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build", help="combined keyfile from Apple keyfile + EID")
    b.add_argument("--apple", help="existing duobeacon_keyfile "
                   "(omit for a Google-only keyfile)")
    eid = b.add_mutually_exclusive_group(required=True)
    eid.add_argument("--eid-hex", help="Google EID as 40 hex characters")
    eid.add_argument("--eid-file", help="file with 20 raw EID bytes or hex text")
    b.add_argument("--out", required=True, help="output combined keyfile")
    b.set_defaults(fn=cmd_build)

    i = sub.add_parser("inspect", help="show what a keyfile contains")
    i.add_argument("keyfile")
    i.set_defaults(fn=cmd_inspect)

    args = ap.parse_args()
    try:
        return args.fn(args)
    except (ValueError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
