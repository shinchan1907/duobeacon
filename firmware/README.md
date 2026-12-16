# Hybrid tracker firmware (Apple Find My + Google Find Hub)

ESP32-S3 Super Mini (HW-747) beacon that advertises **both** networks
from one wake cycle:

- **Apple Find My** offline-finding payload, byte-identical to
  `firmware-fast15` (macless-haystack). Location via the self-hosted
  endpoint / `tag.example.com`, as before.
- **Google Find Hub** FMDN payload (service UUID `0xFEAA`, frame type
  `0x41`, 20-byte EID), format from
  `google-findmy-tools/ESP32Firmware/main/main.c`. Location via
  google-findmy-tools (the tracker does **not** appear in the Google
  Find My Device app; see registration below).

Single static identity per network, deliberately. There is no key,
EID, or address rotation, so nearby phones can detect the tag as an
unknown tracker. That anti-stalking behaviour is wanted for a tag on
Sunny's own belongings and must not be "fixed".

## Wake cycle

```
deep sleep 13 s
  |
  v
boot, read keyfile from 'key' partition (0x110000), init BLE
  |
  v
burst 2 s, 20 ms advertising interval, TX +9 dBm, all 3 channels
  both keys:  [Apple 250ms][Google 250ms] x 4   (~50 adv events each)
  one key:    [that network, uninterrupted 2000ms]  (~100 events)
  no key:     BLE never starts
  |
  v
stop advertising, tear down BLE, deep sleep 13 s
```

Total cycle is ~15.6 s including boot/BLE-init/teardown overhead,
same envelope as firmware-fast15. Interleaved 250 ms sub-bursts
(rather than 1 s Apple then 1 s Google) mean a phone that is in range
or scanning for only part of the burst still has a chance to hear
both networks; 250 ms at a 20 ms interval is ~12 advertising events
(36 channel transmissions) per sub-burst, so each sub-burst is long
enough to be heard on its own. The cost is 7 mid-burst payload +
address switches, each a few ms of GAP operations, plus a hard
deadline that abandons the rest of the burst if switching ever
stalls. With only one usable identity there is no switching at all.

Why 20 ms interval and +9 dBm: awake current (CPU, BLE controller,
regulator, LED quiescent) dominates burst energy, not the TX pulses
(~1.0 ms of TX per 3-channel event, ~5% duty at 20 ms). A longer
interval would save little charge while cutting detection events
proportionally, and lower TX power saves current only during that
~5% duty while costing range. Both values are inherited unchanged
from firmware-fast15, which is field-proven on this board.

## Power budget (estimate, not measured)

Assumptions, stated so they can be replaced by a current measurement:

| Phase | Duration | Assumed current | Charge |
|---|---|---|---|
| Boot + BLE init + teardown | 0.6 s | 70 mA | 11.7 uAh |
| Advertising burst | 2.0 s | 65 mA avg (incl. TX pulses) | 36.1 uAh |
| Deep sleep (board-level) | 13 s | 0.05 mA | 0.18 uAh |
| **Per cycle** | **15.6 s** | | **~48 uAh** |

Average current ~11.1 mA. On 680 mAh usable (850 mAh cell, ~80%
usable): **~2.5 days**. Sensitivity: if board-level sleep current is
0.5 mA (regulator + TP4054 + WS2812 quiescent), ~2.48 days; at
1 mA sleep, ~2.4 days. Sleep current barely matters in fast mode;
awake time is everything.

Versus Apple-only firmware-fast15: the burst envelope is identical
(2 s awake advertising + 13 s sleep), so expected battery life is
the same within a few percent (the 7 payload switches add an
estimated 15-70 ms of awake time per cycle, <3% of the burst). The
trade-off is per-network airtime: each network gets ~50 advertising
events per cycle instead of Apple's 100. Giving each network the
full 100 would need a 4 s burst and would roughly halve battery
life to ~1.3 days, which is why the burst is shared.

These are model numbers. The BUILD_PLAN estimate for fast15 was
2-2.5 days at ~13 mA average; measuring average current over a full
cycle on the real board (battery powered, LED state noted) is still
an open task and supersedes this table.

## Keyfile format

Stored in the `key` partition at flash offset **0x110000** (1 MiB,
unchanged from firmware-fast15). The combined format keeps the
legacy Apple prefix byte-for-byte and appends a trailer:

```
offset   size  field
0        1     Apple key count N (0 = Google-only)
1        28*N  Apple public keys (only the first is ever used)
1+28N    4     magic "STHY"
+4       1     format version (1)
+5       1     flags (bit 0: EID present; other bits must be 0)
+6       1     EID length (20)
+7       1     reserved (0)
+8       20    Google EID / advertisement key
+28      2     CRC-16/CCITT-FALSE of the 28 trailer bytes before it,
               big-endian
```

Compatibility, both directions:

- Hybrid firmware + old `duobeacon_keyfile` (no trailer): Apple-only
  mode, exactly like fast15. Trailing erased-flash `0xFF` padding in
  the partition is recognised as "no trailer".
- Old fast15 firmware + combined keyfile: Apple-only mode; it reads
  count + first key and ignores the trailer.
- Bad magic / version / flags / EID length / CRC, or a truncated
  trailer: EID ignored, Apple-only mode. A bad trailer never breaks
  the working Apple side.
- Erased/zero Apple key with a valid trailer, or count 0 + trailer:
  Google-only mode.
- Nothing usable (e.g. erased partition): BLE never starts, the tag
  sleeps 60 s and re-checks. No reboot loop.

Build/inspect keyfiles with `tools/make_keyfile.py` (the EID comes
from Google registration; the tool invents nothing and never sees a
private key):

```bash
python tools/make_keyfile.py build --apple duobeacon_keyfile \
    --eid-hex <40 hex chars from registration> --out combined_keyfile
python tools/make_keyfile.py inspect combined_keyfile
```

## Google registration (summary)

From `google-findmy-tools/README.md` and
`google-findmy-tools/ESP32Firmware/README.md`:

1. On a PC with up-to-date Chrome and Python: clone
   google-findmy-tools, `pip install -r requirements.txt`,
   run `python main.py`, complete the Google account auth flow
   (credentials go to Google via Chrome, never into this firmware).
2. At the device list, press `r` to register a new ESP32/Zephyr
   tracker. It displays the advertisement key (the 20-byte EID).
3. Put that EID into a combined keyfile with `make_keyfile.py` and
   flash the keyfile at `0x110000` (see `../release-hybrid/FLASH.txt`).
4. Known upstream limits: run `main.py` again at least every ~4 days
   or location reports stop (advertisements must be re-announced to
   Google); the tracker is not visible in the Google Find My Device
   app, locations come from the script; a fresh Google account may
   need Find My Device enabled on an Android phone first, and
   possibly a real tracker paired once, before registration works.

## Production touches

- **Bounded everything**: every GAP step (set address, set data,
  start, stop) waits at most 150 ms for its completion event, max 2
  attempts; a failed segment is skipped and the other network still
  gets its turn. A burst deadline caps total advertising time.
- **No reboot loops**: errors end in deep sleep. A cycle that
  advertises nothing backs off (26 s, 52 s, then 60 s cap); no-key
  sleeps 60 s. Any successful segment resets the backoff.
- **RTC state**: boot count, last error, and consecutive-failure
  count survive deep sleep (magic-validated, reset on power-off).
- **Watchdog**: task watchdog enabled in sdkconfig (10 s, panic);
  `app_main` subscribes and feeds it between phases. It is a last
  resort for a hung BLE stack, not part of normal error handling.
- **Brownout**: detector enabled at the default highest level in
  sdkconfig; do not lower it to squeeze runtime out of a dying cell.
- **Logging**: release log level WARN (app + bootloader), so the
  15 s cycle does not spend awake time printing INFO logs. Raise to
  INFO in `sdkconfig.defaults` for debugging.
- **Battery byte**: the Apple payload state byte stays fixed `0x00`
  as upstream. HW-747 has no known VBAT-to-ADC divider, and the
  regulated 3V3 rail carries no battery information, so any reported
  level would be fabricated. Reporting a real level needs a hardware
  divider (with its own quiescent cost) first.
- **Modular code**: `src/payloads.c/.h` is pure C with no ESP-IDF
  dependencies (payload builders + keyfile parser) and is covered by
  host unit tests; `src/main.c` is the ESP-IDF application;
  `src/config.h` holds every tuning constant with its justification.
- **Google address**: derived static-random address
  (`{eid[0]|0xC0, eid[1..5]}`) instead of upstream's factory public
  address, so both networks share the random-address GAP path and
  the factory MAC is not broadcast. The identity is still static.
  The FMDN packet sent is the exact 29 bytes the length fields
  describe; upstream passes a 31-byte buffer with two trailing zero
  bytes, which are dropped here.

## Tests

```bash
gcc -std=c99 -Wall -Wextra -Werror -Isrc \
    tests/test_payloads.c src/payloads.c -o /tmp/test_payloads
/tmp/test_payloads
```

20 checks: Apple payload/address byte-exact vs the fast15 logic,
FMDN payload byte-exact vs the google-findmy-tools logic, CRC check
value, and keyfile parsing (valid combined, legacy Apple-only,
Google-only, `0xFF` partition padding, bad magic, bad CRC, truncated
trailer, truncated key, erased key, erased partition, empty/NULL).

## Build

```bash
cd firmware-hybrid
../.venv/bin/pio run -e esp32-s3-devkitc-1
```

Outputs in `.pio/build/esp32-s3-devkitc-1/`: `bootloader.bin`,
`partitions.bin`, `firmware.bin`. Flash offsets: bootloader `0x0`,
partitions `0x8000`, firmware `0x10000`, keyfile `0x110000`. See
`../release-hybrid/FLASH.txt` for exact commands.

## NOT verified

- **No field test on the ESP32-S3 yet.** The FMDN payload format is
  byte-exact vs upstream and the firmware builds, but upstream
  lists ESP32 / ESP32-CAM / ESP32-C3 as known-working for Google
  registration; nobody has confirmed an S3 running this hybrid build
  actually produces Google location reports, or that mid-burst
  address/payload switching behaves on the real Bluedroid stack.
  First test: BLE scanner app should show the Apple manufacturer
  payload and the `0xFEAA` service payload alternating in 250 ms
  slices every ~15 s; then register with Google and check reports,
  and confirm the Apple side still reports on tag.example.com.
- Power numbers are a model with stated assumptions, not a
  measurement (same open task as fast15).
- Google-side behaviour (report latency, the ~4-day re-announce
  requirement, account prerequisites) is per upstream docs, not
  tested with Sunny's account.
