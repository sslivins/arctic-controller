/*
 * Active Tuya master runtime for the Arctic/Macon heat pump.
 *
 * In this mode the Tab5 is the SOLE bus master: it periodically polls the two
 * telemetry register windows over fc=0x03 reads (feeding the decoded values
 * into the same HeatPumpState the passive listener populates) and issues
 * fc=0x06 verified writes on demand via the shared-library MaconLink layer.
 *
 * SAFETY: two masters on one RS485 bus collide, so active mode is only safe
 * when the OEM controller is physically disconnected. start() enforces this by
 * refusing to activate if it observes any valid bus traffic during a preflight
 * listen window; on a quiet bus it becomes master, otherwise it stays inactive
 * (no bus TX) and reports the condition.
 *
 * All bus access (polls and writes) is serialised through a single
 * mutex so the half-duplex UART is only ever driven by one transaction at a
 * time. The mutex is held per transaction, not per poll cycle, so a UI/REST
 * setpoint write waits at most one in-flight transaction.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "macon_state.h"   // arctic::MaconWorkingMode
#include "macon_master.h"  // arctic::MaconPollStats

namespace macon_master {

// Configure the RS485 transport and MaconLink. Does NOT start polling and does
// NOT transmit. Idempotent. Returns ESP_OK on success.
esp_err_t init();

// Run the bus-idle preflight and, only if the bus is quiet, start the polling
// task and mark the master ACTIVE. Returns ESP_OK when activated; returns
// ESP_ERR_INVALID_STATE (and leaves the master inactive, never transmitting)
// if init() has not run or the bus is not idle (OEM controller still present).
esp_err_t start();

// True once start() has confirmed an idle bus and begun active mastering.
bool is_active();

// True when start() ran its preflight and refused to transmit because another
// master (the OEM controller) was driving the bus.
bool is_blocked_by_other_master();

// Per-boot active-master link health, for device diagnostics. Counters are RAM
// only and reset on reboot. last_ok_uptime_ms is the esp_timer uptime of the
// most recent successful poll (valid only when has_last_ok).
struct BusStats {
    arctic::MaconPollStats poll;
    uint32_t writes_ok = 0;
    uint32_t writes_failed = 0;
    bool     has_last_ok = false;
    int64_t  last_ok_uptime_ms = 0;
    // Successful decodes per poll window (0 = @0..49, 1 = @50..57).
    uint32_t window_ok[2] = {0, 0};
};

// Lock-free-for-callers snapshot (copied from the poll task after each poll),
// so an HTTP handler never waits behind an in-flight bus transaction.
BusStats get_bus_stats();

// Setpoint commands. Return false (no-op) unless the master is active. The
// legacy arctic::setCoolingSetpoint / setHeatingSetpoint / setHotWaterSetpoint
// route here when active so the existing UI/REST callers work unchanged.
bool set_cooling_setpoint(int celsius);
bool set_heating_setpoint(int celsius);
bool set_hot_water_setpoint(int celsius);

// Selected working-mode command (library-owned wire encoding). Returns false
// (no-op) unless the master is active.
bool set_working_mode(arctic::MaconWorkingMode mode);

// Execute a validated advanced-parameter (AP) write plan. Returns false
// (no-op) unless the master is active; true only when ACKed.
bool write_advanced(const arctic::AdvWritePlan& plan);

// Diagnostic single-register write (PUT /api/heatpump/raw-write): one verified
// fc06 byte to wire address @addr through the bus mutex. Returns the bus
// outcome; WriteFailed when the master is not active or a reboot is pending.
// The caller enforces the allowlist.
// *window_ok_at_write receives the success count of the poll window holding
// @addr, captured under the bus mutex right after the write (see
// window_for_addr / BusStats::window_ok).
arctic::MaconResult write_register(uint16_t addr, uint8_t value, uint32_t* window_ok_at_write);

// Poll window index (BusStats::window_ok) that holds wire address @addr.
int window_for_addr(uint16_t addr);

// Diagnostic bus pause (PUT /api/heatpump/diag/pause-polling): stop ALL master
// TX (polls and writes) for `seconds` from now. The deadline is RAM-only and is
// checked by the poll task itself, which resumes on its own when it passes (and
// logs the resume). Installed under the bus mutex, which every transaction
// re-checks it under. A call while paused may shorten the pause but never
// extend it (WouldExtend). *until_out = the deadline (esp_timer us).
// NotResumed: the previous pause's deadline passed but no poll has been
// transmitted since, so a new pause is refused (the bus is still silent).
enum class PauseResult { Started, Shortened, WouldExtend, NotResumed, NotActive };
PauseResult pause_tx(uint32_t seconds, int64_t* until_out);

// True while a pause deadline is in the future.
bool tx_paused();

// Reject every subsequent setpoint/mode/register write (they return false).
// Called as soon as a reboot is committed (e.g. a successful OTA) so a
// last-second UI/REST/HA command cannot race the reset. Polling continues
// and is_active() is unchanged. Irreversible; idempotent.
void begin_shutdown();

// Final bus hand-off before a reset: begin_shutdown(), wait up to timeout_ms
// for any in-flight transaction, keep the bus mutex so nothing else starts,
// then release the transceiver (TX drained, DE driven low). Safe in any bus
// mode, including before init(). Never returns the bus.
void quiesce_for_restart(int timeout_ms);

// Drive the RS485 DE pin low immediately. Call first thing in app_main().
void drive_de_low_early();

}  // namespace macon_master
