#include "fault_capture.h"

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

class EnvImpl : public fc::Env {
public:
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
        const arctic::MaconFaultBit* b = arctic::macon_fault_bit_for_site(site);
        if (!b || b->id >= arctic::MaconFaultId::Count) return fc::kCodeBuckets - 1;
        return (uint8_t)b->id;
    }
    void on_suppressed(uint16_t site) override { event_log_record(EVENT_FAULT_CAPTURE_SUPPRESSED, site); }
    const char* fw_version() override {
        const esp_app_desc_t* d = esp_app_get_description();
        return d ? d->version : "";
    }
};

static_assert((uint16_t)arctic::MaconFaultId::Count < fc::kCodeBuckets,
              "fault id buckets: one per MaconFaultId plus Unknown");

}  // namespace

struct Download {
    fc::Store::Walk walk;
    uint8_t buf[fc::kSectorSize];
    uint16_t len;
    uint8_t flags;
    fc::Store::Step result;
    uint8_t op;                // kOpNext / kOpDesc
    uint32_t id;
    bool desc_ok;
    fc::Descriptor desc;
};

namespace {
enum : uint8_t { kOpNext = 0, kOpDesc = 1 };
}

// ---------------------------------------------------------------------------
// State. Large objects are placement-constructed in PSRAM at init.
// ---------------------------------------------------------------------------
static fc::Store* s_store = nullptr;
static fc::FrameRing* s_ring = nullptr;
static FlashImpl s_flash;
static EnvImpl s_env;
static SemaphoreHandle_t s_lock = nullptr;
static SemaphoreHandle_t s_dl_done = nullptr;
static TaskHandle_t s_writer = nullptr;
static bool s_available = false;
static const char* s_reason = "not_initialized";
static fc::GateState s_gate = fc::GateState::Unknown;
static uint64_t s_gate_next = 0;
static uint8_t* s_otadata = nullptr;
static Download* s_dl = nullptr;
static std::atomic_bool s_dl_busy{false};
static std::atomic_bool s_dl_pending{false};

static fc::Config default_config() {
    fc::Config c;
    c.pre_s = CONFIG_ARCTIC_FAULT_CAPTURE_PRE_S;
    c.post_s = CONFIG_ARCTIC_FAULT_CAPTURE_POST_S;
    c.min_frame_ms = CONFIG_ARCTIC_FAULT_CAPTURE_MIN_FRAME_MS;
    c.keyframe_s = CONFIG_ARCTIC_FAULT_CAPTURE_KEYFRAME_S;
    return c;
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
    void* sm = psram_alloc(sizeof(fc::Store));
    void* rm = psram_alloc(sizeof(fc::FrameRing));
    auto* slots = static_cast<fc::RingSlot*>(psram_alloc(sizeof(fc::RingSlot) * kRingSlots));
    s_otadata = static_cast<uint8_t*>(psram_alloc(2 * 4096));
    void* dm = psram_alloc(sizeof(Download));
    if (!s_lock || !s_dl_done || !sm || !rm || !slots || !s_otadata || !dm) {
        s_reason = "no_memory";
        ESP_LOGE(TAG, "Fault capture unavailable: out of PSRAM");
        return;
    }
    s_ring = new (rm) fc::FrameRing();
    s_ring->init(slots, kRingSlots);
    s_dl = new (dm) Download();
    fc::Store* st = new (sm) fc::Store();
    s_flash.bind(static_cast<const esp_partition_t*>(part), (uint32_t)off);
    uint32_t boot_id = esp_random();
    if (!boot_id) boot_id = 1;
    if (!st->init(&s_flash, &s_env, s_ring, default_config(), (uint32_t)(size / fc::kSectorSize), boot_id,
                  psram_alloc)) {
        s_reason = "no_memory";
        ESP_LOGE(TAG, "Fault capture unavailable: out of PSRAM");
        return;
    }
    s_store = st;
    s_available = true;
    s_reason = nullptr;
    ESP_LOGI(TAG, "Fault capture ready: %u KiB region, ring %u frames", (unsigned)(size / 1024),
             (unsigned)kRingSlots);
}

void set_writer_task(TaskHandle_t task) { s_writer = task; }

void push_frame(uint8_t mask, bool connected, uint16_t base, uint16_t count, const uint16_t* regs) {
    if (!s_ring) return;
    s_ring->push(now_ms(), mask, connected, base, count, regs);
}

void trip(uint16_t site) {
    if (!s_store) return;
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

uint32_t service() {
    if (!s_store) return 60000;
    const uint64_t now = now_ms();
    uint32_t delay = 1000;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_store->scanned() && (time_mgr_is_synced() || now >= kScanAfterMs)) {
        const int64_t t0 = esp_timer_get_time();
        s_store->scan(now);
        const fc::Usage u = s_store->usage();
        ESP_LOGI(TAG, "Scan: %u captures, %u KiB used, next id %u (%lld ms)", (unsigned)u.files,
                 (unsigned)(u.used_bytes / 1024), (unsigned)s_store->next_id(),
                 (long long)((esp_timer_get_time() - t0) / 1000));
    }
    if (s_store->scanned() && !s_store->gate_open() &&
        (s_gate == fc::GateState::Unknown || (fc::ota_gate_retry(s_gate) && now >= s_gate_next))) {
        s_gate = evaluate_gate();
        s_gate_next = now + kGateRetryMs;
        if (fc::ota_gate_open(s_gate)) {
            s_store->open_gate(now);
            ESP_LOGI(TAG, "Capture gate open (%s)", fc::ota_gate_name(s_gate));
        } else {
            ESP_LOGW(TAG, "Capture gate closed (%s)", fc::ota_gate_name(s_gate));
        }
    }
    delay = s_store->service(now);
    xSemaphoreGive(s_lock);
    // The capture shares the telemetry writer's 4 KiB internal stack: report
    // its low-water mark each time it drops by 256 B (a handful of lines per boot).
    static uint32_t s_stack_logged = UINT32_MAX;
    const uint32_t free_now = (uint32_t)uxTaskGetStackHighWaterMark(nullptr);
    if (free_now + 256 <= s_stack_logged) {
        s_stack_logged = free_now;
        ESP_LOGI(TAG, "Writer stack low-water: %u bytes free", (unsigned)free_now);
    }
    return delay;
}

void serve_requests() {
    if (!s_store || !s_dl_pending.load(std::memory_order_acquire)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_dl->op == kOpDesc) {
        fc::FileSummary sum;
        s_dl->desc_ok = s_store->summary(s_dl->id, &sum, &s_dl->desc);
    } else {
        s_dl->result = s_store->dl_next(&s_dl->walk, s_dl->buf, &s_dl->len, &s_dl->flags);
    }
    xSemaphoreGive(s_lock);
    s_dl_pending.store(false, std::memory_order_release);
    xSemaphoreGive(s_dl_done);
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

Status status() {
    Status s{};
    s.available = s_available;
    s.reason = s_reason;
    s.gate = fc::ota_gate_name(s_gate);
    s.ring_capacity = s_ring ? s_ring->capacity() : 0;
    s.producer_drops = s_ring ? s_ring->producer_drops() : 0;
    if (!s_store) return s;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.usage = s_store->usage();
    s.counters = s_store->counters();
    s.next_id = s_store->next_id();
    s.open = s_store->open_active();
    const fc::Config& c = s_store->config();
    s.pre_s = c.pre_s;
    s.post_s = c.post_s;
    s.frame_ms = c.min_frame_ms;
    s.keyframe_s = c.keyframe_s;
    xSemaphoreGive(s_lock);
    return s;
}

size_t list(fc::FileSummary* out, size_t max) {
    if (!s_store) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const size_t n = s_store->list(out, max);
    xSemaphoreGive(s_lock);
    return n;
}

bool header(uint32_t id, fc::FileSummary* out, fc::Descriptor* desc) {
    if (!s_store) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool ok = s_store->summary(id, out, desc);
    xSemaphoreGive(s_lock);
    return ok;
}

Download* dl_begin(uint32_t id) {
    if (!s_store) return nullptr;
    bool expect = false;
    if (!s_dl_busy.compare_exchange_strong(expect, true)) return nullptr;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool ok = s_store->dl_begin(id, &s_dl->walk);
    xSemaphoreGive(s_lock);
    if (!ok) {
        s_dl_busy.store(false);
        return nullptr;
    }
    xSemaphoreTake(s_dl_done, 0);   // clear a stale completion
    s_dl->id = id;
    s_dl->desc_ok = false;
    return s_dl;
}

// Hands the request in d->op to the writer task and waits for it.
static bool proxy(Download* d, uint8_t op) {
    if (!d || !s_writer) return false;
    d->op = op;
    s_dl_pending.store(true, std::memory_order_release);
    xTaskNotifyGive(s_writer);
    // On a timeout the writer may still complete it; dl_end waits for that.
    return xSemaphoreTake(s_dl_done, pdMS_TO_TICKS(kDownloadWaitMs)) == pdTRUE;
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
    if (!proxy(d, kOpNext)) return fc::Store::Step::Fail;
    *data = d->buf;
    *len = d->len;
    *flags = d->flags;
    return d->result;
}

void dl_end(Download* d) {
    if (!d) return;
    for (int i = 0; i < 50 && s_dl_pending.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_dl_pending.load()) return;   // writer wedged: keep the slot rather than race it
    xSemaphoreTake(s_dl_done, 0);
    s_dl_busy.store(false);
}

const char* code_name(uint16_t site) {
    const arctic::MaconFaultBit* b = arctic::macon_fault_bit_for_site(site);
    return b && b->code ? b->code : "unknown";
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

fc::Config test_get_config() {
    if (!s_store) return default_config();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const fc::Config c = s_store->config();
    xSemaphoreGive(s_lock);
    return c;
}
#endif

}  // namespace fault_capture
