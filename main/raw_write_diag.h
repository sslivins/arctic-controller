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

// EVENT_REGISTER_WRITTEN payload: addr in bits 24..31, old value in 16..23,
// written value in 8..15, bus result (arctic::MaconResult) in bits 0..6, bit 7
// set when the old value was unknown.
inline uint32_t event_payload(uint16_t addr, bool old_known, uint8_t old_value,
                              uint8_t value, unsigned result)
{
    return ((uint32_t)(addr & 0xFF) << 24) | ((uint32_t)old_value << 16) |
           ((uint32_t)value << 8) | (old_known ? 0u : 0x80u) | (result & 0x7Fu);
}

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

inline uint16_t event_addr(uint32_t p) { return (uint16_t)(p >> 24); }
inline bool event_old_known(uint32_t p) { return (p & 0x80u) == 0; }
inline uint8_t event_old(uint32_t p) { return (uint8_t)(p >> 16); }
inline uint8_t event_value(uint32_t p) { return (uint8_t)(p >> 8); }
inline unsigned event_result(uint32_t p) { return p & 0x7Fu; }

}  // namespace raw_write_diag
