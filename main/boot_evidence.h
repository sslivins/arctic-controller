/*
 * Arctic Heat Pump Controller
 * Boot evidence (#459, Stage 1: observation only)
 *
 * Records how each boot started, for later analysis of mains power blips that
 * the chip reports as a watchdog reset (raw 0x07). It never changes how a
 * reset is classified, counted, logged or shown.
 *
 * Sequence in app_main:
 *   1. boot_evidence_arm_marker()  right after drive_de_low_early(): reads the
 *      LP_SYSTEM_REG_LP_STORE15 marker register, writes the magic (when
 *      CONFIG_ARCTIC_RESET_MARKER_WRITE) and reads it back. RAM only.
 *   2. boot_evidence_record()      after boot_stats_init() and
 *      event_log_record_reset_reason(), before the web servers start: hashes
 *      the flashed bootloader once, then appends and saves this boot's record.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <esp_system.h>
#include <cJSON.h>

#ifdef __cplusplus
extern "C" {
#endif

void boot_evidence_arm_marker(void);
void boot_evidence_record(esp_reset_reason_t reason, uint32_t raw_reason);

/** Read the marker register now (test endpoints and diagnostics). */
uint32_t boot_evidence_read_marker(void);
/** Write the marker register (test firmware only uses this). */
void boot_evidence_write_marker(uint32_t value);

/**
 * Full evidence document: marker, platform, current record, ring (oldest
 * first) and pinned pair. Built from a snapshot; no flash I/O. Caller frees.
 */
cJSON* boot_evidence_create_json(void);

/** Compact current-boot object for /api/status (RAM only). */
void boot_evidence_add_current(cJSON* parent, const char* key);

/**
 * POST /api/brownout/clear (only): clear the pinned pair, then write the
 * response body to `buf`. `counters_err` is boot_stats_clear()'s result.
 * Returns the HTTP status (200, or 500 when the counters or the pin could not
 * be cleared on flash). A pin known to be absent is not rewritten.
 */
int boot_evidence_brownout_clear(esp_err_t counters_err, char* buf, size_t n);

/**
 * POST /api/brownout/clear while the settings store is not on flash (#461):
 * nothing is cleared. Writes the body and returns 409.
 */
int boot_evidence_brownout_clear_refused(char* buf, size_t n);

#ifdef __cplusplus
}
#endif
