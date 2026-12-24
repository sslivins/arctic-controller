#include "ota_gate.h"

#include "esp_rom_crc.h"

namespace fc {

bool ota_entry_valid(const OtaSelectEntry& e) {
    if (e.ota_seq == 0xFFFFFFFFu) return false;
    // Same check as the bootloader's bootloader_common_ota_select_crc().
    const uint32_t crc = esp_rom_crc32_le(UINT32_MAX, (const uint8_t*)&e.ota_seq, 4);
    return crc == e.crc;
}

bool ota_entry_selectable(const OtaSelectEntry& e) {
    // bootloader_common_ota_select_valid(): a CRC-valid entry that was
    // rejected (INVALID / ABORTED) never selects a slot, so a newer rejected
    // record must not shadow the older valid one the bootloader runs.
    return ota_entry_valid(e) && e.ota_state != kOtaImgInvalid && e.ota_state != kOtaImgAborted;
}

GateState ota_gate_evaluate(const GateInput& in) {
    if (!in.read_ok) return GateState::OtadataError;
    if (in.all_erased) {
        return in.running_slot == 0 ? GateState::UsbInitial : GateState::OtadataMismatch;
    }
    const bool v0 = ota_entry_selectable(in.entry[0]);
    const bool v1 = ota_entry_selectable(in.entry[1]);
    if (!v0 && !v1) {
        // Only rejected records: the bootloader would fall back to a
        // factory/first slot; never ours to vouch for.
        if (ota_entry_valid(in.entry[0]) || ota_entry_valid(in.entry[1])) return GateState::OtaState;
        return GateState::OtadataCorrupt;
    }
    const OtaSelectEntry* e = nullptr;
    if (v0 && v1) e = in.entry[0].ota_seq >= in.entry[1].ota_seq ? &in.entry[0] : &in.entry[1];
    else e = v0 ? &in.entry[0] : &in.entry[1];
    const int slot = (int)((e->ota_seq - 1) % 2);
    if (in.running_slot < 0 || slot != in.running_slot) return GateState::OtadataMismatch;
    switch (e->ota_state) {
        case kOtaImgValid:
            return GateState::Valid;
        case kOtaImgNew:
        case kOtaImgPendingVerify:
        case kOtaImgUndefined:
            return GateState::PendingVerify;
        default:
            return GateState::OtaState;
    }
}

bool ota_gate_open(GateState s) {
    return s == GateState::UsbInitial || s == GateState::Valid;
}

bool ota_gate_retry(GateState s) {
    return s == GateState::PendingVerify || s == GateState::Unknown;
}

const char* ota_gate_name(GateState s) {
    switch (s) {
        case GateState::UsbInitial: return "usb_initial";
        case GateState::Valid: return "valid";
        case GateState::OtadataError: return "otadata_error";
        case GateState::OtadataCorrupt: return "otadata_corrupt";
        case GateState::PendingVerify: return "pending_verify";
        case GateState::OtaState: return "ota_state";
        case GateState::OtadataMismatch: return "otadata_mismatch";
        default: return "unknown";
    }
}

}  // namespace fc
