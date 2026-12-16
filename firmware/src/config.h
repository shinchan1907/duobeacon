/* config.h - hybrid tracker tuning constants. See ../README.md for
 * the detection-vs-energy justification of every number here. */
#ifndef CONFIG_H
#define CONFIG_H

/* Wake cycle: BURST_MS of advertising, then DEEP_SLEEP_S of deep
 * sleep. Same envelope as firmware-fast15 (2 s + 13 s, ~15 s cycle
 * including boot/BLE-init overhead), so battery life is unchanged;
 * the burst is shared between the two networks. */
#define BURST_MS            2000
#define DEEP_SLEEP_S        13

/* With both networks present the burst is split into interleaved
 * sub-bursts: Apple, Google, Apple, Google, ... SUBBURST_MS each.
 * 250 ms at a 20 ms interval is ~12 advertising events (36 channel
 * transmissions) per sub-burst, 4 sub-bursts = ~50 events per network
 * per cycle. Interleaving (vs 1 s Apple then 1 s Google) means a
 * phone that is only in range / scanning for part of the burst still
 * has a chance to hear BOTH networks, at the cost of 7 mid-burst
 * payload/address switches. With only one network present there is
 * no switching at all: one full BURST_MS segment, exactly like
 * firmware-fast15. */
#define SUBBURST_MS         250

/* Advertising interval, in 0.625 ms units: 0x20 = 20 ms, the BLE
 * minimum and the firmware-fast15 value. Awake current (CPU +
 * controller + regulator + LED quiescent) dominates the burst energy,
 * not the TX pulses (~1.0 ms of TX per 3-channel event = ~5% duty
 * at 20 ms), so a longer interval would save little charge while
 * cutting detection events proportionally. Kept at 20 ms. */
#define ADV_INTERVAL_UNITS  0x0020

/* TX power: ESP_PWR_LVL_P9 (+9 dBm), the ESP32-S3 maximum, same as
 * firmware-fast15. Range is the whole point of a tracker; the extra
 * TX current vs 0 dBm applies only during the ~5% TX duty cycle. */
#define TX_POWER_LEVEL      ESP_PWR_LVL_P9

/* Bounded GAP operations: each step waits at most this long for its
 * completion event and is attempted at most GAP_MAX_ATTEMPTS times.
 * A failed segment is skipped; nothing ever retries forever and
 * nothing reboots on error. */
#define GAP_TIMEOUT_MS      150
#define GAP_MAX_ATTEMPTS    2

/* If a whole cycle advertises nothing (no usable key, or every GAP
 * step failed), sleep longer instead of burning the battery on a
 * 15 s cycle that cannot work: NO_KEY_SLEEP_S when no key is usable,
 * otherwise exponential backoff from DEEP_SLEEP_S capped at
 * MAX_BACKOFF_S. Any successful segment resets the backoff. */
#define NO_KEY_SLEEP_S      60
#define MAX_BACKOFF_S       60

/* Bytes read from the 'key' partition. Worst case keyfile is
 * 1 + 32*28 + 30 = 927 bytes; 1024 covers it with margin. */
#define KEYFILE_READ_LEN    1024

#endif /* CONFIG_H */
