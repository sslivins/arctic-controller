#include "fault_capture.h"
#include "fault_capture_handshake.h"

#include "event_log.h"
#include "history_storage.h"
#include "macon_faults.h"
#include "ota_gate.h"
#include "sdkconfig.h"
#include "time_manager.h"

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <new>

#ifndef CONFIG_ARCTIC_FAULT_CAPTURE_PRE_S
#define CONFIG_ARCTIC_FAULT_CAPTURE_PRE_S 300
#endif
#ifndef CONFIG_ARCTIC_FAULT_CAPTURE_POST_S
#define CONFIG_ARCTIC_FAULT_CAPTURE_POST_S 300
#endif
#ifndef CONFIG_ARCTIC_FAULT_CAPTURE_MIN_FRAME_MS
#define CONFIG_ARCTIC_FAULT_CAPTURE_MIN_FRAME_MS 1000
#endif
#ifndef CONFIG_ARCTIC_FAULT_CAPTURE_KEYFRAME_S
#define CONFIG_ARCTIC_FAULT_CAPTURE_KEYFRAME_S 60
#endif

namespace fault_capture {

static const char* TAG = "fault_capture";

namespace {

constexpr uint32_t kRingSlots = 512;               // ~8.5 min at one frame/s
constexpr uint32_t kScanAfterMs = 30000;           // scan at clock sync or 30 s
constexpr uint32_t kGateRetryMs = 60000;
constexpr uint32_t kDownloadWaitMs = 10000;
constexpr const char* kNvsNs = "fc";
constexpr const char* kNvsNextId = "next_id";

uint64_t now_ms() { return (uint64_t)(esp_timer_get_time() / 1000); }

void* psram_alloc(size_t n) {
    return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

class FlashImpl : public fc::Flash {
public:
    void bind(const esp_partition_t* p, uint32_t base) {
        part_ = p;
        base_ = base;
    }
    bool read(uint32_t off, void* dst, size_t n) override {
        return part_ && esp_partition_read(part_, base_ + off, dst, n) == ESP_OK;
    }
    bool write(uint32_t off, const void* src, size_t n) override {
        // After history_storage_begin_reboot() no history writer may start a
        // flash operation (system_restart.cpp).
        if (!part_ || history_storage_reboot_pending()) return false;
        return esp_partition_write(part_, base_ + off, src, n) == ESP_OK;
    }
    bool erase_sector(uint32_t sector) override {
        if (!part_ || history_storage_reboot_pending()) return false;
        return esp_partition_erase_range(part_, base_ + sector * fc::kSectorSize, fc::kSectorSize) ==
               ESP_OK;
    }

private:
    const esp_partition_t* part_ = nullptr;
    uint32_t base_ = 0;
};

// trip() callers (bus poll task, demo task, HTTP demo path). A mutex, not a
// spinlock: the callers run at different priorities on either core.
SemaphoreHandle_t g_trip_lock = nullptr;

class EnvImpl : public fc::Env {
public:
    void producer_lock() override {
        if (g_trip_lock) xSemaphoreTake(g_trip_lock, portMAX_DELAY);
    }
    void producer_unlock() override {
        if (g_trip_lock) xSemaphoreGive(g_trip_lock);
    }
    uint32_t unix_now() override {
        if (!time_mgr_is_synced()) return 0;
        const time_t t = time(nullptr);
        return t > 0 ? (uint32_t)t : 0;
    }
    uint32_t load_next_id() override {
        nvs_handle_t h;
        uint32_t v = 0;
        if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u32(h, kNvsNextId, &v);
            nvs_close(h);
        }
        return v;
    }
    bool store_next_id(uint32_t next) override {
        nvs_handle_t h;
        if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return false;
        esp_err_t err = nvs_set_u32(h, kNvsNextId, next);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
        return err == ESP_OK;
    }
    uint8_t code_idx(uint16_t site) override {
        const uint8_t p = fc::pseudo_code_idx(site);
        if (p != 0xFF) return p;
        const arctic::MaconFaultBit* b = arctic::macon_fault_bit_for_site(site);
        if (!b || b->id >= arctic::MaconFaultId::Count) return fc::kCodeUnknown;
        return (uint8_t)b->id;
    }
    // The store never reports a pseudo-code here; the check keeps an
    // unverified condition out of the user's event log regardless.
    void on_suppressed(uint16_t site) override {
        if (fc::pseudo_code_idx(site) != 0xFF) return;
        event_log_record(EVENT_FAULT_CAPTURE_SUPPRESSED, site);
    }
    const char* fw_version() override {
        const esp_app_desc_t* d = esp_app_get_description();
        return d ? d->version : "";
    }
};

static_assert((uint16_t)arctic::MaconFaultId::Count <= fc::kCodeUnknown,
              "fault id buckets: one per MaconFaultId, then Unknown and the pseudo-codes");

}  // namespace

struct Download {
    fc::Store::Walk walk;
    uint8_t buf[fc::kSectorSize];
    uint16_t len;
    uint8_t flags;
    fc::Store::Step result;
    uint8_t op;                // kOpBegin / kOpNext / kOpDesc
    uint32_t id;
    bool begin_ok;
    bool desc_ok;
    bool abandoned;            // the last request timed out: the writer releases the slot
    fault_capture::StopFn stop;   // the caller's stop predicate (may be null)
    void* stop_ctx;
    fc::Descriptor desc;
    fc::FileSummary sum;       // kOpDesc scratch (PSRAM, not the writer's 4 KiB stack)
};

// The list/info snapshot: published by the writer, read under a short lock.
struct Snapshot {
    Status st;
    size_t n;
    fc::FileSummary files[fc::kMaxFiles];
    fc::CodeStats stats[fc::kCodeBuckets];
    size_t nuns;
    fc::Unstored uns[fc::kCodeBuckets];
};

namespace {
enum : uint8_t { kOpBegin = 0, kOpNext = 1, kOpDesc = 2 };
constexpr uint32_t kPublishBusyMs = 250;   // snapshot refresh while work is queued
constexpr uint32_t kRescanMs = 60000;      // retry an incomplete scan (read-only meanwhile)
constexpr int kMaxRescans = 3;
constexpr size_t kMaxAllocs = 24;
}  // namespace

// ---------------------------------------------------------------------------
// State. Large objects are placement-constructed in PSRAM at init.
// ---------------------------------------------------------------------------
static fc::Store* s_store = nullptr;
static fc::FrameRing* s_ring = nullptr;     // set only once init succeeded: no producer before
static FlashImpl s_flash;
static EnvImpl s_env;
static SemaphoreHandle_t s_lock = nullptr;  // writer task vs test knobs
static SemaphoreHandle_t s_dl_done = nullptr;
static SemaphoreHandle_t s_snap_lock = nullptr;
static TaskHandle_t s_writer = nullptr;
static const char* s_reason = "not_initialized";
static fc::GateState s_gate = fc::GateState::Unknown;
static uint64_t s_gate_next = 0;
static uint64_t s_rescan_at = 0;
static int s_rescans = 0;
static uint8_t* s_otadata = nullptr;
static Download* s_dl = nullptr;
static Snapshot* s_snap[2] = {nullptr, nullptr};
static Snapshot* s_front = nullptr;         // under s_snap_lock
static uint64_t s_snap_at = 0;
static uint32_t s_snap_acked = 0;           // test settle generation in the published snapshot
static uint32_t s_stack_free = 0;
static std::atomic_bool s_dl_busy{false};
// Download request handshake between the slow_req worker and the writer
// (generation-tagged; see fault_capture_handshake.h).
static fc::RequestSlot s_req;
static void* s_allocs[kMaxAllocs];
static size_t s_nallocs = 0;

static void* tracked_alloc(size_t n) {
    if (s_nallocs >= kMaxAllocs) return nullptr;
    void* p = psram_alloc(n);
    if (p) s_allocs[s_nallocs++] = p;
    return p;
}

static void free_tracked() {
    for (size_t i = 0; i < s_nallocs; ++i) heap_caps_free(s_allocs[i]);
    s_nallocs = 0;
}

static fc::Config default_config() {
    fc::Config c;
    c.pre_s = CONFIG_ARCTIC_FAULT_CAPTURE_PRE_S;
    c.post_s = CONFIG_ARCTIC_FAULT_CAPTURE_POST_S;
    c.min_frame_ms = CONFIG_ARCTIC_FAULT_CAPTURE_MIN_FRAME_MS;
    c.keyframe_s = CONFIG_ARCTIC_FAULT_CAPTURE_KEYFRAME_S;
    return c;
}

static void fail_init(const char* reason) {
    s_reason = reason;
    free_tracked();
    if (s_lock) vSemaphoreDelete(s_lock);
    if (s_dl_done) vSemaphoreDelete(s_dl_done);
    if (s_snap_lock) vSemaphoreDelete(s_snap_lock);
    s_lock = s_dl_done = s_snap_lock = nullptr;
    s_otadata = nullptr;
    s_dl = nullptr;
    s_snap[0] = s_snap[1] = s_front = nullptr;
    ESP_LOGE(TAG, "Fault capture unavailable: out of memory");
}

void init() {
    if (s_store) return;
    if (history_storage_init() != ESP_OK) {
        s_reason = "history_unavailable";
        return;
    }
    if (history_storage_geometry() != HISTORY_GEOMETRY_CURRENT) {
        s_reason = "partition_table";
        ESP_LOGW(TAG, "Fault capture unavailable: history partition is the legacy layout");
        return;
    }
    const void* part = nullptr;
    size_t off = 0, size = 0;
    if (!history_storage_capture_region(&part, &off, &size) || !part) {
        s_reason = "partition_table";
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    s_dl_done = xSemaphoreCreateBinary();
    s_snap_lock = xSemaphoreCreateMutex();
    g_trip_lock = xSemaphoreCreateMutex();
    void* sm = tracked_alloc(sizeof(fc::Store));
    void* rm = tracked_alloc(sizeof(fc::FrameRing));
    auto* slots = static_cast<fc::RingSlot*>(tracked_alloc(sizeof(fc::RingSlot) * kRingSlots));
    s_otadata = static_cast<uint8_t*>(tracked_alloc(2 * 4096));
    void* dm = tracked_alloc(sizeof(Download));
    s_snap[0] = static_cast<Snapshot*>(tracked_alloc(sizeof(Snapshot)));
    s_snap[1] = static_cast<Snapshot*>(tracked_alloc(sizeof(Snapshot)));
    if (!s_lock || !s_dl_done || !s_snap_lock || !g_trip_lock || !sm || !rm || !slots || !s_otadata || !dm || !s_snap[0] ||
        !s_snap[1]) {
        fail_init("no_memory");
        return;
    }
    fc::FrameRing* ring = new (rm) fc::FrameRing();
    ring->init(slots, kRingSlots);
    s_dl = new (dm) Download();
    fc::Store* st = new (sm) fc::Store();
    s_flash.bind(static_cast<const esp_partition_t*>(part), (uint32_t)off);
    uint32_t boot_id = esp_random();
    if (!boot_id) boot_id = 1;
    if (!st->init(&s_flash, &s_env, ring, default_config(), (uint32_t)(size / fc::kSectorSize), boot_id,
                  tracked_alloc)) {
        st->~Store();
        fail_init("no_memory");
        return;
    }
    size_t bytes = sizeof(fc::Store) + sizeof(fc::FrameRing) + sizeof(fc::RingSlot) * kRingSlots + 2 * 4096 +
                   sizeof(Download) + 2 * sizeof(Snapshot);
    s_reason = nullptr;
    Status& s0 = s_snap[0]->st;
    s0.available = true;
    s0.ready = false;
    s0.recording = false;
    s0.reason = "scanning";
    s0.gate = fc::ota_gate_name(s_gate);
    s0.usage.region_bytes = (uint32_t)size;
    s0.ring_capacity = kRingSlots;
    s_front = s_snap[0];
    s_store = st;
    s_ring = ring;   // last: the producer starts pushing from here on
    ESP_LOGI(TAG, "Fault capture ready: %u KiB region, ring %u frames, %u KiB PSRAM in %u blocks + store tables",
             (unsigned)(size / 1024), (unsigned)kRingSlots, (unsigned)(bytes / 1024), (unsigned)s_nallocs);
}

void set_writer_task(TaskHandle_t task) { s_writer = task; }

void push_frame(uint8_t mask, bool connected, uint16_t base, uint16_t count, const uint16_t* regs) {
    fc::FrameRing* r = s_ring;
    if (!r) return;
    r->push(now_ms(), mask, connected, base, count, regs);
}

void trip(uint16_t site) {
    if (!s_store || !s_ring) return;
    s_store->trip(site, now_ms(), s_env.unix_now());
    TaskHandle_t w = s_writer;
    if (w) xTaskNotifyGive(w);
}

// Reads otadata into PSRAM and evaluates the gate. Writer task only.
static fc::GateState evaluate_gate() {
    fc::GateInput in{};
    const esp_partition_t* od =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
    const esp_partition_t* run = esp_ota_get_running_partition();
    in.read_ok = od && od->size >= 2 * 4096 && run &&
                 esp_partition_read(od, 0, s_otadata, 2 * 4096) == ESP_OK;
    if (in.read_ok) {
        in.all_erased = fc::record_erased(s_otadata, 2 * 4096);
        memcpy(&in.entry[0], s_otadata, sizeof(in.entry[0]));
        memcpy(&in.entry[1], s_otadata + 4096, sizeof(in.entry[1]));
        if (run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) in.running_slot = 0;
        else if (run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) in.running_slot = 1;
        else in.running_slot = -1;
    }
    return fc::ota_gate_evaluate(in);
}

// Writer task, under s_lock: copy the store's state into the back buffer,
// then swap it in under the snapshot lock (a pointer swap).
static void publish(uint64_t now) {
    Snapshot* back = s_front == s_snap[0] ? s_snap[1] : s_snap[0];
    Status& s = back->st;
    s = Status{};
    s.available = true;
    s.ready = s_store->scanned();
    s.recording = s_store->gate_open();
    if (!s.ready) s.reason = "scanning";
    else if (!s_store->scan_complete()) s.reason = "scan_incomplete";
    else if (!s.recording) s.reason = "ota_gate";
    else s.reason = nullptr;
    s.gate = fc::ota_gate_name(s_gate);
    s.ring_capacity = s_ring->capacity();
    s.producer_drops = s_ring->producer_drops();
    s.usage = s_store->usage();
    s.counters = s_store->counters();
    s.next_id = s_store->next_id();
    s.open = s_store->open_active();
    const fc::Config& c = s_store->config();
    s.pre_s = c.pre_s;
    s.post_s = c.post_s;
    s.frame_ms = c.min_frame_ms;
    s.keyframe_s = c.keyframe_s;
    s.writer_stack_free = s_stack_free;
    back->n = s.ready ? s_store->list(back->files, fc::kMaxFiles) : 0;
    s_store->code_stats(back->stats);
    back->nuns = s_store->unstored(back->uns, fc::kCodeBuckets);
    s_snap_acked = s_store->settle_done();
    xSemaphoreTake(s_snap_lock, portMAX_DELAY);
    s_front = back;
    xSemaphoreGive(s_snap_lock);
    s_snap_at = now ? now : 1;
}

uint32_t service() {
    if (!s_store) return 60000;
    const uint64_t now = now_ms();
    uint32_t delay = 1000;
    bool changed = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool rescan = s_store->scanned() && !s_store->scan_complete() && s_rescans < kMaxRescans &&
                        now >= s_rescan_at;
    if ((!s_store->scanned() && (time_mgr_is_synced() || now >= kScanAfterMs)) || rescan) {
        const int64_t t0 = esp_timer_get_time();
        if (rescan) s_rescans++;
        s_store->scan(now);
        const fc::Usage u = s_store->usage();
        ESP_LOGI(TAG, "Scan: %u captures, %u KiB used, next id %u (%lld ms)", (unsigned)u.files,
                 (unsigned)(u.used_bytes / 1024), (unsigned)s_store->next_id(),
                 (long long)((esp_timer_get_time() - t0) / 1000));
        if (!s_store->scan_complete()) {
            s_rescan_at = now + kRescanMs;
            ESP_LOGE(TAG, "Scan incomplete (%u read errors): captures are read-only this boot",
                     (unsigned)s_store->counters().read_errors);
        }
        changed = true;
    }
    if (s_store->scanned() && s_store->scan_complete() && !s_store->gate_open() &&
        (s_gate == fc::GateState::Unknown || (fc::ota_gate_retry(s_gate) && now >= s_gate_next))) {
        s_gate = evaluate_gate();
        s_gate_next = now + kGateRetryMs;
        if (fc::ota_gate_open(s_gate)) {
            s_store->open_gate(now);
            ESP_LOGI(TAG, "Capture gate open (%s)", fc::ota_gate_name(s_gate));
        } else {
            ESP_LOGW(TAG, "Capture gate closed (%s)", fc::ota_gate_name(s_gate));
        }
        changed = true;
    }
    delay = s_store->service(now);
    // The capture shares the telemetry writer's 4 KiB internal stack: report
    // its low-water mark each time it drops by 256 B (a handful of lines per boot).
    static uint32_t s_stack_logged = UINT32_MAX;
    const uint32_t free_now = (uint32_t)uxTaskGetStackHighWaterMark(nullptr);
    s_stack_free = free_now;
    if (free_now + 256 <= s_stack_logged) {
        s_stack_logged = free_now;
        ESP_LOGI(TAG, "Writer stack low-water: %u bytes free", (unsigned)free_now);
    }
    if (s_store->settle_done() != s_snap_acked) changed = true;   // test settle ack: publish now
    if (changed || now - s_snap_at >= (delay < 1000 ? kPublishBusyMs : 1000)) publish(now);
    xSemaphoreGive(s_lock);
    return delay;
}

void serve_requests() {
    if (!s_store) return;
    uint32_t gen = 0;
    const fc::RequestSlot::State st = s_req.poll(&gen);
    if (st == fc::RequestSlot::kPending) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        switch (s_dl->op) {
            case kOpBegin:
                s_dl->begin_ok = s_store->dl_begin(s_dl->id, &s_dl->walk);
                break;
            case kOpDesc: {
                s_dl->desc_ok = s_store->summary(s_dl->id, &s_dl->sum, &s_dl->desc);
                break;
            }
            default:
                s_dl->result = s_store->dl_next(&s_dl->walk, s_dl->buf, &s_dl->len, &s_dl->flags);
                break;
        }
        xSemaphoreGive(s_lock);
        if (s_req.complete(gen) == fc::RequestSlot::Outcome::Done) {
            xSemaphoreGive(s_dl_done);   // a wake-up only; the requester checks `gen`
            return;
        }
    } else if (st != fc::RequestSlot::kAbandoned) {
        return;
    }
    // The requester gave up waiting and will not touch the slot again: free
    // it here, after the last write into it.
    s_req.release(gen);
    s_dl_busy.store(false, std::memory_order_release);
}

void shutdown() {
    if (!s_store) return;
    serve_requests();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    // A commit is three operations plus at most one queued chunk per open
    // sector; 64 bounds the wait to well under the restart budget.
    s_store->shutdown(now_ms(), 64);
    xSemaphoreGive(s_lock);
}

static Status unavailable_status() {
    Status s{};
    s.available = false;
    s.reason = s_reason ? s_reason : "unknown";
    s.gate = fc::ota_gate_name(s_gate);
    return s;
}

Status status() {
    if (!s_store) return unavailable_status();
    xSemaphoreTake(s_snap_lock, portMAX_DELAY);
    const Status s = s_front->st;
    xSemaphoreGive(s_snap_lock);
    return s;
}

size_t list(fc::FileSummary* out, size_t max, Status* st) {
    if (!s_store) {
        if (st) *st = unavailable_status();
        return 0;
    }
    xSemaphoreTake(s_snap_lock, portMAX_DELAY);
    const size_t n = s_front->n < max ? s_front->n : max;
    memcpy(out, s_front->files, n * sizeof(fc::FileSummary));
    if (st) *st = s_front->st;
    xSemaphoreGive(s_snap_lock);
    return n;
}

bool header(uint32_t id, fc::FileSummary* out) {
    if (!s_store) return false;
    bool found = false;
    xSemaphoreTake(s_snap_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_front->n; ++i) {
        if (s_front->files[i].id == id) {
            *out = s_front->files[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_snap_lock);
    return found;
}

// Hands the request in d->op to the writer task and waits (bounded, in
// slices, giving up at once when the caller's stop predicate fires). On a
// timeout or stop the request is abandoned: the writer frees the slot when
// it gets to it, and the caller must stop using `d` (dl_end only).
static bool proxy(Download* d, uint8_t op) {
    if (!d || !s_writer || d->abandoned) return false;
    d->op = op;
    const uint32_t gen = s_req.submit();
    xTaskNotifyGive(s_writer);
    // A late wake-up from an earlier request may still be pending; the wait
    // re-checks the slot for this request's generation after every wake-up.
    const bool done = fc::await_request(
        s_req, gen, kDownloadWaitMs, fc::kWaitSliceMs,
        [](uint32_t ms) { xSemaphoreTake(s_dl_done, pdMS_TO_TICKS(ms ? ms : 1)); },
        [] { return (uint32_t)(esp_timer_get_time() / 1000); },
        [d] { return d->stop && d->stop(d->stop_ctx); });
    if (!done) {
        d->abandoned = true;
        return false;
    }
    s_req.finish(gen);
    return true;
}

Download* dl_begin(uint32_t id, BeginResult* why, StopFn stop, void* stop_ctx) {
    *why = BeginResult::NotFound;
    if (!s_store) {
        *why = BeginResult::Unavailable;
        return nullptr;
    }
    bool expect = false;
    if (!s_dl_busy.compare_exchange_strong(expect, true)) {
        *why = BeginResult::Busy;
        return nullptr;
    }
    s_dl->id = id;
    s_dl->abandoned = false;
    s_dl->begin_ok = false;
    s_dl->desc_ok = false;
    s_dl->stop = stop;
    s_dl->stop_ctx = stop_ctx;
    if (!proxy(s_dl, kOpBegin)) {
        *why = BeginResult::Busy;
        dl_end(s_dl);
        return nullptr;
    }
    if (!s_dl->begin_ok) {
        dl_end(s_dl);
        return nullptr;
    }
    *why = BeginResult::Ok;
    return s_dl;
}

bool dl_fw(Download* d, char* out, size_t n) {
    if (!n) return false;
    out[0] = '\0';
    if (!proxy(d, kOpDesc) || !d->desc_ok) return false;
    size_t i = 0;
    for (; i + 1 < n && i < sizeof(d->desc.fw) && d->desc.fw[i]; ++i) {
        const char c = d->desc.fw[i];
        // JSON-safe: the version string is printable ASCII without quotes.
        out[i] = (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? c : '?';
    }
    out[i] = '\0';
    return true;
}

fc::Store::Step dl_next(Download* d, const uint8_t** data, uint16_t* len, uint8_t* flags) {
    if (!proxy(d, kOpNext)) return fc::Store::Step::ReadError;
    *data = d->buf;
    *len = d->len;
    *flags = d->flags;
    return d->result;
}

bool dl_abandoned(const Download* d) { return d && d->abandoned; }

void dl_end(Download* d) {
    if (!d) return;
    if (d->abandoned) return;   // the writer releases the slot once it is done with it
    s_dl_busy.store(false, std::memory_order_release);
}

const char* code_name(uint16_t site) {
    if (const fc::PseudoCode* pc = fc::pseudo_code_for_site(site)) return pc->code;
    const arctic::MaconFaultBit* b = arctic::macon_fault_bit_for_site(site);
    return b && b->code ? b->code : "unknown";
}

const char* code_name_for_idx(uint8_t idx) {
    if (const fc::PseudoCode* pc = fc::pseudo_code_for_idx(idx)) return pc->code;
    if (idx >= fc::kCodeUnknown) return "unknown";
    const char* c = arctic::macon_code_for_fault_id((arctic::MaconFaultId)idx);
    return c ? c : "unknown";
}

size_t code_stats(fc::CodeStats* stats, fc::Unstored* uns, size_t max_uns) {
    if (!s_store) {
        if (stats) memset(stats, 0, sizeof(fc::CodeStats) * fc::kCodeBuckets);
        return 0;
    }
    xSemaphoreTake(s_snap_lock, portMAX_DELAY);
    if (stats) memcpy(stats, s_front->stats, sizeof(s_front->stats));
    const size_t n = s_front->nuns < max_uns ? s_front->nuns : max_uns;
    if (uns && n) memcpy(uns, s_front->uns, n * sizeof(fc::Unstored));
    xSemaphoreGive(s_snap_lock);
    return n;
}

#ifdef CONFIG_TEST_ENDPOINTS
bool test_set_config(const fc::Config& cfg) {
    if (!s_store) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_store->set_config(cfg);
    xSemaphoreGive(s_lock);
    return true;
}

fc::Config test_default_config() { return default_config(); }

uint32_t test_settle_request() {
    if (!s_store) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t gen = s_store->request_settle();
    if (!gen) gen = s_store->request_settle();   // 0 means "unavailable"
    xSemaphoreGive(s_lock);
    if (s_writer) xTaskNotifyGive(s_writer);
    return gen;
}

bool test_settle_acked(uint32_t gen) {
    if (!s_store || !gen) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    // service() publishes the snapshot in the same locked pass that acks.
    const bool done = s_store->settle_acked(gen) && (int32_t)(s_snap_acked - gen) >= 0;
    xSemaphoreGive(s_lock);
    return done;
}

fc::Config test_get_config() {
    if (!s_store) return default_config();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const fc::Config c = s_store->config();
    xSemaphoreGive(s_lock);
    return c;
}
#endif

}  // namespace fault_capture
