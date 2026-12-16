/* payloads.h - pure C, no ESP-IDF dependencies. Host-compilable.
 *
 * Apple Find My (macless-haystack / OpenHaystack) + Google Find Hub
 * (FMDN) advertisement payload builders and the combined keyfile parser.
 * See ../README.md for the keyfile format specification.
 */
#ifndef PAYLOADS_H
#define PAYLOADS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APPLE_KEY_LEN        28
#define GOOGLE_EID_LEN       20
#define APPLE_ADV_LEN        31
#define FMDN_ADV_LEN         29
#define BLE_ADDR_LEN         6
#define MAX_APPLE_KEYS       32

/* Combined-keyfile trailer (appended after the legacy Apple prefix). */
#define KEYFILE_MAGIC_0      'S'
#define KEYFILE_MAGIC_1      'T'
#define KEYFILE_MAGIC_2      'H'
#define KEYFILE_MAGIC_3      'Y'
#define KEYFILE_VERSION      1
#define KEYFILE_FLAG_EID     0x01u
/* magic(4) + version(1) + flags(1) + eid_len(1) + reserved(1)
 * + eid(20) + crc16(2, big-endian) */
#define KEYFILE_TRAILER_LEN  30

typedef enum {
    KEYFILE_OK = 0,          /* parsed; see has_apple / has_eid          */
    KEYFILE_ERR_NULL,        /* NULL buffer or output                    */
    KEYFILE_ERR_EMPTY,       /* zero length                              */
    KEYFILE_ERR_BAD_COUNT,   /* Apple key count > MAX_APPLE_KEYS         */
    KEYFILE_ERR_TRUNCATED,   /* buffer ends inside the Apple keys        */
    KEYFILE_ERR_BAD_MAGIC,   /* non-padding trailer, wrong magic         */
    KEYFILE_ERR_BAD_VERSION, /* trailer version != KEYFILE_VERSION       */
    KEYFILE_ERR_BAD_FLAGS,   /* reserved flag bits set / reserved != 0   */
    KEYFILE_ERR_BAD_EID_LEN, /* eid_len != GOOGLE_EID_LEN                */
    KEYFILE_ERR_BAD_CRC,     /* trailer CRC-16 mismatch                  */
    KEYFILE_ERR_BAD_EID,     /* EID all 0x00 or all 0xFF                 */
    KEYFILE_ERR_TRAILER_TRUNCATED /* magic present, trailer incomplete   */
} keyfile_status_t;

typedef struct {
    bool has_apple;                     /* first Apple key is usable    */
    uint8_t apple_key[APPLE_KEY_LEN];   /* valid only if has_apple      */
    uint8_t apple_key_count;            /* count byte from the file     */
    bool has_eid;                       /* Google EID is usable         */
    uint8_t eid[GOOGLE_EID_LEN];        /* valid only if has_eid        */
    keyfile_status_t status;            /* first problem found, or OK   */
} keyfile_t;

/* Parse a keyfile image.
 *
 * Legacy format:  [count:1][count x 28-byte Apple public keys]
 * Combined format: legacy prefix, then a KEYFILE_TRAILER_LEN trailer.
 * Google-only format: count == 0, then the trailer at offset 1.
 *
 * `len` may be larger than the file (e.g. a fixed-size partition read):
 * trailing 0xFF (erased flash) or 0x00 padding after the legacy prefix
 * is treated as "no trailer" (legacy Apple-only file).
 *
 * Fail-safe contract: a bad/missing trailer never invalidates a good
 * Apple key, and a bad Apple key never invalidates a good EID.
 * Only the FIRST Apple key is ever used: single static identity is a
 * deliberate anti-stalking choice, there is no key rotation.
 */
keyfile_status_t keyfile_parse(const uint8_t *buf, size_t len, keyfile_t *out);

/* CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, no reflection). */
uint16_t keyfile_crc16(const uint8_t *buf, size_t len);

/* Build the 31-byte Apple offline-finding advertisement.
 * Byte-exact with firmware-fast15/src/openhaystack_main.c:
 *   1e ff 4c00 1219 00 <key[6..27]> <key[0]>>6> 00
 * The state byte (offset 6) is fixed 0x00, as upstream: HW-747 has no
 * known VBAT-to-ADC divider, and the regulated 3V3 rail carries no
 * battery information, so no battery level can be reported honestly.
 */
void apple_build_adv(const uint8_t key[APPLE_KEY_LEN],
                     uint8_t adv[APPLE_ADV_LEN]);

/* BLE random address derived from the Apple key, as upstream:
 * addr = { key[0] | 0xC0, key[1..5] } (static random, top bits 11). */
void apple_build_addr(const uint8_t key[APPLE_KEY_LEN],
                      uint8_t addr[BLE_ADDR_LEN]);

/* Build the 29-byte Google FMDN advertisement.
 * Layout per google-findmy-tools/ESP32Firmware/main/main.c:
 *   02 01 06 | 19 16 aafe 41 <eid[20]> 00
 * (flags, then service data UUID 0xFEAA little-endian, frame type
 * 0x41, 20-byte EID, hashed-flags 0x00.) Upstream passes a 31-byte
 * buffer with two trailing zero bytes; the length fields describe a
 * 29-byte packet, so exactly 29 bytes are built/sent here.
 */
void fmdn_build_adv(const uint8_t eid[GOOGLE_EID_LEN],
                    uint8_t adv[FMDN_ADV_LEN]);

/* Static random address derived from the EID: { eid[0] | 0xC0,
 * eid[1..5] }. Upstream uses the factory public address; a derived
 * static random address keeps own_addr_type=RANDOM for both networks
 * (one GAP path, no address-type switching mid-burst) and does not
 * broadcast the factory MAC. Finder phones report the EID from the
 * payload, so the address value does not affect location reporting.
 * The identity is still static and recognisable, same as the EID. */
void fmdn_build_addr(const uint8_t eid[GOOGLE_EID_LEN],
                     uint8_t addr[BLE_ADDR_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* PAYLOADS_H */
