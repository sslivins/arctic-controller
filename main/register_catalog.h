#pragma once

// GET /api/heatpump/catalog body (#454).
//
// `fields` is the long-standing contract (live-field key -> OEM code, unit,
// range) and keeps its shape. The fault report adds three sections from
// arctic-macon's register catalog (macon_catalog.h) that let a capture's raw
// registers be shown by name:
//
//   registers  every register the library describes: address, scale, sign;
//              name, unit and OEM code only where it backs a verified field.
//   bits       named single bits (the fault table and the run-state flags).
//   windows    each capture frame `mask` bit and the poll window it reports:
//              bit 0 the holding poll, bit 1 the telemetry poll.
//
// Built from const tables at request time: no RAM tables, nothing
// allocated. Pure (no ESP-IDF), so the host tests run the real thing.

#include <cstddef>

namespace regcat {

// Sends one piece of the body. Returns false once the response must stop
// (client gone, budget spent); the writer then sends nothing more.
using EmitFn = bool (*)(void* ctx, const char* buf, size_t len);

// Writes the whole JSON object. Returns false if an emit failed.
bool write_json(EmitFn emit, void* ctx);

}  // namespace regcat
