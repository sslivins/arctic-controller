/*
 * Arctic Heat Pump State and Control
 */

#include "sdkconfig.h"
#include "heatpump_controller.h"
#include "macon_master_iface.h"
#include "heatpump_errors.h"
#include "event_log.h"
#include "macon_state.h"
#include "macon_fields.h"
#include "macon_image.h"
#include "macon_advanced_params.h"
#include "macon_listener.h"
#include "macon_master.h"
#include "macon_faults.h"
#include "macon_fluid.h"
#include "ext_temp_sensors.h"
#include "daily_energy_store.h"
#include "energy_ledger.h"
#include "energy_store.h"
#include "run_store.h"
#include "history_storage.h"
#include "time_manager.h"
#include "task_report.h"
#include "fault_capture.h"
#include "fault_capture_triggers.h"
#include "telemetry_feed.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <atomic>
#include <math.h>
#include <atomic>
#include <string.h>
#include <stdio.h>
#include <time.h>

static const char* TAG = "arctic";

namespace arctic {

// Forward declaration: decode the real-Tuya register cache into HeatPumpState.
// cov: which windows this ingest refreshed (nullptr = the demo/test paths,
// where every reading is current). now: one timestamp for the whole update.
static void applyMaconMapping(const MaconCoverage* cov = nullptr, uint32_t now = 0);
static void pushCaptureFrame(uint8_t mask);

// State protected by mutex
static HeatPumpState s_state;
static SemaphoreHandle_t s_state_mutex = nullptr;
#if CONFIG_DEMO_MODE
static TaskHandle_t s_demo_sync_task = nullptr;
static bool s_demo_sync_enabled = false;
#endif
static bool s_demo_mode = false;
static bool s_feed_mode = false;  // Passive Tuya external-feed mode
static uint32_t s_holding_window_ms = 0;
static uint32_t s_telemetry_window_ms = 0;
static bool s_inlet_valid = false;
static bool s_outlet_valid = false;
static bool s_tank_valid = false;
static bool s_outdoor_coil_valid = false;
static bool s_outdoor_air_valid = false;
static bool s_suction_valid = false;
static bool s_discharge_valid = false;
static bool s_ipm_valid = false;
// Energy ledger, under s_state_mutex.
static energy::EnergyLedger s_ledger;
static bool s_ledger_loaded = false;
static energy::Lifetime s_lifetime = {};
static bool s_lifetime_valid = false;
// Handed from the poll task to persistEnergyLedger(), under s_state_mutex.
static energy::DayRecord s_closed_day = {};
static bool s_closed_pending = false;
static uint64_t s_migrate_ws = 0;
// Serialises persistEnergyLedger() between the recorder task and a restart.
static SemaphoreHandle_t s_persist_mutex = nullptr;
static energy::Day s_ledger_day = {};
static constexpr uint32_t TELEMETRY_FRESHNESS_MS = 90000;
static_assert(TELEMETRY_FRESHNESS_MS == fc::StateTriggers::kRebaselineMs,
              "pseudo-code reconnect boundary is the telemetry connected flag's");
static_assert(TELEMETRY_FRESHNESS_MS == TelemetryFeed::kFreshnessMs,
              "snapshot and per-field freshness must agree");
// Per-field freshness (each reading ages on the window that carried it) and
// the 30 s averages, under s_state_mutex.
static TelemetryFeed s_telemetry_feed;
// 30 s sample cuts, under s_state_mutex. The queue is PSRAM; the recorder
// drains it within one interval, so 4 entries only cover a stalled recorder.
static constexpr uint32_t kTelemetryCutMs = HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC * 1000;
static constexpr size_t kCutQueue = 4;
EXT_RAM_BSS_ATTR static TelemetryCut s_cut_queue[kCutQueue];
static uint8_t s_cut_head = 0;
static uint8_t s_cut_count = 0;
// Written under s_state_mutex; telemetryMsUntilCut() reads it lock-free.
static std::atomic<uint32_t> s_next_cut_ms{0};
static uint32_t s_cuts_dropped = 0;
// Per-run summaries, under s_state_mutex. Finished runs wait here for
// persistEnergyLedger() to store them.
static energy::RunTracker s_runs;
static constexpr size_t kRunQueue = 4;
static energy::RunRecord s_run_queue[kRunQueue];
static size_t s_run_queued = 0;
// Updated in applyMaconMapping() under s_state_mutex.
static TempTrendTracker s_tank_trend = make_tank_trend_tracker();
static TempTrendTracker s_outlet_trend = make_water_trend_tracker();
static TempTrendTracker s_inlet_trend = make_water_trend_tracker();
static bool s_cooling_setpoint_valid = false;
static bool s_heating_setpoint_valid = false;
static bool s_hot_water_setpoint_valid = false;
static bool s_mode_valid = false;
static bool s_compressor_valid = false;
// Whether the heating setpoint has been decoded at all.
static bool s_heating_setpoint_decoded = false;

// Connection state tracking
static bool s_was_connected = false;  // For logging state changes

// Previous state for event detection (compared each poll cycle)
static bool s_prev_unit_on = false;
static WorkingMode s_prev_mode = WorkingMode::COOLING;
static bool s_prev_compressor = false;
static bool s_prev_fan = false;
static bool s_prev_pump = false;
static bool s_prev_aux_heater = false;
static bool s_prev_defrosting = false;
static uint8_t s_prev_fault_bytes[5] = {0};  // the five opaque Macon fault-byte groups
static int16_t s_prev_cooling_sp = 0;
static int16_t s_prev_heating_sp = 0;
static int16_t s_prev_hotwater_sp = 0;
static bool s_prev_state_valid = false;  // False until first successful poll
// Per-field baselines: the first bus window after boot often lacks the mode /
// setpoint registers, so those fields only get a baseline once they decode.
static bool s_prev_mode_valid = false;
static bool s_prev_cooling_sp_valid = false;
static bool s_prev_heating_sp_valid = false;
static bool s_prev_hotwater_sp_valid = false;

// Get current time in milliseconds
static uint32_t getTimeMs() {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool elapsed_within(uint32_t now, uint32_t then, uint32_t limit) {
    return then != 0 && (uint32_t)(now - then) <= limit;
}

// ============================================================================
// Register Image
// ============================================================================
// The heat pump's register state is held OPAQUELY in a MaconImage. The
// controller never references a register address, bit position, or scaling
// factor: the arctic-macon library owns all of that. The image is mutated
// through semantic operations (set_flag/set_value/set_fault/ingest/…) under
// s_image_mutex; applyMaconMapping() copies it under that lock, releases it,
// then decodes the copy — so the image lock and the state lock are never held
// at the same time.
static MaconImage s_image;
static SemaphoreHandle_t s_image_mutex = nullptr;

static void ensureImageMutex() {
    if (s_state_mutex == nullptr) {
        s_state_mutex = xSemaphoreCreateMutex();
        task_report_register_lock("heat pump state", s_state_mutex);
    }
    if (s_image_mutex == nullptr) {
        s_image_mutex = xSemaphoreCreateMutex();
        task_report_register_lock("Macon image", s_image_mutex);
    }
    if (s_persist_mutex == nullptr) {
        s_persist_mutex = xSemaphoreCreateMutex();
        task_report_register_lock("heat pump persist", s_persist_mutex);
    }
}

static inline void imageLock()   { if (s_image_mutex) xSemaphoreTake(s_image_mutex, portMAX_DELAY); }
static inline void imageUnlock() { if (s_image_mutex) xSemaphoreGive(s_image_mutex); }

// Observed-window diagnostic catalog and the passive/active ingest engines all
// live in the arctic-macon library, so the controller holds no frame, window,
// or register knowledge. The listener drains passive-bus bytes; the image sink
// ingests active-master poll windows. Both write s_image + s_observed under the
// image lock (the caller serialises access).
static MaconObservedCatalog s_observed;
static MaconListener        s_listener(s_image, s_observed);
static MaconImageSink       s_live_sink(s_image, s_observed);


// Compare the freshly-updated s_state against the previous snapshot and record
// operational events (power/mode/setpoint/component/defrost/error transitions).
// The caller MUST hold s_state_mutex. Used by demo synchronization and the
// passive/active Tuya feed path.
static void detectAndLogStateEvents() {
    // ---- Event detection: compare current vs previous state ----
    if (s_prev_state_valid) {
        // Power on/off
        if (s_state.unit_on != s_prev_unit_on) {
            event_log_record(s_state.unit_on ? EVENT_POWER_ON : EVENT_POWER_OFF, 0);
        }
        // Mode changed
        if (s_mode_valid && s_prev_mode_valid && s_state.working_mode != s_prev_mode) {
            uint32_t payload = ((uint32_t)s_prev_mode << 8) | (uint32_t)s_state.working_mode;
            event_log_record(EVENT_MODE_CHANGED, payload);
        }
        // Setpoint changes
        if (s_cooling_setpoint_valid && s_prev_cooling_sp_valid &&
            s_state.cooling_setpoint != s_prev_cooling_sp) {
            uint32_t payload = ((uint32_t)EVENT_SETPOINT_COOLING << 16) | ((uint16_t)s_prev_cooling_sp << 8) | (uint16_t)s_state.cooling_setpoint;
            event_log_record(EVENT_SETPOINT_CHANGED, payload);
        }
        if (s_heating_setpoint_decoded && s_prev_heating_sp_valid &&
            s_state.heating_setpoint != s_prev_heating_sp) {
            uint32_t payload = ((uint32_t)EVENT_SETPOINT_HEATING << 16) | ((uint16_t)s_prev_heating_sp << 8) | (uint16_t)s_state.heating_setpoint;
            event_log_record(EVENT_SETPOINT_CHANGED, payload);
        }
        if (s_hot_water_setpoint_valid && s_prev_hotwater_sp_valid &&
            s_state.hot_water_setpoint != s_prev_hotwater_sp) {
            uint32_t payload = ((uint32_t)EVENT_SETPOINT_HOT_WATER << 16) | ((uint16_t)s_prev_hotwater_sp << 8) | (uint16_t)s_state.hot_water_setpoint;
            event_log_record(EVENT_SETPOINT_CHANGED, payload);
        }
        // Component state changes
        bool cur_comp = s_state.isCompressorRunning();
        if (cur_comp != s_prev_compressor) {
            event_log_record(cur_comp ? EVENT_COMPRESSOR_ON : EVENT_COMPRESSOR_OFF, 0);
        }
        bool cur_fan = s_state.isFanRunning();
        if (cur_fan != s_prev_fan) {
            event_log_record(cur_fan ? EVENT_FAN_ON : EVENT_FAN_OFF, 0);
        }
        bool cur_pump = s_state.isWaterPumpRunning();
        if (cur_pump != s_prev_pump) {
            event_log_record(cur_pump ? EVENT_PUMP_ON : EVENT_PUMP_OFF, 0);
        }
        bool cur_aux = s_state.isBackupHeaterOn();
        if (cur_aux != s_prev_aux_heater) {
            event_log_record(cur_aux ? EVENT_AUX_HEATER_ON : EVENT_AUX_HEATER_OFF, 0);
        }
        // Defrost
        bool cur_defrost = s_state.isDefrosting();
        if (cur_defrost != s_prev_defrosting) {
            event_log_record(cur_defrost ? EVENT_DEFROST_START : EVENT_DEFROST_END, 0);
        }
    }
    {
        // Fault changes: decode the previous and current fault bytes into
        // semantic sites (the library skips the RUN indicator) and diff by
        // opaque site id. The event-log payload is that site id — no register
        // or bit position is handled here.
        // Unlike the other fields this also runs on the first poll, against an
        // all-clear baseline: a fault already present at boot is logged as
        // appeared, so its later clear pairs up (the history charts rebuild
        // fault spans from these pairs).
        // Keep these large (MAX_ACTIVE_FAULTS-entry, ~1.5 KB each) decode
        // buffers OFF the stack. This runs on the demo-sync task's modest 4 KB
        // stack, and a full fault set plus the event_log calls below would
        // otherwise overflow it (observed: "stack overflow in task
        // arctic_demo_sync"). Safe as static because every caller of
        // detectAndLogStateEvents() holds s_state_mutex, so only one execution
        // is ever in this region at a time.
        static MaconFault prev_f[arctic::MAX_ACTIVE_FAULTS];
        static MaconFault cur_f[arctic::MAX_ACTIVE_FAULTS];
        const size_t np = macon_decode_faults(
            s_prev_fault_bytes[0], s_prev_fault_bytes[1], s_prev_fault_bytes[2],
            s_prev_fault_bytes[3], s_prev_fault_bytes[4], prev_f, arctic::MAX_ACTIVE_FAULTS);
        const size_t nc = macon_decode_faults(
            s_state.fault_run, s_state.fault_ee, s_state.fault_comp,
            s_state.fault_elec, s_state.fault_ref, cur_f, arctic::MAX_ACTIVE_FAULTS);
        for (size_t i = 0; i < nc; ++i) {
            bool was_present = false;
            for (size_t j = 0; j < np; ++j) {
                if (prev_f[j].site == cur_f[i].site) { was_present = true; break; }
            }
            if (!was_present) {
                event_log_record(EVENT_ERROR_APPEARED, cur_f[i].site);
                // Same edge as the event (#429): one detector for both.
                fault_capture::trip(cur_f[i].site);
            }
        }
        for (size_t j = 0; j < np; ++j) {
            bool still_present = false;
            for (size_t i = 0; i < nc; ++i) {
                if (cur_f[i].site == prev_f[j].site) { still_present = true; break; }
            }
            if (!still_present) event_log_record(EVENT_ERROR_CLEARED, prev_f[j].site);
        }
    }

    // Update previous state
    s_prev_unit_on = s_state.unit_on;
    // Only advance a field's baseline while it decodes, so a window that lacks
    // it neither seeds a bogus 0 nor wipes the last known value.
    if (s_mode_valid) {
        s_prev_mode = s_state.working_mode;
        s_prev_mode_valid = true;
    }
    if (s_cooling_setpoint_valid) {
        s_prev_cooling_sp = s_state.cooling_setpoint;
        s_prev_cooling_sp_valid = true;
    }
    if (s_heating_setpoint_decoded) {
        s_prev_heating_sp = s_state.heating_setpoint;
        s_prev_heating_sp_valid = true;
    }
    if (s_hot_water_setpoint_valid) {
        s_prev_hotwater_sp = s_state.hot_water_setpoint;
        s_prev_hotwater_sp_valid = true;
    }
    s_prev_compressor = s_state.isCompressorRunning();
    s_prev_fan = s_state.isFanRunning();
    s_prev_pump = s_state.isWaterPumpRunning();
    s_prev_aux_heater = s_state.isBackupHeaterOn();
    s_prev_defrosting = s_state.isDefrosting();
    s_prev_fault_bytes[0] = s_state.fault_run;
    s_prev_fault_bytes[1] = s_state.fault_ee;
    s_prev_fault_bytes[2] = s_state.fault_comp;
    s_prev_fault_bytes[3] = s_state.fault_elec;
    s_prev_fault_bytes[4] = s_state.fault_ref;
    s_prev_state_valid = true;
}

// Re-decode the image into HeatPumpState after a demo-mode mutation AND
// synchronously record any resulting transitions, mirroring the demoSyncTask /
// applyIngestResult post-mapping sequence.
//
// Without this, event logging is deferred to the demoSyncTask's 500 ms tick,
// which diffs current-vs-previous state. A test that injects a fault and then
// clears it faster than one tick (it only waits on /api/heatpump/errors, which
// applyMaconMapping updates synchronously) leaves the diff loop observing no net
// change, so neither EVENT_ERROR_APPEARED nor EVENT_ERROR_CLEARED is ever
// recorded — the event log stays empty and test_system_start_event_present
// flakes. Logging here makes demo fault mutations deterministic: by the time the
// endpoint returns, the transition is in the durable log. Serialised against
// demoSyncTask via s_state_mutex (detectAndLogStateEvents requires it held).
static void applyDemoMutationAndLog() {
    applyMaconMapping();

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    detectAndLogStateEvents();
    const uint8_t f_run  = s_state.fault_run;
    const uint8_t f_ee   = s_state.fault_ee;
    const uint8_t f_comp = s_state.fault_comp;
    const uint8_t f_elec = s_state.fault_elec;
    const uint8_t f_ref  = s_state.fault_ref;
    xSemaphoreGive(s_state_mutex);

    updateErrorHistory(f_run, f_ee, f_comp, f_elec, f_ref);
}

// Periodically decode the register cache into HeatPumpState and emit events.
#if CONFIG_DEMO_MODE
static void demoSyncTask(void*) {
    ESP_LOGI(TAG, "Demo synchronization task started");

    while (s_demo_sync_enabled) {
        uint32_t now = getTimeMs();

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_state.last_attempt_ms = now;
        xSemaphoreGive(s_state_mutex);

        // Decode the real-Tuya register cache into HeatPumpState (locks internally).
        applyMaconMapping();

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_state.connected = true;
        s_state.last_successful_read_ms = now;
        s_state.consecutive_failures = 0;

        if (!s_was_connected) {
            ESP_LOGI(TAG, "Demo heat pump connected");
            s_was_connected = true;
            event_log_record(EVENT_CONNECTED, 0);
        }

        detectAndLogStateEvents();

        const uint8_t f_run  = s_state.fault_run;
        const uint8_t f_ee   = s_state.fault_ee;
        const uint8_t f_comp = s_state.fault_comp;
        const uint8_t f_elec = s_state.fault_elec;
        const uint8_t f_ref  = s_state.fault_ref;
        xSemaphoreGive(s_state_mutex);

        updateErrorHistory(f_run, f_ee, f_comp, f_elec, f_ref);

        // Demo frames for fault capture at the live poll cadence (~1 s).
        static bool s_demo_frame_tick = false;
        s_demo_frame_tick = !s_demo_frame_tick;
        if (s_demo_frame_tick) pushCaptureFrame(3);

        vTaskDelay(pdMS_TO_TICKS(500));
    }

    ESP_LOGI(TAG, "Demo synchronization task stopped");
    s_demo_sync_task = nullptr;
    vTaskDelete(nullptr);
}

void initDemoState() {
    ensureImageMutex();

    s_demo_mode = true;

    // Seed a realistic RUNNING image entirely through the opaque semantic API:
    // no register address, bit, or scaling factor appears here. The arctic-macon
    // library applies the wire encoding (e.g. DcVoltage 380 V -> raw 38).
    imageLock();
    s_image.clear();

    // Run-state / mode. (Compressor run-state is derived from compressor_freq,
    // and the operating-mode register is unused by the mapping, so neither is
    // seeded.)
    s_image.set_working_mode(MaconWorkingMode::Heating);
    s_image.set_flag(MaconFlag::Pump, true);
    s_image.set_flag(MaconFlag::Fan, true);

    // Setpoints (whole °C).
    s_image.set_temp(MaconField::CoolingSetpoint, 18);
    s_image.set_temp(MaconField::HeatingSetpoint, 45);
    s_image.set_temp(MaconField::HotWaterSetpoint, 50);
    s_image.set_value(MaconField::HotWaterCeiling, 50);   // AP13 ceiling

    // Temperatures (signed whole °C).
    s_image.set_temp(MaconField::WaterTankTemp, 42);
    s_image.set_temp(MaconField::OutletWaterTemp, 45);
    s_image.set_temp(MaconField::InletWaterTemp, 38);
    // A plausible heating run at 7 °C outdoors: coil 5 below air, suction a few
    // degrees above the coil, water HX a few degrees above the outlet.
    s_image.set_temp(MaconField::OutdoorAmbientTemp, 7);
    s_image.set_temp(MaconField::IndoorCoilTemp, 48);
    s_image.set_temp(MaconField::OutdoorCoilTemp, 2);
    s_image.set_temp(MaconField::SuctionTemp, 6);
    s_image.set_temp(MaconField::DischargeTemp, 85);
    s_image.set_temp(MaconField::IpmTemp, 55);

    // Electrical / system readings (natural units; the library owns scaling).
    s_image.set_value(MaconField::AcCurrent, 5);        // A
    s_image.set_value(MaconField::AcVoltage, 230);      // V
    s_image.set_value(MaconField::DcVoltage, 380);      // V
    s_image.set_value(MaconField::FanLevel, 400);      // RPM
    s_image.set_value(MaconField::PrimaryEev, 180);     // steps (OEM A5)
    s_image.set_value(MaconField::AuxEev, 0);           // steps, OEM o6
    s_image.set_value(MaconField::CompressorFreq, 60);  // Hz
    // ~19 kW heat out (7 K at loop flow) / 5.5 kW in: COP ~3.5.
    s_image.set_value(MaconField::RealtimePower, 5500); // W

    // Mark all five fault registers present (so faults decode as valid) with
    // no fault active, and keep the unit running. Faults are injected on
    // demand (PATCH /api/heatpump/demo, /api/test/inject-fault).
    s_image.clear_faults();
    s_image.set_flag(MaconFlag::UnitOn, true);
    imageUnlock();

    // Decode the seeded cache into HeatPumpState and mark connected.
    applyMaconMapping();

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_state.connected = true;
    s_state.last_successful_read_ms = getTimeMs();
    const uint8_t f_run  = s_state.fault_run;
    const uint8_t f_ee   = s_state.fault_ee;
    const uint8_t f_comp = s_state.fault_comp;
    const uint8_t f_elec = s_state.fault_elec;
    const uint8_t f_ref  = s_state.fault_ref;
    xSemaphoreGive(s_state_mutex);

    // Seed error history with the current fault state. Not a new problem, so
    // nothing seeded here raises the bell on boot.
    updateErrorHistory(f_run, f_ee, f_comp, f_elec, f_ref, false);

    // Also seed some cleared historical errors
    populateDemoErrorHistory();

    ESP_LOGI(TAG, "Demo state initialized");
}
#endif  // CONFIG_DEMO_MODE

bool isDemoMode() {
    return s_demo_mode;
}

// ============================================================================
// External Feed (passive Tuya listen mode)
// ============================================================================

void initExternalFeed() {
    ensureImageMutex();
    s_feed_mode = true;

    imageLock();
    s_image.clear();
    imageUnlock();

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_state = HeatPumpState();  // Reset to defaults (connected=false until first feed)
    xSemaphoreGive(s_state_mutex);

    s_was_connected = false;
    ESP_LOGI(TAG, "Macon register feed initialized");
}

bool isExternalFeed() {
    return s_feed_mode;
}

// The arctic-macon library is the single source of truth for the Macon Tuya
// register layout, scaling, and fault/icon bit positions. This adapter consumes
// the already-decoded MaconState; it does NOT re-interpret raw registers.
// High/low pressure (A11/A12) are uninstalled sensors on this DHW
// unit and are not reported.
//
// In Auto working mode, expose the actual water-side direction while the
// compressor runs (rather than the raw menu enum).
static WorkingMode to_working_mode(const MaconState& state) {
    switch (state.working_mode) {
        case MaconWorkingMode::Cooling:
            return WorkingMode::COOLING;
        case MaconWorkingMode::Heating:
            return WorkingMode::HEATING;
        case MaconWorkingMode::FreezeProtection:
            return WorkingMode::FREEZE_PROTECTION;
        case MaconWorkingMode::Mode3:
            return WorkingMode::MODE_3;
        case MaconWorkingMode::Mode4:
            return WorkingMode::MODE_4;
        case MaconWorkingMode::HotWater:
            return WorkingMode::HOT_WATER;
        case MaconWorkingMode::HotWaterCooling:
            return WorkingMode::HOT_WATER_COOLING;
        default:
            return WorkingMode::UNKNOWN;
    }
}

// Explicit controller->library working-mode translation for the write path.
// The two enums are intentionally NOT assumed to share a numeric encoding — the
// wire mapping is owned by the library, so keep this translation explicit
// rather than casting one enum's integer value onto the other.
static MaconWorkingMode to_macon_working_mode(WorkingMode mode) {
    switch (mode) {
        case WorkingMode::COOLING:           return MaconWorkingMode::Cooling;
        case WorkingMode::HEATING:           return MaconWorkingMode::Heating;
        case WorkingMode::FREEZE_PROTECTION:            return MaconWorkingMode::FreezeProtection;
        case WorkingMode::MODE_3:            return MaconWorkingMode::Mode3;
        case WorkingMode::MODE_4:            return MaconWorkingMode::Mode4;
        case WorkingMode::HOT_WATER:         return MaconWorkingMode::HotWater;
        case WorkingMode::HOT_WATER_COOLING: return MaconWorkingMode::HotWaterCooling;
        default:                             return MaconWorkingMode::Unknown;
    }
}

static HeatPumpOperation to_operation(const MaconState& state) {
    switch (decode_operation(state)) {
        case MaconOperation::Off:      return HeatPumpOperation::OFF;
        case MaconOperation::Idle:     return HeatPumpOperation::IDLE;
        case MaconOperation::Heating:  return HeatPumpOperation::HEATING;
        case MaconOperation::Cooling:  return HeatPumpOperation::COOLING;
        case MaconOperation::Defrost:  return HeatPumpOperation::DEFROST;
        case MaconOperation::Fault:    return HeatPumpOperation::FAULT;
        default:                       return HeatPumpOperation::UNKNOWN;
    }
}

// The local calendar day `now_s` falls in. Midnight is found with mktime so a
// DST change day still starts and ends at its own midnights. Cached until the
// date or the UTC offset (timezone change) moves.
__attribute__((noinline)) static energy::Day localDay(time_t now_s) {
    struct tm local;
    localtime_r(&now_s, &local);
    const uint32_t date = (uint32_t)(local.tm_year + 1900) * 10000 +
                          (uint32_t)(local.tm_mon + 1) * 100 + (uint32_t)local.tm_mday;
    struct tm utc;
    gmtime_r(&now_s, &utc);
    utc.tm_isdst = local.tm_isdst;
    const int16_t offset_min = (int16_t)((now_s - mktime(&utc)) / 60);
    if (date != s_ledger_day.date || offset_min != s_ledger_day.utc_offset_min) {
        energy::Day d;
        d.date = date;
        struct tm mid = local;
        mid.tm_hour = mid.tm_min = mid.tm_sec = 0;
        mid.tm_isdst = -1;
        d.start_s = mktime(&mid);
        struct tm next = local;
        next.tm_mday += 1;
        next.tm_hour = next.tm_min = next.tm_sec = 0;
        next.tm_isdst = -1;
        d.end_s = mktime(&next);
        d.utc_offset_min = offset_min;
        s_ledger_day = d;
    }
    return s_ledger_day;
}

// Book a reading into the energy ledger. Caller holds s_state_mutex. NVS work
// (loading, the day close, checkpoints) is left to persistEnergyLedger() on the
// telemetry recorder task: the deep blob-write path doesn't fit the 4 KB
// poll/demo-sync task stacks, and the state lock isn't held across flash writes.
__attribute__((noinline)) static void updateEnergyLedger(const energy::Input& in) {
    if (!time_mgr_is_synced() || !s_ledger_loaded) {
        s_ledger.pause();
        s_runs.pause();
        return;
    }
    const time_t now_s = time(nullptr);
    const energy::Day day = localDay(now_s);
    if (s_ledger.add(now_s, day, in) && !s_closed_pending &&
        s_ledger.take_finished(&s_closed_day)) {
        s_closed_pending = true;
    }
    if (s_runs.add(now_s, day.date, in)) {
        if (s_run_queued == kRunQueue) {
            // Storage is behind; the oldest run gives way.
            memmove(&s_run_queue[0], &s_run_queue[1], sizeof(s_run_queue[0]) * (kRunQueue - 1));
            s_run_queued--;
        }
        s_runs.take_finished(&s_run_queue[s_run_queued++]);
    }
    if (s_migrate_ws) {
        s_ledger.add_unattributed(s_migrate_ws);
        s_migrate_ws = 0;
    }
    s_state.energy_today_wh = s_ledger.today_elec_wh();
    s_state.energy_today_valid = s_ledger.valid();
}

// Build what the energy ledger books this reading as (see energy_ledger.h) and
// book it. Kept out of line so its locals sit on the poll/demo-sync task stack
// only for this call, not across all of applyMaconMapping(). Caller holds
// s_state_mutex.
__attribute__((noinline)) static void bookEnergy(const MaconState& ms, const perf::Settings& perf_cfg,
                                                 const perf::Selection& sel, bool external,
                                                 const arctic::PerformanceInputs& perf_in,
                                                 const arctic::PerformanceEstimate& perf) {
    energy::Input energy_in;
    const bool running = ms.compressor_freq_valid && ms.compressor_freq > 0;
    energy_in.running = running;
    energy_in.defrost = ms.defrost_on;
    energy_in.power_valid = ms.realtime_power_valid;
    energy_in.power_w = ms.realtime_power_w;
    if (running || ms.defrost_on) {
        // Defrost serves the heating it interrupts, even though the
        // reversing valve reads "cooling" while it runs.
        const WorkingMode wm = to_working_mode(ms);
        const bool hot_water =
            wm == WorkingMode::HOT_WATER || wm == WorkingMode::HOT_WATER_COOLING;
        if (!ms.defrost_on && arctic::live_direction(ms) == MaconMode::Cooling) {
            energy_in.bucket = energy::BUCKET_COOLING;
        } else {
            energy_in.bucket = hot_water ? energy::BUCKET_HOT_WATER : energy::BUCKET_HEATING;
        }
    }
    energy_in.thermal_valid = perf.valid;
    energy_in.thermal_w = perf.thermal_w;
    energy_in.source = external && sel.settling ? energy::SOURCE_SETTLING
                       : external               ? energy::SOURCE_EXTERNAL
                       : sel.fallback           ? energy::SOURCE_FALLBACK
                                                : energy::SOURCE_UNIT;
    if (ms.defrost_on && ms.pump_on && ms.inlet_valid && ms.outlet_valid &&
        perf_in.water_flow_lpm > 0) {
        const float kg_s = perf_in.water_flow_lpm * perf_in.fluid_density_kg_per_l / 60.0f;
        energy_in.defrost_thermal_valid = true;
        energy_in.defrost_thermal_w = static_cast<int32_t>(
            kg_s * perf_in.fluid_cp_j_per_kgK * static_cast<float>(ms.outlet_c - ms.inlet_c));
    }
    energy_in.outdoor_valid = ms.outdoor_ambient_valid;
    energy_in.outdoor_c = ms.outdoor_ambient_c;
    energy_in.flow_lpm_x10 = perf_cfg.flow_lpm_x10;
    energy_in.glycol_pct = perf_cfg.glycol_pct;
    energy_in.connected =
        s_demo_mode ? s_state.connected
                    : elapsed_within(getTimeMs(), s_telemetry_window_ms, TELEMETRY_FRESHNESS_MS);
    updateEnergyLedger(energy_in);
}

// Copies the image (one frame per refresh) into the fault-capture ring.
// PSRAM scratch: callers are the bus poll task and the demo task, never both
// (demo mode has no live bus), so one buffer suffices.
static void pushCaptureFrame(uint8_t mask) {
    EXT_RAM_BSS_ATTR static uint16_t regs[kRawRegisterCapacity];
    uint16_t base = 0;
    imageLock();
    const uint16_t n = s_image.raw(&base, regs, kRawRegisterCapacity);
    imageUnlock();
    fault_capture::push_frame(mask, mask != 0, base, n, regs);
    // State-change pseudo-codes (provisional, #449): one observation per
    // image refresh, from the same copy the capture frame holds. Callers are
    // the bus poll task or the demo task, never both, so the tracker needs no
    // lock. @3 and @36 are in the telemetry window (mask bit 1): a refresh
    // where it didn't answer is no observation (the image would hold the old
    // value, or zero before the first read). fault_capture::trip() serialises
    // these trips with the fault-edge trips of other tasks.
    if (!(mask & 2)) return;
    static fc::StateTriggers s_triggers;
    auto reg = [&](uint16_t addr, uint16_t* v) {
        if (addr < base || addr >= base + n) return false;
        *v = regs[addr - base];
        return true;
    };
    uint16_t lock = 0, mode = 0;
    const bool have_lock = reg(fc::StateTriggers::kLockoutReg, &lock);
    const bool have_mode = reg(fc::StateTriggers::kModeReg, &mode);
    uint16_t sites[fc::StateTriggers::kMaxSites];
    const size_t k = s_triggers.observe(getTimeMs(), have_lock, lock, have_mode, mode, sites);
    for (size_t i = 0; i < k; ++i) fault_capture::trip(sites[i]);
}

static TelemetrySnapshot buildTelemetrySnapshotLocked(uint32_t now);

// Caller holds s_state_mutex. Cuts every sample whose deadline has passed,
// using the accumulators as they stand: nothing after the deadline has been
// added yet (the ingest side calls this before adding the new reading).
static void cutIfDueLocked(uint32_t now) {
    uint32_t next = s_next_cut_ms.load(std::memory_order_relaxed);
    if (next == 0) {
        s_next_cut_ms.store((now / kTelemetryCutMs + 1) * kTelemetryCutMs, std::memory_order_relaxed);
        return;
    }
    // A long stall (e.g. debugger) skips stale deadlines rather than looping.
    if ((int32_t)(now - next) > (int32_t)(kCutQueue * kTelemetryCutMs)) {
        next = (now / kTelemetryCutMs) * kTelemetryCutMs;
    }
    while ((int32_t)(now - next) >= 0) {
        const uint32_t b = next;
        next += kTelemetryCutMs;
        s_next_cut_ms.store(next, std::memory_order_relaxed);
        TelemetryCut c;
        c.snap = buildTelemetrySnapshotLocked(b);
        if (time_mgr_is_synced()) {
            const time_t t = time(nullptr);
            const uint32_t late_s = (now - b) / 1000;
            if (t > (time_t)late_s) c.unix_s = (uint32_t)t - late_s;
        }
        // Power, heat and COP keep their pre-v3 contract: valid only while the
        // unit is connected at the deadline. Hz and current are v3 fields: they
        // average whatever valid time the interval had (each reading expires
        // TELEMETRY_FRESHNESS_MS after its own window), so a feed that drops
        // mid-interval still reports the part it covered, and only an interval
        // with no valid time at all is null.
        s_telemetry_feed.take(b, &c);
        if (s_cut_count == kCutQueue) {
            s_cut_head = (uint8_t)((s_cut_head + 1) % kCutQueue);
            s_cut_count--;
            s_cuts_dropped++;
        }
        s_cut_queue[(s_cut_head + s_cut_count) % kCutQueue] = c;
        s_cut_count++;
    }
}

void telemetryCutIfDue() {
    ensureImageMutex();
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    cutIfDueLocked(getTimeMs());
    xSemaphoreGive(s_state_mutex);
}

bool popTelemetryCut(TelemetryCut* out) {
    ensureImageMutex();
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool ok = s_cut_count > 0;
    if (ok) {
        *out = s_cut_queue[s_cut_head];
        s_cut_head = (uint8_t)((s_cut_head + 1) % kCutQueue);
        s_cut_count--;
    }
    xSemaphoreGive(s_state_mutex);
    return ok;
}

uint32_t telemetryMsUntilCut() {
    const uint32_t now = getTimeMs();
    const uint32_t next = s_next_cut_ms.load(std::memory_order_relaxed);
    if (next == 0) return kTelemetryCutMs;
    const int32_t d = (int32_t)(next - now);
    return d > 0 ? (uint32_t)d : 0;
}

uint32_t telemetryCutsDropped() { return s_cuts_dropped; }

static void applyMaconMapping(const MaconCoverage* cov, uint32_t now) {
    if (now == 0) now = getTimeMs();
    // `cov` says which readings this call brings in (null: a demo tick, or a
    // local write echo that brings none). TelemetryFeed::ingest uses it so a
    // window that didn't carry a field never re-ages that field's value.
    // The arctic-macon library owns the register->field mapping. Copy the opaque
    // image under its own lock, release it, then decode the copy — so the image
    // lock and the state lock are never held simultaneously. This adapter only
    // (a) drives that decode and (b) adapts the native MaconState into the
    // controller's legacy HeatPumpState (status bitfields, WorkingMode enum).
    imageLock();
    MaconImage snapshot = s_image;
    imageUnlock();
    MaconState ms;
    snapshot.decode(&ms);

    // Estimated performance (thermal output + COP). The mainboard reports no
    // flow (only a flow switch), so flow and loop fluid come from the user's
    // settings. Supply/return come from external network sensors when they are
    // configured and healthy, otherwise from the unit's whole-degree readings.
    // The macon library owns the physics.
    const perf::Settings perf_cfg = ext_temp::settings();
    const perf::HeatPumpContext hp_ctx = {
        ms.compressor_freq_valid && ms.compressor_freq > 0, ms.defrost_on,
        arctic::live_direction(ms)};
    const perf::Selection sel = ext_temp::choose_source(hp_ctx);
    float supply_c = static_cast<float>(ms.outlet_c);
    float return_c = static_cast<float>(ms.inlet_c);
    bool supply_ok = ms.outlet_valid;
    bool return_ok = ms.inlet_valid;
    const bool external = sel.source == perf::PerfSource::External;
    if (external) {
        if (perf_cfg.sensors[0].source == perf::SensorSource::ModbusTcp ||
            perf_cfg.sensors[0].source == perf::SensorSource::BacnetIp) {
            supply_c = sel.supply_c;
            supply_ok = true;
        }
        if (perf_cfg.sensors[1].source == perf::SensorSource::ModbusTcp ||
            perf_cfg.sensors[1].source == perf::SensorSource::BacnetIp) {
            return_c = sel.return_c;
            return_ok = true;
        }
    }
    const arctic::PerformanceInputs perf_in = arctic::loop_performance_inputs(
        perf_cfg.flow_lpm_x10 / 10.0f, perf_cfg.fluid, perf_cfg.glycol_pct,
        (supply_c + return_c) / 2.0f);
    arctic::PerformanceEstimate perf = {};
    if (!external) {
        perf = arctic::estimate_performance(ms, perf_in);
    } else if (!sel.settling) {
        perf = arctic::estimate_performance_with_temps(ms, supply_c, return_c, perf_in);
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);

    // Telemetry sample boundary first: the cut must see only readings from
    // before the deadline (#429 rev 3 item 8).
    cutIfDueLocked(now);
    // A cut taken while this mapping was in flight (its timestamp predates
    // the lock) moves the reading to that deadline (#429 review, item 8).
    now = s_telemetry_feed.accepted_ms(now);
    if (cov != nullptr) {
        if (cov->status_updated) s_holding_window_ms = now;
        if (cov->telemetry_updated) s_telemetry_window_ms = now;
    }

    // Temperatures (signed whole °C).
    s_state.water_tank_temp      = ms.water_tank_c;
    s_state.outlet_water_temp    = ms.outlet_c;
    s_state.inlet_water_temp     = ms.inlet_c;
    s_state.outdoor_ambient_temp = ms.outdoor_ambient_c;
    s_state.indoor_coil_temp     = ms.indoor_coil_c;
    s_state.ipm_temp             = ms.ipm_c;
    s_state.discharge_temp       = ms.discharge_c;
    s_state.suction_temp         = ms.suction_c;
    s_state.outdoor_coil_temp    = ms.outdoor_coil_c;

    {
        auto plausible = [](bool valid, int16_t c) { return valid && c >= -50 && c <= 150; };
        s_tank_trend.update(now, ms.water_tank_c, plausible(ms.water_tank_valid, ms.water_tank_c));
        s_outlet_trend.update(now, ms.outlet_c, plausible(ms.outlet_valid, ms.outlet_c));
        s_inlet_trend.update(now, ms.inlet_c, plausible(ms.inlet_valid, ms.inlet_c));
        s_state.water_tank_trend = s_tank_trend.trend();
        s_state.outlet_water_trend = s_outlet_trend.trend();
        s_state.inlet_water_trend = s_inlet_trend.trend();
    }

    // Setpoints (whole °C), decoded by the macon library;
    // previously left unmapped so the API reported 0.
    s_state.hot_water_setpoint   = ms.hot_water_setpoint;
    s_state.cooling_setpoint     = ms.cooling_setpoint;
    if (ms.heating_setpoint_valid) {
        s_state.heating_setpoint = ms.heating_setpoint;
    }

    s_inlet_valid = ms.inlet_valid;
    s_outlet_valid = ms.outlet_valid;
    s_tank_valid = ms.water_tank_valid;
    s_outdoor_coil_valid = ms.outdoor_coil_valid;
    s_outdoor_air_valid = ms.outdoor_ambient_valid;
    s_suction_valid = ms.suction_valid;
    s_discharge_valid = ms.discharge_valid;
    s_ipm_valid = ms.ipm_valid;
    s_cooling_setpoint_valid = ms.cooling_setpoint_valid;
    s_heating_setpoint_valid = ms.heating_setpoint_valid;
    s_heating_setpoint_decoded = ms.heating_setpoint_valid;
    s_hot_water_setpoint_valid = ms.hot_water_setpoint_valid;
    s_mode_valid = ms.working_mode_valid;
    s_compressor_valid = ms.compressor_freq_valid;

    // Component run-state (derived by the macon library from the native
    // MaconState) + readings. No fictional status bitfields any more.
    s_state.compressor_running      = ms.compressor_freq_valid && ms.compressor_freq > 0;
    s_state.pump_running            = ms.pump_on;
    s_state.fan_running             = ms.fan_on;
    s_state.defrosting              = ms.defrost_on;
    {
        // "Coil at start" is the last reading before defrost began: by the
        // first poll that sees the defrost flag the coil is already warming.
        static int16_t s_pre_defrost_coil_c = 0;
        static bool s_pre_defrost_coil_valid = false;
        if (ms.defrost_on && s_state.defrost_start_ms == 0) {
            s_state.defrost_start_ms = now ? now : 1;
            s_state.defrost_start_coil_c = s_pre_defrost_coil_valid ? s_pre_defrost_coil_c : ms.outdoor_coil_c;
            s_state.defrost_start_coil_valid = s_pre_defrost_coil_valid || ms.outdoor_coil_valid;
        } else if (!ms.defrost_on) {
            s_state.defrost_start_ms = 0;
            s_state.defrost_start_coil_valid = false;
            s_pre_defrost_coil_c = ms.outdoor_coil_c;
            s_pre_defrost_coil_valid = ms.outdoor_coil_valid;
        }
        if (ms.pump_on && s_state.pump_on_since_ms == 0) {
            s_state.pump_on_since_ms = now ? now : 1;
        } else if (!ms.pump_on) {
            s_state.pump_on_since_ms = 0;
        }
    }
    s_state.backup_heater           = false;  // no confirmed Macon register
    s_state.reversing_valve_cooling = ms.cooling_on;
    s_state.unit_on         = ms.running;
    s_state.working_mode    = to_working_mode(ms);
    s_state.operation       = to_operation(ms);
    s_state.fan_speed       = ms.fan_level;
    s_state.fan_speed_max   = ms.fan_speed_max;

    // Electrical readings.
    s_state.ac_current          = ms.ac_current;
    s_state.ac_current_valid    = ms.ac_current_valid;
    s_state.ac_voltage          = ms.ac_voltage;
    s_state.ac_voltage_valid    = ms.ac_voltage_valid;
    // The macon library owns raw->unit conversion and reports dc_voltage in
    // VOLTS. Store it as-is; no re-scaling in the consumer.
    s_state.dc_voltage          = ms.dc_voltage;
    s_state.dc_voltage_valid    = ms.dc_voltage_valid;
    s_state.primary_eev_opening = ms.primary_eev;
    s_state.primary_eev_valid   = ms.primary_eev_valid;
    s_state.aux_eev_opening     = ms.aux_eev;
    s_state.aux_eev_valid       = ms.aux_eev_valid;
    s_state.eev_max_steps       = MACON_EEV_MAX_STEPS;
    s_state.compressor_freq     = ms.compressor_freq;
    // Real-time power in watts, decoded by the macon library.
    // Preferred over the old V*I/10 estimate, which is now 10x low because the
    // library normalises ac_current to whole amps.
    s_state.realtime_power_w    = ms.realtime_power_w;
    // Stamps each covered field and feeds each average only when its own
    // field arrived (a write echo brings no new reading).
    s_telemetry_feed.ingest(cov, s_demo_mode, ms, perf.valid,
                  (uint32_t)(perf.thermal_w < 0 ? -perf.thermal_w : perf.thermal_w), now);
    bookEnergy(ms, perf_cfg, sel, external, perf_in, perf);
    s_state.thermal_w = perf.valid ? perf.thermal_w : 0;
    s_state.cop_x100  = perf.valid ? perf.cop_x100 : 0;
    s_state.cop_valid = perf.valid;
    s_state.perf_external = external;
    s_state.perf_fallback = sel.fallback;
    s_state.perf_pending  = sel.pending;
    s_state.perf_settling = external && sel.settling;
    s_state.flow_lpm_x10  = perf_cfg.flow_lpm_x10;
    s_state.supply_x10 = static_cast<int16_t>(lroundf(supply_c * 10.0f));
    s_state.return_x10 = static_cast<int16_t>(lroundf(return_c * 10.0f));
    s_state.supply_return_valid = supply_ok && return_ok;
    s_state.water_delta_valid = supply_ok && return_ok && ms.pump_on;


    // Raw Macon fault-register bytes, stored exactly as the mainboard reports
    // them. Decoding into P/E codes is done natively by macon_decode_faults()
    // (see heatpump_errors.cpp) — no fictional error1/error2 mask translation.
    s_state.fault_run  = ms.fault_run;
    s_state.fault_ee   = ms.fault_ee;
    s_state.fault_comp = ms.fault_comp;
    s_state.fault_elec = ms.fault_elec;
    s_state.fault_ref  = ms.fault_ref;
    s_state.any_fault  = macon_has_fault(ms.fault_run, ms.fault_ee, ms.fault_comp,
                                         ms.fault_elec, ms.fault_ref);

    xSemaphoreGive(s_state_mutex);
}

uint16_t getRawRegisters(uint16_t* out, uint16_t max_count, uint16_t* base_out) {
    // The image relays its bytes without interpretation; it owns the window base
    // so the controller needs no window-bound constants of its own.
    static_assert(MaconImage::window_count() <= kRawRegisterCapacity,
                  "kRawRegisterCapacity must hold the whole library register image, "
                  "or GET /api/heatpump/raw silently truncates");
    imageLock();
    uint16_t n = s_image.raw(base_out, out, max_count);
    imageUnlock();
    return n;
}

bool getRawRegister(uint16_t addr, uint16_t* out) {
    imageLock();
    const bool ok = s_image.get_register(addr, out);
    imageUnlock();
    return ok;
}

MaconListenerStats getListenerStats() {
    imageLock();
    MaconListenerStats s = s_listener.stats();
    imageUnlock();
    return s;
}

uint16_t getObservedWindows(MaconObservedWindow* out, uint16_t max_count) {
    if (out == nullptr || max_count == 0) return 0;
    imageLock();
    uint16_t n = (uint16_t)s_observed.count();
    if (n > max_count) n = max_count;
    for (uint16_t i = 0; i < n; ++i) {
        out[i] = *s_observed.at(i);
    }
    imageUnlock();
    return n;
}

// Re-sync HeatPumpState from the freshly-ingested image and update connection
// bookkeeping. Shared by the passive listener and the active-master paths. The
// caller must NOT hold the image lock (applyMaconMapping re-acquires it).
static void applyIngestResult(const MaconCoverage& cov, uint32_t now) {
    // Map the image into HeatPumpState using the library-owned decode. It
    // stamps the window times under the same lock as the averagers.
    applyMaconMapping(&cov, now);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_state.connected = true;
    s_state.last_successful_read_ms = now;
    s_state.last_attempt_ms = s_state.last_successful_read_ms;
    s_state.consecutive_failures = 0;
    // Log operational transitions for the ingest path.
    detectAndLogStateEvents();
    const uint8_t f_run  = s_state.fault_run;
    const uint8_t f_ee   = s_state.fault_ee;
    const uint8_t f_comp = s_state.fault_comp;
    const uint8_t f_elec = s_state.fault_elec;
    const uint8_t f_ref  = s_state.fault_ref;
    xSemaphoreGive(s_state_mutex);

    updateErrorHistory(f_run, f_ee, f_comp, f_elec, f_ref);

    if (!s_was_connected) {
        ESP_LOGI(TAG, "Heat pump connected");
        s_was_connected = true;
        event_log_record(EVENT_CONNECTED, 0);
    }
}

void feedListenerBytes(const uint8_t* data, size_t len) {
    // Passive LISTEN (Kconfig ARCTIC_TUYA_MASTER off) is a sniffing aid, not
    // a field mode: it feeds the image but publishes no fault-capture frames
    // (fault_capture::push_frame runs only on the MASTER cycle, which knows
    // when a whole image refresh is done). Trips are still detected, so a
    // capture made in LISTEN holds trip records and GAPs only. Unsupported
    // for fault capture by design (#429); see docs/openapi.yaml.
    if (!s_feed_mode || data == nullptr || len == 0) {
        return;
    }

    const uint32_t now = getTimeMs();

    // The library drains frames and ingests decoded response windows straight
    // into the opaque image, returning only semantic coverage — no register
    // number ever crosses back to the controller.
    imageLock();
    const MaconFeedResult r = s_listener.feed_bytes(data, len, now);
    imageUnlock();

    if (!r.any_response) return;
    applyIngestResult(r.coverage, now);
}

// --- active bus-master live ingest -----------------------------------------
MaconWindowSink& liveIngestSink() { return s_live_sink; }

void liveIngestBeginCycle() {
    imageLock();
    s_live_sink.set_now_ms(getTimeMs());
}

void liveIngestCycleComplete(uint8_t window_mask) {
    pushCaptureFrame(window_mask);
}

void liveIngestEndCycle() {
    const bool any = s_live_sink.any_since_reset();
    const MaconCoverage cov = s_live_sink.take_coverage();
    imageUnlock();
    if (!any) return;
    applyIngestResult(cov, getTimeMs());
}

// Caller holds s_state_mutex and has already set the *_valid flags.
static void applySnapshotTrends(TelemetrySnapshot& snapshot) {
    snapshot.inlet_trend = snapshot.inlet_valid ? s_state.inlet_water_trend : TempTrend::UNKNOWN;
    snapshot.outlet_trend =
        snapshot.outlet_valid ? s_state.outlet_water_trend : TempTrend::UNKNOWN;
    snapshot.tank_trend = snapshot.tank_valid ? s_state.water_tank_trend : TempTrend::UNKNOWN;
}

TelemetrySnapshot getTelemetrySnapshot() {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const TelemetrySnapshot snapshot = buildTelemetrySnapshotLocked(getTimeMs());
    xSemaphoreGive(s_state_mutex);
    return snapshot;
}

// Caller holds s_state_mutex. True while the last window that carried `f` is
// younger than TELEMETRY_FRESHNESS_MS.
static bool field_fresh(uint32_t now, MaconField f) { return s_telemetry_feed.fresh(f, now); }

static TelemetrySnapshot buildTelemetrySnapshotLocked(uint32_t now) {
        TelemetrySnapshot snapshot;
        if (s_demo_mode) {
            snapshot.connected = s_state.connected;
            snapshot.inlet_valid = snapshot.connected;
            snapshot.outlet_valid = snapshot.connected;
            snapshot.compressor_valid = snapshot.connected;
            snapshot.compressor_running = s_state.isCompressorRunning();
            snapshot.inlet_c = s_state.inlet_water_temp;
            snapshot.outlet_c = s_state.outlet_water_temp;
            snapshot.tank_valid = snapshot.connected;
            snapshot.tank_c = s_state.water_tank_temp;
            snapshot.outdoor_coil_valid = snapshot.connected;
            snapshot.outdoor_coil_c = s_state.outdoor_coil_temp;
            snapshot.outdoor_air_valid = snapshot.connected;
            snapshot.outdoor_air_c = s_state.outdoor_ambient_temp;
            snapshot.suction_valid = snapshot.connected;
            snapshot.suction_c = s_state.suction_temp;
            snapshot.discharge_valid = snapshot.connected;
            snapshot.discharge_c = s_state.discharge_temp;
            snapshot.ipm_valid = snapshot.connected;
            snapshot.ipm_c = s_state.ipm_temp;
            snapshot.fan_valid = snapshot.connected;
            snapshot.fan_rpm = s_state.fan_speed;
            snapshot.eev_valid = snapshot.connected;
            snapshot.eev_steps = s_state.primary_eev_opening;
            snapshot.eev_aux_valid = snapshot.connected;
            snapshot.eev_aux_steps = s_state.aux_eev_opening;
            snapshot.dc_bus_valid = snapshot.connected;
            snapshot.dc_bus_v = s_state.dc_voltage;
            if (s_state.operation == HeatPumpOperation::COOLING) {
                snapshot.operation = TelemetryOperation::COOLING;
            } else if (s_state.operation == HeatPumpOperation::HEATING) {
                snapshot.operation = TelemetryOperation::HEATING;
            }
            if (s_state.working_mode == WorkingMode::COOLING) {
                snapshot.active_setpoint_c = s_state.cooling_setpoint;
                snapshot.setpoint_valid = snapshot.connected;
            } else if (s_state.working_mode == WorkingMode::HOT_WATER_COOLING &&
                       s_state.operation == HeatPumpOperation::COOLING) {
                snapshot.active_setpoint_c = s_state.cooling_setpoint;
                snapshot.setpoint_valid = snapshot.connected;
            } else if (s_state.working_mode == WorkingMode::HOT_WATER ||
                       s_state.working_mode == WorkingMode::HOT_WATER_COOLING) {
                snapshot.active_setpoint_c = s_state.hot_water_setpoint;
                snapshot.setpoint_valid = snapshot.connected;
            } else if (s_state.working_mode == WorkingMode::HEATING ||
                       s_state.working_mode == WorkingMode::FREEZE_PROTECTION) {
                snapshot.active_setpoint_c = s_state.heating_setpoint;
                snapshot.setpoint_valid = snapshot.connected;
            }
            applySnapshotTrends(snapshot);
            return snapshot;
        }

        const bool telemetry_fresh =
            elapsed_within(now, s_telemetry_window_ms, TELEMETRY_FRESHNESS_MS);
        snapshot.connected = telemetry_fresh;
        snapshot.inlet_valid = field_fresh(now, MaconField::InletWaterTemp) && s_inlet_valid &&
            !macon_has_fault_id(s_state.fault_run, s_state.fault_ee,
                                s_state.fault_comp, s_state.fault_elec,
                                s_state.fault_ref, MaconFaultId::InletWaterSensor) &&
            s_state.inlet_water_temp >= -50 && s_state.inlet_water_temp <= 150;
        snapshot.outlet_valid = field_fresh(now, MaconField::OutletWaterTemp) && s_outlet_valid &&
            !macon_has_fault_id(s_state.fault_run, s_state.fault_ee,
                                s_state.fault_comp, s_state.fault_elec,
                                s_state.fault_ref, MaconFaultId::OutletWaterSensor) &&
            s_state.outlet_water_temp >= -50 && s_state.outlet_water_temp <= 150;
        snapshot.compressor_valid = field_fresh(now, MaconField::CompressorFreq) && s_compressor_valid;
        snapshot.compressor_running =
            snapshot.compressor_valid && s_state.compressor_freq > 0;
        snapshot.inlet_c = s_state.inlet_water_temp;
        snapshot.outlet_c = s_state.outlet_water_temp;
        snapshot.tank_valid = field_fresh(now, MaconField::WaterTankTemp) && s_tank_valid &&
            s_state.water_tank_temp >= -50 && s_state.water_tank_temp <= 150;
        snapshot.tank_c = s_state.water_tank_temp;
        snapshot.outdoor_coil_valid = field_fresh(now, MaconField::OutdoorCoilTemp) && s_outdoor_coil_valid &&
            s_state.outdoor_coil_temp >= -50 && s_state.outdoor_coil_temp <= 100;
        snapshot.outdoor_coil_c = s_state.outdoor_coil_temp;
        snapshot.outdoor_air_valid = field_fresh(now, MaconField::OutdoorAmbientTemp) && s_outdoor_air_valid &&
            s_state.outdoor_ambient_temp >= -50 && s_state.outdoor_ambient_temp <= 70;
        snapshot.outdoor_air_c = s_state.outdoor_ambient_temp;
        TelemetryFeed::Readings r;
        r.suction_c = s_state.suction_temp;        r.suction_valid = s_suction_valid;
        r.discharge_c = s_state.discharge_temp;    r.discharge_valid = s_discharge_valid;
        r.ipm_c = s_state.ipm_temp;                r.ipm_valid = s_ipm_valid;
        r.fan_rpm = s_state.fan_speed;
        r.eev_steps = s_state.primary_eev_opening; r.eev_valid = s_state.primary_eev_valid;
        r.eev_aux_steps = s_state.aux_eev_opening; r.eev_aux_valid = s_state.aux_eev_valid;
        r.dc_bus_v = s_state.dc_voltage;           r.dc_bus_valid = s_state.dc_voltage_valid;
        s_telemetry_feed.fill_snapshot(r, now, &snapshot);

        if (telemetry_fresh) {
            if (s_state.operation == HeatPumpOperation::COOLING) {
                snapshot.operation = TelemetryOperation::COOLING;
            } else if (s_state.operation == HeatPumpOperation::HEATING) {
                snapshot.operation = TelemetryOperation::HEATING;
            }
        }

        if (telemetry_fresh && s_mode_valid) {
            switch (s_state.working_mode) {
                case WorkingMode::COOLING:
                    snapshot.active_setpoint_c = s_state.cooling_setpoint;
                    snapshot.setpoint_valid =
                        telemetry_fresh && s_cooling_setpoint_valid;
                    break;
                // Hot water / cooling works to the cooling setpoint while
                // cooling and makes hot water the rest of the time.
                case WorkingMode::HOT_WATER_COOLING:
                    if (s_state.operation == HeatPumpOperation::COOLING) {
                        snapshot.active_setpoint_c = s_state.cooling_setpoint;
                        snapshot.setpoint_valid =
                            telemetry_fresh && s_cooling_setpoint_valid;
                    } else {
                        snapshot.active_setpoint_c = s_state.hot_water_setpoint;
                        snapshot.setpoint_valid =
                            telemetry_fresh && s_hot_water_setpoint_valid;
                    }
                    break;
                case WorkingMode::HOT_WATER:
                    snapshot.active_setpoint_c = s_state.hot_water_setpoint;
                    snapshot.setpoint_valid =
                        telemetry_fresh && s_hot_water_setpoint_valid;
                    break;
                // Heating and freeze protection (mode 2) both use the heating
                // setpoint; modes 3/4 use P2/P3, which aren't exposed yet.
                case WorkingMode::HEATING:
                case WorkingMode::FREEZE_PROTECTION:
                    snapshot.active_setpoint_c = s_state.heating_setpoint;
                    snapshot.setpoint_valid =
                        telemetry_fresh && s_heating_setpoint_valid;
                    break;
                default:
                    break;
            }
        }
        applySnapshotTrends(snapshot);
        return snapshot;
}

#if CONFIG_DEMO_MODE
void startDemoSync() {
    if (!s_demo_mode) {
        ESP_LOGE(TAG, "Cannot start demo synchronization outside demo mode");
        return;
    }
    if (s_demo_sync_task != nullptr) {
        ESP_LOGW(TAG, "Demo synchronization already running");
        return;
    }

    s_demo_sync_enabled = true;

    BaseType_t ret = xTaskCreate(
        demoSyncTask,
        "arctic_demo_sync",
        4096,
        nullptr,
        5,  // Priority
        &s_demo_sync_task
    );

    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create demo synchronization task");
        s_demo_sync_enabled = false;
    }
}
#endif  // CONFIG_DEMO_MODE

HeatPumpState getState() {
    HeatPumpState copy;
    
    if (s_state_mutex != nullptr) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        copy = s_state;
        xSemaphoreGive(s_state_mutex);
    }
    
    return copy;
}

bool isConnected() {
    bool connected = false;
    
    if (s_state_mutex != nullptr) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        connected = s_state.connected;
        xSemaphoreGive(s_state_mutex);
    }
    
    return connected;
}

// Store the finished runs, oldest first. Caller holds s_persist_mutex.
static void persistRuns() {
    for (size_t i = 0; i < kRunQueue; i++) {
        energy::RunRecord run;
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
        const bool have = s_run_queued > 0;
        if (have) run = s_run_queue[0];
        xSemaphoreGive(s_state_mutex);
        if (!have) return;
        if (!energy::store_append_run(run)) {
            ESP_LOGW(TAG, "Energy: storing run at %lu failed, retrying",
                     (unsigned long)run.start_s);
            return;
        }
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
        // Unless the queue overflowed meanwhile and dropped it already.
        if (s_run_queued > 0 && s_run_queue[0].start_s == run.start_s) {
            memmove(&s_run_queue[0], &s_run_queue[1], sizeof(s_run_queue[0]) * (kRunQueue - 1));
            s_run_queued--;
        }
        xSemaphoreGive(s_state_mutex);
    }
}

void persistEnergyLedger(bool force) {
    if (s_state_mutex == nullptr || s_persist_mutex == nullptr || !time_mgr_is_synced()) return;
    // Bounded waits: a restart must not hang on a wedged lock.
    if (xSemaphoreTake(s_persist_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) return;
    // Static: the copies are too big for the caller's stack; s_persist_mutex
    // serialises them.
    static energy::DayAccum accum;
    static energy::DayRecord closed;
    static energy::Lifetime life;
    const time_t now_s = time(nullptr);

    if (!s_ledger_loaded) {
        // A checkpoint from an earlier day is closed by the first reading; the
        // old today-only total only counts for today.
        struct tm local;
        localtime_r(&now_s, &local);
        const uint32_t date = (uint32_t)(local.tm_year + 1900) * 10000 +
                              (uint32_t)(local.tm_mon + 1) * 100 + (uint32_t)local.tm_mday;
        const bool have_today = energy::store_load_today(&accum);
        int32_t old_day = 0;
        uint64_t old_ws = 0;
        const bool migrate = !have_today && daily_energy_store_load(&old_day, &old_ws) &&
                             old_day == (local.tm_year + 1900) * 1000 + local.tm_yday;
        const bool life_ok = energy::store_load_lifetime(date, &life);
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (have_today) s_ledger.restore(accum);
            if (migrate) s_migrate_ws = old_ws;
            s_lifetime = life;
            s_lifetime_valid = life_ok;
            s_ledger_loaded = true;
            xSemaphoreGive(s_state_mutex);
        }
        xSemaphoreGive(s_persist_mutex);
        return;
    }

    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        xSemaphoreGive(s_persist_mutex);
        return;
    }
    const bool have_closed = s_closed_pending;
    if (have_closed) {
        closed = s_closed_day;
        life = s_lifetime;
    }
    const bool save = s_ledger.save_due(now_s, force);
    if (save) accum = s_ledger.accum();
    xSemaphoreGive(s_state_mutex);

    const bool committed = have_closed && energy::store_commit_day(closed, &life);
    const bool saved = save && energy::store_save_today(accum);
    if (have_closed && !committed) {
        ESP_LOGW(TAG, "Energy: committing %lu failed, retrying", (unsigned long)closed.date);
    }
    if ((committed || saved) && xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (committed) s_closed_pending = false;
        if (committed) {
            s_lifetime = life;
            s_lifetime_valid = true;
        }
        if (saved) s_ledger.mark_saved(now_s, accum);
        xSemaphoreGive(s_state_mutex);
    }
    persistRuns();
    if (force) {
        // Ahead of a restart: keep the run so far. The rest of it after the
        // reboot is a new piece, attached to the same run when listed.
        energy::RunRecord open;
        bool have = false;
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            have = s_runs.current(&open);
            xSemaphoreGive(s_state_mutex);
        }
        if (have) energy::store_append_run(open);
    }
    xSemaphoreGive(s_persist_mutex);
}

void flushEnergyLedger() { persistEnergyLedger(true); }

bool getEnergyToday(energy::DayRecord* out) {
    if (s_state_mutex == nullptr) return false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool ok = s_ledger.valid();
    if (ok) *out = s_ledger.today();
    xSemaphoreGive(s_state_mutex);
    return ok;
}

#ifdef CONFIG_TEST_ENDPOINTS
bool seedEnergyTodayForTest(const energy::DayRecord& d) {
    if (s_state_mutex == nullptr) return false;
    static energy::DayAccum a;  // too big for the httpd stack alongside the rest
    memset(&a, 0, sizeof(a));
    a.flags = d.flags & (uint8_t)~energy::DAY_RUN_OUTDOOR_SET;
    a.glycol_pct = d.glycol_pct;
    a.flow_lpm_x10 = d.flow_lpm_x10;
    a.starts = d.starts;
    a.defrosts = d.defrosts;
    for (int b = 0; b < energy::kBuckets; b++) a.elec_ws[b] = (uint64_t)d.elec_wh[b] * 3600;
    a.elec_unattributed_ws = (uint64_t)d.elec_unattributed_wh * 3600;
    for (int m = 0; m < energy::kModes; m++) {
        a.thermal_ws[m] = (uint64_t)d.thermal_wh[m] * 3600;
        a.covered_elec_ws[m] = (uint64_t)d.covered_elec_wh[m] * 3600;
        a.run_s[m] = d.run_s[m];
    }
    a.defrost_thermal_ws = (int64_t)d.defrost_thermal_wh * 3600;
    a.defrost_s = d.defrost_s;
    a.power_s = d.power_s;
    a.thermal_s = d.thermal_s;
    for (int s = 0; s < energy::kSources; s++) a.source_s[s] = d.source_s[s];
    if (d.flags & energy::DAY_OUTDOOR_SET) {
        a.outdoor_min_deci = d.outdoor_min_deci;
        a.outdoor_max_deci = d.outdoor_max_deci;
        a.outdoor_s = d.power_s > 0 ? d.power_s : 1;
        a.outdoor_sum_deci_s = (int64_t)d.outdoor_avg_deci * a.outdoor_s;
    }
    if (d.flags & energy::DAY_RUN_OUTDOOR_SET) {
        uint32_t run_s = 0;
        for (int m = 0; m < energy::kModes; m++) run_s += d.run_s[m];
        a.run_outdoor_s = run_s > 0 ? run_s : 1;
        a.run_outdoor_sum_deci_s = (int32_t)d.outdoor_run_avg_deci * (int32_t)a.run_outdoor_s;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool ok = s_ledger.replace_totals(a);
    xSemaphoreGive(s_state_mutex);
    return ok;
}
#endif

bool getEnergyPendingDay(energy::DayRecord* out) {
    if (s_state_mutex == nullptr) return false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool ok = s_closed_pending;
    if (ok) *out = s_closed_day;
    xSemaphoreGive(s_state_mutex);
    return ok;
}

size_t getEnergyUnstoredRuns(energy::RunRecord* out, size_t capacity) {
    if (s_state_mutex == nullptr) return 0;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    size_t n = 0;
    for (; n < s_run_queued && n < capacity; n++) out[n] = s_run_queue[n];
    if (n < capacity && s_runs.current(&out[n])) n++;
    xSemaphoreGive(s_state_mutex);
    return n;
}

bool getEnergyTotals(EnergyTotals* out) {
    if (s_state_mutex == nullptr) return false;
    *out = {};
    // Summed in place under the lock: this runs on the HA push task, whose
    // stack has no room for copies of the 112-byte records.
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!s_ledger_loaded) {
        xSemaphoreGive(s_state_mutex);
        return false;
    }
    const auto add_day = [out](uint32_t date, uint32_t elec, const uint32_t* thermal,
                               const uint32_t* covered) {
        if (out->since_date == 0) out->since_date = date;
        out->elec_wh += elec;
        for (int m = 0; m < energy::kModes; m++) {
            out->thermal_wh[m] += thermal[m];
            out->covered_elec_wh[m] += covered[m];
        }
    };
    if (s_lifetime_valid) {
        const energy::Lifetime& life = s_lifetime;
        out->have_reset_id = true;
        out->reset_id = life.reset_id;
        out->since_date = life.since_date;
        out->through_date = life.through_date;
        add_day(life.since_date, life.elec_wh, life.thermal_wh, life.covered_elec_wh);
    }
    if (s_closed_pending && s_closed_day.date > out->through_date) {
        const energy::DayRecord& d = s_closed_day;
        add_day(d.date, energy::total_elec_wh(d), d.thermal_wh, d.covered_elec_wh);
        out->through_date = d.date;
    }
    // A day already folded into the totals isn't added twice.
    if (s_ledger.valid() && s_ledger.accum().date > out->through_date) {
        const energy::DayAccum& a = s_ledger.accum();
        out->includes_today = true;
        if (out->since_date == 0) out->since_date = a.date;
        out->elec_wh += s_ledger.today_elec_wh();
        for (int m = 0; m < energy::kModes; m++) {
            out->thermal_wh[m] += energy::ws_to_wh(a.thermal_ws[m]);
            out->covered_elec_wh[m] += energy::ws_to_wh(a.covered_elec_ws[m]);
        }
    }
    xSemaphoreGive(s_state_mutex);
    return true;
}

bool getEnergyLifetime(energy::Lifetime* out) {
    if (s_state_mutex == nullptr) return false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool ok = s_lifetime_valid;
    if (ok) *out = s_lifetime;
    xSemaphoreGive(s_state_mutex);
    return ok;
}


// ============================================================================
// Control Functions
// ============================================================================

#if CONFIG_TEST_ENDPOINTS
static std::atomic<bool> s_test_power_unsupported{false};
static std::atomic<bool> s_test_writes_fail{false};
static std::atomic<bool> s_test_force_passive{false};

void setControlTestOverrides(int power_unsupported, int writes_fail, int force_passive) {
    if (power_unsupported >= 0) s_test_power_unsupported.store(power_unsupported != 0);
    if (writes_fail >= 0) s_test_writes_fail.store(writes_fail != 0);
    if (force_passive >= 0) s_test_force_passive.store(force_passive != 0);
}

bool controlWritesForcedToFail() { return s_test_writes_fail.load(); }

// Test firmware: make a control write fail the way a NAK or timeout would.
#define TEST_WRITE_REFUSED(what)                                             \
    do {                                                                    \
        if (s_test_writes_fail.load()) {                                    \
            ESP_LOGW(TAG, "%s write refused by a test override", what);     \
            return false;                                                   \
        }                                                                   \
    } while (0)
#else
#define TEST_WRITE_REFUSED(what) do { } while (0)
#endif

bool controlWritesAvailable() {
#if CONFIG_TEST_ENDPOINTS
    if (s_test_force_passive.load()) return false;
#endif
    return isDemoMode() || macon_master::is_active();
}

// Passive (LISTEN) mode transmits nothing: refuse instead of changing only the
// local image and reporting success (#433).
#define PASSIVE_REFUSED(what)                                                \
    do {                                                                    \
        if (!controlWritesAvailable()) {                                    \
            ESP_LOGW(TAG, "%s not sent: passive mode (not demo, not bus master)", what); \
            return false;                                                   \
        }                                                                   \
    } while (0)

bool unitPowerSupported() {
#if CONFIG_TEST_ENDPOINTS
    if (s_test_power_unsupported.load()) return false;
#endif
    // Only demo mode can switch the unit today: the fc06 power write has never
    // been verified against a real mainboard, and LISTEN mode never transmits.
    return controlWritesAvailable() && isDemoMode();
}

bool setUnitPower(bool on) {
#if CONFIG_TEST_ENDPOINTS
    if (s_test_power_unsupported.load()) return false;
#endif
    TEST_WRITE_REFUSED("Unit power");
    PASSIVE_REFUSED("Unit power");
    if (macon_master::is_active()) {
        ESP_LOGW(TAG, "Unit power write unsupported in Tuya master mode (no verified fc06 mapping)");
        return false;
    }
    // Set the run-state flag by identity; the library owns the bit position and
    // preserves the fault bits sharing that register.
    imageLock();
    s_image.set_flag(MaconFlag::UnitOn, on);
    imageUnlock();
    applyMaconMapping();
    ESP_LOGI(TAG, "Unit power set to %s", on ? "ON" : "OFF");
    return true;
}

bool setWorkingMode(WorkingMode mode) {
    if (!isSelectableWorkingMode(mode)) {
        ESP_LOGW(TAG, "Refusing to select working mode %s", workingModeToString(mode));
        return false;
    }
    // Translate the controller's WorkingMode to the library's MaconWorkingMode
    // via an explicit mapping; the controller never touches the wire encoding.
    const MaconWorkingMode macon_mode = to_macon_working_mode(mode);
    TEST_WRITE_REFUSED("Working mode");
    PASSIVE_REFUSED("Working mode");
    if (macon_master::is_active()) {
        if (!macon_master::set_working_mode(macon_mode)) {
            return false;
        }
        // ACKed: reflect it in the image now; the next poll re-reads it.
    }
    imageLock();
    s_image.set_working_mode(macon_mode);
    imageUnlock();
    applyMaconMapping();
    ESP_LOGI(TAG, "Working mode set to %s", workingModeToString(mode));
    return true;
}

bool setCoolingSetpoint(int16_t temp) {
    // Enforce the library-owned range (the mainboard enforces none of its own).
    temp = static_cast<int16_t>(clamp_setpoint(SetpointKind::Cooling, temp));
    TEST_WRITE_REFUSED("Cooling setpoint");
    PASSIVE_REFUSED("Cooling setpoint");
    if (macon_master::is_active()) {
        // Route through the shared-library MaconLink (fc06 write + ACK).
        if (macon_master::set_cooling_setpoint((int)temp)) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_state.cooling_setpoint = temp;
            xSemaphoreGive(s_state_mutex);
            return true;
        }
        return false;
    }
    imageLock();
    s_image.set_temp(MaconField::CoolingSetpoint, temp);
    imageUnlock();
    applyMaconMapping();
    ESP_LOGI(TAG, "Cooling setpoint set to %d", temp);
    return true;
}

bool setHeatingSetpoint(int16_t temp) {
    temp = static_cast<int16_t>(clamp_setpoint(SetpointKind::Heating, temp));
    TEST_WRITE_REFUSED("Heating setpoint");
    PASSIVE_REFUSED("Heating setpoint");
    if (macon_master::is_active()) {
        if (macon_master::set_heating_setpoint((int)temp)) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_state.heating_setpoint = temp;
            xSemaphoreGive(s_state_mutex);
            return true;
        }
        return false;
    }
    imageLock();
    s_image.set_temp(MaconField::HeatingSetpoint, temp);
    imageUnlock();
    applyMaconMapping();
    ESP_LOGI(TAG, "Heating setpoint set to %d", temp);
    return true;
}

bool setHotWaterSetpoint(int16_t temp) {
    temp = static_cast<int16_t>(clamp_setpoint(SetpointKind::HotWater, temp));
    TEST_WRITE_REFUSED("HotWater setpoint");
    PASSIVE_REFUSED("HotWater setpoint");
    if (macon_master::is_active()) {
        if (macon_master::set_hot_water_setpoint((int)temp)) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_state.hot_water_setpoint = temp;
            xSemaphoreGive(s_state_mutex);
            return true;
        }
        return false;
    }
    imageLock();
    s_image.set_temp(MaconField::HotWaterSetpoint, temp);
    imageUnlock();
    applyMaconMapping();
    ESP_LOGI(TAG, "Hot water setpoint set to %d", temp);
    return true;
}

bool writeAdvancedParam(const AdvWritePlan& plan) {
    if (!plan.valid()) {
        ESP_LOGE(TAG, "Refusing invalid AP write plan");
        return false;
    }
    TEST_WRITE_REFUSED("Advanced parameter");
    PASSIVE_REFUSED("Advanced parameter");
    if (macon_master::is_active()) {
        return macon_master::write_advanced(plan);
    }
    imageLock();
    bool ok = s_image.apply_advanced(plan);
    imageUnlock();
    if (!ok) {
        ESP_LOGE(TAG, "AP%u write rejected by image", (unsigned)plan.ap());
        return false;
    }
    applyMaconMapping();
    ESP_LOGI(TAG, "AP%u set to %u", (unsigned)plan.ap(), (unsigned)plan.raw());
    return true;
}

bool readAdvancedParam(uint8_t ap, uint16_t* raw_out) {
    if (raw_out == nullptr) {
        return false;
    }
    // Demo, passive-listen, and active-master polling all populate this image.
    if (s_demo_mode || s_feed_mode) {
        imageLock();
        bool ok = s_image.read_advanced(ap, raw_out);
        imageUnlock();
        return ok;
    }
    ESP_LOGW(TAG, "Register image is not initialized");
    return false;
}

// ============================================================================
// Diagnostic Functions
// ============================================================================

int getErrorDescriptions(char* buffer, size_t buffer_size) {
    HeatPumpState state = getState();
    int error_count = 0;
    size_t offset = 0;

    // Iterate the natively-decoded active faults (macon library owns the
    // canonical (reg,bit) -> code/label table); no fictional error1/error2 masks.
    arctic::ActiveError active[arctic::MAX_ACTIVE_FAULTS];
    int n = arctic::getActiveErrors(active, arctic::MAX_ACTIVE_FAULTS);
    for (int i = 0; i < n && offset < buffer_size - 1; ++i) {
        const char* label = active[i].name ? active[i].name : active[i].code;
        int written = snprintf(buffer + offset, buffer_size - offset, "%s%s",
                               error_count > 0 ? ", " : "", label);
        if (written > 0) offset += written;
        error_count++;
    }

    if (error_count == 0 && buffer_size > 0) {
        strncpy(buffer, "No errors", buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
    }
    
    return error_count;
}

void getStatusDescription(char* buffer, size_t buffer_size) {
    HeatPumpState state = getState();
    
    if (!state.connected) {
        snprintf(buffer, buffer_size, "Disconnected");
        return;
    }
    
    snprintf(buffer, buffer_size, "%s | %s | Comp:%s Pump:%s Fan:%d",
             state.unit_on ? "ON" : "OFF",
             heatPumpOperationToString(state.operation),
             state.isCompressorRunning() ? "Y" : "N",
             state.isWaterPumpRunning() ? "Y" : "N",
             state.getFanSpeedLevel());
}

#if CONFIG_DEMO_MODE
bool setDemoField(const char* field, int32_t value) {
    if (!s_demo_mode || field == nullptr) return false;

    // Field names, aliases, units and the image encoding all come from the
    // arctic-macon field catalog (macon_fields.h) -- the same catalog the
    // simulator's /api/state uses -- so no register, bit or scaling lives here.
    // Fault injection is NOT a field write: use injectDemoFault()/
    // clearDemoFaults() (which reference faults by identity).
    //
    // working_mode is the one exception: the demo API takes the controller's
    // own WorkingMode numbering, so translate it before handing it over.
    bool matched = false;
    if (strcmp(field, "working_mode") == 0) {
        imageLock();
        s_image.set_working_mode(to_macon_working_mode(static_cast<WorkingMode>(value)));
        imageUnlock();
        matched = true;
    } else if (const MaconFieldDesc* d = macon_field_find(field)) {
        imageLock();
        const MaconSetResult r = macon_field_set(s_image, *d, value, /*strict=*/false);
        imageUnlock();
        if (r != MaconSetResult::Ok) {
            ESP_LOGW(TAG, "[DEMO] Field '%s'=%ld not encodable (%d)", field, (long)value, (int)r);
        }
        matched = true;
    }

    if (!matched) return false;

    // Re-decode the image and log the transition synchronously, so two writes
    // inside one demo-sync tick still record the intermediate state.
    applyDemoMutationAndLog();

    ESP_LOGI(TAG, "[DEMO] Field '%s' set to %ld", field, (long)value);
    return true;
}

bool setDemoRegister(uint16_t addr, uint16_t value) {
    if (!s_demo_mode) return false;
    imageLock();
    const bool ok = s_image.set_register(addr, value);
    imageUnlock();
    if (!ok) return false;
    applyDemoMutationAndLog();
    ESP_LOGI(TAG, "[DEMO] Register @%u set to 0x%04x", (unsigned)addr, (unsigned)value);
    return true;
}

int injectDemoFault(const char* code, bool active) {
    if (!s_demo_mode || code == nullptr) return 0;
    imageLock();
    int sites = s_image.set_fault_by_code(code, active);
    imageUnlock();
    if (sites > 0) {
        applyDemoMutationAndLog();
        ESP_LOGI(TAG, "[DEMO] Fault '%s' %s (%d site%s)",
                 code, active ? "set" : "cleared", sites, sites == 1 ? "" : "s");
    }
    return sites;
}

void clearDemoFaults() {
    if (!s_demo_mode) return;
    imageLock();
    s_image.clear_faults();
    imageUnlock();
    applyDemoMutationAndLog();
    ESP_LOGI(TAG, "[DEMO] All faults cleared");
}
#endif  // CONFIG_DEMO_MODE

}  // namespace arctic
