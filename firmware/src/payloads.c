/* payloads.c - see payloads.h. Pure C99, no ESP-IDF dependencies. */
#include "payloads.h"

#include <string.h>

uint16_t keyfile_crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)buf[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static bool all_same(const uint8_t *buf, size_t len, uint8_t value)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != value) {
            return false;
        }
    }
    return true;
}

static bool key_usable(const uint8_t *key, size_t len)
{
    /* Erased flash (0xFF) and zero-filled space are not keys. */
    return !all_same(key, len, 0xFFu) && !all_same(key, len, 0x00u);
}

keyfile_status_t keyfile_parse(const uint8_t *buf, size_t len, keyfile_t *out)
{
    if (buf == NULL || out == NULL) {
        return KEYFILE_ERR_NULL;
    }
    memset(out, 0, sizeof(*out));
    out->status = KEYFILE_OK;

    if (len == 0) {
        out->status = KEYFILE_ERR_EMPTY;
        return out->status;
    }

    uint8_t count = buf[0];
    out->apple_key_count = count;

    if (count > MAX_APPLE_KEYS) {
        /* Includes 0xFF: an erased/never-written key partition.
         * Trailer offset is unknowable, so nothing is usable. */
        out->status = KEYFILE_ERR_BAD_COUNT;
        return out->status;
    }

    size_t apple_bytes = 1u + (size_t)count * APPLE_KEY_LEN;
    if (len < apple_bytes) {
        out->status = KEYFILE_ERR_TRUNCATED;
        return out->status;
    }

    if (count >= 1 && key_usable(&buf[1], APPLE_KEY_LEN)) {
        memcpy(out->apple_key, &buf[1], APPLE_KEY_LEN);
        out->has_apple = true;
    }
    /* count >= 1 but first key erased/zero: has_apple stays false,
     * but a valid trailer can still give Google-only operation. */

    /* Trailer, if any, starts right after the legacy prefix. */
    const uint8_t *trailer = buf + apple_bytes;
    size_t remaining = len - apple_bytes;

    if (remaining == 0 ||
        all_same(trailer, remaining, 0xFFu) ||
        all_same(trailer, remaining, 0x00u)) {
        return out->status; /* legacy Apple-only (or empty) file */
    }

    if (remaining < 4 ||
        trailer[0] != KEYFILE_MAGIC_0 || trailer[1] != KEYFILE_MAGIC_1 ||
        trailer[2] != KEYFILE_MAGIC_2 || trailer[3] != KEYFILE_MAGIC_3) {
        out->status = KEYFILE_ERR_BAD_MAGIC; /* Apple part still valid */
        return out->status;
    }

    if (remaining < KEYFILE_TRAILER_LEN) {
        out->status = KEYFILE_ERR_TRAILER_TRUNCATED;
        return out->status;
    }

    if (trailer[4] != KEYFILE_VERSION) {
        out->status = KEYFILE_ERR_BAD_VERSION;
        return out->status;
    }
    if ((trailer[5] & (uint8_t)~KEYFILE_FLAG_EID) != 0 || trailer[7] != 0) {
        out->status = KEYFILE_ERR_BAD_FLAGS;
        return out->status;
    }
    if (trailer[6] != GOOGLE_EID_LEN) {
        out->status = KEYFILE_ERR_BAD_EID_LEN;
        return out->status;
    }

    uint16_t stored_crc = (uint16_t)((trailer[28] << 8) | trailer[29]);
    if (keyfile_crc16(trailer, 28) != stored_crc) {
        out->status = KEYFILE_ERR_BAD_CRC;
        return out->status;
    }

    if ((trailer[5] & KEYFILE_FLAG_EID) == 0) {
        return out->status; /* valid trailer, deliberately no EID */
    }
    if (!key_usable(&trailer[8], GOOGLE_EID_LEN)) {
        out->status = KEYFILE_ERR_BAD_EID;
        return out->status;
    }

    memcpy(out->eid, &trailer[8], GOOGLE_EID_LEN);
    out->has_eid = true;
    return out->status;
}

void apple_build_adv(const uint8_t key[APPLE_KEY_LEN],
                     uint8_t adv[APPLE_ADV_LEN])
{
    static const uint8_t header[7] = {
        0x1e,       /* length 30 */
        0xff,       /* manufacturer specific data */
        0x4c, 0x00, /* Apple company ID, little-endian */
        0x12, 0x19, /* offline finding type + length 25 */
        0x00,       /* state (fixed; see payloads.h) */
    };
    memcpy(adv, header, sizeof(header));
    memcpy(&adv[7], &key[6], 22); /* last 22 bytes of the key */
    adv[29] = (uint8_t)(key[0] >> 6); /* top two bits of key[0] */
    adv[30] = 0x00;                   /* hint */
}

void apple_build_addr(const uint8_t key[APPLE_KEY_LEN],
                      uint8_t addr[BLE_ADDR_LEN])
{
    addr[0] = (uint8_t)(key[0] | 0xC0u);
    memcpy(&addr[1], &key[1], 5);
}

void fmdn_build_adv(const uint8_t eid[GOOGLE_EID_LEN],
                    uint8_t adv[FMDN_ADV_LEN])
{
    static const uint8_t header[8] = {
        0x02, 0x01, 0x06, /* flags: LE general discoverable, no BR/EDR */
        0x19,             /* length 25 */
        0x16,             /* service data */
        0xAA, 0xFE,       /* UUID 0xFEAA, little-endian */
        0x41,             /* FMDN frame type (as upstream firmware) */
    };
    memcpy(adv, header, sizeof(header));
    memcpy(&adv[8], eid, GOOGLE_EID_LEN);
    adv[28] = 0x00; /* hashed flags */
}

void fmdn_build_addr(const uint8_t eid[GOOGLE_EID_LEN],
                     uint8_t addr[BLE_ADDR_LEN])
{
    addr[0] = (uint8_t)(eid[0] | 0xC0u);
    memcpy(&addr[1], &eid[1], 5);
}
