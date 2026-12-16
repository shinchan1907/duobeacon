/* main.c - hybrid Apple Find My + Google Find Hub (FMDN) beacon.
 *
 * One wake cycle: read the combined keyfile from the 'key' partition
 * (0x110000, unchanged from firmware-fast15), advertise the Apple
 * and/or Google payload in interleaved sub-bursts for BURST_MS total,
 * tear BLE down, deep-sleep DEEP_SLEEP_S. Single static identity per
 * network, deliberately: no key/EID/address rotation, so the tag
 * stays detectable as an unknown tracker (anti-stalking behaviour).
 *
 * Failure policy: no reboot loops, no unbounded retries. Every GAP
 * step is timeout-bounded; a failed segment is skipped and the other
 * network still gets its turn; a cycle that advertises nothing backs
 * off to a longer sleep. State that must survive deep sleep lives in
 * RTC memory (boot count, last error, consecutive failures).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_bt.h"
#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_err.h"
#include "esp_gap_ble_api.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "soc/soc_caps.h"

#include "config.h"
#include "payloads.h"

static const char *TAG = "hybrid_tag";

/* ---- RTC state (survives deep sleep, lost on power-off) ---- */
#define RTC_MAGIC 0x53544859u /* 'STHY' */
RTC_DATA_ATTR static uint32_t rtc_magic;
RTC_DATA_ATTR static uint32_t rtc_boot_count;
RTC_DATA_ATTR static int32_t rtc_last_error; /* esp_err_t or -status */
RTC_DATA_ATTR static uint32_t rtc_consecutive_failures;

/* ---- GAP completion signalling ---- */
#define BIT_ADDR_SET  (1u << 0)
#define BIT_DATA_SET  (1u << 1)
#define BIT_ADV_START (1u << 2)
#define BIT_ADV_STOP  (1u << 3)

static EventGroupHandle_t gap_events;
static volatile esp_bt_status_t gap_status[4];

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_SET_STATIC_RAND_ADDR_EVT:
        gap_status[0] = param->set_rand_addr_cmpl.status;
        xEventGroupSetBits(gap_events, BIT_ADDR_SET);
        break;
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        gap_status[1] = param->adv_data_raw_cmpl.status;
        xEventGroupSetBits(gap_events, BIT_DATA_SET);
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        gap_status[2] = param->adv_start_cmpl.status;
        xEventGroupSetBits(gap_events, BIT_ADV_START);
        break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        gap_status[3] = param->adv_stop_cmpl.status;
        xEventGroupSetBits(gap_events, BIT_ADV_STOP);
        break;
    default:
        break;
    }
}

typedef esp_err_t (*gap_op_fn)(void *ctx);

/* Run one GAP operation and wait (bounded) for its completion event.
 * Retries up to GAP_MAX_ATTEMPTS total attempts. Returns ESP_OK only
 * if the stack reported ESP_BT_STATUS_SUCCESS. */
static esp_err_t gap_step(EventBits_t bit, int status_idx,
                          gap_op_fn op, void *ctx, const char *what)
{
    for (int attempt = 0; attempt < GAP_MAX_ATTEMPTS; attempt++) {
        xEventGroupClearBits(gap_events, bit);
        esp_err_t err = op(ctx);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s rejected: %s", what, esp_err_to_name(err));
            rtc_last_error = err;
            continue;
        }
        EventBits_t got = xEventGroupWaitBits(
            gap_events, bit, pdTRUE, pdFALSE,
            pdMS_TO_TICKS(GAP_TIMEOUT_MS));
        if ((got & bit) == 0) {
            ESP_LOGW(TAG, "%s timed out", what);
            rtc_last_error = ESP_ERR_TIMEOUT;
            continue;
        }
        if (gap_status[status_idx] != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "%s failed: status %d", what, gap_status[status_idx]);
            rtc_last_error = ESP_FAIL;
            continue;
        }
        return ESP_OK;
    }
    return ESP_FAIL;
}

struct adv_ctx {
    uint8_t addr[BLE_ADDR_LEN];
    const uint8_t *adv;
    uint16_t adv_len;
    esp_ble_adv_params_t params;
};

static esp_err_t op_set_addr(void *ctx)
{
    return esp_ble_gap_set_rand_addr(((struct adv_ctx *)ctx)->addr);
}
static esp_err_t op_set_data(void *ctx)
{
    struct adv_ctx *c = ctx;
    /* IDF API takes uint8_t* but does not modify the buffer. */
    return esp_ble_gap_config_adv_data_raw((uint8_t *)c->adv, c->adv_len);
}
static esp_err_t op_start(void *ctx)
{
    return esp_ble_gap_start_advertising(&((struct adv_ctx *)ctx)->params);
}
static esp_err_t op_stop(void *ctx)
{
    (void)ctx;
    return esp_ble_gap_stop_advertising();
}

/* Advertise one segment. Assumes advertising is currently stopped.
 * On success advertising is left running; caller stops it. */
static bool advertise_segment(struct adv_ctx *ctx, uint32_t duration_ms)
{
    if (gap_step(BIT_ADDR_SET, 0, op_set_addr, ctx, "set rand addr") != ESP_OK) {
        return false;
    }
    if (gap_step(BIT_DATA_SET, 1, op_set_data, ctx, "set adv data") != ESP_OK) {
        return false;
    }
    if (gap_step(BIT_ADV_START, 2, op_start, ctx, "start adv") != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    return true;
}

static void stop_advertising_bounded(void)
{
    /* Best effort: even if the stop event never arrives, BLE teardown
     * and deep sleep follow immediately, so the radio cannot stay on. */
    (void)gap_step(BIT_ADV_STOP, 3, op_stop, NULL, "stop adv");
}

static bool read_keyfile(keyfile_t *out)
{
    static uint8_t buf[KEYFILE_READ_LEN];
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS, "key");
    if (part == NULL) {
        ESP_LOGE(TAG, "key partition not found");
        rtc_last_error = ESP_ERR_NOT_FOUND;
        return false;
    }
    esp_err_t err = esp_partition_read(part, 0, buf, sizeof(buf));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "key partition read failed: %s", esp_err_to_name(err));
        rtc_last_error = err;
        return false;
    }
    keyfile_status_t st = keyfile_parse(buf, sizeof(buf), out);
    if (st != KEYFILE_OK) {
        ESP_LOGW(TAG, "keyfile status %d (apple=%d eid=%d)",
                 (int)st, out->has_apple, out->has_eid);
        rtc_last_error = -(int32_t)st;
    }
    return out->has_apple || out->has_eid;
}

static void deep_sleep_seconds(uint32_t seconds)
{
    esp_task_wdt_delete(NULL); /* ignore error if not subscribed */
    ESP_LOGI(TAG, "boot %lu, sleeping %lu s",
             (unsigned long)rtc_boot_count, (unsigned long)seconds);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000u);
    esp_deep_sleep_start();
    /* Never returns. If it somehow does, do not spin: sleep again. */
    esp_deep_sleep(60u * 1000000u);
}

void app_main(void)
{
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED ||
        rtc_magic != RTC_MAGIC) {
        rtc_magic = RTC_MAGIC;
        rtc_boot_count = 0;
        rtc_last_error = 0;
        rtc_consecutive_failures = 0;
    }
    rtc_boot_count++;

    /* Task watchdog: subscribed for this wake cycle only. sdkconfig
     * sets a 10 s timeout with panic, so a genuinely hung cycle
     * reboots instead of draining the cell awake forever; all normal
     * paths are far shorter and feed the watchdog between phases. */
    (void)esp_task_wdt_add(NULL);

    keyfile_t keys;
    if (!read_keyfile(&keys)) {
        /* No usable identity at all: do not even start BLE. Sleep
         * long and re-check; reflashing the keyfile is the fix. */
        rtc_consecutive_failures++;
        deep_sleep_seconds(NO_KEY_SLEEP_S);
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    bool ble_up = false;
    if (err == ESP_OK) {
#if SOC_BT_CLASSIC_SUPPORTED
        (void)esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
#endif
        esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        err = esp_bt_controller_init(&bt_cfg);
        if (err == ESP_OK) {
            err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
        }
        if (err == ESP_OK) {
            esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
            err = esp_bluedroid_init_with_cfg(&bd_cfg);
        }
        if (err == ESP_OK) {
            err = esp_bluedroid_enable();
        }
        ble_up = (err == ESP_OK);
    }
    if (!ble_up) {
        ESP_LOGE(TAG, "BLE init failed: %s", esp_err_to_name(err));
        rtc_last_error = err;
        rtc_consecutive_failures++;
        uint32_t backoff = DEEP_SLEEP_S << (rtc_consecutive_failures < 3
                                                ? rtc_consecutive_failures
                                                : 3);
        if (backoff > MAX_BACKOFF_S) {
            backoff = MAX_BACKOFF_S;
        }
        deep_sleep_seconds(backoff);
    }
    (void)esp_task_wdt_reset();

    gap_events = xEventGroupCreate();
    if (gap_events == NULL ||
        esp_ble_gap_register_callback(gap_cb) != ESP_OK ||
        esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, TX_POWER_LEVEL) != ESP_OK) {
        ESP_LOGE(TAG, "GAP setup failed");
        rtc_last_error = ESP_FAIL;
        rtc_consecutive_failures++;
        goto teardown;
    }

    {
        uint8_t apple_adv[APPLE_ADV_LEN], fmdn_adv[FMDN_ADV_LEN];
        struct adv_ctx apple_ctx = {
            .adv = apple_adv,
            .adv_len = APPLE_ADV_LEN,
            .params = {
                .adv_int_min = ADV_INTERVAL_UNITS,
                .adv_int_max = ADV_INTERVAL_UNITS,
                .adv_type = ADV_TYPE_NONCONN_IND,
                .own_addr_type = BLE_ADDR_TYPE_RANDOM,
                .channel_map = ADV_CHNL_ALL,
                .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
            },
        };
        struct adv_ctx fmdn_ctx = apple_ctx;
        fmdn_ctx.adv = fmdn_adv;
        fmdn_ctx.adv_len = FMDN_ADV_LEN;

        if (keys.has_apple) {
            apple_build_adv(keys.apple_key, apple_adv);
            apple_build_addr(keys.apple_key, apple_ctx.addr);
        }
        if (keys.has_eid) {
            fmdn_build_adv(keys.eid, fmdn_adv);
            fmdn_build_addr(keys.eid, fmdn_ctx.addr);
        }

        int segments_ok = 0;
        if (keys.has_apple && keys.has_eid) {
            /* Interleaved: A G A G A G A G, SUBBURST_MS each. */
            int segments = BURST_MS / SUBBURST_MS; /* 8 */
            int64_t burst_start_us = esp_timer_get_time();
            for (int i = 0; i < segments; i++) {
                /* Hard deadline: switch overhead is normally a few
                 * ms, but if GAP operations start timing out the
                 * burst must not stretch and eat the sleep budget. */
                if (esp_timer_get_time() - burst_start_us >
                    (int64_t)(BURST_MS + 500) * 1000) {
                    ESP_LOGW(TAG, "burst deadline hit at segment %d", i);
                    break;
                }
                struct adv_ctx *ctx = (i % 2 == 0) ? &apple_ctx : &fmdn_ctx;
                if (advertise_segment(ctx, SUBBURST_MS)) {
                    segments_ok++;
                }
                stop_advertising_bounded();
                (void)esp_task_wdt_reset();
            }
        } else {
            /* Single network: one uninterrupted burst, no switching,
             * identical envelope to firmware-fast15. */
            struct adv_ctx *ctx = keys.has_apple ? &apple_ctx : &fmdn_ctx;
            if (advertise_segment(ctx, BURST_MS)) {
                segments_ok++;
            }
            stop_advertising_bounded();
        }

        if (segments_ok > 0) {
            rtc_consecutive_failures = 0;
            rtc_last_error = 0;
        } else {
            rtc_consecutive_failures++;
        }
        ESP_LOGI(TAG, "apple=%d google=%d segments_ok=%d failures=%lu",
                 keys.has_apple, keys.has_eid, segments_ok,
                 (unsigned long)rtc_consecutive_failures);
    }

teardown:
    (void)esp_task_wdt_reset();
    (void)esp_bluedroid_disable();
    (void)esp_bluedroid_deinit();
    (void)esp_bt_controller_disable();
    (void)esp_bt_controller_deinit();

    if (rtc_consecutive_failures == 0) {
        deep_sleep_seconds(DEEP_SLEEP_S);
    } else {
        uint32_t backoff = DEEP_SLEEP_S << (rtc_consecutive_failures < 3
                                                ? rtc_consecutive_failures
                                                : 3);
        if (backoff > MAX_BACKOFF_S) {
            backoff = MAX_BACKOFF_S;
        }
        deep_sleep_seconds(backoff);
    }
}
