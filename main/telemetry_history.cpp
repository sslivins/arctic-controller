#include "telemetry_history.h"

#include "heatpump_controller.h"
#include "history_storage.h"
#include "fault_capture.h"
#include "time_manager.h"
#include <atomic>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <time.h>

static const char* TAG = "telemetry_history";
static TaskHandle_t s_task = nullptr;
static SemaphoreHandle_t s_stopped = nullptr;
static std::atomic_bool s_stop_requested{false};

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

static void append_cut(const arctic::TelemetryCut& c, uint32_t* last_timestamp) {
    // Unsynced cuts have no wall time; the ring is ordered by timestamp.
    if (c.unix_s == 0 || c.unix_s <= *last_timestamp) return;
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

    esp_err_t err = history_storage_append_telemetry(&sample);
    if (err == ESP_OK) {
        *last_timestamp = sample.timestamp;
    } else if (err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to append telemetry sample: %s", esp_err_to_name(err));
    }
}

// The single history writer (#429): 30 s telemetry cuts, the energy ledger and
// every fault-capture flash operation run here, on this internal stack.
// Wakes at the earlier of the next telemetry deadline and the capture
// service's requested delay; trips and download requests notify it.
static void recorder_task(void*) {
    uint32_t last_timestamp = 0;
    history_storage_latest_telemetry_timestamp(&last_timestamp);
    fault_capture::set_writer_task(xTaskGetCurrentTaskHandle());
    uint32_t fc_delay = 0;

    while (!s_stop_requested.load()) {
        uint32_t wait = arctic::telemetryMsUntilCut();
        if (fc_delay < wait) wait = fc_delay;
        if (wait) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
        if (s_stop_requested.load()) break;

        fault_capture::serve_requests();

        // Also arms the first deadline when the bus has never answered.
        arctic::telemetryCutIfDue();
        arctic::TelemetryCut cut;
        bool any_cut = false;
        while (arctic::popTelemetryCut(&cut)) {
            append_cut(cut, &last_timestamp);
            any_cut = true;
        }
        if (any_cut && time_mgr_is_synced()) arctic::persistEnergyLedger();

        fault_capture::serve_requests();
        fc_delay = fault_capture::service();
    }

    // Planned restart: close an open capture while flash writes are allowed
    // (system_safe_restart stops this task before history_storage_begin_reboot).
    fault_capture::shutdown();
    fault_capture::set_writer_task(nullptr);
    s_task = nullptr;
    xSemaphoreGive(s_stopped);
    vTaskDelete(nullptr);
}

esp_err_t telemetry_history_init(void) {
    if (s_task != nullptr) return ESP_OK;
    if (s_stopped == nullptr) {
        s_stopped = xSemaphoreCreateBinary();
        if (s_stopped == nullptr) return ESP_ERR_NO_MEM;
    }
    s_stop_requested.store(false);
    BaseType_t created = xTaskCreate(
        recorder_task, "telemetry_history", 4096, nullptr, 3, &s_task);
    if (created != pdPASS) {
        s_task = nullptr;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Telemetry recorder started (%ds interval)",
             HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC);
    return ESP_OK;
}

void telemetry_history_stop(void) {
    s_stop_requested.store(true);
    TaskHandle_t task = s_task;
    if (task != nullptr) {
        xTaskNotifyGive(task);
        // The capture close-out (bounded) runs inside this wait.
        if (xSemaphoreTake(s_stopped, pdMS_TO_TICKS(8000)) != pdTRUE) {
            ESP_LOGE(TAG, "Timed out waiting for telemetry recorder to stop");
        }
    }
}

void telemetry_history_prepare_factory_reset(void) {
    telemetry_history_stop();
    history_storage_prepare_factory_reset();
}
