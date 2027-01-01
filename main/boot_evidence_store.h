/*
 * Arctic Heat Pump Controller
 * Boot evidence history (#459, Stage 1: observation only)
 *
 * Every boot appends one fixed-size record describing how it started: the
 * reset reason, what the LP STORE15 reset marker held before this boot armed
 * it, and which image and OTA state it booted. The last kRingSize records are
 * kept in one NVS blob, plus a "pinned pair" that preserves the first boot
 * that looks like it followed a power interruption (and the armed boot before
 * it) until it is cleared through POST /api/brownout/clear.
 *
 * Nothing here changes how a reset is classified, counted or shown. The data
 * is evidence for a later, separately reviewed design.
 *
 * Limits: records are written only when a boot reaches the evidence step and
 * its NVS write succeeds. `seq` orders the *saved* records; two adjacent
 * records do not prove no boot happened between them (a boot can crash before
 * the write, or its write can fail), nor that no OTA/rollback to the same
 * image happened in between.
 *
 * This file is host-testable (main/tests/test_boot_evidence.cpp).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

namespace boot_evidence {

// Value this firmware writes into LP_SYSTEM_REG_LP_STORE15_REG at boot ("PWM1").
constexpr uint32_t kMarkerMagic = 0x50574D31u;

constexpr int kRingSize = 8;
constexpr int kPinSize = 2;
constexpr size_t kRecordSize = 56;
constexpr size_t kHeaderSize = 16;
constexpr size_t kBlobSize = kHeaderSize + kRecordSize * (kRingSize + kPinSize);
constexpr uint8_t kBlobVersion = 1;

// Raw ESP32-P4 ROM reset code for an HP-core reset by a main-system watchdog.
constexpr uint8_t kRawCoreMwdt = 0x07;

// Boot-time OTA state of the running image, as recorded. Our own encoding so
// the stored format doesn't depend on IDF enum values.
enum OtaState : uint8_t {
    kOtaNew = 0,
    kOtaPendingVerify = 1,
    kOtaValid = 2,
    kOtaInvalid = 3,
    kOtaAborted = 4,
    kOtaUndefined = 5,
    kOtaUnknown = 0xFF,  // the state could not be read
};

// BootRecord::flags
constexpr uint8_t kFlagWriteAttempted = 0x01;  // this boot wrote the marker
constexpr uint8_t kFlagReadbackOk = 0x02;      // readback after the write == magic
constexpr uint8_t kFlagOtaReadOk = 0x04;       // ota_state was read successfully

struct BootRecord {
    uint32_t seq = 0;              // order of saved records (assigned on save)
    uint32_t boot_id = 0;          // event_log boot id
    uint32_t store15_pre = 0;      // marker register before this boot armed it
    uint32_t store15_readback = 0; // marker register after the write (0 if none)
    uint8_t raw_reset = 0;         // esp_rom_get_reset_reason(0)
    uint8_t idf_reason = 0;        // esp_reset_reason()
    uint8_t ota_state = kOtaUnknown;
    uint8_t slot = 0xFF;           // running app partition subtype & 0x0F
    uint8_t flags = 0;
    uint8_t elf_sha8[8] = {};      // first 8 bytes of the binary ELF SHA-256
    char version[24] = {};         // app version, NUL-terminated (truncated)
};

enum class History : uint8_t {
    Ok,           // a valid history was loaded
    Empty,        // no history stored yet
    Unavailable,  // NVS could not be read; history left untouched on flash
    Invalid,      // stored blob failed validation; started a fresh history
    NotPersistent, // settings store not on flash (#461 RAM/Defaults): NVS not touched
};

enum class SaveState : uint8_t {
    Pending,    // not attempted yet
    Saved,      // nvs_set_blob and nvs_commit both succeeded
    Failed,     // failed before anything was written (open failed, or skipped)
    Uncertain,  // the write itself failed; what is on flash is unknown
};

// Whether data shown from a Snapshot is what flash holds.
enum class Stored : uint8_t {
    Saved,      // confirmed: loaded from flash or written successfully
    Uncertain,  // a later write failed; flash holds this or that newer attempt
    Unknown,    // the history could not be read
};

struct State {
    uint8_t ring_len = 0;   // number of valid ring entries (== kRingSize when full)
    uint8_t head = 0;       // index the next record is written to (< kRingSize)
    uint8_t pin_state = 0;  // 0 none, 1 pinned
    uint16_t pin_hits = 0;  // eligible pairs seen after the pinned one
    uint32_t next_seq = 1;
    BootRecord ring[kRingSize];
    BootRecord pin[kPinSize];  // [0] armed predecessor, [1] the candidate boot
};

struct Snapshot {
    History history = History::Empty;
    bool has_current = false;
    BootRecord current;
    SaveState current_saved = SaveState::Pending;  // is `current` on flash
    esp_err_t current_err = ESP_OK;
    // `state` is the last history confirmed on flash, never an unconfirmed
    // attempt; `stored` and `pin_stored` say whether flash may differ.
    Stored stored = Stored::Unknown;
    Stored pin_stored = Stored::Unknown;
    esp_err_t pin_err = ESP_OK;  // error of the last failed pin write this boot
    State state;  // ring in storage order; use ring_at() for oldest-first
};

// Outcome of clear_pin().
enum class ClearPin : uint8_t {
    Cleared,       // the cleared pin was saved
    AlreadyEmpty,  // no pin on flash: nothing written
    Unavailable,   // the history could not be read: nothing written
    Failed,        // nothing written (NVS open failed); pin unchanged
    Uncertain,     // the write failed; flash holds the old or the cleared pin
    NotPersistent, // settings store not on flash (#461): nothing written
};

struct ClearResult {
    ClearPin pin = ClearPin::Failed;
    esp_err_t err = ESP_OK;
};

// --- Pure helpers (no NVS) ---------------------------------------------------

// The pin rule. `cur` is a candidate only if it is an HP-core watchdog reset
// (raw 0x07 with IDF reason ESP_RST_WDT) that found the marker register zero,
// and both it and `prev` booted an accepted image (OTA state valid or
// undefined, read successfully), and `prev` really armed the marker, booted
// the same image from the same slot, and is the record saved just before it.
bool pin_eligible(const BootRecord& prev, const BootRecord& cur);

// Append `rec` (seq assigned from st.next_seq) and apply the pin rule.
// Returns true if the pin changed (new pin or pin_hits incremented).
bool append(State& st, BootRecord rec, BootRecord* stored = nullptr);

// Ring entry `i` in oldest-first order, i < st.ring_len.
const BootRecord& ring_at(const State& st, int i);

// Encode/decode the NVS blob (little-endian, CRC-16/CCITT over the header
// bytes 0..13 and every record). decode() validates version, record size,
// lengths, indices and the CRC; on failure it leaves `out` untouched.
void encode(const State& st, uint8_t out[kBlobSize]);
bool decode(const uint8_t* buf, size_t len, State* out);

// --- Persistent store ----------------------------------------------------------

// Load the history, append `rec`, apply the pin rule and save, once per boot.
// Never blocks boot on failure; the outcome is reported through snapshot().
// If the stored history can't be read (NVS error other than "not found"),
// nothing is written so a transient error can't destroy it.
// persistent=false (#461 RAM/Defaults mode): NVS is neither read nor written;
// the record is kept in RAM and history reports NotPersistent.
void store_boot(const BootRecord& rec, bool persistent = true);

// Consistent copy of the current state (short lock, no flash I/O).
void snapshot(Snapshot* out);

// Clear the pinned pair (only POST /api/brownout/clear calls this). The ring
// is kept. A pin known to be absent is not rewritten. On Cleared the boot's
// own record is on flash too (the write carries the whole history).
// persistent=false (#461): refuses with NotPersistent, nothing written.
ClearResult clear_pin(bool persistent = true);

// Body and HTTP status for POST /api/brownout/clear. `counters_err` is
// boot_stats_clear()'s result. 200 only when both the counters and the pin
// are known clear on flash; otherwise 500 with what did and didn't clear.
int format_clear_response(esp_err_t counters_err, const ClearResult& pin, char* buf, size_t n);

// POST /api/brownout/clear while the settings store is not on flash (#461):
// neither the counters nor the pin are touched. Body and HTTP status (409).
int format_not_persistent_response(char* buf, size_t n);

const char* clear_pin_name(ClearPin p);

// Host tests only: forget all RAM state.
void reset_for_test();

}  // namespace boot_evidence
