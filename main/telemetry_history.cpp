#include "telemetry_history.h"

#include "heatpump_controller.h"
#include "history_storage.h"
#include "telemetry_sample.h"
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

static void append_cut(const arctic::TelemetryCut& c, uint32_t* last_timestamp) {
    // Unsynced cuts have no wall time; the ring is ordered by timestamp.
    if (c.unix_s == 0 || c.unix_s <= *last_timestamp) return;
    history_telemetry_sample_t sample;
    telemetry_cut_to_sample(c, &sample);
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
