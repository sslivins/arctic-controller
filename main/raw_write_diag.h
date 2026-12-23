/*
 * Arctic Heat Pump Controller
 * Diagnostic single-register write (PUT /api/heatpump/raw-write).
 *
 * Header-only, pure logic so the native tests can check it: the address
 * allowlist, body validation and the event payload. The HTTP handler and the
 * bus write live in api_server.cpp / tuya/macon_master.cpp.
 */
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#include "macon_link.h"  // arctic::MaconResult

namespace raw_write_diag {

// Wire addresses (@N) the endpoint may write. Nothing else, whatever the key.
constexpr uint16_t kAllowedAddrs[] = {35, 36, 37, 57};

inline bool addr_allowed(double addr)
{
    for (uint16_t a : kAllowedAddrs) {
        if (addr == (double)a) return true;
    }
    return false;
}

// Validate a parsed body. `has_*` say whether the field was present and a JSON
// number. Returns nullptr when valid (and fills the outputs), otherwise the
// 400 message.
inline const char* validate(bool has_addr, double addr, bool has_value, double value,
                            uint16_t* addr_out, uint8_t* value_out)
{
    if (!has_addr || !has_value) return "Body must be {\"addr\":N,\"value\":V} with numbers";
    if (!std::isfinite(addr) || !addr_allowed(addr)) return "addr not allowed (35, 36, 37 or 57)";
    if (!std::isfinite(value) || value < 0 || value > 255 || value != std::floor(value)) {
        return "value must be a whole number 0-255";
    }
    *addr_out = (uint16_t)addr;
    *value_out = (uint8_t)value;
    return nullptr;
}

// ---- Event encoding --------------------------------------------------------
//
// The diagnostic build adds NO event type: v3.16.0 treats unknown type IDs as
// a corrupt journal tail, so a rollback would drop later history. The events
// are recorded as EVENT_PARAM_CHANGED with an AP byte no real parameter uses
// (real APs are 1..57), in the documented event_param_changed_pack layout
// (ap << 24 | from12 << 12 | to12), so v3.16.0 still decodes them (as an
// unknown "APn" change) and keeps every record.
//
//   register write: ap = 0x80 | addr, from = old byte (or -2048 = unknown),
//                   to = written byte | result << 8   (0..0x5FF, positive)
//   bus paused:     ap = 0xF0, from = 0, to = seconds requested (1..300)
//   bus resumed:    ap = 0xF1, from = 0, to = seconds paused
constexpr uint8_t kEvApRegisterBase = 0x80;
constexpr uint8_t kEvApBusPaused = 0xF0;
constexpr uint8_t kEvApBusResumed = 0xF1;
constexpr int kEvUnknown = -2048;  // == EVENT_PARAM_UNKNOWN

inline uint32_t ev_pack(uint8_t ap, int from, int to)
{
    return ((uint32_t)ap << 24) | (((uint32_t)from & 0xFFF) << 12) | ((uint32_t)to & 0xFFF);
}
inline int ev_sext12(uint32_t v) { return (v & 0x800) ? (int)(v & 0xFFF) - 0x1000 : (int)(v & 0xFFF); }
inline uint8_t ev_ap(uint32_t p) { return (uint8_t)(p >> 24); }
inline int ev_from(uint32_t p) { return ev_sext12(p >> 12); }
inline int ev_to(uint32_t p) { return ev_sext12(p); }

enum class DiagEvent { None, RegisterWritten, BusPaused, BusResumed };

// Which diagnostic event an EVENT_PARAM_CHANGED payload is (None = a real AP).
inline DiagEvent diag_kind(uint32_t p)
{
    const uint8_t ap = ev_ap(p);
    if (ap == kEvApBusPaused) return DiagEvent::BusPaused;
    if (ap == kEvApBusResumed) return DiagEvent::BusResumed;
    if (ap >= kEvApRegisterBase && ap < kEvApBusPaused) return DiagEvent::RegisterWritten;
    return DiagEvent::None;
}

inline uint32_t event_payload(uint16_t addr, bool old_known, uint8_t old_value,
                              uint8_t value, unsigned result)
{
    return ev_pack((uint8_t)(kEvApRegisterBase | (addr & 0x7F)),
                   old_known ? (int)old_value : kEvUnknown,
                   (int)value | (int)((result & 0x7u) << 8));
}
inline uint32_t pause_payload(uint32_t seconds) { return ev_pack(kEvApBusPaused, 0, (int)(seconds & 0x7FF)); }
inline uint32_t resume_payload(uint32_t seconds) { return ev_pack(kEvApBusResumed, 0, (int)(seconds & 0x7FF)); }

// Stable key for a bus result (arctic::MaconResult as an integer): "ack",
// "nak", "timeout", ...
inline const char* result_key(unsigned r)
{
    switch (static_cast<arctic::MaconResult>(r)) {
        case arctic::MaconResult::Ok:                  return "ack";
        case arctic::MaconResult::Nack:                return "nak";
        case arctic::MaconResult::NoResponse:          return "timeout";
        case arctic::MaconResult::BadResponse:         return "bad_response";
        case arctic::MaconResult::WriteFailed:         return "write_failed";
        case arctic::MaconResult::UnsupportedRegister: return "unsupported_register";
    }
    return "unknown";
}

// PUT /api/heatpump/diag/pause-polling: whole seconds, 1..kMaxPauseS.
constexpr uint32_t kMaxPauseS = 300;

inline const char* validate_pause(bool has_seconds, double seconds, uint32_t* seconds_out)
{
    if (!has_seconds) return "Body must be {\"seconds\":N} with a number";
    if (!std::isfinite(seconds) || seconds < 1 || seconds > kMaxPauseS ||
        seconds != std::floor(seconds)) {
        return "seconds must be a whole number 1-300";
    }
    *seconds_out = (uint32_t)seconds;
    return nullptr;
}

inline uint16_t event_addr(uint32_t p) { return (uint16_t)(ev_ap(p) & 0x7F); }
inline bool event_old_known(uint32_t p) { return ev_from(p) != kEvUnknown; }
inline uint8_t event_old(uint32_t p) { return (uint8_t)ev_from(p); }
inline uint8_t event_value(uint32_t p) { return (uint8_t)(ev_to(p) & 0xFF); }
inline unsigned event_result(uint32_t p) { return (unsigned)((ev_to(p) >> 8) & 0x7); }
inline uint32_t event_seconds(uint32_t p) { return (uint32_t)ev_to(p); }

// ---- Read-back -------------------------------------------------------------
//
// `after` is reported only when the poll window that contains the address
// decoded a response after the write (its success counter moved past the
// value captured under the bus mutex at the write). The wait ends at >= 2 s
// once that window refreshed, or at 3 s regardless.
constexpr int64_t kReadbackMinUs = 2000 * 1000;
constexpr int64_t kReadbackMaxUs = 3000 * 1000;

inline bool readback_refreshed(uint32_t window_ok_now, uint32_t window_ok_at_write)
{
    return window_ok_now != window_ok_at_write;
}
inline bool readback_done(int64_t waited_us, uint32_t window_ok_now, uint32_t window_ok_at_write)
{
    if (waited_us >= kReadbackMaxUs) return true;
    return waited_us >= kReadbackMinUs && readback_refreshed(window_ok_now, window_ok_at_write);
}

// ---- Pause -----------------------------------------------------------------
//
// One uninterrupted pause never exceeds kMaxPauseS: a call while paused may
// shorten the pause (or keep it), never extend it.
enum class PauseDecision { Start, Shorten, RejectExtend, RejectNotResumed };

// `resume_pending`: a previous pause has not yet been followed by a poll
// transmitted after its deadline (the bus is still silent). A new pause is
// refused then, so back-to-back pauses can never keep the bus silent past
// kMaxPauseS. Evaluated under the bus mutex.
inline PauseDecision pause_decide(int64_t now_us, int64_t current_until_us, bool resume_pending,
                                  uint32_t seconds)
{
    const int64_t want = now_us + (int64_t)seconds * 1000000;
    if (now_us >= current_until_us) {
        return resume_pending ? PauseDecision::RejectNotResumed : PauseDecision::Start;
    }
    return want > current_until_us ? PauseDecision::RejectExtend : PauseDecision::Shorten;
}

// ---- Bounded body read -----------------------------------------------------
enum class BodyVerdict { Ok, Incomplete, Timeout };

// After the read loop: late (past the absolute deadline, even if complete),
// incomplete (peer closed / error), or OK.
inline BodyVerdict body_verdict(size_t got, size_t content_len, int64_t now_us, int64_t deadline_us)
{
    if (now_us >= deadline_us) return BodyVerdict::Timeout;
    if (got < content_len) return BodyVerdict::Incomplete;
    return BodyVerdict::Ok;
}

// A request rejected before its body was read (401) closes the session
// rather than letting the server drain the body without a bound, unless the
// handler already consumed a small body within the deadline (then the session
// stays open so the 401 is not lost to a TCP reset).
inline bool close_after_reject(size_t content_len, bool drained) {
    return content_len > 0 && !drained;
}

}  // namespace raw_write_diag
