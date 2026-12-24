#pragma once

// The 30 s telemetry sample as the controller cuts it (#429). Pure types, so
// the host tests can build them; heatpump_controller.h re-exports them.

#include <stdint.h>

#include "temp_trend.h"

namespace arctic {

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
}  // namespace arctic
