#include "register_catalog.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "macon_faults.h"
#include "macon_fields.h"
#include "macon_image.h"
#include "macon_registers.h"

namespace regcat {

namespace {

using arctic::MaconFlag;

constexpr uint16_t kFirstAddr = arctic::TELEMETRY_FIRST;
constexpr uint16_t kEndAddr = arctic::HOLDING_FIRST + arctic::HOLDING_COUNT;
static_assert(arctic::TELEMETRY_FIRST + arctic::TELEMETRY_COUNT == arctic::HOLDING_FIRST,
              "the two read windows are contiguous");

// Live-field keys of the original catalog (unchanged since 3.x).
struct FieldKey {
    const char* key;
    const char* field;
};
const FieldKey kFieldKeys[] = {
    {"temperatures.tank", "water_tank_temp"},
    {"temperatures.outlet", "outlet_water_temp"},
    {"temperatures.inlet", "inlet_water_temp"},
    {"temperatures.outdoor", "outdoor_ambient_temp"},
    {"temperatures.discharge", "discharge_temp"},
    {"temperatures.suction", "suction_temp"},
    {"temperatures.outdoor_coil", "outdoor_coil_temp"},
    {"temperatures.indoor_coil", "indoor_coil_temp"},
    {"temperatures.ipm", "ipm_temp"},
    {"readings.compressor_freq", "compressor_freq"},
    {"readings.fan_rpm", "fan_speed"},
    {"readings.ac_voltage", "ac_voltage"},
    {"readings.ac_current", "ac_current"},
    {"readings.dc_voltage", "dc_voltage"},
    {"readings.primary_eev", "primary_eev"},
    {"readings.aux_eev", "aux_eev"},
    {"readings.power_consumption", "realtime_power"},
};

// Is `addr` the single register behind a verified named numeric field?
const arctic::MaconFieldDesc* verified_field_at(uint16_t addr)
{
    for (size_t i = 0; i < arctic::MACON_FIELDS_COUNT; ++i) {
        const arctic::MaconFieldDesc& d = arctic::MACON_FIELDS[i];
        if (d.kind != arctic::MaconFieldKind::Number || !d.verified) continue;
        if (arctic::macon_field_address(d.field) == addr) return &d;
    }
    return nullptr;
}

bool describe(uint16_t addr, RegisterEntry* out)
{
    const arctic::RegisterInfo* ri = arctic::register_lookup(addr);
    if (ri == nullptr) return false;
    const arctic::MaconFieldDesc* d = verified_field_at(addr);
    out->addr = addr;
    out->name = d ? ri->name : nullptr;
    out->code = d ? d->oem_code : nullptr;
    out->unit = d ? ri->unit : nullptr;
    out->scale = ri->scale;
    out->is_signed = ri->is_signed;
    return true;
}

// Bits in order: the fault table, then the run-state flags; an (addr, bit)
// already listed is skipped. Index n counts only the bits that are kept.
bool raw_bit(size_t j, BitEntry* out)
{
    if (j < arctic::MACON_FAULT_BITS_COUNT) {
        const arctic::MaconFaultBit& f = arctic::MACON_FAULT_BITS[j];
        *out = {f.reg, f.bit, f.label, f.code};
        return true;
    }
    j -= arctic::MACON_FAULT_BITS_COUNT;
    if (j < kFlagBitCount) {
        *out = {kFlagBits[j].addr, kFlagBits[j].bit, kFlagBits[j].name, nullptr};
        return true;
    }
    return false;
}

bool duplicate_before(size_t j, const BitEntry& b)
{
    BitEntry e;
    for (size_t k = 0; k < j && raw_bit(k, &e); ++k) {
        if (e.addr == b.addr && e.bit == b.bit) return true;
    }
    return false;
}

// Small formatted pieces through a stack buffer. Stops at the first failed
// emit.
class Out {
public:
    Out(EmitFn emit, void* ctx) : emit_(emit), ctx_(ctx) {}

    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (!ok_) return;
        char buf[160];
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n < 0 || (size_t)n >= sizeof(buf)) {
            ok_ = false;   // a piece never exceeds the buffer: a bug, not data
            return;
        }
        ok_ = emit_(ctx_, buf, (size_t)n);
    }

    // A JSON string, or null. Library strings are ASCII or UTF-8 literals;
    // quotes, backslashes and control characters are escaped all the same.
    void str(const char* s)
    {
        if (!ok_) return;
        if (s == nullptr) {
            add("null");
            return;
        }
        char buf[96];
        size_t n = 0;
        buf[n++] = '"';
        for (const char* p = s; *p; ++p) {
            if (n + 8 >= sizeof(buf)) {
                ok_ = emit_(ctx_, buf, n);
                if (!ok_) return;
                n = 0;
            }
            const unsigned char c = (unsigned char)*p;
            if (c == '"' || c == '\\') {
                buf[n++] = '\\';
                buf[n++] = (char)c;
            } else if (c < 0x20) {
                n += (size_t)snprintf(buf + n, sizeof(buf) - n, "\\u%04x", c);
            } else {
                buf[n++] = (char)c;
            }
        }
        buf[n++] = '"';
        ok_ = emit_(ctx_, buf, n);
    }

    bool ok() const { return ok_; }

private:
    EmitFn emit_;
    void* ctx_;
    bool ok_ = true;
};

}  // namespace

// Wire bits of the run-state flags (arctic-macon's flag map, which it keeps
// private). The native test proves each one with MaconImage::set_flag, so a
// library change fails the build's tests instead of mislabelling a bit.
const FlagBit kFlagBits[] = {
    {(uint8_t)MaconFlag::Defrost, 36, 1, "Defrost"},
    {(uint8_t)MaconFlag::Cooling, 36, 2, "Cooling (reversing valve)"},
    {(uint8_t)MaconFlag::Fan, 36, 4, "Fan running"},
    {(uint8_t)MaconFlag::CompressorIcon, 37, 2, "Compressor icon"},
    {(uint8_t)MaconFlag::Pump, 37, 3, "Water pump running"},
    {(uint8_t)MaconFlag::UnitOn, 57, 5, "Unit on"},
};
const size_t kFlagBitCount = sizeof(kFlagBits) / sizeof(kFlagBits[0]);

bool register_at(size_t i, RegisterEntry* out)
{
    size_t k = 0;
    for (uint16_t a = kFirstAddr; a < kEndAddr; ++a) {
        if (!describe(a, out)) continue;
        if (k++ == i) return true;
    }
    return false;
}

bool bit_at(size_t i, BitEntry* out)
{
    size_t k = 0;
    for (size_t j = 0; raw_bit(j, out); ++j) {
        if (duplicate_before(j, *out)) continue;
        if (k++ == i) return true;
    }
    return false;
}

bool write_json(EmitFn emit, void* ctx)
{
    Out o(emit, ctx);
    o.add("{\"fields\":{");
    bool first = true;
    for (const FieldKey& m : kFieldKeys) {
        const arctic::MaconFieldDesc* d = arctic::macon_field_find(m.field);
        if (d == nullptr) continue;
        o.add("%s\"%s\":{\"code\":", first ? "" : ",", m.key);
        first = false;
        o.str(d->oem_code);
        o.add(",\"unit\":");
        o.str(d->unit);
        o.add(",\"min\":%ld,\"max\":%ld}", (long)d->min, (long)d->max);
    }
    o.add("},\"registers\":[");
    first = true;
    RegisterEntry r;
    for (uint16_t a = kFirstAddr; a < kEndAddr; ++a) {
        if (!describe(a, &r)) continue;
        // Scales are 1, 10 or 100 (exact in %g).
        o.add("%s{\"addr\":%u,\"scale\":%g,\"signed\":%s", first ? "" : ",", (unsigned)r.addr, (double)r.scale,
              r.is_signed ? "true" : "false");
        first = false;
        if (r.name) {
            o.add(",\"name\":");
            o.str(r.name);
        }
        if (r.code) {
            o.add(",\"code\":");
            o.str(r.code);
        }
        if (r.unit) {
            o.add(",\"unit\":");
            o.str(r.unit);
        }
        o.add("}");
    }
    o.add("],\"bits\":[");
    first = true;
    BitEntry b;
    for (size_t j = 0; raw_bit(j, &b); ++j) {
        if (duplicate_before(j, b)) continue;
        o.add("%s{\"addr\":%u,\"bit\":%u,\"name\":", first ? "" : ",", (unsigned)b.addr, (unsigned)b.bit);
        first = false;
        o.str(b.name);
        if (b.code) {
            o.add(",\"code\":");
            o.str(b.code);
        }
        o.add("}");
    }
    // Capture frames: mask bit 1 = the telemetry window answered, bit 0 =
    // the holding window (main/tuya/macon_master.cpp).
    o.add("],\"windows\":[{\"bit\":1,\"base\":%u,\"count\":%u},{\"bit\":0,\"base\":%u,\"count\":%u}]}",
          (unsigned)arctic::TELEMETRY_FIRST, (unsigned)arctic::TELEMETRY_COUNT, (unsigned)arctic::HOLDING_FIRST,
          (unsigned)arctic::HOLDING_COUNT);
    return o.ok();
}

}  // namespace regcat
