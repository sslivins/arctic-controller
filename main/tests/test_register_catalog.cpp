// Register catalog (#454): what the fault report uses to name a capture's
// registers. The JSON lists exactly arctic-macon's catalog (whose own tests
// check the names, bits and windows); the original `fields` section keeps
// its shape; and the whole response, sent through the real fault-capture
// transport on a server thread, stops within the list budget however slowly
// the client reads.

#include "register_catalog.h"

#include "fc_transport.h"
#include "macon_catalog.h"

#include <cstdio>
#include <cstring>
#include <string>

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

size_t count(const std::string& s, const std::string& what, size_t from, size_t to)
{
    size_t n = 0;
    for (size_t p = s.find(what, from); p != std::string::npos && p < to; p = s.find(what, p + 1)) ++n;
    return n;
}

// Every library register and bit, once each, in its section.
void test_lists_the_library_catalog()
{
    const std::string s = body();
    const size_t regs = s.find("\"registers\":["), bits = s.find("\"bits\":["), wins = s.find("\"windows\":[");
    CHECK(regs != std::string::npos && bits != std::string::npos && wins != std::string::npos);
    CHECK(regs < bits && bits < wins);
    size_t nr = 0, nb = 0, named = 0;
    arctic::CatalogRegister r;
    for (; arctic::catalog_register_at(nr, &r); ++nr) {
        char key[48];
        std::snprintf(key, sizeof(key), "{\"addr\":%u,", (unsigned)r.addr);
        CHECK(count(s, key, regs, bits) == 1);
        if (r.name) ++named;
    }
    arctic::CatalogBit b;
    for (; arctic::catalog_bit_at(nb, &b); ++nb) {
        char key[48];
        std::snprintf(key, sizeof(key), "{\"addr\":%u,\"bit\":%u,", (unsigned)b.addr, (unsigned)b.bit);
        CHECK(count(s, key, bits, wins) == 1);
    }
    CHECK(nr >= 30 && nb >= 10);
    CHECK(count(s, "{\"addr\":", regs, bits) == nr);
    CHECK(count(s, "{\"addr\":", bits, wins) == nb);
    CHECK(count(s, "\"name\":", regs, bits) == named);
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
    test_lists_the_library_catalog();
    test_json_shape();
    test_deadline();
    if (g_failures) {
        std::fprintf(stderr, "register_catalog: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("register_catalog: all passed\n");
    return 0;
}
