/*
 * Arctic Heat Pump Controller
 * Boot evidence history (see boot_evidence_store.h)
 */

#include "boot_evidence_store.h"

#include <string.h>

#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <nvs.h>

namespace boot_evidence {

namespace {

const char* TAG = "boot_evidence";

constexpr const char* kNamespace = "boot_stats";
constexpr const char* kBlobKey = "boot_ring";
// Times an invalid stored history was discarded. Kept outside the blob so a
// corrupt blob can never feed it.
constexpr const char* kResetsKey = "bev_resets";

static_assert(kBlobSize == 576, "boot evidence blob size is part of the stored format");

// RAM lock: guards `g` only, never held across flash I/O or JSON building.
// Write lock: serializes every NVS write of the blob, so an older write can't
// land after a newer one.
struct Locks {
    SemaphoreHandle_t ram;
    SemaphoreHandle_t write;
};

Locks& locks()
{
    static Locks l = {xSemaphoreCreateMutex(), xSemaphoreCreateMutex()};
    return l;
}

struct Guard {
    SemaphoreHandle_t m;
    explicit Guard(SemaphoreHandle_t mm) : m(mm) { xSemaphoreTake(m, portMAX_DELAY); }
    ~Guard() { xSemaphoreGive(m); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

Snapshot g;

void put16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

void put32(uint8_t* p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

uint32_t get32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

// CRC-16/CCITT-FALSE, bitwise: 576 bytes once per boot doesn't need a table.
uint16_t crc16(uint16_t crc, const uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        crc ^= (uint16_t)p[i] << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

uint16_t blob_crc(const uint8_t* buf)
{
    uint16_t crc = crc16(0xFFFF, buf, 14);
    return crc16(crc, buf + kHeaderSize, kBlobSize - kHeaderSize);
}

// Record layout (56 bytes, little-endian):
//   0 seq u32 | 4 boot_id u32 | 8 store15_pre u32 | 12 store15_readback u32
//  16 raw_reset | 17 idf_reason | 18 ota_state | 19 slot | 20 flags
//  21..23 reserved (0) | 24..31 elf_sha8 | 32..55 version (NUL-padded)
void encode_record(const BootRecord& r, uint8_t* p)
{
    memset(p, 0, kRecordSize);
    put32(p + 0, r.seq);
    put32(p + 4, r.boot_id);
    put32(p + 8, r.store15_pre);
    put32(p + 12, r.store15_readback);
    p[16] = r.raw_reset;
    p[17] = r.idf_reason;
    p[18] = r.ota_state;
    p[19] = r.slot;
    p[20] = r.flags;
    memcpy(p + 24, r.elf_sha8, 8);
    memcpy(p + 32, r.version, sizeof(r.version));
    p[55] = '\0';
}

void decode_record(const uint8_t* p, BootRecord* r)
{
    r->seq = get32(p + 0);
    r->boot_id = get32(p + 4);
    r->store15_pre = get32(p + 8);
    r->store15_readback = get32(p + 12);
    r->raw_reset = p[16];
    r->idf_reason = p[17];
    r->ota_state = p[18];
    r->slot = p[19];
    r->flags = p[20];
    memcpy(r->elf_sha8, p + 24, 8);
    memcpy(r->version, p + 32, sizeof(r->version));
    r->version[sizeof(r->version) - 1] = '\0';
}

bool accepted_ota(const BootRecord& r)
{
    return (r.flags & kFlagOtaReadOk) &&
           (r.ota_state == kOtaValid || r.ota_state == kOtaUndefined);
}

// Write the blob under the write lock. Reports Failed when nothing was
// written and Uncertain when the write itself failed.
SaveState save_blob(const uint8_t* blob, esp_err_t* err_out)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        *err_out = err;
        return SaveState::Failed;
    }
    err = nvs_set_blob(h, kBlobKey, blob, kBlobSize);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    *err_out = err;
    return err == ESP_OK ? SaveState::Saved : SaveState::Uncertain;
}

uint16_t bump_resets(nvs_handle_t h)
{
    uint32_t n = 0;
    nvs_get_u32(h, kResetsKey, &n);
    if (n < 0xFFFF) ++n;
    nvs_set_u32(h, kResetsKey, n);  // committed together with the blob
    return (uint16_t)n;
}

}  // namespace

bool pin_eligible(const BootRecord& prev, const BootRecord& cur)
{
    if (cur.raw_reset != kRawCoreMwdt) return false;
    if (cur.idf_reason != (uint8_t)ESP_RST_WDT) return false;
    if (cur.store15_pre != 0) return false;
    if (!accepted_ota(cur) || !accepted_ota(prev)) return false;
    if (!(prev.flags & kFlagWriteAttempted) || !(prev.flags & kFlagReadbackOk)) return false;
    if (prev.store15_readback != kMarkerMagic) return false;
    if (memcmp(prev.elf_sha8, cur.elf_sha8, sizeof(cur.elf_sha8)) != 0) return false;
    if (prev.slot != cur.slot) return false;
    if (prev.seq + 1 != cur.seq) return false;
    return true;
}

const BootRecord& ring_at(const State& st, int i)
{
    const int start = (st.ring_len < kRingSize) ? 0 : st.head;
    return st.ring[(start + i) % kRingSize];
}

bool append(State& st, BootRecord rec, BootRecord* stored)
{
    rec.seq = st.next_seq++;
    bool pin_changed = false;
    if (st.ring_len > 0) {
        const BootRecord& prev = ring_at(st, st.ring_len - 1);
        if (pin_eligible(prev, rec)) {
            if (st.pin_state == 0) {
                st.pin[0] = prev;
                st.pin[1] = rec;
                st.pin_state = 1;
            } else if (st.pin_hits < 0xFFFF) {
                ++st.pin_hits;
            }
            pin_changed = true;
        }
    }
    st.ring[st.head] = rec;
    st.head = (uint8_t)((st.head + 1) % kRingSize);
    if (st.ring_len < kRingSize) ++st.ring_len;
    if (stored) *stored = rec;
    return pin_changed;
}

// Header (16 bytes, little-endian):
//   0 ver | 1 rec_size | 2 ring_len | 3 head | 4 pin_state | 5 reserved (0)
//   6 pin_hits u16 | 8 history_resets u16 | 10 next_seq u32 | 14 crc16 u16
// Then kRingSize ring records (storage order) and kPinSize pin records.
void encode(const State& st, uint8_t out[kBlobSize])
{
    memset(out, 0, kBlobSize);
    out[0] = kBlobVersion;
    out[1] = (uint8_t)kRecordSize;
    out[2] = st.ring_len;
    out[3] = st.head;
    out[4] = st.pin_state;
    put16(out + 6, st.pin_hits);
    put16(out + 8, st.history_resets);
    put32(out + 10, st.next_seq);
    uint8_t* p = out + kHeaderSize;
    for (int i = 0; i < kRingSize; ++i, p += kRecordSize) encode_record(st.ring[i], p);
    for (int i = 0; i < kPinSize; ++i, p += kRecordSize) encode_record(st.pin[i], p);
    put16(out + 14, blob_crc(out));
}

bool decode(const uint8_t* buf, size_t len, State* out)
{
    if (buf == nullptr || len != kBlobSize) return false;
    if (buf[0] != kBlobVersion || buf[1] != kRecordSize) return false;
    const uint8_t ring_len = buf[2];
    const uint8_t head = buf[3];
    const uint8_t pin_state = buf[4];
    if (ring_len > kRingSize || head >= kRingSize || pin_state > 1 || buf[5] != 0) return false;
    // A ring that isn't full is filled from index 0, so head == ring_len.
    if (ring_len < kRingSize && head != ring_len) return false;
    if (get16(buf + 14) != blob_crc(buf)) return false;
    State st;
    st.ring_len = ring_len;
    st.head = head;
    st.pin_state = pin_state;
    st.pin_hits = get16(buf + 6);
    st.history_resets = get16(buf + 8);
    st.next_seq = get32(buf + 10);
    const uint8_t* p = buf + kHeaderSize;
    for (int i = 0; i < kRingSize; ++i, p += kRecordSize) decode_record(p, &st.ring[i]);
    for (int i = 0; i < kPinSize; ++i, p += kRecordSize) decode_record(p, &st.pin[i]);
    *out = st;
    return true;
}

void store_boot(const BootRecord& rec)
{
    Guard w(locks().write);

    History history = History::Empty;
    State st;
    static uint8_t blob[kBlobSize];  // boot-time only, under the write lock

    nvs_handle_t h;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        Guard r(locks().ram);
        g.history = History::Unavailable;
        g.current = rec;
        g.has_current = true;
        g.current_saved = SaveState::Failed;
        g.current_err = err;
        ESP_LOGW(TAG, "nvs_open failed (%s); boot evidence not saved", esp_err_to_name(err));
        return;
    }

    size_t len = kBlobSize;
    err = nvs_get_blob(h, kBlobKey, blob, &len);
    if (err == ESP_OK) {
        if (decode(blob, len, &st)) {
            history = History::Ok;
        } else {
            history = History::Invalid;
        }
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        history = History::Empty;
    } else if (err == ESP_ERR_NVS_INVALID_LENGTH) {
        history = History::Invalid;  // a blob of another size: not ours to keep
    } else {
        // Can't read it: keep RAM-only so a transient error can't wipe it.
        nvs_close(h);
        Guard r(locks().ram);
        g.history = History::Unavailable;
        g.current = rec;
        g.has_current = true;
        g.current_saved = SaveState::Failed;
        g.current_err = err;
        ESP_LOGW(TAG, "history unreadable (%s); boot evidence not saved", esp_err_to_name(err));
        return;
    }

    if (history == History::Invalid) {
        st = State();
        st.history_resets = bump_resets(h);
        ESP_LOGW(TAG, "stored boot evidence invalid; starting a fresh history (%u)",
                 (unsigned)st.history_resets);
    }

    BootRecord stored;
    const bool pin_changed = append(st, rec, &stored);
    encode(st, blob);
    err = nvs_set_blob(h, kBlobKey, blob, kBlobSize);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    const SaveState saved = (err == ESP_OK) ? SaveState::Saved : SaveState::Uncertain;
    if (saved != SaveState::Saved) {
        ESP_LOGW(TAG, "saving boot evidence failed (%s)", esp_err_to_name(err));
    }

    Guard r(locks().ram);
    g.history = history;
    g.current = stored;
    g.has_current = true;
    g.current_saved = saved;
    g.current_err = err;
    if (pin_changed) {
        g.pin_saved = saved;
        g.pin_err = err;
    }
    // RAM mirrors what was attempted; current_saved says whether it is durable.
    g.state = st;
}

void snapshot(Snapshot* out)
{
    Guard r(locks().ram);
    *out = g;
}

esp_err_t clear_pin()
{
    Guard w(locks().write);
    State st;
    {
        Guard r(locks().ram);
        if (g.history == History::Unavailable) {
            g.pin_saved = SaveState::Failed;
            g.pin_err = ESP_ERR_INVALID_STATE;
            return ESP_ERR_INVALID_STATE;  // no trusted history to rewrite
        }
        st = g.state;
    }
    st.pin_state = 0;
    st.pin_hits = 0;
    st.pin[0] = BootRecord();
    st.pin[1] = BootRecord();

    static uint8_t blob[kBlobSize];  // under the write lock
    encode(st, blob);
    esp_err_t err = ESP_OK;
    const SaveState saved = save_blob(blob, &err);

    Guard r(locks().ram);
    g.pin_saved = saved;
    g.pin_err = err;
    if (saved == SaveState::Saved) {
        g.state.pin_state = 0;
        g.state.pin_hits = 0;
        g.state.pin[0] = BootRecord();
        g.state.pin[1] = BootRecord();
    }
    return err;
}

void reset_for_test()
{
    Guard r(locks().ram);
    g = Snapshot();
}

}  // namespace boot_evidence
