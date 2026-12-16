/* test_payloads.c - host unit tests for src/payloads.c.
 *
 * Build & run (from firmware-hybrid/):
 *   gcc -std=c99 -Wall -Wextra -Werror -Isrc \
 *       tests/test_payloads.c src/payloads.c -o /tmp/test_payloads
 *   /tmp/test_payloads
 *
 * Expected bytes below are derived by hand from the reference
 * firmware, not from payloads.c:
 *  - Apple: firmware-fast15/src/openhaystack_main.c template
 *    {1e ff 4c00 1219 00, key[6..27] at offset 7, key[0]>>6 at 29,
 *    00 at 30}; address {key[0]|0xC0, key[1..5]}.
 *  - Google: google-findmy-tools/ESP32Firmware/main/main.c
 *    {02 01 06 19 16 aafe 41, eid[0..19] at offset 8, 00 at 28}.
 * Test vectors are synthetic patterns, not real keys.
 */
#include <stdio.h>
#include <string.h>

#include "payloads.h"

static int failures;
static int checks;

#define CHECK(cond, name)                                              \
    do {                                                               \
        checks++;                                                      \
        if (cond) {                                                    \
            printf("PASS %s\n", name);                                 \
        } else {                                                       \
            printf("FAIL %s (line %d)\n", name, __LINE__);             \
            failures++;                                                \
        }                                                              \
    } while (0)

static void check_bytes(const char *name, const uint8_t *got,
                        const uint8_t *want, size_t len)
{
    checks++;
    if (memcmp(got, want, len) == 0) {
        printf("PASS %s\n", name);
    } else {
        printf("FAIL %s\n  got:  ", name);
        for (size_t i = 0; i < len; i++) printf("%02x", got[i]);
        printf("\n  want: ");
        for (size_t i = 0; i < len; i++) printf("%02x", want[i]);
        printf("\n");
        failures++;
    }
}

/* Synthetic Apple key: ab 01 02 ... 1b */
static const uint8_t TEST_KEY[APPLE_KEY_LEN] = {
    0xAB, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B,
};
/* key[6..27] = 06..1b, key[0]>>6 = 0xAB>>6 = 2 */
static const uint8_t WANT_APPLE_ADV[APPLE_ADV_LEN] = {
    0x1E, 0xFF, 0x4C, 0x00, 0x12, 0x19, 0x00,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
    0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
    0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x02, 0x00,
};
static const uint8_t WANT_APPLE_ADDR[BLE_ADDR_LEN] = {
    0xEB, 0x01, 0x02, 0x03, 0x04, 0x05, /* 0xAB|0xC0 = 0xEB */
};

/* Synthetic EID: 10 11 12 ... 23 */
static const uint8_t TEST_EID[GOOGLE_EID_LEN] = {
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
    0x20, 0x21, 0x22, 0x23,
};
static const uint8_t WANT_FMDN_ADV[FMDN_ADV_LEN] = {
    0x02, 0x01, 0x06, 0x19, 0x16, 0xAA, 0xFE, 0x41,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
    0x20, 0x21, 0x22, 0x23, 0x00,
};
static const uint8_t WANT_FMDN_ADDR[BLE_ADDR_LEN] = {
    0xD0, 0x11, 0x12, 0x13, 0x14, 0x15, /* 0x10|0xC0 = 0xD0 */
};

/* Build a combined keyfile image in buf; returns its length.
 * apple_count < 0 means count byte 0 (Google-only). */
static size_t make_combined(uint8_t *buf, int apple_count, int with_eid)
{
    size_t n = 0;
    buf[n++] = (uint8_t)(apple_count < 0 ? 0 : apple_count);
    for (int i = 0; i < apple_count; i++) {
        memcpy(buf + n, TEST_KEY, APPLE_KEY_LEN);
        n += APPLE_KEY_LEN;
    }
    if (!with_eid) {
        return n;
    }
    uint8_t *t = buf + n;
    t[0] = 'S'; t[1] = 'T'; t[2] = 'H'; t[3] = 'Y';
    t[4] = 1;    /* version */
    t[5] = 0x01; /* flags: EID present */
    t[6] = 20;   /* eid_len */
    t[7] = 0;    /* reserved */
    memcpy(t + 8, TEST_EID, GOOGLE_EID_LEN);
    uint16_t crc = keyfile_crc16(t, 28);
    t[28] = (uint8_t)(crc >> 8);
    t[29] = (uint8_t)(crc & 0xFF);
    return n + KEYFILE_TRAILER_LEN;
}

int main(void)
{
    uint8_t adv[APPLE_ADV_LEN];
    uint8_t addr[BLE_ADDR_LEN];
    uint8_t buf[1024];
    keyfile_t kf;

    /* --- payload builders, byte-exact --- */
    apple_build_adv(TEST_KEY, adv);
    check_bytes("apple adv byte-exact vs fast15 logic",
                adv, WANT_APPLE_ADV, APPLE_ADV_LEN);
    apple_build_addr(TEST_KEY, addr);
    check_bytes("apple addr byte-exact vs fast15 logic",
                addr, WANT_APPLE_ADDR, BLE_ADDR_LEN);

    uint8_t fadv[FMDN_ADV_LEN];
    fmdn_build_adv(TEST_EID, fadv);
    check_bytes("fmdn adv byte-exact vs google-findmy-tools logic",
                fadv, WANT_FMDN_ADV, FMDN_ADV_LEN);
    fmdn_build_addr(TEST_EID, addr);
    check_bytes("fmdn addr derived static-random",
                addr, WANT_FMDN_ADDR, BLE_ADDR_LEN);

    /* CRC-16/CCITT-FALSE standard check value. */
    CHECK(keyfile_crc16((const uint8_t *)"123456789", 9) == 0x29B1,
          "crc16 check value 0x29B1");

    /* --- keyfile parser --- */
    size_t len = make_combined(buf, 1, 1);
    CHECK(len == 1 + 28 + 30, "combined keyfile length 59");
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_OK &&
          kf.has_apple && kf.has_eid &&
          memcmp(kf.apple_key, TEST_KEY, APPLE_KEY_LEN) == 0 &&
          memcmp(kf.eid, TEST_EID, GOOGLE_EID_LEN) == 0,
          "valid combined keyfile: apple+eid");

    /* Same file inside a 1024-byte erased-flash partition read. */
    memset(buf + len, 0xFF, sizeof(buf) - len);
    CHECK(keyfile_parse(buf, sizeof(buf), &kf) == KEYFILE_OK &&
          kf.has_apple && kf.has_eid,
          "combined keyfile with 0xFF partition padding");

    len = make_combined(buf, 1, 0); /* legacy duobeacon_keyfile */
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_OK &&
          kf.has_apple && !kf.has_eid,
          "legacy apple-only keyfile");
    memset(buf + len, 0xFF, sizeof(buf) - len);
    CHECK(keyfile_parse(buf, sizeof(buf), &kf) == KEYFILE_OK &&
          kf.has_apple && !kf.has_eid,
          "legacy apple-only with 0xFF partition padding");

    len = make_combined(buf, -1, 1); /* count 0 + trailer */
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_OK &&
          !kf.has_apple && kf.has_eid,
          "google-only keyfile");

    len = make_combined(buf, 1, 1);
    buf[29] ^= 0xFF; /* corrupt first magic byte */
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_ERR_BAD_MAGIC &&
          kf.has_apple && !kf.has_eid,
          "bad magic: falls back to apple-only");

    len = make_combined(buf, 1, 1);
    buf[len - 1] ^= 0x01; /* corrupt CRC */
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_ERR_BAD_CRC &&
          kf.has_apple && !kf.has_eid,
          "bad crc: falls back to apple-only");

    len = make_combined(buf, 1, 1);
    CHECK(keyfile_parse(buf, len - 10, &kf) ==
              KEYFILE_ERR_TRAILER_TRUNCATED &&
          kf.has_apple && !kf.has_eid,
          "truncated trailer: falls back to apple-only");

    len = make_combined(buf, 1, 0);
    CHECK(keyfile_parse(buf, len - 5, &kf) == KEYFILE_ERR_TRUNCATED &&
          !kf.has_apple && !kf.has_eid,
          "truncated apple key: nothing usable");

    len = make_combined(buf, 1, 1);
    memset(buf + 1, 0xFF, APPLE_KEY_LEN); /* erased Apple key */
    CHECK(keyfile_parse(buf, len, &kf) == KEYFILE_OK &&
          !kf.has_apple && kf.has_eid,
          "erased apple key + valid trailer: google-only");

    memset(buf, 0xFF, sizeof(buf)); /* never-written partition */
    CHECK(keyfile_parse(buf, sizeof(buf), &kf) == KEYFILE_ERR_BAD_COUNT &&
          !kf.has_apple && !kf.has_eid,
          "erased partition: nothing usable");

    buf[0] = 0;
    CHECK(keyfile_parse(buf, 1, &kf) == KEYFILE_OK &&
          !kf.has_apple && !kf.has_eid,
          "count 0, no trailer: nothing usable");

    CHECK(keyfile_parse(NULL, 10, &kf) == KEYFILE_ERR_NULL,
          "NULL buffer rejected");
    CHECK(keyfile_parse(buf, 0, &kf) == KEYFILE_ERR_EMPTY,
          "empty buffer rejected");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
