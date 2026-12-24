/*
 * Fault capture: device glue around fc::Store (fault_capture_store.h).
 *
 * - The bus poll task (or the demo task) pushes one register frame per image
 *   refresh into a PSRAM ring: push_frame() never waits and never touches
 *   flash.
 * - The fault edge detector (detectAndLogStateEvents, the same one that logs
 *   EVENT_ERROR_APPEARED) calls trip(): lock-free, then a task notify.
 * - The telemetry_history task is the only writer: it calls service() and
 *   serve_requests(), so every flash operation runs on its internal stack.
 * - API readers: status()/list()/header() copy a PSRAM snapshot that the
 *   writer publishes (at most every 250 ms while busy, 1 s otherwise, and
 *   right after scan/gate changes); they never wait on the store lock.
 *   Downloads run on the slow_req worker (PSRAM stack), which may not touch
 *   flash, so each verified chunk read is handed to the writer task with a
 *   bounded wait; a timed-out request is abandoned and the writer frees the
 *   slot when it finishes.
 *
 * Frames come from the MASTER poll loop only. In LISTEN (sniffer) mode the
 * controller never assembles a complete image, so nothing is captured
 * (unsupported by design).
 *
 * Available only on the current partition table (history 0x6F0000); on the
 * legacy table the module reports available:false, reason "partition_table".
 */
#pragma once

#include "fault_capture_store.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stddef.h>
#include <stdint.h>

namespace fault_capture {

// Call after history_storage_init(). Allocates the ring and tables in PSRAM.
void init();
// The task that runs service(); trips and download requests notify it.
void set_writer_task(TaskHandle_t task);

// Producer side (bus poll task / demo task).
void push_frame(uint8_t mask, bool connected, uint16_t base, uint16_t count, const uint16_t* regs);
// Fault edge (site = MaconFaultSiteId). Lock-free.
void trip(uint16_t site);

// Writer task. Returns the delay (ms) before the next call is useful.
uint32_t service();
// Writer task: run queued download reads. Cheap when idle.
void serve_requests();
// Writer task, planned restart: close the open file and drain (bounded).
void shutdown();

struct Status {
    bool available;               // capability: current table, memory allocated
    bool ready;                   // the region scan finished
    bool recording;               // the OTA gate is open: new trips are written
    const char* reason;           // why not recording; nullptr when recording
    const char* gate;             // ota gate state name
    fc::Usage usage;
    fc::Counters counters;
    uint32_t producer_drops;
    uint32_t ring_capacity;
    uint32_t next_id;
    bool open;
    uint32_t pre_s;
    uint32_t post_s;
    uint32_t frame_ms;
    uint32_t keyframe_s;
    uint32_t writer_stack_free;   // bytes, last sample
};
Status status();

// Fills up to `max` summaries (oldest first) from the snapshot, plus the
// status of the same snapshot when `st` is set. Returns the count.
size_t list(fc::FileSummary* out, size_t max, Status* st = nullptr);
// One file's summary from the snapshot.
bool header(uint32_t id, fc::FileSummary* out);

// Downloads. One at a time (the slow_req worker is a single task).
struct Download;
enum class BeginResult { Ok, NotFound, Busy, Unavailable };
// The caller's stop predicate: true when the download must give its thread
// back now (a request is queued for the worker past its share, or the
// worker is shutting down). Every wait on the writer task checks it before
// each slice of fc::kWaitSliceMs, so a stop is noticed within one slice.
using StopFn = bool (*)(void* ctx);
// Returns nullptr and the reason when the download can't start: NotFound,
// or Busy (another download holds the slot, the writer did not answer in
// time, or `stop` fired: retry later). The buffers live in PSRAM.
Download* dl_begin(uint32_t id, BeginResult* why, StopFn stop = nullptr, void* stop_ctx = nullptr);
// Next verified chunk; `data`/`len`/`flags` point into the download's buffer.
// Blocks until the writer task has read it (bounded).
// The writer's firmware version from the file's descriptor (JSON-safe).
bool dl_fw(Download* d, char* out, size_t n);
// ReadError when the writer did not answer in time (dl_abandoned() then
// says so) or the flash read failed.
fc::Store::Step dl_next(Download* d, const uint8_t** data, uint16_t* len, uint8_t* flags);
bool dl_abandoned(const Download* d);
void dl_end(Download* d);

// Code label for a capture (as the OEM display shows it), the pseudo-code
// name (lockout_set, lockout_cleared, freeze_protection) or "unknown".
const char* code_name(uint16_t site);
// The same for a code bucket (fc::kCode*, MaconFaultId).
const char* code_name_for_idx(uint8_t idx);
// Per-code counters (kCodeBuckets entries) and the codes whose current
// episode has no stored file (RAM only), from the published snapshot.
size_t code_stats(fc::CodeStats* stats, fc::Unstored* uns, size_t max_uns);

#ifdef CONFIG_TEST_ENDPOINTS
// Test knobs (testfw): override the windows/rates for device tests.
bool test_set_config(const fc::Config& cfg);
fc::Config test_get_config();
fc::Config test_default_config();
// Ends the current episode (see fc::Store::request_settle): returns the
// settle generation (0 = capture unavailable). test_settle_acked() is true
// once the writer has handled every trip queued before the request, cut and
// closed any open capture, cleared the rate limit and latch, and published
// the resulting snapshot.
uint32_t test_settle_request();
bool test_settle_acked(uint32_t gen);
#endif

}  // namespace fault_capture
