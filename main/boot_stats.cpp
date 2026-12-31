/*
 * Arctic Heat Pump Controller
 * Boot / reset statistics implementation
 */

#include "boot_stats.h"
#include <nvs.h>
#include <esp_log.h>

static const char* TAG = "boot_stats";

#define NVS_NAMESPACE   "boot_stats"
#define NVS_KEY_BO_CNT  "bo_count"
#define NVS_KEY_PANIC_STREAK "panic_strk"
#define NVS_KEY_PANIC_CNT "panic_cnt"
#define NVS_KEY_WDT_CNT   "wdt_cnt"

// Consecutive crash reboots at/above this count trip SAFE MODE for the boot.
#define SAFE_MODE_PANIC_THRESHOLD 3

static struct {
    bool initialized;
    uint32_t brownout_count;
    uint32_t panic_streak;
    uint32_t panic_count;
    uint32_t watchdog_count;
    bool safe_mode;
    esp_reset_reason_t reason;
    uint32_t raw_reason;
} s = { false, 0, 0, 0, 0, false, ESP_RST_UNKNOWN, 0 };

static bool is_watchdog_reason(esp_reset_reason_t reason, uint32_t raw_reason) {
    if (boot_stats_is_startup_stall(reason, raw_reason)) return false;
    return reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_WDT;
}

// Lifetime counter bumped at most once per boot, so flash wear is bounded by
// the reboot rate. Returns the (possibly incremented) persisted value.
static uint32_t bump_lifetime_counter(nvs_handle_t nvs, const char* key, bool bump) {
    uint32_t cnt = 0;
    nvs_get_u32(nvs, key, &cnt);   // leaves cnt=0 if key absent
    if (bump) {
        cnt++;
        nvs_set_u32(nvs, key, cnt);
        nvs_commit(nvs);
    }
    return cnt;
}

static bool is_crash_reason(esp_reset_reason_t reason, uint32_t raw_reason) {
    // A startup stall can't be helped by safe mode: the firmware never ran.
    if (boot_stats_is_startup_stall(reason, raw_reason)) return false;
    return reason == ESP_RST_PANIC || reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT;
}

void boot_stats_init(esp_reset_reason_t reason, uint32_t raw_reason) {
    if (s.initialized) return;
    s.reason = reason;
    s.raw_reason = raw_reason;
    if (boot_stats_is_startup_stall(reason, raw_reason)) {
        ESP_LOGW(TAG, "Startup stalled before the firmware ran (rst:0x%02lx) - "
                 "likely a power interruption; not counted as a crash",
                 (unsigned long)raw_reason);
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        uint32_t cnt = 0;
        nvs_get_u32(nvs, NVS_KEY_BO_CNT, &cnt);   // leaves cnt=0 if key absent
        if (reason == ESP_RST_BROWNOUT) {
            cnt++;
            nvs_set_u32(nvs, NVS_KEY_BO_CNT, cnt);
            nvs_commit(nvs);
            ESP_LOGW(TAG, "BROWNOUT reset detected - persistent count now %lu",
                     (unsigned long)cnt);
        }
        s.brownout_count = cnt;

        // Consecutive crash-reboot streak: increment on a crash-induced reset,
        // leave untouched otherwise. It is cleared to zero only by
        // boot_stats_note_healthy() once the device proves healthy this boot.
        uint32_t streak = 0;
        nvs_get_u32(nvs, NVS_KEY_PANIC_STREAK, &streak);
        if (is_crash_reason(reason, raw_reason)) {
            streak++;
            nvs_set_u32(nvs, NVS_KEY_PANIC_STREAK, streak);
            nvs_commit(nvs);
            ESP_LOGW(TAG, "Crash reboot (%s) - consecutive crash streak now %lu",
                     boot_stats_reset_reason_name(reason), (unsigned long)streak);
        }
        s.panic_streak = streak;

        // Lifetime crash evidence. Unlike the streak these are never cleared
        // by a healthy boot, nor by boot_stats_clear().
        s.panic_count = bump_lifetime_counter(nvs, NVS_KEY_PANIC_CNT,
                                              reason == ESP_RST_PANIC);
        s.watchdog_count = bump_lifetime_counter(nvs, NVS_KEY_WDT_CNT,
                                                 is_watchdog_reason(reason, raw_reason));

        nvs_close(nvs);
    } else {
        ESP_LOGW(TAG, "Failed to open NVS (%s); boot stats unavailable",
                 esp_err_to_name(err));
    }

    s.safe_mode = (s.panic_streak >= SAFE_MODE_PANIC_THRESHOLD);
    if (s.safe_mode) {
        ESP_LOGE(TAG, "SAFE MODE: %lu consecutive crash reboots >= threshold %d; "
                 "optional subsystems (e.g. demo mode) disabled this boot",
                 (unsigned long)s.panic_streak, SAFE_MODE_PANIC_THRESHOLD);
    }
    s.initialized = true;
}

uint32_t boot_stats_brownout_count(void) { return s.brownout_count; }

uint32_t boot_stats_panic_streak(void) { return s.panic_streak; }

uint32_t boot_stats_panic_count(void) { return s.panic_count; }

uint32_t boot_stats_watchdog_count(void) { return s.watchdog_count; }

bool boot_stats_in_safe_mode(void) { return s.safe_mode; }

bool boot_stats_note_healthy(void) {
    if (s.panic_streak == 0) return true;  // nothing persisted to clear
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "note_healthy: nvs_open failed (%s); will retry", esp_err_to_name(err));
        return false;  // leave RAM streak intact so a later call retries
    }
    err = nvs_set_u32(nvs, NVS_KEY_PANIC_STREAK, 0);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "note_healthy: persist failed (%s); will retry", esp_err_to_name(err));
        return false;  // do NOT zero RAM: the persisted value must stay
                       // authoritative until it is actually cleared
    }
    ESP_LOGI(TAG, "Device healthy - cleared crash streak (was %lu)",
             (unsigned long)s.panic_streak);
    s.panic_streak = 0;
    return true;
}

esp_reset_reason_t boot_stats_last_reset_reason(void) { return s.reason; }

uint32_t boot_stats_last_raw_reset_reason(void) { return s.raw_reason; }

const char* boot_stats_reset_reason_name(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:   return "POWER_ON";
        case ESP_RST_EXT:       return "EXTERNAL";
        case ESP_RST_SW:        return "SOFTWARE";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INTERRUPT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "OTHER_WDT";
        case ESP_RST_DEEPSLEEP: return "DEEP_SLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_USB:       return "USB";
        case ESP_RST_JTAG:      return "JTAG";
        case ESP_RST_EFUSE:     return "EFUSE_ERROR";
        case ESP_RST_PWR_GLITCH: return "POWER_GLITCH";
        case ESP_RST_CPU_LOCKUP: return "CPU_LOCKUP";
        default:                return "UNKNOWN";
    }
}

esp_err_t boot_stats_clear(void) {
    s.brownout_count = 0;
    s.panic_streak = 0;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, NVS_KEY_BO_CNT, 0);
        const esp_err_t e2 = nvs_set_u32(nvs, NVS_KEY_PANIC_STREAK, 0);
        if (err == ESP_OK) err = e2;
        const esp_err_t e3 = nvs_commit(nvs);
        if (err == ESP_OK) err = e3;
        nvs_close(nvs);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Boot stats counters cleared");
    } else {
        ESP_LOGW(TAG, "Boot stats counters cleared in RAM; saving failed (%s)",
                 esp_err_to_name(err));
    }
    return err;
}
