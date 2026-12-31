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

static_assert(kBlobSize == 576, "boot evidence blob size is part of the stored format");

// RAM lock: guards `g` and the private attempt state only, never held across
// flash I/O or JSON building. Write lock: serializes every NVS write of the
// blob, so an older write can't land after a newer one. Static storage:
// creation can't fail, so an observation-only feature can't stop a boot.
struct Locks {
    StaticSemaphore_t ram_buf;
    StaticSemaphore_t write_buf;
    SemaphoreHandle_t ram;
    SemaphoreHandle_t write;
    Locks()
    {
        ram = xSemaphoreCreateMutexStatic(&ram_buf);
        write = xSemaphoreCreateMutexStatic(&write_buf);
    }
};

Locks& locks()
{
    static Locks l;
    return l;
}

struct Guard {
    SemaphoreHandle_t m;
    explicit Guard(SemaphoreHandle_t mm) : m(mm) { xSemaphoreTake(m, portMAX_DELAY); }
    ~Guard() { xSemaphoreGive(m); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

// Published view (confirmed history only) ...
Snapshot g;
// ... and the newest history this boot tried to write. Equal to g.state when
// g.stored == Saved. Never published; it is the base for the next write so a
// clear can't drop this boot's record.
State g_attempt;
bool g_readable = false;  // the history was read (or is new): writes allowed
// Since the last confirmed write (or load), flash holds g.state or any one of
// the writes that failed uncertainly. Track, over all of those, whether any
// holds a pin and whether any pin differs from g.state's. Only a successful
// write or a reload settles them; a later uncertain write never does.
bool g_maybe_pin = false;
bool g_maybe_other_pin = false;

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

bool same_pin(const State& a, const State& b)
{
    if (a.pin_state != b.pin_state || a.pin_hits != b.pin_hits) return false;
    if (a.pin_state == 0) return true;
    uint8_t ra[kRecordSize], rb[kRecordSize];
    for (int i = 0; i < kPinSize; ++i) {
        encode_record(a.pin[i], ra);
        encode_record(b.pin[i], rb);
        if (memcmp(ra, rb, kRecordSize) != 0) return false;
    }
    return true;
}

// Under the RAM lock, after g.state is set: a write of `st` failed uncertainly,
// so flash may now hold it.
void note_uncertain(const State& st)
{
    if (st.pin_state != 0) g_maybe_pin = true;
    if (!same_pin(g.state, st)) g_maybe_other_pin = true;
}

// Under the RAM lock: a write of the published g.state is confirmed (or g.state
// was just loaded from flash): nothing else is possible any more.
void settle()
{
    g_maybe_pin = false;
    g_maybe_other_pin = false;
}

// Under the RAM lock: derive pin_stored. The pin is certain even after failed
// writes when every possible flash state has the same pin.
void update_pin_stored()
{
    if (!g_readable) {
        g.pin_stored = Stored::Unknown;
    } else if (g.stored == Stored::Saved || !g_maybe_other_pin) {
        g.pin_stored = Stored::Saved;
    } else {
        g.pin_stored = Stored::Uncertain;
    }
}

// Write the blob under the write lock. Reports Failed when nothing was
// written and Uncertain when the write itself (set_blob or commit) failed.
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
//   6 pin_hits u16 | 8 reserved u16 (0, ignored) | 10 next_seq u32 | 14 crc16 u16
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
    st.next_seq = get32(buf + 10);
    const uint8_t* p = buf + kHeaderSize;
    for (int i = 0; i < kRingSize; ++i, p += kRecordSize) decode_record(p, &st.ring[i]);
    for (int i = 0; i < kPinSize; ++i, p += kRecordSize) decode_record(p, &st.pin[i]);
    *out = st;
    return true;
}

void store_boot(const BootRecord& rec, bool persistent)
{
    Guard w(locks().write);

    if (!persistent) {
        // #461: the settings store runs from RAM or defaults. Don't read or
        // append: a RAM-only append would look saved and vanish at restart.
        Guard r(locks().ram);
        g.history = History::NotPersistent;
        g.current = rec;
        g.has_current = true;
        g.current_saved = SaveState::Failed;
        g.current_err = ESP_ERR_INVALID_STATE;
        g.stored = Stored::Unknown;
        g.state = State();
        g_attempt = State();
        g_readable = false;
        settle();
        update_pin_stored();
        return;
    }

    History history = History::Empty;
    State st;
    static uint8_t blob[kBlobSize];  // boot-time only, under the write lock

    auto unavailable = [&](esp_err_t e) {
        Guard r(locks().ram);
        g.history = History::Unavailable;
        g.current = rec;
        g.has_current = true;
        g.current_saved = SaveState::Failed;
        g.current_err = e;
        g.stored = Stored::Unknown;
        g.state = State();
        g_attempt = State();
        g_readable = false;
        settle();
        update_pin_stored();
    };

    nvs_handle_t h;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed (%s); boot evidence not saved", esp_err_to_name(err));
        unavailable(err);
        return;
    }

    size_t len = kBlobSize;
    err = nvs_get_blob(h, kBlobKey, blob, &len);
    if (err == ESP_OK) {
        history = decode(blob, len, &st) ? History::Ok : History::Invalid;
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        history = History::Empty;
    } else if (err == ESP_ERR_NVS_INVALID_LENGTH) {
        history = History::Invalid;  // a blob of another size: not ours to keep
    } else {
        // Can't read it: keep RAM-only so a transient error can't wipe it.
        nvs_close(h);
        ESP_LOGW(TAG, "history unreadable (%s); boot evidence not saved", esp_err_to_name(err));
        unavailable(err);
        return;
    }
    if (history == History::Invalid) {
        st = State();
        ESP_LOGW(TAG, "stored boot evidence invalid; starting a fresh history");
    }
    // What flash holds now, as far as a reader is concerned: the loaded
    // history, or none (an invalid blob is discarded at the next load anyway).
    const State loaded = st;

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
    g_readable = true;
    g_attempt = st;
    settle();  // a load is definitive
    if (saved == SaveState::Saved) {
        g.state = st;
        g.stored = Stored::Saved;
    } else {
        // Publish only what is confirmed; flash holds `loaded` or `st`.
        g.state = loaded;
        g.stored = Stored::Uncertain;
        note_uncertain(st);
        if (pin_changed) g.pin_err = err;
    }
    update_pin_stored();
}

void snapshot(Snapshot* out)
{
    Guard r(locks().ram);
    *out = g;
}

ClearResult clear_pin(bool persistent)
{
    Guard w(locks().write);
    ClearResult res;
    if (!persistent) {
        res.pin = ClearPin::NotPersistent;  // #461: never write NVS outside flash mode
        res.err = ESP_ERR_INVALID_STATE;
        return res;
    }
    State st;
    {
        Guard r(locks().ram);
        if (!g_readable) {
            res.pin = ClearPin::Unavailable;  // no trusted history to rewrite
            res.err = ESP_ERR_INVALID_STATE;
            return res;
        }
        if (g.state.pin_state == 0 && g_attempt.pin_state == 0 && !g_maybe_pin) {
            res.pin = ClearPin::AlreadyEmpty;  // no possible flash state has one
            return res;
        }
        st = g_attempt;  // includes this boot's record even if its save failed
    }
    st.pin_state = 0;
    st.pin_hits = 0;
    st.pin[0] = BootRecord();
    st.pin[1] = BootRecord();

    static uint8_t blob[kBlobSize];  // under the write lock
    encode(st, blob);
    esp_err_t err = ESP_OK;
    const SaveState saved = save_blob(blob, &err);
    res.err = err;

    Guard r(locks().ram);
    if (saved == SaveState::Saved) {
        res.pin = ClearPin::Cleared;
        g_attempt = st;
        g.state = st;
        g.stored = Stored::Saved;
        g.pin_err = ESP_OK;
        settle();
        // The write carried this boot's record as well.
        if (g.has_current && g.current_saved == SaveState::Uncertain) {
            g.current_saved = SaveState::Saved;
            g.current_err = ESP_OK;
        }
    } else if (saved == SaveState::Uncertain) {
        res.pin = ClearPin::Uncertain;
        g_attempt = st;  // flash holds g.state, an earlier attempt, or st
        g.stored = Stored::Uncertain;
        note_uncertain(st);  // earlier possible pins stay possible
        g.pin_err = err;
    } else {
        res.pin = ClearPin::Failed;  // nothing written: flash unchanged
        g.pin_err = err;
    }
    update_pin_stored();
    return res;
}

const char* clear_pin_name(ClearPin p)
{
    switch (p) {
        case ClearPin::Cleared:      return "cleared";
        case ClearPin::AlreadyEmpty: return "already_empty";
        case ClearPin::Unavailable:  return "unavailable";
        case ClearPin::Failed:       return "failed";
        case ClearPin::Uncertain:    return "uncertain";
        case ClearPin::NotPersistent: return "not_persistent";
    }
    return "unknown";
}

int format_not_persistent_response(char* buf, size_t n)
{
    snprintf(buf, n,
             "{\"success\":false,\"counters_cleared\":false,\"pin_cleared\":false,"
             "\"pin\":\"not_persistent\",\"error\":\"Settings storage needs repair; nothing "
             "was cleared because changes can't be saved\"}");
    return 409;
}

int format_clear_response(esp_err_t counters_err, const ClearResult& pin, char* buf, size_t n)
{
    const bool counters_ok = counters_err == ESP_OK;
    const bool pin_ok = pin.pin == ClearPin::Cleared || pin.pin == ClearPin::AlreadyEmpty;
    int w = snprintf(buf, n, "{\"success\":%s,\"counters_cleared\":%s,\"pin_cleared\":%s,\"pin\":\"%s\"",
                     (counters_ok && pin_ok) ? "true" : "false", counters_ok ? "true" : "false",
                     pin_ok ? "true" : "false", clear_pin_name(pin.pin));
    if (!counters_ok || !pin_ok) {
        char msg[160];
        msg[0] = '\0';
        if (!counters_ok) {
            snprintf(msg, sizeof(msg), "Could not save the cleared counters (%s)",
                     esp_err_to_name(counters_err));
        }
        if (!pin_ok) {
            const size_t used = strlen(msg);
            snprintf(msg + used, sizeof(msg) - used, "%sCould not clear the saved boot evidence (%s)",
                     used ? "; " : "", esp_err_to_name(pin.err));
        }
        if (w > 0 && (size_t)w < n) w += snprintf(buf + w, n - w, ",\"error\":\"%s\"", msg);
    }
    if (w > 0 && (size_t)w < n) snprintf(buf + w, n - w, "}");
    return (counters_ok && pin_ok) ? 200 : 500;
}

void reset_for_test()
{
    Guard r(locks().ram);
    g = Snapshot();
    g_attempt = State();
    g_readable = false;
    settle();
}

}  // namespace boot_evidence
