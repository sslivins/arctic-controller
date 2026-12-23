#pragma once

#include "event_log.h"
#include <esp_err.h>
#include <stddef.h>
#include <stdint.h>

/**
 * History partition layout (partitions.csv: history at 0x910000, 0x6F0000):
 *   [0, 256K)          dual-bank event journal
 *   [256K, 3008K)      telemetry ring (688 sectors)
 *   [3008K, 7104K)     fault-capture region (1024 sectors, fault_capture.cpp)
 * Units still on the pre-3.17 table have a 2 MiB history partition: the
 * telemetry ring uses everything after the events and fault capture is
 * unavailable ("legacy_2m").
 */
#define HISTORY_EVENT_REGION_SIZE (256 * 1024)
#define HISTORY_TELEMETRY_REGION_END (3008 * 1024)
#define HISTORY_TELEMETRY_MAX_SECTORS \
    ((HISTORY_TELEMETRY_REGION_END - HISTORY_EVENT_REGION_SIZE) / 4096)
#define HISTORY_CAPTURE_REGION_OFFSET HISTORY_TELEMETRY_REGION_END
#define HISTORY_CAPTURE_REGION_SIZE (4096 * 1024)
#define HISTORY_PARTITION_CURRENT_SIZE 0x6F0000
#define HISTORY_PARTITION_LEGACY_SIZE (2 * 1024 * 1024)
#define HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC 30
// Nominal look-back for the screens and the seed fallback, not the stored
// span. The 64 B format-3 ring really holds 15.0 days on the current table
// (687 x 63 samples) and 9.8 days on the legacy 2 MiB one (447 x 63):
// history_storage_telemetry_retention_s() reports the real figure.
#define HISTORY_TELEMETRY_RETENTION_DAYS 14
#define HISTORY_TELEMETRY_PAGE_CAPACITY 1024
// Format 3: 64 B records after a 32 B sector header.
#define HISTORY_TELEMETRY_RECORD_SIZE 64
#define HISTORY_TELEMETRY_RECORDS_PER_SECTOR ((4096 - 32) / HISTORY_TELEMETRY_RECORD_SIZE)

typedef enum {
    HISTORY_GEOMETRY_UNKNOWN = 0,
    HISTORY_GEOMETRY_CURRENT = 1,    // 0x6F0000: events + telemetry + captures
    HISTORY_GEOMETRY_LEGACY_2M = 2,  // pre-3.17 table: no capture region
} history_geometry_t;

typedef enum {
    HISTORY_TELEMETRY_MODE_UNKNOWN = 0,
    HISTORY_TELEMETRY_MODE_HEATING = 1,
    HISTORY_TELEMETRY_MODE_COOLING = 2,
    HISTORY_TELEMETRY_MODE_HOT_WATER = 3,
} history_telemetry_mode_t;

enum {
    HISTORY_TELEMETRY_CONNECTED = 1 << 0,
    HISTORY_TELEMETRY_COMPRESSOR_VALID = 1 << 1,
    HISTORY_TELEMETRY_COMPRESSOR_RUNNING = 1 << 2,
    HISTORY_TELEMETRY_INLET_VALID = 1 << 3,
    HISTORY_TELEMETRY_OUTLET_VALID = 1 << 4,
    HISTORY_TELEMETRY_SETPOINT_VALID = 1 << 5,
    // Set only by firmware 3.2.0+; older samples carry no tank reading.
    HISTORY_TELEMETRY_TANK_VALID = 1 << 6,
    // Set only by firmware with the energy ledger; older samples carry no power.
    HISTORY_TELEMETRY_POWER_VALID = 1 << 7,
};

// Second flags byte (journal format 2+). Samples recorded in format 1 read
// back with none of these set.
enum {
    // Heat output and COP, averaged over the time the estimate was valid
    // within the sample (compressor running, not defrosting).
    HISTORY_TELEMETRY_HEAT_VALID = 1 << 0,
    HISTORY_TELEMETRY_COP_VALID = 1 << 1,
    HISTORY_TELEMETRY_OUTDOOR_COIL_VALID = 1 << 2,
    HISTORY_TELEMETRY_OUTDOOR_AIR_VALID = 1 << 3,
};

// Third flags word (journal format 3+): validity of the refrigerant-circuit
// and electrical fields. Samples recorded in formats 1-2 read back with none
// set.
enum {
    HISTORY_TELEMETRY_SUCTION_VALID = 1 << 0,
    HISTORY_TELEMETRY_DISCHARGE_VALID = 1 << 1,
    HISTORY_TELEMETRY_IPM_VALID = 1 << 2,
    HISTORY_TELEMETRY_COMPRESSOR_HZ_VALID = 1 << 3,
    HISTORY_TELEMETRY_FAN_VALID = 1 << 4,
    HISTORY_TELEMETRY_EEV_VALID = 1 << 5,
    HISTORY_TELEMETRY_EEV_AUX_VALID = 1 << 6,
    HISTORY_TELEMETRY_AC_CURRENT_VALID = 1 << 7,
    HISTORY_TELEMETRY_DC_BUS_VALID = 1 << 8,
    HISTORY_TELEMETRY_FLAGS3_ALL = 0x1FF,
};

typedef struct {
    uint32_t timestamp;
    uint32_t sequence;
    int16_t inlet_deci_c;
    int16_t outlet_deci_c;
    int16_t setpoint_deci_c;
    uint8_t mode;
    uint8_t flags;
    int16_t tank_deci_c;
    // Electrical power averaged over the sample interval (W). Meaningful only
    // with HISTORY_TELEMETRY_POWER_VALID.
    uint16_t average_power_w;
    // Heat delivered (heating/hot water) or removed (cooling), W. Meaningful
    // only with HISTORY_TELEMETRY_HEAT_VALID.
    uint16_t average_heat_w;
    // COP x100. Meaningful only with HISTORY_TELEMETRY_COP_VALID.
    uint16_t average_cop_x100;
    int16_t outdoor_coil_deci_c;
    int16_t outdoor_air_deci_c;
    uint8_t flags2;
    // Format 3 fields, each meaningful only with its flags3 bit. Compressor
    // frequency and AC current are time-weighted averages over the sample
    // interval (valid time only); the rest are the last reading before the
    // sample boundary.
    uint16_t flags3;
    int16_t suction_deci_c;
    int16_t discharge_deci_c;
    int16_t ipm_deci_c;
    uint16_t compressor_deci_hz;
    uint16_t fan_rpm;
    uint16_t eev_steps;
    uint16_t eev_aux_steps;
    uint16_t ac_deci_a;
    uint16_t dc_bus_deci_v;
} history_telemetry_sample_t;

esp_err_t history_storage_init(void);

/**
 * Load events oldest-first into contiguous output arrays.
 */
esp_err_t history_storage_load_events(event_entry_t* entries,
                                      uint32_t* event_ids,
                                      size_t capacity,
                                      size_t* count,
                                      uint32_t* next_event_id);

/**
 * Append a new version of an event. Updating an existing event uses the same
 * event ID, which preserves timestamp backfills without rewriting flash.
 */
esp_err_t history_storage_append_event(uint32_t event_id, const event_entry_t* entry);

/**
 * Atomically compact a ring buffer into the inactive bank. The old committed
 * bank remains valid until the replacement bank is fully written and committed.
 */
esp_err_t history_storage_replace_events(const event_entry_t* entries,
                                         const uint32_t* event_ids,
                                         size_t capacity,
                                         size_t head,
                                         size_t count);

esp_err_t history_storage_append_telemetry(
    const history_telemetry_sample_t* sample);

esp_err_t history_storage_query_telemetry(
    uint32_t start_timestamp,
    uint32_t end_timestamp,
    history_telemetry_sample_t* samples,
    size_t capacity,
    size_t* count);

esp_err_t history_storage_latest_telemetry_timestamp(uint32_t* timestamp);

/** Partition geometry, detected at init (UNKNOWN before or on failure). */
history_geometry_t history_storage_geometry(void);
const char* history_storage_geometry_name(history_geometry_t geometry);
/** Number of telemetry sectors the ring uses (0 before init). */
size_t history_storage_telemetry_sectors(void);
/** Telemetry the ring can hold, in seconds (one sector is always free). */
uint32_t history_storage_telemetry_retention_s(void);
/** Size of the history partition in bytes (0 when not found). */
size_t history_storage_partition_size(void);
/**
 * The fault-capture region. Available only on the current geometry; returns
 * false (and nulls) otherwise.
 */
bool history_storage_capture_region(const void** partition, size_t* offset, size_t* size);
/** True once history_storage_begin_reboot() has been called. */
bool history_storage_reboot_pending(void);

/**
 * Block new telemetry operations and wait for an in-flight operation before
 * the history partition is erased.
 */
void history_storage_prepare_factory_reset(void);

/**
 * Permanently stop accepting new event/telemetry flash writes and wait for any
 * in-flight write to complete. Call immediately before rebooting so that no
 * esp_partition operation is running when esp_restart_noos() stalls the other
 * core and runs Cache_WriteBack_All() (an in-flight SPI-flash op would make the
 * cache write-back fault with a Store access fault in ROM). Not reversible.
 */
void history_storage_begin_reboot(void);

#ifdef CONFIG_TEST_ENDPOINTS
esp_err_t history_storage_seed_telemetry_for_test(
    const history_telemetry_sample_t* samples,
    size_t count);
#endif
