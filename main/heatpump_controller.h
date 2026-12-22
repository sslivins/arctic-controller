/*
 * Arctic Heat Pump State and Control
 * Protocol-neutral interface for monitoring and controlling the heat pump
 */
#pragma once

#include "sdkconfig.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "heatpump_types.h"
#include "energy_store.h"
#include "run_ledger.h"
#include "macon_listener.h"   // MaconObservedWindow, MaconObservedCatalog, MaconListenerStats
#include "temp_trend.h"

namespace arctic {

class AdvWritePlan;

class MaconWindowSink;   // fwd (defined in macon_master.h); used by liveIngestSink()

// ============================================================================
// Heat Pump State Structure
// ============================================================================

struct HeatPumpState {
    // Connection status
    bool connected = false;
    uint32_t last_successful_read_ms = 0;
    uint32_t last_attempt_ms = 0;
    uint8_t consecutive_failures = 0;
    
    // Settings (decoded by the macon library)
    bool unit_on = false;
    WorkingMode working_mode = WorkingMode::COOLING;
    HeatPumpOperation operation = HeatPumpOperation::UNKNOWN;
    int16_t cooling_setpoint = 0;    // °C
    int16_t heating_setpoint = 0;    // °C
    int16_t hot_water_setpoint = 0;  // °C
    
    // Temperatures (decoded by the macon library)
    int16_t water_tank_temp = 0;
    int16_t outlet_water_temp = 0;
    int16_t inlet_water_temp = 0;
    int16_t discharge_temp = 0;
    int16_t suction_temp = 0;
    int16_t outdoor_coil_temp = 0;
    int16_t indoor_coil_temp = 0;
    int16_t outdoor_ambient_temp = 0;
    int16_t ipm_temp = 0;

    // Direction of the tank/supply/return readings (see temp_trend.h). Raw
    // tracker output; getTelemetrySnapshot() masks them when stale/invalid.
    TempTrend water_tank_trend = TempTrend::UNKNOWN;
    TempTrend outlet_water_trend = TempTrend::UNKNOWN;
    TempTrend inlet_water_trend = TempTrend::UNKNOWN;
    
    // System readings (decoded by the macon library from the real Tuya window)
    uint16_t compressor_freq = 0;    // Hz
    uint16_t fan_speed = 0;          // fan speed in RPM (decoded by the macon library)
    uint16_t fan_speed_max = 0;      // full-scale fan speed in RPM (from macon lib); 0 until first read
    // Electrical readings. Each carries a validity flag because 0 is a
    // legitimate value for every one of them, so consumers must be able to
    // distinguish "measured zero" from "never read / stale".
    uint16_t ac_voltage = 0;         // V
    bool     ac_voltage_valid = false;
    uint16_t ac_current = 0;         // A
    bool     ac_current_valid = false;
    uint16_t dc_voltage = 0;         // V (volts; unit conversion owned by macon lib)
    bool     dc_voltage_valid = false;
    // Main electronic expansion valve opening (OEM A5) in steps (the macon
    // library scales the wire byte; see arctic-macon REGISTERS.md).
    // 0 is a REAL state (valve closed), so "unknown"
    // must never be reported as 0 - consult primary_eev_valid and surface
    // null/unavailable instead.
    uint16_t primary_eev_opening = 0;   // steps
    bool     primary_eev_valid = false;
    // Auxiliary (EVI) expansion valve opening (OEM o6), steps. Usually 0.
    uint16_t aux_eev_opening = 0;       // steps
    bool     aux_eev_valid = false;
    // Full EEV travel in steps (library-owned MACON_EEV_MAX_STEPS); UIs show
    // opening as a percentage of this.
    uint16_t eev_max_steps = 0;

    // Defrost bookkeeping (controller-side): when the current defrost began
    // (getTimeMs) and the outdoor coil temperature at that moment. Both are
    // meaningful only while defrosting.
    uint32_t defrost_start_ms = 0;
    int16_t  defrost_start_coil_c = 0;
    bool     defrost_start_coil_valid = false;
    // When the water pump last switched on (getTimeMs); 0 while it is off.
    uint32_t pump_on_since_ms = 0;
    uint32_t realtime_power_w = 0;   // W (real-time power; conversion owned by macon lib)
    // Electrical energy used today (local day), from the energy ledger.
    uint32_t energy_today_wh = 0;
    bool     energy_today_valid = false;

    // Estimated performance (owned by the macon library; flow and loop fluid
    // are user settings -- see perf_settings.h). thermal_w is signed:
    // + heating, - cooling.
    int32_t  thermal_w = 0;          // W water-side heat (estimated); 0 when !cop_valid
    uint16_t cop_x100 = 0;           // COP x100 (e.g. 392 = 3.92); 0 when !cop_valid
    bool     cop_valid = false;      // true when the estimate is meaningful
    // Where the supply/return temperatures came from: external (Modbus TCP)
    // sensors, or the unit's own. perf_fallback: an external sensor is failing,
    // so the unit's own are used. perf_pending: external sensors read fine but
    // aren't trusted yet (the clean minute after start-up, a settings change
    // or a failure). perf_settling: external sensors in use but the
    // loop is still settling after a start, defrost or mode change.
    bool     perf_external = false;
    bool     perf_fallback = false;
    bool     perf_pending = false;
    bool     perf_settling = false;
    uint16_t flow_lpm_x10 = 400;     // assumed loop flow, L/min x10
    // Loop supply/return water as used by the estimate (median-filtered
    // external sensors when in use, else the unit's whole-degree outlet/inlet),
    // 0.1 °C. Valid whenever the readings are, pump on or off. The water
    // delta (supply - return) is only meaningful while the pump circulates.
    int16_t  supply_x10 = 0;
    int16_t  return_x10 = 0;
    bool     supply_return_valid = false;
    bool     water_delta_valid = false;
    
    // Component run-state, derived by the macon library from the native
    // MaconState (icon bits / compressor frequency / reversing-valve mode).
    // These replace the fictional Arctic status1/status2 bitfields, which the
    // Macon mainboard never actually used.
    bool compressor_running = false;
    bool pump_running = false;
    bool fan_running = false;
    bool defrosting = false;
    bool backup_heater = false;           // no confirmed Macon register -> always false
    bool reversing_valve_cooling = false; // reversing valve energized (cooling)

    // Opaque Macon fault-byte groups exactly as the mainboard reports them.
    // Decoded natively via arctic-macon's macon_decode_faults(); the controller
    // never interprets the bits itself.
    uint8_t fault_run = 0;   // run/operation faults
    uint8_t fault_ee = 0;    // EEPROM / configuration faults
    uint8_t fault_comp = 0;  // compressor faults
    uint8_t fault_elec = 0;  // electrical faults
    uint8_t fault_ref = 0;   // refrigerant-circuit faults
    bool    any_fault = false; // macon_has_fault() over the five bytes (ex-RUN)

    // Convenience status getters (now plain accessors over the derived fields).
    bool isCompressorRunning() const { return compressor_running; }
    bool isWaterPumpRunning() const { return pump_running; }
    bool isFanRunning() const { return fan_running; }
    bool isDefrosting() const { return defrosting; }
    bool isBackupHeaterOn() const { return backup_heater; }
    bool hasAnyError() const { return any_fault; }

    // DC bus voltage in volts (already converted by the macon library).
    float getDcVoltageV() const { return static_cast<float>(dc_voltage); }

    // Fan UI level (0=off..3=high) as a percentage of the library-provided
    // full-scale fan speed (fan_speed_max). The controller no longer encodes
    // the fan register's range or maximum — that assumption lives entirely in
    // arctic-macon (MACON_FAN_SPEED_MAX_RPM); only the bar banding is UI policy.
    int getFanSpeedLevel() const {
        if (!fan_running || fan_speed == 0 || fan_speed_max == 0) return 0;
        const uint32_t pct = static_cast<uint32_t>(fan_speed) * 100u / fan_speed_max;
        if (pct >= 66) return 3;   // top third
        if (pct >= 33) return 2;   // middle third
        return 1;                  // bottom third
    }
};

enum class TelemetryOperation : uint8_t {
    UNKNOWN = 0,
    HEATING = 1,
    COOLING = 2,
    HOT_WATER = 3,
};

struct TelemetrySnapshot {
    bool connected = false;
    bool inlet_valid = false;
    bool outlet_valid = false;
    bool setpoint_valid = false;
    bool compressor_valid = false;
    bool compressor_running = false;
    bool tank_valid = false;
    bool outdoor_coil_valid = false;
    bool outdoor_air_valid = false;
    int16_t inlet_c = 0;
    int16_t outlet_c = 0;
    int16_t tank_c = 0;
    int16_t outdoor_coil_c = 0;
    int16_t outdoor_air_c = 0;
    int16_t active_setpoint_c = 0;
    // Telemetry format 3 (#429): last reading before the sample boundary.
    bool suction_valid = false;
    bool discharge_valid = false;
    bool ipm_valid = false;
    bool fan_valid = false;
    bool eev_valid = false;
    bool eev_aux_valid = false;
    bool dc_bus_valid = false;
    int16_t suction_c = 0;
    int16_t discharge_c = 0;
    int16_t ipm_c = 0;
    uint16_t fan_rpm = 0;
    uint16_t eev_steps = 0;
    uint16_t eev_aux_steps = 0;
    uint16_t dc_bus_v = 0;
    TelemetryOperation operation = TelemetryOperation::UNKNOWN;
    // UNKNOWN whenever the matching reading is invalid or stale.
    TempTrend inlet_trend = TempTrend::UNKNOWN;
    TempTrend outlet_trend = TempTrend::UNKNOWN;
    TempTrend tank_trend = TempTrend::UNKNOWN;
};

// ============================================================================
// API Functions
// ============================================================================

// Initialize demo mode - populates state with simulated values
#if CONFIG_DEMO_MODE
void initDemoState();
#endif

// Check if running in demo mode (always available; returns false when demo
// mode is compiled out so callers can guard without extra #ifdefs)
bool isDemoMode();

// Start the demo-state synchronization task.
#if CONFIG_DEMO_MODE
void startDemoSync();
#endif

// Get current state (thread-safe copy)
HeatPumpState getState();

/**
 * Return an atomic, freshness-checked snapshot suitable for persistent
 * telemetry. Invalid or stale fields remain explicitly marked invalid.
 */
TelemetrySnapshot getTelemetrySnapshot();

// Check if connected (always true in demo mode)
bool isConnected();

// Load the energy ledger once the clock is set, then commit closed days and
// checkpoint the open one when due (or now, with `force`). Does NVS writes, so
// it runs on the telemetry recorder task rather than the bus poll task.
void persistEnergyLedger(bool force = false);

// Save the open day's energy checkpoint now, ahead of a planned restart.
void flushEnergyLedger();

// Today's energy so far (see energy_ledger.h). False until the clock is set.
bool getEnergyToday(energy::DayRecord* out);
// Test firmware only (CONFIG_TEST_ENDPOINTS): replace the open day's totals
// with `day`'s, keeping today's date.
bool seedEnergyTodayForTest(const energy::DayRecord& day);

// Energy totals over every closed day since install or factory reset. False
// until the first day has closed.
bool getEnergyLifetime(energy::Lifetime* out);

// A day that has closed but isn't in flash yet (persisted within ~30 s).
// Readers add it so totals don't dip while it waits.
bool getEnergyPendingDay(energy::DayRecord* out);

// Run summaries not in flash yet: finished runs waiting to be stored, then
// the run in progress (flag energy::RUN_OPEN). Oldest first.
size_t getEnergyUnstoredRuns(energy::RunRecord* out, size_t capacity);

// Running totals since install or factory reset: closed days, the day
// waiting to be saved and today so far, read together so they never dip.
struct EnergyTotals {
    bool     have_reset_id;  // false until the first day is in flash
    uint32_t reset_id;
    uint32_t since_date;     // YYYYMMDD, 0 when nothing recorded yet
    uint32_t through_date;   // last closed day counted, 0 if none
    bool     includes_today;
    uint32_t elec_wh;
    uint32_t thermal_wh[energy::kModes];
    uint32_t covered_elec_wh[energy::kModes];
};
// False until the ledger has loaded.
bool getEnergyTotals(EnergyTotals* out);

// One 30 s telemetry sample, cut at a fixed uptime deadline (#429). The
// averages cover exactly the interval ending at the deadline: the cut happens
// on the ingest side (before the first reading after the deadline is added)
// or, while the bus is quiet, from the recorder task.
struct TelemetryCut {
    uint32_t unix_s = 0;           // wall time of the deadline, 0 if unsynced
    TelemetrySnapshot snap;        // last readings before the deadline
    bool power_valid = false;
    uint16_t power_w = 0;          // time-weighted average electrical power
    bool perf_valid = false;
    uint16_t heat_w = 0;           // average heat output (magnitude)
    uint16_t cop_x100 = 0;
    bool hz_valid = false;
    uint16_t compressor_deci_hz = 0;   // average compressor frequency x10
    bool amps_valid = false;
    uint16_t ac_deci_a = 0;            // average AC current x10
};
// Recorder task: cut any due samples (no-op when the ingest side already has).
void telemetryCutIfDue();
// Recorder task: oldest pending cut. False when none.
bool popTelemetryCut(TelemetryCut* out);
// Milliseconds until the next cut deadline.
uint32_t telemetryMsUntilCut();
// Cuts dropped because the recorder fell 4 samples behind.
uint32_t telemetryCutsDropped();

// ============================================================================
// Control Functions (write to heat pump)
// In demo mode, these update the synthetic state. Live writes require the
// active Macon master; passive-listen mode rejects writes.
// ============================================================================

// Turn unit on/off
bool setUnitPower(bool on);

// True when this controller can switch the unit on/off in its current setup
// (demo mode only today). The web UI, touch screen and HA all use this.
bool unitPowerSupported();

// True when control writes (mode, setpoints, advanced parameters, power) can
// take effect: demo mode (simulated) or an active bus master. In passive
// (LISTEN) mode nothing is transmitted, so every write is refused rather than
// changing only the local image (#433).
bool controlWritesAvailable();

#if CONFIG_TEST_ENDPOINTS
// Test firmware only: force power control unavailable, or make every control
// write (power, mode, setpoints, advanced parameters) fail as a NAK would.
// -1 leaves a setting unchanged.
// force_passive: behave as passive (LISTEN) mode for control writes.
void setControlTestOverrides(int power_unsupported, int writes_fail, int force_passive = -1);
// True while the writes_fail override is set (demo-mode writers that never
// reach the controller setters honour it too).
bool controlWritesForcedToFail();
#endif


// Set working mode
bool setWorkingMode(WorkingMode mode);

// Set temperature setpoints
bool setCoolingSetpoint(int16_t temp);
bool setHeatingSetpoint(int16_t temp);
bool setHotWaterSetpoint(int16_t temp);

// Execute a validated advanced-parameter (AP) write plan from
// arctic::advanced_prepare_*write*. Returns true on success (ACKed when the
// bus master is active). Invalid plans are refused.
bool writeAdvancedParam(const AdvWritePlan& plan);

// Read an AP's raw wire value from the register image. False when the AP's
// register is unknown or has not been ingested from the bus yet.
bool readAdvancedParam(uint8_t ap, uint16_t* raw_out);

// ============================================================================
// Debug/Diagnostic Functions
// ============================================================================

// Get error description strings for current errors
// Returns number of errors found, fills buffer with descriptions
int getErrorDescriptions(char* buffer, size_t buffer_size);

// Get status description string
void getStatusDescription(char* buffer, size_t buffer_size);

// ============================================================================
// Demo State Injection (only works in demo mode)
// ============================================================================
#if CONFIG_DEMO_MODE

// Set a field in the heat pump state by name. Returns true if the field was found.
// Allows testing read-only values (temps, readings, errors, status) via REST API.
bool setDemoField(const char* field, int32_t value);

// Inject (or clear) a fault by its canonical Macon code (opaque to the
// controller — the arctic-macon library owns the code namespace).
// Delegates the code -> (register, bit) mapping to the arctic-macon library so
// no bit positions are hardcoded here. Returns the number of register-bit sites
// written (some codes map to two register-bit sites), or 0 if the code is
// unknown. Demo mode only; re-decodes the register cache before returning.
int injectDemoFault(const char* code, bool active);

// Clear every active fault in the demo register cache (all five fault
// registers), preserving the run/state indicator. Demo mode only.
void clearDemoFaults();

#endif  // CONFIG_DEMO_MODE


// ============================================================================
// External Feed (passive Tuya listen mode)
// ============================================================================
// Populates HeatPumpState from frames decoded off the RS485 bus by the passive
// listener. The Tab5 never transmits in this mode. All frame/register/window
// decoding happens inside the arctic-macon library, so no register address ever
// crosses into the controller.

// Initialize external-feed mode (creates the state mutex, clears state).
void initExternalFeed();

// Returns true if running in external-feed (passive listen) mode.
bool isExternalFeed();

// Feed raw bytes read off the RS485 bus by the passive listener. The library
// drains complete frames, ingests decoded response windows into the opaque
// register image, and catalogs observed windows — all internally, so the
// controller carries no wire knowledge. Re-syncs HeatPumpState and marks it
// connected when a decode-relevant response arrives. Safe to call from the
// listener task.
void feedListenerBytes(const uint8_t* data, size_t len);

// Snapshot of the library listener statistics (diagnostics / heartbeat).
MaconListenerStats getListenerStats();

// Diagnostics: copy the raw fed register cache into `out` (up to `max_count`
// entries). Returns the number of registers copied. `base_out` receives the
// wire byte offset of index 0. A buffer of kRawRegisterCapacity always holds
// the whole cache (heatpump_controller.cpp asserts it against the library).
constexpr uint16_t kRawRegisterCapacity = 160;
uint16_t getRawRegisters(uint16_t* out, uint16_t max_count, uint16_t* base_out);

// One cached register (wire address @N) from the last poll. False when the
// address is outside the image or has not been seen yet.
bool getRawRegister(uint16_t addr, uint16_t* out);

// Copy the library-owned observed-window diagnostic catalog into `out` (up to
// `max_count`). Returns the number of distinct windows recorded.
uint16_t getObservedWindows(MaconObservedWindow* out, uint16_t max_count);

// ============================================================================
// Active bus-master live ingest
// ============================================================================
// The active-master shim (main/tuya) drives the library MaconMaster with the
// sink returned by liveIngestSink(), which ingests decoded windows into the
// opaque image internally (no register address reaches the shim). A poll cycle
// is bracketed by liveIngestBeginCycle()/liveIngestEndCycle(): begin acquires
// the image lock so the sink's ingest is serialised, end applies the mapping
// and connection bookkeeping if any response was seen.

// The window sink the active master feeds decoded windows into.
MaconWindowSink& liveIngestSink();

// Acquire the image lock ahead of an active-master poll cycle.
void liveIngestBeginCycle();

// Release the image lock after an active-master poll cycle and, if any response
// was ingested, re-sync HeatPumpState and update connection bookkeeping.
void liveIngestEndCycle();

// After both windows of one poll cycle: hands the image to fault capture as
// one frame. bit 0 = the holding window answered, bit 1 = the telemetry window.
void liveIngestCycleComplete(uint8_t window_mask);

}  // namespace arctic
