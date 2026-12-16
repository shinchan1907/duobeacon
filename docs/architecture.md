# Architecture

## Wake cycle
Deep sleep ~13 s -> wake -> 2 s advertising burst -> deep sleep.
Dual-network bursts interleave 250 ms slices per network (4 slices each,
~50 advertising events per network at a 20 ms interval). Single-network
bursts are one uninterrupted 2 s window. A hard deadline ends the burst
even if a GAP operation stalls; every GAP step is timeout-bounded with at
most 2 attempts, and a failed segment never blocks the other network.

## Keyfile (flash partition `key`, 0x110000)
Legacy Apple prefix, byte-for-byte compatible with macless-haystack:
`[count:1][count x 28-byte public keys]`, followed by an optional 30-byte
trailer: magic `STHY`, version, flags, EID length (20), reserved, 20-byte
Google EID, CRC-16/CCITT-FALSE (big-endian). Invalid trailer -> Apple-only.
No usable identity -> radio stays off, 60 s sleep, re-check. No reboot loops.

## Server
Caddy (HTTPS + basic auth) fronts three localhost services:
`/api` macless-haystack endpoint (Apple reports, decrypted in browser),
`/google` Google fetcher (reports decrypted server-side from the owner's
own GoogleFindMyTools secrets), `/config` saved tag config so every
logged-in device loads the tag without re-importing the key file.
Timers: Google fetch every 5 min, re-announce every 3 days (Google
reports expire after ~4 days without it).

## Trust boundaries
- Private Apple key: owner's PC + browser + saved-config on owner's server.
- Google secrets: owner's PC -> server over SSH, 0600, never logged.
- Panel password is the single gate for all three services; treat it
  accordingly. Ports 6176/6180/6181 bind localhost only.
