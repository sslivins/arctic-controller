/*
 * Active Tuya master runtime — ESP-IDF shim. See macon_master_iface.h.
 *
 * The wire logic (window polling, bus-idle preflight, verified writes) now
 * lives in the shared library as arctic::MaconMaster. This file is only the
 * platform glue the library deliberately does not own:
 *
 *   * the concrete RS485 UART transport (tuya::MaconUartTransport),
 *   * a monotonic clock over esp_timer (EspClock),
 *   * the FreeRTOS poll task and the bus mutex that serialises transactions.
 *
 * Decoded windows are ingested into the opaque register image by the library
 * sink returned from arctic::liveIngestSink(); a poll cycle is bracketed by
 * arctic::liveIngestBeginCycle()/liveIngestEndCycle(). No register/bit/frame
 * detail ever reaches this shim — it is all behind the library API.
 */
#include "macon_master_iface.h"    // this module's public API (macon_master::)

#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "macon_uart_transport.h"   // tuya::MaconUartTransport
#include "macon_master.h"           // arctic::MaconMaster / MaconClock
#include "macon_link.h"             // arctic::MaconResult / macon_result_name
#include "macon_advanced_params.h"  // arctic::AdvWritePlan
#include "heatpump_controller.h"    // arctic::liveIngestSink / liveIngestBeginCycle / liveIngestEndCycle
#include "event_log.h"              // EVENT_PARAM_CHANGED (diagnostic pause/resume)
#include "raw_write_diag.h"         // diagnostic event payloads, pause decision

static const char *TAG = "macon_master";

namespace macon_master {

// ---------------------------------------------------------------------------
// Tunables (controller-side cadence + timeouts handed to the library master)
// ---------------------------------------------------------------------------
static constexpr int POLL_INTERVAL_MS     = 800;   // gap between poll cycles
static constexpr int RESP_TIMEOUT_MS      = 200;   // per transport read slice
static constexpr int POLL_TXN_DEADLINE_MS = 500;   // whole read of one window
static constexpr int PREFLIGHT_MS         = 2000;  // bus-idle listen window

// ---------------------------------------------------------------------------
// Platform adapters injected into arctic::MaconMaster
// ---------------------------------------------------------------------------

// Monotonic millisecond clock over esp_timer.
class EspClock : public arctic::MaconClock {
public:
    uint32_t now_ms() override {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }
};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static tuya::MaconUartTransport s_transport;   // trivial ctor; hardware set up in init()
static EspClock                 s_clock;
static arctic::MaconMaster     *s_master      = nullptr;
static SemaphoreHandle_t        s_bus_mutex   = nullptr;
static TaskHandle_t             s_task        = nullptr;
static std::atomic<bool>        s_active{false};
static std::atomic<bool>        s_shutdown{false};
static bool                     s_initialized = false;
static std::atomic<bool>        s_blocked{false};
// Diagnostic TX pause deadline (esp_timer us); 0 or past = not paused. RAM only.
// Written only under the bus mutex, and checked under it before every
// transaction, so nothing transmits once pause_tx() has returned.
static std::atomic<int64_t>     s_pause_until_us{0};
static std::atomic<int64_t>     s_pause_started_us{0};
// Set (under the bus mutex) when a pause starts; cleared under the bus mutex by
// the first poll transmitted after the deadline. While set, pause_tx() refuses
// a new pause once the deadline has passed (NotResumed).
static std::atomic<bool>        s_pause_resume_pending{false};

// Diagnostics snapshot, published by the poll task / write paths and read by
// HTTP handlers. Guarded by a spinlock (never held across bus I/O).
static portMUX_TYPE             s_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static BusStats                 s_stats;

// Caller holds the bus mutex (the library stats are only touched under it).
// `window` is the poll window index (0 = @0..49, 1 = @50..57).
static void publish_poll_stats(bool polled_ok, int window)
{
    const arctic::MaconPollStats poll = s_master->poll_stats();
    const int64_t now_ms = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_stats_lock);
    s_stats.poll = poll;
    if (polled_ok) {
        s_stats.has_last_ok = true;
        s_stats.last_ok_uptime_ms = now_ms;
        ++s_stats.window_ok[window];
    }
    taskEXIT_CRITICAL(&s_stats_lock);
}

int window_for_addr(uint16_t addr)
{
    return addr < 50 ? 0 : 1;
}

// Caller holds the bus mutex.
static bool paused_locked()
{
    return esp_timer_get_time() < s_pause_until_us.load();
}

static void note_write(bool ok)
{
    taskENTER_CRITICAL(&s_stats_lock);
    if (ok) {
        ++s_stats.writes_ok;
    } else {
        ++s_stats.writes_failed;
    }
    taskEXIT_CRITICAL(&s_stats_lock);
}

BusStats get_bus_stats()
{
    taskENTER_CRITICAL(&s_stats_lock);
    const BusStats copy = s_stats;
    taskEXIT_CRITICAL(&s_stats_lock);
    return copy;
}

bool is_blocked_by_other_master()
{
    return s_blocked.load();
}

// ---------------------------------------------------------------------------
// Poll task — serialises each window read through the bus mutex so the
// half-duplex UART is only ever driven by one transaction at a time. The mutex
// is held per transaction, not per cycle, so a UI/REST setpoint write waits at
// most one in-flight transaction.
// ---------------------------------------------------------------------------
static void poll_task(void *)
{
    ESP_LOGI(TAG, "Active-master poll task started");
    bool paused = false;
    for (;;) {
        // Diagnostic pause: the deadline is checked under the bus mutex before
        // each transaction, and the resume (the first poll transmitted after
        // the deadline) is recorded under the same mutex, so pause_tx() sees
        // a consistent state. No timer or handler state is involved.
        bool skipped = false;
        bool resumed = false;
        uint32_t resumed_secs = 0;
        if (s_bus_mutex && s_master) {
            // Each poll cycle is bracketed by the controller's image-lock so the
            // library sink can ingest decoded windows internally; the bus mutex
            // is released between polls so a UI/REST write waits at most one
            // in-flight transaction.
            uint8_t ok_mask = 0;   // bit0 holding (@50..57), bit1 telemetry (@0..49)
            for (int w = 1; w >= 0; --w) {   // @50..57 first, then @0..49 (as before)
                xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
                if (paused_locked()) {
                    xSemaphoreGive(s_bus_mutex);
                    skipped = true;
                    break;
                }
                arctic::liveIngestBeginCycle();
                const bool ok = (w == 1) ? s_master->poll_holding() : s_master->poll_telemetry();
                publish_poll_stats(ok, w);
                arctic::liveIngestEndCycle();
                if (ok) ok_mask |= (w == 1) ? 1 : 2;
                if (s_pause_resume_pending.load()) {
                    // First transaction since the pause deadline: TX resumed.
                    s_pause_resume_pending.store(false);
                    resumed = true;
                    const int64_t secs_us = s_pause_until_us.load() - s_pause_started_us.load();
                    resumed_secs = (uint32_t)((secs_us + 500000) / 1000000);
                }
                xSemaphoreGive(s_bus_mutex);
            }
            // One fault-capture frame per image refresh (#429). Never waits. A
            // cycle cut short by a diagnostic pause is not a refresh: no frame
            // (the capture records the missing seconds as a gap).
            if (!skipped) arctic::liveIngestCycleComplete(ok_mask);
        }
        if (resumed) {
            paused = false;
            ESP_LOGW(TAG, "Bus TX resumed after %u s (diagnostic pause)", (unsigned)resumed_secs);
            event_log_record(EVENT_PARAM_CHANGED, raw_write_diag::resume_payload(resumed_secs));
        }
        if (skipped) {
            if (!paused) {
                paused = true;
                ESP_LOGW(TAG, "Bus TX paused (diagnostic)");
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
esp_err_t init()
{
    if (s_initialized) return ESP_OK;

    const esp_err_t err = s_transport.init();
    if (err != ESP_OK) return err;

    if (s_bus_mutex == nullptr) {
        s_bus_mutex = xSemaphoreCreateMutex();
        if (s_bus_mutex == nullptr) {
            ESP_LOGE(TAG, "failed to create bus mutex");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_master == nullptr) {
        s_master = new arctic::MaconMaster(s_transport, s_clock,
                                           arctic::liveIngestSink(),
                                           RESP_TIMEOUT_MS, POLL_TXN_DEADLINE_MS);
    }

    s_initialized = true;
    ESP_LOGI(TAG, "macon_master initialised");
    return ESP_OK;
}

esp_err_t start()
{
    if (!s_initialized || s_master == nullptr) {
        ESP_LOGE(TAG, "start() before init()");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_active.load()) return ESP_OK;

    ESP_LOGI(TAG, "Preflight: listening %d ms for other bus masters...", PREFLIGHT_MS);
    if (!s_master->preflight_bus_idle(PREFLIGHT_MS)) {
        ESP_LOGE(TAG,
                 "Bus is NOT idle - the OEM controller appears to still be "
                 "connected. Staying passive; no telemetry or setpoint writes.");
        s_blocked.store(true);
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Preflight passed (bus quiet). Becoming active master.");
    s_blocked.store(false);

    // Mark active before the task starts so setters queued immediately after
    // start() are honoured; clear it again if task creation fails.
    s_active.store(true);
    if (xTaskCreate(poll_task, "macon_master", 4096, nullptr, 5, &s_task) != pdPASS) {
        s_active.store(false);
        s_task = nullptr;
        ESP_LOGE(TAG, "failed to create poll task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool is_active()
{
    return s_active.load();
}

// Take the bus for a control write. Fails (without holding the mutex) once a
// reboot is committed; re-checked after the wait so a write queued behind a
// poll cannot slip in after begin_shutdown().
static bool acquire_for_write(const char *what)
{
    if (!s_active.load() || s_master == nullptr || s_bus_mutex == nullptr) {
        return false;
    }
    if (!s_shutdown.load()) {
        xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
        if (!s_shutdown.load() && !paused_locked()) return true;
        xSemaphoreGive(s_bus_mutex);
    }
    ESP_LOGW(TAG, "%s write rejected: reboot pending or bus TX paused", what);
    return false;
}

PauseResult pause_tx(uint32_t seconds, int64_t *until_out)
{
    if (!s_active.load() || s_bus_mutex == nullptr) return PauseResult::NotActive;
    // Under the bus mutex: any in-flight transaction finishes first, and every
    // later one re-checks the deadline under the same mutex.
    xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    const int64_t current = s_pause_until_us.load();
    const raw_write_diag::PauseDecision d =
        raw_write_diag::pause_decide(now, current, s_pause_resume_pending.load(), seconds);
    PauseResult r = PauseResult::Started;
    if (d == raw_write_diag::PauseDecision::RejectExtend) {
        r = PauseResult::WouldExtend;
        *until_out = current;
    } else if (d == raw_write_diag::PauseDecision::RejectNotResumed) {
        r = PauseResult::NotResumed;
        *until_out = current;
    } else {
        const int64_t until = now + (int64_t)seconds * 1000000;
        if (d == raw_write_diag::PauseDecision::Start) {
            s_pause_started_us.store(now);
            s_pause_resume_pending.store(true);
        } else {
            r = PauseResult::Shortened;
        }
        s_pause_until_us.store(until);
        *until_out = until;
    }
    xSemaphoreGive(s_bus_mutex);
    ESP_LOGW(TAG, "Bus TX pause %u s: %s", (unsigned)seconds,
             r == PauseResult::WouldExtend ? "rejected (would extend)" :
             r == PauseResult::NotResumed ? "rejected (TX not resumed yet)" :
             r == PauseResult::Shortened ? "shortened" : "started");
    return r;
}

bool tx_paused()
{
    return esp_timer_get_time() < s_pause_until_us.load();
}

// Serialise a verified setpoint write through the bus mutex, then log the
// outcome. The library master owns the RX flush before/after the write.
static bool guarded_setpoint(arctic::MaconResult (arctic::MaconMaster::*fn)(int),
                             int celsius, const char *what)
{
    if (!acquire_for_write(what)) return false;
    const arctic::MaconResult r = (s_master->*fn)(celsius);
    xSemaphoreGive(s_bus_mutex);
    note_write(r == arctic::MaconResult::Ok);

    if (r == arctic::MaconResult::Ok) {
        ESP_LOGI(TAG, "%s setpoint -> %d C (ACKed)", what, celsius);
        return true;
    }
    ESP_LOGW(TAG, "%s setpoint write failed: %s", what, arctic::macon_result_name(r));
    return false;
}

bool set_cooling_setpoint(int celsius)
{
    return guarded_setpoint(&arctic::MaconMaster::set_cooling_setpoint, celsius, "cooling");
}

bool set_heating_setpoint(int celsius)
{
    return guarded_setpoint(&arctic::MaconMaster::set_heating_setpoint, celsius, "heating");
}

bool set_hot_water_setpoint(int celsius)
{
    return guarded_setpoint(&arctic::MaconMaster::set_hot_water_setpoint, celsius, "hot-water");
}

bool set_working_mode(arctic::MaconWorkingMode mode)
{
    if (!acquire_for_write("working mode")) return false;
    const arctic::MaconResult r = s_master->set_working_mode(mode);
    xSemaphoreGive(s_bus_mutex);
    note_write(r == arctic::MaconResult::Ok);

    if (r == arctic::MaconResult::Ok) {
        ESP_LOGI(TAG, "working mode -> %s (ACKed)", arctic::working_mode_name(mode));
        return true;
    }
    ESP_LOGW(TAG, "working mode write failed: %s", arctic::macon_result_name(r));
    return false;
}

bool write_advanced(const arctic::AdvWritePlan& plan)
{
    if (!acquire_for_write("advanced param")) return false;
    const arctic::MaconResult r = s_master->write_advanced(plan);
    xSemaphoreGive(s_bus_mutex);
    note_write(r == arctic::MaconResult::Ok);

    if (r == arctic::MaconResult::Ok) {
        ESP_LOGI(TAG, "AP%u -> %u (ACKed)", (unsigned)plan.ap(), (unsigned)plan.raw());
        return true;
    }
    ESP_LOGW(TAG, "AP%u write failed: %s",
             (unsigned)plan.ap(), arctic::macon_result_name(r));
    return false;
}

arctic::MaconResult write_register(uint16_t addr, uint8_t value, uint32_t *window_ok_at_write)
{
    if (!acquire_for_write("register")) return arctic::MaconResult::WriteFailed;
    const arctic::MaconResult r = s_master->write_register(addr, value);
    // Still under the bus mutex: any later success of this window is a poll
    // that started after the write.
    taskENTER_CRITICAL(&s_stats_lock);
    *window_ok_at_write = s_stats.window_ok[window_for_addr(addr)];
    taskEXIT_CRITICAL(&s_stats_lock);
    xSemaphoreGive(s_bus_mutex);
    note_write(r == arctic::MaconResult::Ok);

    if (r == arctic::MaconResult::Ok) {
        ESP_LOGW(TAG, "@%u -> %u (ACKed, diagnostic write)", (unsigned)addr, (unsigned)value);
    } else {
        ESP_LOGW(TAG, "@%u write failed: %s", (unsigned)addr, arctic::macon_result_name(r));
    }
    return r;
}

void begin_shutdown()
{
    if (!s_shutdown.exchange(true)) {
        ESP_LOGW(TAG, "Reboot committed - rejecting further bus writes");
    }
}

void quiesce_for_restart(int timeout_ms)
{
    begin_shutdown();
    const int64_t t0 = esp_timer_get_time();
    // Deliberately never given back: the poll task and any late writer block
    // here until the reset. On timeout (a wedged transaction) we still release
    // the transceiver; a truncated frame fails the protocol checksum.
    if (s_bus_mutex != nullptr &&
        xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        ESP_LOGW(TAG, "Bus still busy after %d ms - releasing anyway", timeout_ms);
    }
    s_transport.release_bus();
    ESP_LOGW(TAG, "Bus quiesced for restart in %d ms (DE low)",
             (int)((esp_timer_get_time() - t0) / 1000));
}

void drive_de_low_early()
{
    tuya::MaconUartTransport::drive_de_low();
}

}  // namespace macon_master
