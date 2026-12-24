// Fault-capture response transport (#429 review, blocker 9): every byte of
// the download and list responses, headers included, goes out in bounded
// calls with the stop checked before each; the worker's budget starts at
// worker entry, before any wait on the writer task; a cleanly stopped
// response closes within a short grace; and the end-to-end bound on how long
// a queued request (a screenshot) waits behind a download holds whatever the
// client and the writer task do. Simulated clock and socket.

#include "bounded_send.h"
#include "fault_capture_handshake.h"
#include "fc_transport.h"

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

constexpr int64_t kQueueNever = INT64_MAX;

// The firmware's FcIo with a fake socket: a call takes up to `per_call`
// bytes (0: not writable within kWritableWaitUs) and costs `call_us`.
struct SimIo {
    int64_t t = 0;
    fct::Budget budget;
    int64_t queue_at = kQueueNever;   // a request queues for the worker here
    bool aborting = false;
    bool on_worker = true;
    size_t per_call = 1 << 20;
    int64_t call_us = 1000;
    size_t max_call = 0;
    int calls = 0;
    std::string got;

    int send(const char* b, size_t n) {
        ++calls;
        if (n > max_call) max_call = n;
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
    const char* stop() const {
        return budget.stop(t, on_worker && t >= queue_at, on_worker && aborting);
    }
};

using Writer = fct::Writer<SimIo>;

SimIo worker_io(int64_t t0) {
    SimIo io;
    io.t = t0;
    io.budget = {t0, true, INT64_MAX};
    return io;
}

bool is(const char* a, const char* b) { return a && b && std::strcmp(a, b) == 0; }

void test_budget_rules() {
    fct::Budget b{1000, true, INT64_MAX};
    CHECK(b.stop(1000, false, false) == nullptr);
    CHECK(b.stop(1000 + fct::kPreemptAfterUs - 1, true, false) == nullptr);   // within its share
    CHECK(is(b.stop(1000 + fct::kPreemptAfterUs, true, false), "preempted"));
    CHECK(b.stop(1000 + 60'000'000, false, false) == nullptr);                // nothing queued
    CHECK(is(b.stop(1000, false, true), "aborted"));                          // shutdown: at once
    fct::Budget list{0, false, fct::kListBudgetUs};
    CHECK(list.stop(fct::kListBudgetUs - 1, true, false) == nullptr);         // no queue to yield to
    CHECK(is(list.stop(fct::kListBudgetUs, false, false), "timeout"));
}

// The status line and headers are built here and sent like any other piece.
void test_headers_and_framing() {
    SimIo io = worker_io(0);
    Writer w(io);
    CHECK(w.begin("200 OK", "application/json", "Access-Control-Allow-Origin: *\r\n"));
    CHECK(w.chunk("[1,2]", 5));
    CHECK(w.chunk(nullptr, 0));
    CHECK(io.got ==
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nAccess-Control-Allow-Origin: *\r\n"
          "Transfer-Encoding: chunked\r\n\r\n5\r\n[1,2]\r\n0\r\n\r\n");

    SimIo e = worker_io(0);
    Writer we(e);
    CHECK(we.reply("503 Service Unavailable", "Retry-After: 5\r\n", "{\"error\":\"busy\"}"));
    CHECK(e.got ==
          "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nRetry-After: 5\r\n"
          "Transfer-Encoding: chunked\r\n\r\n10\r\n{\"error\":\"busy\"}\r\n0\r\n\r\n");
}

// A call never carries more than kCallBytes (one TLS record that a writable
// socket takes whole).
void test_calls_capped() {
    SimIo io = worker_io(0);
    Writer w(io);
    const std::string big(10000, 'x');
    CHECK(w.begin("200 OK", "application/json"));
    CHECK(w.chunk(big.data(), big.size()));
    CHECK(io.got.size() > big.size());
    CHECK(io.calls >= 5);
    CHECK(io.got.find(big) != std::string::npos);
}

// The trickle attack on the headers themselves (IDF's send loop would hold
// the thread for as long as the client trickled): preempted at the first
// check after the worker's share, within one call.
void test_trickled_headers_preempted() {
    SimIo io = worker_io(0);
    io.queue_at = 0;
    io.per_call = 1;
    io.call_us = fct::kWritableWaitUs;
    io.t = fct::kPreemptAfterUs - 350'000;   // the share is nearly used up (a long writer wait)
    Writer w(io);
    CHECK(!w.begin("200 OK", "application/json", "Access-Control-Allow-Origin: *\r\n"));
    CHECK(is(w.reason(), "preempted"));
    CHECK(io.t <= fct::kPreemptAfterUs + fct::kWritableWaitUs);
    CHECK(io.calls <= 4);
    // Nothing further goes out once stopped.
    const int calls = io.calls;
    CHECK(!w.chunk("x", 1));
    CHECK(io.calls == calls);
}

// After a clean stop the trailer goes out within kCloseGraceUs, ignoring
// the stop; a client that takes nothing ends the close at the grace.
void test_close_grace() {
    SimIo io = worker_io(0);
    Writer w(io);
    CHECK(w.begin("200 OK", "application/json"));
    io.queue_at = 0;
    io.t = fct::kPreemptAfterUs + 1;        // stop pending
    CHECK(!w.chunk("x", 1) && is(w.reason(), "preempted"));

    SimIo c = worker_io(0);
    Writer wc(c);
    CHECK(wc.begin("200 OK", "application/json"));
    c.queue_at = 0;
    c.t = fct::kPreemptAfterUs + 1;
    wc.closing();
    CHECK(wc.chunk("],\"end\":{}}", 11));
    CHECK(wc.chunk(nullptr, 0));
    CHECK(c.got.size() >= 5 && c.got.compare(c.got.size() - 5, 5, "0\r\n\r\n") == 0);

    SimIo s = worker_io(0);
    Writer ws(s);
    CHECK(ws.begin("200 OK", "application/json"));
    s.per_call = 0;
    const int64_t at = s.t;
    ws.closing();
    CHECK(!ws.chunk("trailer", 7));
    CHECK(is(ws.reason(), "timeout"));
    CHECK(s.t - at <= fct::kCloseGraceUs + fct::kWritableWaitUs);
}

// The list on a server thread: a queued worker request is not its business,
// but the whole response is bounded by kListBudgetUs, headers included.
void test_list_deadline() {
    SimIo io;
    io.on_worker = false;
    io.budget = {0, false, fct::kListBudgetUs};
    io.queue_at = 0;
    io.per_call = 1;
    io.call_us = 90'000;
    Writer w(io);
    const std::string body(4096, 'x');
    const bool ok = w.begin("200 OK", "application/json") && w.chunk(body.data(), body.size());
    CHECK(!ok);
    CHECK(is(w.reason(), "timeout"));
    CHECK(io.t <= fct::kListBudgetUs + io.call_us);
}

// End to end, the bound reported on #429: a request queued at any time waits
// at most max(0, kPreemptAfterUs - age) + one wait slice or transport call
// + kCloseGraceUs (+ CPU) behind a download, whatever the client and the
// writer task do. Each scenario starts the budget at worker entry (t0 = 0).
struct Bound {
    int64_t queue_at;
    int64_t done;
};

int64_t allowed(int64_t queue_at) {
    const int64_t share_left = fct::kPreemptAfterUs - queue_at;
    // One wait slice to notice the stop, one transport call already under
    // way, then the close grace.
    return (share_left > 0 ? share_left : 0) + (int64_t)fc::kWaitSliceMs * 1000 + fct::kWritableWaitUs +
           fct::kCloseGraceUs;
}

// The writer task never answers dl_begin (a long flash operation): the sliced
// wait notices the stop, then the 503 goes out under the close grace to a
// client that takes nothing.
int64_t scenario_writer_stuck(int64_t queue_at) {
    SimIo io = worker_io(0);
    io.queue_at = queue_at;
    io.per_call = 0;
    fc::RequestSlot slot;
    const uint32_t gen = slot.submit();
    auto now_ms = [&] { return (uint32_t)(io.t / 1000); };
    const bool done = fc::await_request(
        slot, gen, 10000, fc::kWaitSliceMs, [&](uint32_t ms) { io.t += (int64_t)ms * 1000; }, now_ms,
        [&] { return io.stop() != nullptr; });
    CHECK(!done);
    Writer w(io);
    w.closing();
    w.reply("503 Service Unavailable", "Retry-After: 5\r\n", "{}");
    return io.t;
}

// Streaming to a trickling client (1 byte per 100 ms call).
int64_t scenario_trickle(int64_t queue_at) {
    SimIo io = worker_io(0);
    io.queue_at = queue_at;
    io.per_call = 1;
    io.call_us = fct::kWritableWaitUs;
    Writer w(io);
    const std::string frame(1024, 'f');
    if (w.begin("200 OK", "application/json")) {
        while (w.chunk(frame.data(), frame.size())) {
        }
    }
    CHECK(w.reason() != nullptr);
    return io.t;
}

// A fast client, a slow writer task (2 s per chunk): stops cleanly between
// chunks and still sends the trailer.
int64_t scenario_slow_writer(int64_t queue_at) {
    SimIo io = worker_io(0);
    io.queue_at = queue_at;
    Writer w(io);
    CHECK(w.begin("200 OK", "application/json"));
    fc::RequestSlot slot;
    for (;;) {
        if (io.stop()) break;
        const uint32_t gen = slot.submit();
        const int64_t answer_at = io.t + 2'000'000;
        auto now_ms = [&] { return (uint32_t)(io.t / 1000); };
        const bool done = fc::await_request(
            slot, gen, 10000, fc::kWaitSliceMs,
            [&](uint32_t ms) {
                io.t += (int64_t)ms * 1000;
                if (io.t >= answer_at) slot.complete(gen);
            },
            now_ms, [&] { return io.stop() != nullptr; });
        if (!done) {
            slot.release(gen);
            break;
        }
        slot.finish(gen);
        CHECK(w.chunk("{\"t_ms\":0}", 10));
    }
    w.closing();
    CHECK(w.chunk("],\"end\":{\"truncated\":true}}", 27));
    CHECK(w.chunk(nullptr, 0));
    CHECK(w.ok());
    return io.t;
}

void test_queued_request_latency_bound() {
    const int64_t queue_times[] = {0, 1'000'000, 4'990'000, 5'000'000, 7'300'000};
    int64_t worst = 0;
    for (int64_t q : queue_times) {
        const int64_t a = scenario_writer_stuck(q) - q;
        const int64_t b = scenario_trickle(q) - q;
        const int64_t c = scenario_slow_writer(q) - q;
        CHECK(a <= allowed(q));
        CHECK(b <= allowed(q));
        CHECK(c <= allowed(q));
        for (int64_t v : {a, b, c})
            if (v > worst) worst = v;
    }
    std::printf("fc_transport: worst wait for a queued request %lld ms (bound %lld ms)\n",
                (long long)(worst / 1000), (long long)(allowed(0) / 1000));
}

}  // namespace

int main() {
    test_budget_rules();
    test_headers_and_framing();
    test_calls_capped();
    test_trickled_headers_preempted();
    test_close_grace();
    test_list_deadline();
    test_queued_request_latency_bound();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("fc_transport: all passed\n");
    return 0;
}
