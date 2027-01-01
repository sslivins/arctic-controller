/*
 * Arctic Heat Pump Controller
 * Boot / reset statistics
 *
 * Persists across reboots (NVS) the number of brownout resets, so power-supply
 * sags survive the reboot they cause and can be inspected after the fact. The
 * RAM event log is wiped on every boot, so it alone cannot tell you how often
 * the board has browned out over a test session — this module can.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <esp_system.h>   // esp_reset_reason_t

#ifdef __cplusplus
extern "C" {
#endif

// ESP32-P4 ROM reset codes (soc/reset_reasons.h) for the RTC watchdog. ESP-IDF
// folds these, together with the main-system watchdogs, into ESP_RST_WDT.
#define BOOT_RAW_RST_CORE_RWDT 0x09
#define BOOT_RAW_RST_CPU_RWDT  0x0D
#define BOOT_RAW_RST_SYS_RWDT  0x10

/**
 * @brief True if an ESP_RST_WDT reset was the RTC watchdog firing during
 *        startup rather than a hang of the running firmware.
 *
 * The RTC watchdog guards the bootloader and is switched off by ESP-IDF before
 * app_main, and this firmware never re-arms it. So an RTC-watchdog reset means
 * the chip stalled while starting up, which is what power coming back unevenly
 * after an outage tends to cause. The only other source is a panic handler that
 * hangs while saving its crash dump, which is rare.
 *
 * @param reason      Value from esp_reset_reason().
 * @param raw_reason  Value from esp_rom_get_reset_reason(0); 0 if unknown.
 */
static inline bool boot_stats_is_startup_stall(esp_reset_reason_t reason,
                                               uint32_t raw_reason) {
    return reason == ESP_RST_WDT &&
           (raw_reason == BOOT_RAW_RST_CORE_RWDT ||
            raw_reason == BOOT_RAW_RST_CPU_RWDT ||
            raw_reason == BOOT_RAW_RST_SYS_RWDT);
}

/**
 * @brief Initialize persistent boot/reset statistics. Call once at startup,
 *        AFTER NVS has been initialized. Pass the values from
 *        esp_reset_reason() and esp_rom_get_reset_reason(0). If the reason is
 *        a brownout, the persistent brownout counter (in NVS) is incremented
 *        and committed. A startup stall (see boot_stats_is_startup_stall) is
 *        not counted as a crash or a watchdog reset.
 */
void boot_stats_init(esp_reset_reason_t reason, uint32_t raw_reason);

/**
 * @brief The raw ROM reset code for the current boot (as passed to
 *        boot_stats_init), e.g. 0x10 for an RTC watchdog reset.
 */
uint32_t boot_stats_last_raw_reset_reason(void);

/**
 * @brief Total number of brownout resets recorded across all boots (NVS).
 */
uint32_t boot_stats_brownout_count(void);

/**
 * @brief The reset reason for the current boot (as passed to boot_stats_init).
 */
esp_reset_reason_t boot_stats_last_reset_reason(void);

/**
 * @brief Short human-readable name for a reset reason ("BROWNOUT", ...).
 */
const char* boot_stats_reset_reason_name(esp_reset_reason_t reason);

/**
 * @brief Reset the persistent brownout counter to zero (e.g. before a test).
 *        The RAM counters are always cleared. Returns ESP_OK only when the
 *        zeroed counters were committed to NVS; otherwise the first NVS error.
 */
esp_err_t boot_stats_clear(void);

/**
 * @brief Number of consecutive crash-induced reboots (panic / task WDT /
 *        interrupt WDT) recorded across boots (NVS). Reset to zero once the
 *        device proves healthy via boot_stats_note_healthy(). A brief power
 *        cycle or a clean software reset does not clear it — only a healthy
 *        boot does — so a genuine crash loop is distinguishable from a one-off.
 */
uint32_t boot_stats_panic_streak(void);

/**
 * @brief Lifetime number of panic resets (ESP_RST_PANIC) recorded in NVS.
 *        Never cleared by boot_stats_note_healthy() or boot_stats_clear().
 */
uint32_t boot_stats_panic_count(void);

/**
 * @brief Lifetime number of watchdog resets (task / interrupt / other WDT)
 *        recorded in NVS. Never cleared by boot_stats_note_healthy() or
 *        boot_stats_clear().
 */
uint32_t boot_stats_watchdog_count(void);

/**
 * @brief True if this boot entered SAFE MODE because the consecutive
 *        crash-reboot streak reached the safe-mode threshold. In safe mode the
 *        firmware disables optional/risky subsystems (e.g. demo mode) so a
 *        crashing optional path cannot hold the device in an unrecoverable
 *        boot loop. The value is fixed for the duration of the current boot.
 */
bool boot_stats_in_safe_mode(void);

/**
 * @brief Clear the consecutive crash-reboot streak in NVS. Call once the device
 *        has proven healthy (up for a stability window) so a later isolated
 *        crash does not immediately re-enter safe mode. Does not change the
 *        current boot's safe-mode state.
 * @return true if the streak is now cleared (or was already zero); false if the
 *         NVS persist failed and the caller should retry later.
 */
bool boot_stats_note_healthy(void);

#ifdef __cplusplus
}
#endif
