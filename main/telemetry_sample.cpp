#include "telemetry_sample.h"

#include <stdio.h>
#include <string.h>

static uint8_t storage_mode(arctic::TelemetryOperation operation) {
    switch (operation) {
        case arctic::TelemetryOperation::HEATING:
            return HISTORY_TELEMETRY_MODE_HEATING;
        case arctic::TelemetryOperation::COOLING:
            return HISTORY_TELEMETRY_MODE_COOLING;
        case arctic::TelemetryOperation::HOT_WATER:
            return HISTORY_TELEMETRY_MODE_HOT_WATER;
        default:
            return HISTORY_TELEMETRY_MODE_UNKNOWN;
    }
}

static int16_t deci(int16_t whole) { return (int16_t)(whole * 10); }

void telemetry_cut_to_sample(const arctic::TelemetryCut& c, history_telemetry_sample_t* out) {
    const arctic::TelemetrySnapshot& s = c.snap;
    history_telemetry_sample_t sample = {};
    sample.timestamp = c.unix_s;
    sample.inlet_deci_c = deci(s.inlet_c);
    sample.outlet_deci_c = deci(s.outlet_c);
    sample.setpoint_deci_c = deci(s.active_setpoint_c);
    sample.mode = storage_mode(s.operation);
    if (s.connected) sample.flags |= HISTORY_TELEMETRY_CONNECTED;
    if (s.compressor_valid) sample.flags |= HISTORY_TELEMETRY_COMPRESSOR_VALID;
    if (s.compressor_running) sample.flags |= HISTORY_TELEMETRY_COMPRESSOR_RUNNING;
    if (s.inlet_valid) sample.flags |= HISTORY_TELEMETRY_INLET_VALID;
    if (s.outlet_valid) sample.flags |= HISTORY_TELEMETRY_OUTLET_VALID;
    if (s.setpoint_valid) sample.flags |= HISTORY_TELEMETRY_SETPOINT_VALID;
    if (s.tank_valid) {
        sample.flags |= HISTORY_TELEMETRY_TANK_VALID;
        sample.tank_deci_c = deci(s.tank_c);
    }
    if (c.power_valid) {
        sample.average_power_w = c.power_w;
        sample.flags |= HISTORY_TELEMETRY_POWER_VALID;
    }
    if (c.perf_valid) {
        sample.average_heat_w = c.heat_w;
        sample.average_cop_x100 = c.cop_x100;
        sample.flags2 |= HISTORY_TELEMETRY_HEAT_VALID | HISTORY_TELEMETRY_COP_VALID;
    }
    if (s.outdoor_coil_valid) {
        sample.flags2 |= HISTORY_TELEMETRY_OUTDOOR_COIL_VALID;
        sample.outdoor_coil_deci_c = deci(s.outdoor_coil_c);
    }
    if (s.outdoor_air_valid) {
        sample.flags2 |= HISTORY_TELEMETRY_OUTDOOR_AIR_VALID;
        sample.outdoor_air_deci_c = deci(s.outdoor_air_c);
    }
    // Format 3 (#429). Values that don't fit (0xFFFF is the erased marker)
    // drop their valid bit rather than wrap.
    auto u16ok = [](uint32_t v) { return v < 0xFFFFu; };
    if (s.suction_valid) {
        sample.flags3 |= HISTORY_TELEMETRY_SUCTION_VALID;
        sample.suction_deci_c = deci(s.suction_c);
    }
    if (s.discharge_valid) {
        sample.flags3 |= HISTORY_TELEMETRY_DISCHARGE_VALID;
        sample.discharge_deci_c = deci(s.discharge_c);
    }
    if (s.ipm_valid) {
        sample.flags3 |= HISTORY_TELEMETRY_IPM_VALID;
        sample.ipm_deci_c = deci(s.ipm_c);
    }
    if (c.hz_valid && u16ok(c.compressor_deci_hz)) {
        sample.flags3 |= HISTORY_TELEMETRY_COMPRESSOR_HZ_VALID;
        sample.compressor_deci_hz = c.compressor_deci_hz;
    }
    if (s.fan_valid && u16ok(s.fan_rpm)) {
        sample.flags3 |= HISTORY_TELEMETRY_FAN_VALID;
        sample.fan_rpm = s.fan_rpm;
    }
    if (s.eev_valid && u16ok(s.eev_steps)) {
        sample.flags3 |= HISTORY_TELEMETRY_EEV_VALID;
        sample.eev_steps = s.eev_steps;
    }
    if (s.eev_aux_valid && u16ok(s.eev_aux_steps)) {
        sample.flags3 |= HISTORY_TELEMETRY_EEV_AUX_VALID;
        sample.eev_aux_steps = s.eev_aux_steps;
    }
    if (c.amps_valid && u16ok(c.ac_deci_a)) {
        sample.flags3 |= HISTORY_TELEMETRY_AC_CURRENT_VALID;
        sample.ac_deci_a = c.ac_deci_a;
    }
    if (s.dc_bus_valid && u16ok((uint32_t)s.dc_bus_v * 10u)) {
        sample.flags3 |= HISTORY_TELEMETRY_DC_BUS_VALID;
        sample.dc_bus_deci_v = (uint16_t)(s.dc_bus_v * 10u);
    }
    *out = sample;
}

int telemetry_sample_json(const history_telemetry_sample_t& s, bool first, char* line, size_t cap) {
    char in_buf[12], out_buf[12], set_buf[12], tank_buf[12];
    if (s.flags & HISTORY_TELEMETRY_INLET_VALID)
        snprintf(in_buf, sizeof(in_buf), "%d", (int)s.inlet_deci_c);
    else
        strcpy(in_buf, "null");
    if (s.flags & HISTORY_TELEMETRY_OUTLET_VALID)
        snprintf(out_buf, sizeof(out_buf), "%d", (int)s.outlet_deci_c);
    else
        strcpy(out_buf, "null");
    if (s.flags & HISTORY_TELEMETRY_SETPOINT_VALID)
        snprintf(set_buf, sizeof(set_buf), "%d", (int)s.setpoint_deci_c);
    else
        strcpy(set_buf, "null");
    if (s.flags & HISTORY_TELEMETRY_TANK_VALID)
        snprintf(tank_buf, sizeof(tank_buf), "%d", (int)s.tank_deci_c);
    else
        strcpy(tank_buf, "null");
    bool running = (s.flags & HISTORY_TELEMETRY_COMPRESSOR_VALID) &&
                   (s.flags & HISTORY_TELEMETRY_COMPRESSOR_RUNNING);
    bool conn = (s.flags & HISTORY_TELEMETRY_CONNECTED) != 0;
    char p_buf[8];
    if (s.flags & HISTORY_TELEMETRY_POWER_VALID)
        snprintf(p_buf, sizeof(p_buf), "%u", (unsigned)s.average_power_w);
    else
        strcpy(p_buf, "null");
    char q_buf[8], cop_buf[12], coil_buf[12], air_buf[12];
    if (s.flags2 & HISTORY_TELEMETRY_HEAT_VALID)
        snprintf(q_buf, sizeof(q_buf), "%u", (unsigned)s.average_heat_w);
    else
        strcpy(q_buf, "null");
    if (s.flags2 & HISTORY_TELEMETRY_COP_VALID)
        snprintf(cop_buf, sizeof(cop_buf), "%u.%02u",
                 (unsigned)(s.average_cop_x100 / 100),
                 (unsigned)(s.average_cop_x100 % 100));
    else
        strcpy(cop_buf, "null");
    if (s.flags2 & HISTORY_TELEMETRY_OUTDOOR_COIL_VALID)
        snprintf(coil_buf, sizeof(coil_buf), "%d", (int)s.outdoor_coil_deci_c);
    else
        strcpy(coil_buf, "null");
    if (s.flags2 & HISTORY_TELEMETRY_OUTDOOR_AIR_VALID)
        snprintf(air_buf, sizeof(air_buf), "%d", (int)s.outdoor_air_deci_c);
    else
        strcpy(air_buf, "null");
    // Format 3 fields, raw stored units (deci-°C, deci-Hz, rpm, steps,
    // deci-A, deci-V); null when the sample has no valid value.
    char v3[9][8];
    const struct { uint16_t bit; int value; } f3[9] = {
        {HISTORY_TELEMETRY_SUCTION_VALID, s.suction_deci_c},
        {HISTORY_TELEMETRY_DISCHARGE_VALID, s.discharge_deci_c},
        {HISTORY_TELEMETRY_IPM_VALID, s.ipm_deci_c},
        {HISTORY_TELEMETRY_COMPRESSOR_HZ_VALID, s.compressor_deci_hz},
        {HISTORY_TELEMETRY_FAN_VALID, s.fan_rpm},
        {HISTORY_TELEMETRY_EEV_VALID, s.eev_steps},
        {HISTORY_TELEMETRY_EEV_AUX_VALID, s.eev_aux_steps},
        {HISTORY_TELEMETRY_AC_CURRENT_VALID, s.ac_deci_a},
        {HISTORY_TELEMETRY_DC_BUS_VALID, s.dc_bus_deci_v},
    };
    for (int k = 0; k < 9; k++) {
        if (s.flags3 & f3[k].bit)
            snprintf(v3[k], sizeof(v3[k]), "%d", f3[k].value);
        else
            strcpy(v3[k], "null");
    }
    int n = snprintf(line, cap,
             "%s{\"t\":%u,\"in\":%s,\"out\":%s,\"set\":%s,\"tank\":%s,"
             "\"mode\":%u,\"run\":%s,\"conn\":%s,\"p\":%s,\"q\":%s,"
             "\"cop\":%s,\"coil\":%s,\"air\":%s,\"suc\":%s,\"dis\":%s,"
             "\"ipm\":%s,\"hz\":%s,\"fan\":%s,\"eev\":%s,\"eev2\":%s,"
             "\"amps\":%s,\"vdc\":%s}",
             first ? "" : ",", (unsigned)s.timestamp, in_buf, out_buf,
             set_buf, tank_buf, (unsigned)s.mode, running ? "true" : "false",
             conn ? "true" : "false", p_buf, q_buf, cop_buf, coil_buf, air_buf,
             v3[0], v3[1], v3[2], v3[3], v3[4], v3[5], v3[6], v3[7], v3[8]);
    if (n < 0) n = 0;
    if (cap == 0) return 0;
    if (n > (int)cap - 1) n = (int)cap - 1;
    return n;
}
