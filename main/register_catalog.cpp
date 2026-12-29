#include "register_catalog.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "macon_catalog.h"
#include "macon_fields.h"

namespace regcat {

namespace {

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
    arctic::CatalogRegister r;
    for (size_t i = 0; arctic::catalog_register_at(i, &r); ++i) {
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
    arctic::CatalogBit b;
    for (size_t i = 0; arctic::catalog_bit_at(i, &b); ++i) {
        o.add("%s{\"addr\":%u,\"bit\":%u,\"name\":", first ? "" : ",", (unsigned)b.addr, (unsigned)b.bit);
        first = false;
        o.str(b.name);
        if (b.code) {
            o.add(",\"code\":");
            o.str(b.code);
        }
        o.add("}");
    }
    // Capture frames: mask bit 0 = the holding poll answered, bit 1 = the
    // telemetry poll (main/tuya/macon_master.cpp).
    const arctic::CatalogSpan h = arctic::catalog_window(arctic::CatalogWindow::Holding);
    const arctic::CatalogSpan t = arctic::catalog_window(arctic::CatalogWindow::Telemetry);
    o.add("],\"windows\":[{\"bit\":1,\"base\":%u,\"count\":%u},{\"bit\":0,\"base\":%u,\"count\":%u}]}",
          (unsigned)t.first, (unsigned)t.count, (unsigned)h.first, (unsigned)h.count);
    return o.ok();
}

}  // namespace regcat
