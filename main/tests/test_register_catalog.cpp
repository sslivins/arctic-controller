// Register catalog (#454): what the fault report uses to name a capture's
// registers. Names only for verified fields; the flag bits the firmware
// states match arctic-macon's own flag map; every (addr, bit) once; the
// original `fields` section keeps its shape; and the whole response, sent
// through the real fault-capture transport on a server thread, stops within
// the list budget however slowly the client reads.

#include "register_catalog.h"

#include "fc_transport.h"
#include "macon_faults.h"
#include "macon_fields.h"
#include "macon_image.h"
#include "macon_registers.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <utility>

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

namespace {

bool append(void* ctx, const char* buf, size_t len)
{
    static_cast<std::string*>(ctx)->append(buf, len);
    return true;
}

std::string body()
{
    std::string s;
    CHECK(regcat::write_json(append, &s));
    return s;
}

// Each flag bit, set alone on a cleared image, is the only bit that the
// library sets.
void test_flag_bits_match_library()
{
    CHECK(regcat::kFlagBitCount == 6);
    for (size_t i = 0; i < regcat::kFlagBitCount; ++i) {
        const regcat::FlagBit& f = regcat::kFlagBits[i];
        arctic::MaconImage img;
        img.fill_baseline();
        img.set_flag(static_cast<arctic::MaconFlag>(f.flag), true);
        uint16_t v = 0;
        CHECK(img.get_register(f.addr, &v));
        CHECK(v == (uint16_t)(1u << f.bit));
        uint16_t base = 0;
        static uint16_t regs[256];
        const uint16_t n = img.raw(&base, regs, 256);
        for (uint16_t k = 0; k < n; ++k) {
            if (base + k == f.addr) continue;
            if (regs[k] != 0) {
                std::fprintf(stderr, "flag %u also set @%u\n", (unsigned)f.flag, (unsigned)(base + k));
                ++g_failures;
            }
        }
    }
}

void test_registers()
{
    regcat::RegisterEntry r;
    size_t named = 0, total = 0;
    std::set<uint16_t> seen;
    for (size_t i = 0; regcat::register_at(i, &r); ++i) {
        ++total;
        CHECK(seen.insert(r.addr).second);
        CHECK(r.addr < arctic::HOLDING_FIRST + arctic::HOLDING_COUNT);
        const arctic::RegisterInfo* ri = arctic::register_lookup(r.addr);
        CHECK(ri != nullptr);
        if (ri) {
            CHECK(r.scale == ri->scale);
            CHECK(r.is_signed == ri->is_signed);
        }
        if (r.name) {
            ++named;
            // Named only if it backs a verified numeric field.
            bool backed = false;
            for (size_t k = 0; k < arctic::MACON_FIELDS_COUNT; ++k) {
                const arctic::MaconFieldDesc& d = arctic::MACON_FIELDS[k];
                if (d.kind == arctic::MaconFieldKind::Number && d.verified &&
                    arctic::macon_field_address(d.field) == r.addr)
                    backed = true;
            }
            CHECK(backed);
        } else {
            CHECK(r.unit == nullptr && r.code == nullptr);
        }
    }
    CHECK(total >= 30);
    CHECK(named >= 15);
    // Spot checks the report's chart depends on.
    auto find = [](uint16_t addr, regcat::RegisterEntry* out) {
        for (size_t i = 0; regcat::register_at(i, out); ++i)
            if (out->addr == addr) return true;
        return false;
    };
    CHECK(find(44, &r) && r.name && std::string(r.code) == "A3" && r.is_signed && r.scale == 1.0f);   // suction
    CHECK(find(47, &r) && r.scale == 10.0f && !r.is_signed);                                            // main EEV
    CHECK(find(51, &r) && r.scale == 10.0f);                                                            // DC bus
    // Bitfield registers carry no name: the report lists their bits.
    CHECK(find(35, &r) && r.name == nullptr);
    CHECK(find(36, &r) && r.name == nullptr);
    // Not in arctic-macon: absent, so the report shows it as Undocumented.
    CHECK(!find(3, &r));
    CHECK(!find(99, &r));
}

void test_bits_unique_and_named()
{
    regcat::BitEntry b;
    std::set<std::pair<uint16_t, uint8_t>> seen;
    bool p06 = false, defrost = false;
    for (size_t i = 0; regcat::bit_at(i, &b); ++i) {
        CHECK(b.bit < 8);
        CHECK(b.name && *b.name);
        CHECK(seen.insert({b.addr, b.bit}).second);
        if (b.code && std::string(b.code) == "P06") p06 = true;
        if (b.addr == 36 && b.bit == 1) defrost = true;
    }
    CHECK(p06);
    CHECK(defrost);
    // @36 bit 0 (lockout latch, field-observed only) is not claimed.
    CHECK(seen.count({36, 0}) == 0);
}

void test_json_shape()
{
    const std::string s = body();
    // The original contract, byte for byte for one entry.
    CHECK(s.rfind("{\"fields\":{\"temperatures.tank\":{\"code\":\"o1\",\"unit\":\"C\",\"min\":-128,\"max\":127},", 0) == 0);
    CHECK(s.find("\"readings.power_consumption\":{\"code\":\"A9\",\"unit\":\"W\"") != std::string::npos);
    CHECK(s.find("\"registers\":[{\"addr\":") != std::string::npos);
    CHECK(s.find("{\"addr\":44,\"scale\":1,\"signed\":true,\"name\":\"Suction Temp\",\"code\":\"A3\",\"unit\":\"\xC2\xB0" "C\"}") !=
          std::string::npos);
    CHECK(s.find("\"windows\":[{\"bit\":1,\"base\":0,\"count\":50},{\"bit\":0,\"base\":50,\"count\":58}]}") !=
          std::string::npos);
    CHECK(s.back() == '}');
    // Balanced and quote-safe (a cheap structural check; the device test
    // parses it for real).
    int depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (in_str) {
            if (c == '\\') ++i;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') --depth;
        CHECK(depth >= 0);
    }
    CHECK(depth == 0 && !in_str);
    std::printf("register_catalog: body %zu bytes\n", s.size());
}

// The firmware's FcIo with a fake socket (as test_fc_transport.cpp).
struct SimIo {
    int64_t t = 0;
    fct::Budget budget;
    size_t per_call = 1 << 20;
    int64_t call_us = 1000;
    std::string got;

    int send(const char* b, size_t n)
    {
        if (per_call == 0) {
            t += fct::kWritableWaitUs;
            return 0;
        }
        t += call_us;
        size_t k = n < per_call ? n : per_call;
        if (k > fct::kCallBytes) k = fct::kCallBytes;
        got.append(b, k);
        return (int)k;
    }
    int64_t now() const { return t; }
    const char* stop() const { return budget.stop(t, false, false); }
};
using Writer = fct::Writer<SimIo>;

bool to_writer(void* ctx, const char* buf, size_t len)
{
    return static_cast<Writer*>(ctx)->chunk(buf, len);
}

// As the firmware's DiagJsonStream: pieces gather in a buffer that goes out
// as one chunk when the next piece doesn't fit.
struct Buffered {
    Writer* w;
    std::string buf;
    static bool emit(void* ctx, const char* b, size_t n)
    {
        auto* self = static_cast<Buffered*>(ctx);
        if (self->buf.size() + n > 1024 && !self->flush()) return false;
        self->buf.append(b, n);
        return true;
    }
    bool flush()
    {
        const bool ok = buf.empty() || w->chunk(buf.data(), buf.size());
        buf.clear();
        return ok;
    }
};

// A client that trickles one byte per 90 ms, or takes nothing at all: the
// response stops on the deadline, not when the client lets it.
void test_deadline()
{
    for (size_t per_call : {(size_t)1, (size_t)0}) {
        SimIo io;
        io.budget = {0, false, fct::kListBudgetUs};
        io.per_call = per_call;
        io.call_us = 90'000;
        Writer w(io);
        const bool ok = w.begin("200 OK", "application/json") && regcat::write_json(to_writer, &w);
        CHECK(!ok);
        CHECK(w.reason() && std::strcmp(w.reason(), "timeout") == 0);
        CHECK(io.t <= fct::kListBudgetUs + (io.call_us > fct::kWritableWaitUs ? io.call_us : fct::kWritableWaitUs));
    }
    // A normal client gets all of it, well inside the budget.
    SimIo io;
    io.budget = {0, false, fct::kListBudgetUs};
    Writer w(io);
    Buffered bw{&w, {}};
    CHECK(w.begin("200 OK", "application/json") && regcat::write_json(Buffered::emit, &bw) && bw.flush() &&
          w.chunk(nullptr, 0));
    CHECK(io.t < fct::kListBudgetUs / 10);
    CHECK(io.got.find("\"windows\":") != std::string::npos);
}

}  // namespace

int main()
{
    test_flag_bits_match_library();
    test_registers();
    test_bits_unique_and_named();
    test_json_shape();
    test_deadline();
    if (g_failures) {
        std::fprintf(stderr, "register_catalog: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("register_catalog: all passed\n");
    return 0;
}
