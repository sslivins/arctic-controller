#pragma once

// GET /api/heatpump/catalog body (#454).
//
// `fields` is the long-standing contract (live-field key -> OEM code, unit,
// range) and keeps its shape. The fault report adds three sections that let
// a capture's raw registers be shown by name:
//
//   registers  one entry per register arctic-macon describes: wire address,
//              scale and sign for every one; a name, unit and OEM code only
//              where the register backs a verified named field.
//   bits       named single bits: the fault bits and the run-state flags.
//              (addr, bit) is unique.
//   windows    the two read windows and the capture frame `mask` bit that
//              says each one answered.
//
// Everything is built from arctic-macon's const tables at request time: no
// RAM tables, nothing allocated. Pure (no ESP-IDF), so the host tests run
// the real thing.

#include <cstddef>
#include <cstdint>

namespace regcat {

// Sends one piece of the body. Returns false once the response must stop
// (client gone, budget spent); the writer then sends nothing more.
using EmitFn = bool (*)(void* ctx, const char* buf, size_t len);

// Writes the whole JSON object. Returns false if an emit failed.
bool write_json(EmitFn emit, void* ctx);

struct RegisterEntry {
    uint16_t addr;
    const char* name;   // nullptr: not a verified named field
    const char* code;   // OEM display code ("A3"), or nullptr
    const char* unit;   // "°C", "Hz", ... or nullptr
    float scale;        // display = raw * scale
    bool is_signed;     // one-byte register: raw > 127 is negative
};

struct BitEntry {
    uint16_t addr;
    uint8_t bit;
    const char* name;
    const char* code;   // fault code ("P06"), or nullptr for a flag
};

// Iteration, for the writer and the tests. Index past the end: false.
bool register_at(size_t i, RegisterEntry* out);
bool bit_at(size_t i, BitEntry* out);

// The run-state flags' wire bits, as the firmware states them. The native
// test checks each one against arctic-macon's MaconImage::set_flag.
struct FlagBit {
    uint8_t flag;   // arctic::MaconFlag
    uint16_t addr;
    uint8_t bit;
    const char* name;
};
extern const FlagBit kFlagBits[];
extern const size_t kFlagBitCount;

}  // namespace regcat
