/*
 * Arctic Heat Pump Controller
 * Settings storage guard (#461 stage 1): never wipe the NVS partition.
 *
 * nvs_guard_init() replaces the old "erase and re-init on NO_FREE_PAGES /
 * NEW_VERSION_FOUND" in app_main. When the flash copy mounts, nothing changes
 * (FLASH mode). When it doesn't, the firmware never erases the partition and
 * never writes to it for the rest of the boot:
 *
 *   NO_FREE_PAGES   -> copy the partition to PSRAM, add a spare page and run
 *                      NVS from that copy (RAM mode). Settings work; changes
 *                      last until restart.
 *   NEW_VERSION     -> a newer firmware wrote a newer format. Run from a blank
 *                      RAM store with built-in defaults (DEGRADED), and hold
 *                      a pending OTA image unverified so a restart rolls back.
 *   anything else   -> DEGRADED, blank RAM store if one can be mounted, or no
 *                      store at all.
 *
 * IDF's own repairs inside the normal flash mount still happen, as they did
 * before. The only explicit erase left is factory reset.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NVS_STORE_FLASH = 0,     ///< normal: settings saved to flash
    NVS_STORE_RAM,           ///< running from a RAM copy of the saved settings
    NVS_STORE_DEGRADED,      ///< built-in defaults; saved settings not loaded
} nvs_store_mode_t;

typedef enum {
    NVS_GUARD_REASON_NONE = 0,
    NVS_GUARD_REASON_NO_FREE_PAGES,
    NVS_GUARD_REASON_NEW_VERSION,
    NVS_GUARD_REASON_UNSUPPORTED_GEOMETRY,
    NVS_GUARD_REASON_MOUNT_ERROR,
    NVS_GUARD_REASON_SNAPSHOT_FAILED,
    NVS_GUARD_REASON_RAM_MOUNT_FAILED,
    NVS_GUARD_REASON_CRITICAL_CHECK_FAILED,
} nvs_guard_reason_t;

/** Mount the settings store. Call once, first thing in app_main. */
void nvs_guard_init(void);

nvs_store_mode_t nvs_guard_mode(void);
nvs_guard_reason_t nvs_guard_reason(void);

/** True only in FLASH mode: writes reach flash and survive a restart. */
bool nvs_guard_persistent(void);

/**
 * False in DEGRADED when not even a blank RAM store could be mounted. The
 * unit then runs with network features off (Wi-Fi refuses to start, so no
 * web/API, Home Assistant or OTA) and only local control.
 */
bool nvs_guard_has_store(void);

/**
 * What the screen shows: the no-store message. Same as !has_store, except
 * that the testfw "no_store_ui" fixture shows it over a working store so the
 * unit stays reachable for screenshots.
 */
bool nvs_guard_show_no_store(void);

/** True when the flash mount hit NEW_VERSION_FOUND (OTA commit is held). */
bool nvs_guard_new_version(void);

/** "flash", "ram" or "degraded". */
const char* nvs_guard_mode_key(nvs_store_mode_t mode);
/** "none", "no_free_pages", "new_version", ... */
const char* nvs_guard_reason_key(nvs_guard_reason_t reason);

/**
 * Settings in the saved copy that the RAM store doesn't serve as they were:
 * absent + possibly replaced (an older value) + damaged entries with no
 * trustworthy name. 0 means every setting loaded as its newest intact copy.
 */
uint32_t nvs_guard_lost_count(void);
uint32_t nvs_guard_absent_count(void);
uint32_t nvs_guard_replaced_count(void);
uint32_t nvs_guard_unidentified_count(void);
/** True once the lost-settings scan has run (RAM mode only). */
bool nvs_guard_scan_ran(void);
/** True only if the scan ran and finished; false if it was cut short or never ran. */
bool nvs_guard_scan_complete(void);
/** Up to 8 names "namespace/key" (absent or replaced); index >= count returns NULL. */
uint32_t nvs_guard_lost_name_count(void);
const char* nvs_guard_lost_name(uint32_t index);
/** Critical groups cleared from the RAM copy because they failed sanity checks. */
uint32_t nvs_guard_dropped_group_count(void);
const char* nvs_guard_dropped_group(uint32_t index);

/** Raw copy of the partition taken when the flash mount failed; NULL if none. */
const uint8_t* nvs_guard_snapshot(size_t* len);

typedef struct {
    uint32_t total_us;           ///< whole rescue, from the failed mount
    uint32_t snapshot_us;
    uint32_t mount_us;
    uint32_t psram_retained;     ///< bytes kept for the rest of the boot
    uint32_t internal_free_before;
    uint32_t internal_free_after;
    uint32_t internal_largest_after;
    uint32_t stack_hwm_bytes;    ///< boot task stack high-water after the rescue
    uint32_t max_step_us;        ///< longest unyielded step (one 4 KiB read or copy)
    uint32_t yields;             ///< times the rescue gave way to other tasks
    uint32_t internal_min_free;  ///< lowest internal free heap since boot, after the rescue
    uint32_t scan_us;            ///< lost-settings scan, yields included
    uint32_t scan_max_step_us;   ///< its longest unyielded step
    uint32_t scan_steps;
    uint32_t scan_yields;
} nvs_guard_metrics_t;

const nvs_guard_metrics_t* nvs_guard_metrics(void);

/** Test firmware only: the fixture variant this boot runs, or NULL. */
const char* nvs_guard_fixture(void);

#ifdef CONFIG_TEST_ENDPOINTS
/**
 * testfw: arm a one-shot rescue boot (RTC memory, never NVS) and restart.
 * Variants: "ram" (real NO_FREE_PAGES image -> RAM mode), "new_version",
 * "no_store" (both DEGRADED; restart after 90 s; no_store has no network),
 * "defaults_ui" / "no_store_ui" / "new_version_ui" (DEGRADED UI over a RAM copy of the live
 * settings so the unit stays reachable for screenshots), "ram_lost" (as
 * "ram", with one non-critical string damaged so one setting is lost),
 * "no_store_nonet" (as "no_store", and the network stack start-up is made to
 * fail). Returns false for an unknown variant.
 */
bool nvs_guard_test_arm(const char* variant, uint32_t fault, uint32_t auth_setup);

/**
 * testfw: fake the web sign-in setup state for the armed boot only (RTC, never
 * NVS; the next boot is real again). Only auth_mgr_setup_complete() sees it,
 * so sign-in and the API key keep working while the backup export is denied.
 */
enum {
    NVS_GUARD_TEST_AUTH_REAL = 0,
    NVS_GUARD_TEST_AUTH_FACTORY = 1,     ///< as if the factory sign-in were still in place
    NVS_GUARD_TEST_AUTH_INCOMPLETE = 2,  ///< as if no password had been set
};
uint32_t nvs_guard_test_auth_setup(void);

/** testfw fault injection for nvs_guard_test_arm() (UI variants only). */
enum {
    NVS_GUARD_TEST_FAULT_NONE = 0,
    NVS_GUARD_TEST_FAULT_REJECT = 1,   ///< reject the fixture after its RAM store mounted
    NVS_GUARD_TEST_FAULT_UNMOUNT = 2,  ///< ...and make that store's unmount fail
};

/** testfw: cancel an arm that was never used (e.g. the restart could not be scheduled). */
void nvs_guard_test_disarm(void);

/** The last fixture boot's report (RTC memory; survives the auto-restart). */
typedef struct {
    char variant[16];
    char mode[12];
    char reason[24];
    char rejected[16];               ///< why the fixture fell back to a normal boot, or ""
    nvs_guard_metrics_t metrics;
    uint32_t lost;
    uint8_t nvs_sha256_at_boot[32];  ///< live flash partition, read before anything else.
                                     ///< The served snapshot's own SHA (it differs for
                                     ///< ram/new_version, which damage their copy) is
                                     ///< computed by the report endpoint.
    bool auto_restarted;
    uint32_t uptime_s;               ///< when the report was last updated
} nvs_guard_test_report_t;

bool nvs_guard_test_report(nvs_guard_test_report_t* out);
#endif

#ifdef NVS_GUARD_HOST_TEST
/** Host harness (test/nvs_host) fault injection; not in firmware. */
typedef struct {
    bool snap_alloc, snap_read, ram_alloc, ram_mount, critical_clear, blank_alloc, blank_mount;
} nvs_guard_faults_t;
extern nvs_guard_faults_t nvs_guard_faults;
/** Unmount any RAM store, free the buffers and forget this boot (second boot). */
void nvs_guard_host_reset(void);
#endif

#ifdef __cplusplus
}
#endif
