/*
 * Capture gate: may the fault capture writer mutate the capture region on
 * this boot?
 *
 * It opens only on positive evidence that the running image is the committed
 * one, read straight from otadata:
 *   - otadata is the initial all-0xFF pattern (a fresh USB flash) and we run
 *     from ota_0, or
 *   - the highest selectable otadata entry (CRC-valid, not INVALID/ABORTED,
 *     as the bootloader picks it) selects the running slot and is VALID.
 * Any read error, corruption, pending/aborted state or slot mismatch keeps it
 * closed. Pure logic: the ESP glue (fault_capture.cpp) reads the partition.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fc {

// Mirrors esp_ota_select_entry_t (32 bytes).
struct OtaSelectEntry {
    uint32_t ota_seq;
    uint8_t seq_label[20];
    uint32_t ota_state;
    uint32_t crc;
};
static_assert(sizeof(OtaSelectEntry) == 32, "esp_ota_select_entry_t layout");

// esp_ota_img_states_t values.
enum : uint32_t {
    kOtaImgNew = 0x0,
    kOtaImgPendingVerify = 0x1,
    kOtaImgValid = 0x2,
    kOtaImgInvalid = 0x3,
    kOtaImgAborted = 0x4,
    kOtaImgUndefined = 0xFFFFFFFFu,
};

enum class GateState : uint8_t {
    Unknown = 0,          // not evaluated yet
    UsbInitial,           // open: initial otadata, running ota_0
    Valid,                // open: committed image
    OtadataError,         // closed for the boot: read/find error
    OtadataCorrupt,       // closed: no valid entry and not the initial pattern
    PendingVerify,        // closed, re-evaluated: NEW / PENDING_VERIFY / UNDEFINED
    OtaState,             // closed: INVALID / ABORTED
    OtadataMismatch,      // closed: entry selects the other slot (or initial on ota_1)
};

struct GateInput {
    bool read_ok;                // partition found and both sectors read
    bool all_erased;             // all 8192 bytes are 0xFF
    OtaSelectEntry entry[2];     // at 0x0 and 0x1000
    int running_slot;            // 0 = ota_0, 1 = ota_1, -1 = other (factory)
};

GateState ota_gate_evaluate(const GateInput& in);
bool ota_gate_open(GateState s);
// Re-evaluation helps only for PendingVerify; every other closed state is
// final for the boot.
bool ota_gate_retry(GateState s);
const char* ota_gate_name(GateState s);
bool ota_entry_valid(const OtaSelectEntry& e);        // CRC + not erased
bool ota_entry_selectable(const OtaSelectEntry& e);   // valid and not INVALID/ABORTED

}  // namespace fc
