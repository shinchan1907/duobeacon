<div align="center">

# 📡 Duobeacon

### One ESP32. Both finding networks.

**A DIY Bluetooth tracker that reports through Apple's Find My network *and*
Google's Find Hub network at the same time — from a single $4 ESP32-S3 board.**

[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue.svg)](LICENSE)
[![Firmware: ESP-IDF](https://img.shields.io/badge/firmware-ESP--IDF%20%2F%20PlatformIO-orange.svg)](firmware/)
[![Board: ESP32-S3](https://img.shields.io/badge/board-ESP32--S3%20Super%20Mini-green.svg)](firmware/README.md)
[![Networks: Apple + Google](https://img.shields.io/badge/networks-Apple%20Find%20My%20%2B%20Google%20Find%20Hub-purple.svg)](#how-it-works)
[![PRs welcome](https://img.shields.io/badge/PRs-welcome-brightgreen.svg)](#contributing)

[How it works](#how-it-works) · [Quick start](#quick-start) · [Full guide](#full-step-by-step-guide) ·
[Battery](#power-and-battery) · [Pros & cons](#pros-and-cons-honestly) · [FAQ](#faq) · [Roadmap](#roadmap)

</div>

---

Commercial trackers make you choose: AirTag for Apple phones, a Find Hub tag
for Android phones. In most of the world — India included — Android phones
outnumber iPhones many times over, so an Apple-only tag can sit silent for
hours waiting for an iPhone to walk past.

**Duobeacon refuses to choose.** Every ~15 seconds it wakes up, broadcasts
both an Apple offline-finding advertisement and a Google FMDN advertisement,
then deep-sleeps. Whichever phone walks past — iPhone or Android — relays an
encrypted location report. Your own small server collects both streams, and a
polished phone-first web panel shows one merged map with a smart-estimate pin.

> ⚠️ **Honest status:** the Apple side is proven end-to-end on real hardware.
> The Google side is implemented byte-exact against the upstream
> GoogleFindMyTools format and host-tested, but is still **experimental** —
> ESP32-S3 field reports through Google's network are not yet confirmed.
> Read [Limitations](#limitations) before you build one.

## Features

- 🔀 **Dual-network beacon** — Apple Find My + Google Find Hub advertisements
  interleaved in one 2-second burst (`[Apple 250 ms][Google 250 ms] × 4`), so
  even a phone scanning briefly can hear both.
- 🔋 **Efficiency-first firmware** — deep sleep between bursts, bounded
  retries, failure backoff, watchdog + brownout awareness, RTC state, WARN-only
  release logging. ~2.5 days per charge on an 850 mAh LiPo in fast mode
  (modelled, see [power budget](firmware/README.md)).
- 🧩 **Fail-safe keyfile** — one flash partition holds the Apple key and the
  Google EID with magic, version and CRC-16. Corrupt or missing Google data
  degrades gracefully to Apple-only; your old Apple-only keyfile keeps working
  unchanged, and vice versa.
- 🗺️ **A web panel you'll actually enjoy** — full-screen map, bottom-sheet
  card, live/stale/offline pill, Apple/Google source badges, weighted
  smart-estimate pin with accuracy circle, history trail, directions/share,
  dark mode, PWA install to home screen, mobile-first with safe-area support.
- 🔐 **Your server, your keys** — self-hosted endpoint behind HTTPS + basic
  auth; Apple reports are decrypted in your browser; saved config syncs your
  tag across phone and PC; Google secrets live in a `0600` file on your box.
- 🧪 **Tested where it counts** — host unit tests pin both payload formats
  byte-for-byte against upstream implementations; keyfile parser tests cover
  legacy, combined, truncated and corrupted inputs.
- 🛡️ **Anti-stalking by design** — a single static identity per network, so
  nearby phones treat it as an unknown tracker and warn their owners, exactly
  as they should. No key/address rotation to evade detection. Ever.

## How it works

```mermaid
flowchart LR
    subgraph TAG["📡 Duobeacon (ESP32-S3)"]
        FW["Wake → advertise<br/>Apple + Google → deep sleep<br/>every ~15 s"]
    end
    IPHONE["📱 Passing iPhone"]
    ANDROID["🤖 Passing Android"]
    APPLE["🍎 Apple Find My network"]
    GOOGLE["🔍 Google Find Hub network"]
    subgraph SERVER["🖥️ Your server (HTTPS + basic auth)"]
        EP["macless-haystack<br/>endpoint /api"]
        GF["Google fetcher<br/>/google"]
        CFG["Saved config<br/>/config"]
    end
    PANEL["🗺️ Web panel (PWA)<br/>merged map + smart estimate"]

    FW -->|"BLE offline-finding adv"| IPHONE --> APPLE --> EP
    FW -->|"BLE FMDN adv (FEAA)"| ANDROID --> GOOGLE --> GF
    EP --> PANEL
    GF --> PANEL
    CFG --> PANEL
```

1. The tag broadcasts two Bluetooth advertisements. It has no GPS and no SIM;
   the *passing phone* supplies the location, encrypted so only you can read it.
2. Apple reports are fetched by a self-hosted
   [macless-haystack](https://github.com/dchristl/macless-haystack) endpoint and
   decrypted in your browser with your private key.
3. Google reports are fetched/decrypted server-side via
   [GoogleFindMyTools](https://github.com/leonboe1/GoogleFindMyTools) and served
   as JSON behind the same password.
4. The panel merges both streams, dedupes near-identical reports, and computes
   a weighted smart estimate — sharp, recent reports count more; far outliers
   are dropped.

## Quick start

You need: an ESP32-S3 Super Mini (HW-747) or similar, a USB-C cable, a
3.7 V LiPo cell with protection board, a small Linux VPS (1–2 GB RAM, x86),
and a domain you control.

```bash
# 1. Generate your Apple keys (on your own PC — private key never leaves it)
pip install cryptography
python3 scripts/generate_keys.py --prefix mytag
# -> output/mytag_keyfile        (public key, flashed to the tag)
# -> output/mytag_devices.json   (PRIVATE key, import into the web panel)

# 2. Build the firmware
cd firmware
pio run -e esp32-s3-devkitc-1

# 3. Flash (hold BOOT while plugging in USB to enter download mode)
esptool --chip esp32s3 write-flash \
  0x0      .pio/build/esp32-s3-devkitc-1/bootloader.bin \
  0x8000   .pio/build/esp32-s3-devkitc-1/partitions.bin \
  0x10000  .pio/build/esp32-s3-devkitc-1/firmware.bin \
  0x110000 ../output/mytag_keyfile
```

That already gives you a working Apple-network tag. Add Google, the server and
the panel with the full guide below.

## Full step-by-step guide

### 1. Keys

Run `scripts/generate_keys.py` as above. Keep `*_devices.json` backed up
somewhere safe and private — anyone holding it can track your tag. Default is
a single key, deliberately: the tag stays detectable as an unknown tracker.

### 2. Flash the firmware

As in Quick start. On Windows use `py -m esptool ...` and add `--port COMx`.
Verify with a BLE scanner app: every ~15 s you should see a 2-second burst
containing Apple manufacturer data (`0x004C`) and, once Google is configured,
service data `0xFEAA`.

### 3. Battery

Solder the LiPo to the board's `B+`/`B-` pads. **Check polarity twice with a
multimeter** — these boards have no reverse-polarity protection. Use a cell
with a protection board, and add a slide switch in series with `B+` if you
want a real off switch. Keep the ceramic antenna end away from metal and from
the battery pouch in your enclosure.

### 4. Server (Apple side + panel)

On a small x86 VPS with Docker and [Caddy](https://caddyserver.com):

- Run the macless-haystack endpoint container bound to `127.0.0.1:6176`,
  install its `CoreADI.x86_64` library, and register it with your Apple ID
  interactively (see the upstream FAQ). Keep the auth volume backed up
  (encrypted) — losing it means re-registering.
- Point a subdomain (e.g. `tag.example.com`) at the VPS. Caddy serves the
  `web/` panel over HTTPS with basic auth and reverse-proxies `/api` to the
  endpoint and `/config` to the saved-config service. Never expose port 6176
  directly — it holds your Apple session.

### 5. Google registration (experimental)

1. On an Android phone signed into your Google account, enable offline finding
   for all areas (Settings → Google → Find My Device → Find your offline
   devices), otherwise Google locks the encryption data.
2. On your PC with up-to-date Chrome, clone GoogleFindMyTools, run
   `python main.py`, and log in yourself. Press `r` to register a custom
   tracker and save the one-time **Advertisement Key** (the EID).
3. Build the combined keyfile and flash only that partition:

   ```bash
   python3 firmware/tools/make_keyfile.py build \
     --apple output/mytag_keyfile --eid-hex <40-hex-chars> \
     --out output/mytag_hybrid_keyfile
   esptool --chip esp32s3 write-flash 0x110000 output/mytag_hybrid_keyfile
   ```

4. Copy `Auth/secrets.json` from your PC to the server over SSH into a
   `0700` directory as a `0600` file — never through chat or email.
5. Install `server/` (fetcher service + fetch timer every 5 min +
   re-announce timer every 3 days, because Google reports expire after ~4 days
   without re-announcing). Details in [server/README.md](server/README.md).

### 6. Phone setup

Open your panel URL in Safari/Chrome, log in, import `*_devices.json` once,
then **Add to Home Screen**. The saved-config service means your other devices
load the tag automatically after login — no re-importing the key file.

## Power and battery

Fast-detection mode: 2 s burst + 13 s deep sleep, ~15 s cycle.

| Mode | Broadcast | Sleep | Est. life on 850 mAh LiPo* |
|---|---|---|---|
| **Fast (default)** | 2 s every ~15 s | 13 s | **~2.5 days** |
| Balanced | 2 s every 2 min | ~118 s | ~2 weeks |
| Frugal | 100 ms every 1 min | ~60 s | ~1 month, sparse reports |

\* Modelled from ~48 µAh/cycle and ~680 mAh usable capacity; assumptions and
math in [firmware/README.md](firmware/README.md). Measure your board's real
average current before trusting any row. A CR2032 coin cell cannot supply the
ESP32's transmit pulses — don't try.

Dual-network costs almost nothing extra: both advertisements share the same
awake window, so hybrid life is within a few percent of Apple-only.

## Pros and cons, honestly

**Pros**

- Coverage of *both* phone ecosystems from one cheap board — decisive in
  Android-majority regions.
- No SIM, no subscription, no GPS; reports come from the crowd.
- Fully self-hosted panel and data; Apple decryption happens in your browser.
- Open, auditable firmware with host tests and a documented power model.
- Graceful degradation: Apple-only, Google-only, or both, from one keyfile.

**Cons**

- Accuracy is the *reporting phone's* GPS, typically ±10–70 m. No UWB means
  no Precision Finding, no arrow, no centimetres.
- It does **not** appear in Apple's Find My app or Google's Find Hub app —
  those registries require certified accessory credentials. You track from
  your own web panel.
- Reports depend on passing phones; at home or in sparse areas, updates can
  be hours apart. Your own phone generally won't report your own tag.
- Battery life is days, not the year-plus of a coin-cell AirTag. The ESP32 is
  a hungry chip doing a sipper's job.
- The Google path is experimental upstream: periodic re-announce, possible
  fresh-account quirks, and no guarantee Google won't change the protocol.
- Not a theft tracker. For a bike you truly can't lose, use GPS + SIM.

## Limitations

- **No UWB / Precision Finding, no Play Sound** through Apple or Google.
- **Not in the Find My / Find Hub apps** — certified-accessory programs only.
- **Google side unproven on ESP32-S3** at time of writing; upstream lists
  ESP32 / ESP32-CAM / ESP32-C3 as known-working. Payload format is byte-exact
  and host-tested; field confirmation is the top roadmap item.
- Static identity per network (anti-stalking by design) means a nearby scanner
  can recognise the same tag again.
- Apple endpoint depends on a proprietary library extracted from iTunes and
  on Apple continuing to accept the session; back up the auth state.

## FAQ

**Is this an AirTag clone?**
No. It speaks the same crowdsourced advertisement format, but it is not
registered with Apple, has no UWB, no speaker control, and never shows in
Find My. Same for Google's app.

**Why don't I see reports at home?**
Your own iPhone won't report a tag sitting next to it (anti-stalking), and
nobody else's phone is passing. Take it somewhere with foot traffic.

**How often does location update?**
The tag broadcasts every ~15 s; a report appears only when a participating
phone hears it and uploads. Busy street: minutes. Quiet home: hours.

**Can accuracy reach 5–10 m?**
Sometimes, outdoors with a close reporter. The panel's smart estimate helps by
combining reports, but the ceiling is the reporters' GPS. There is no UWB.

**Is my location private?**
Reports are end-to-end encrypted to your keys. Your server sees Apple reports
only as ciphertext (decrypted in your browser); Google reports are decrypted
on your server from your own account secrets. Protect the panel password and
`*_devices.json` like house keys.

**Will this get my Apple/Google account banned?**
It's unofficial use of both networks, like all OpenHaystack-family projects.
No guarantees. Use accounts you can afford to lose, and don't do anything
creepy — the anti-stalking design is deliberate.

## Roadmap

- [ ] ESP32-S3 Google field confirmation + report-rate measurements
- [ ] Motion sensor (LIS3DH): frugal when still, fast when moving → weeks of battery
- [ ] Server-side geofence / stale-tag alerts (e.g. Telegram)
- [ ] Button-triggered burst + local buzzer over BLE
- [ ] Waterproof 3D-printed enclosure, antenna-aware
- [ ] Measured power numbers replacing the model, per board revision

## Repository layout

```
firmware/   ESP-IDF/PlatformIO hybrid firmware, payload builders, host tests, keyfile tool
server/     Google report fetcher service + systemd units
web/        Single-page tracking panel (PWA, no framework)
scripts/    Apple key generation
docs/       Architecture and design notes
```

## Credits and licenses

Duobeacon stands on [macless-haystack](https://github.com/dchristl/macless-haystack)
(AGPL-3.0), [OpenHaystack](https://github.com/seemoo-lab/openhaystack) by the
SEEMOO lab, and [GoogleFindMyTools](https://github.com/leonboe1/GoogleFindMyTools)
(GPL-3.0). This repository is licensed **AGPL-3.0**; see [LICENSE](LICENSE)
and [NOTICE](NOTICE).

Not affiliated with or endorsed by Apple Inc. or Google LLC. "Find My" is a
trademark of Apple Inc.; "Find Hub" / "Find My Device" are trademarks of
Google LLC. Names are used descriptively only.

## Contributing

Issues and PRs welcome — especially ESP32-S3 Google field results, measured
current draws, and enclosure designs. Please keep the anti-stalking properties
intact: contributions that evade tracker detection will not be merged.
