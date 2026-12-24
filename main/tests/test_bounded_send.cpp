// Bounded download sends (#429 review, blocker 9): a client that drains a
// few bytes at a time must not hold the worker past the stop conditions or
// the per-piece deadline; retries resend the same bytes; chunk framing.

#include "bounded_send.h"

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

constexpr int64_t kTimeoutUs = 250 * 1000;  // one transport call that times out

// A fake transport over a fake clock: each call takes `per_call` bytes (0 =
// time out with nothing) and advances the clock by `call_us`.
struct Client {
    int64_t now = 0;
    size_t per_call = 1 << 20;
    int64_t call_us = 1000;
    int calls = 0;
    int fail_at = -1;  // call index that returns a hard error
    std::string got;
    const char* last_ptr = nullptr;
    size_t last_len = 0;

    int send(const char* b, size_t n)
    {
        last_ptr = b;
        last_len = n;
        const int idx = calls++;
        if (idx == fail_at) return -1;
        if (per_call == 0) {
            now += kTimeoutUs;
            return 0;
        }
        now += call_us;
        const size_t k = n < per_call ? n : per_call;
        got.append(b, k);
        return (int)k;
    }
};

const char* run(Client& c, const char* buf, size_t len, const char* (*stop)(Client&), int64_t deadline)
{
    return bsend::send_all(
        buf, len, [&](const char* b, size_t n) { return c.send(b, n); }, [&] { return c.now; },
        [&] { return stop(c); }, deadline);
}

const char* never(Client&) { return nullptr; }

void test_fast_client()
{
    Client c;
    const std::string data(700, 'x');
    CHECK(run(c, data.data(), data.size(), never, 30'000'000) == nullptr);
    CHECK(c.got == data);
    CHECK(c.calls == 1);
}

void test_partial_writes_complete_in_order()
{
    Client c;
    c.per_call = 7;
    std::string data;
    for (int i = 0; i < 100; ++i) data += (char)('a' + i % 26);
    CHECK(run(c, data.data(), data.size(), never, 30'000'000) == nullptr);
    CHECK(c.got == data);
}

// Timeouts resend the same bytes (mbedtls WANT_WRITE needs the same args).
void test_timeout_retries_same_bytes()
{
    Client c;
    const std::string data = "hello";
    int timeouts = 2;
    auto send = [&](const char* b, size_t n) {
        if (timeouts-- > 0) {
            c.now += kTimeoutUs;
            CHECK(b == data.data() && n == data.size());
            return 0;
        }
        return c.send(b, n);
    };
    const char* why = bsend::send_all(data.data(), data.size(), send, [&] { return c.now; },
                                      [] { return (const char*)nullptr; }, 30'000'000);
    CHECK(why == nullptr);
    CHECK(c.got == data);
}

// A client that takes nothing: bounded by the deadline, within one call.
void test_stalled_client_hits_deadline()
{
    Client c;
    c.per_call = 0;
    const std::string data(512, 'x');
    const int64_t deadline = 30'000'000;
    const char* why = run(c, data.data(), data.size(), never, deadline);
    CHECK(why && std::strcmp(why, "timeout") == 0);
    CHECK(c.now <= deadline + kTimeoutUs);
}

// The trickle attack: 1 byte per call, each just under the old 5 s send
// timeout. Progress never stalls, but the per-piece deadline still ends it.
void test_trickle_bounded_by_deadline()
{
    Client c;
    c.per_call = 1;
    c.call_us = 4'900'000;
    const std::string data(512, 'x');
    const int64_t deadline = 30'000'000;
    const char* why = run(c, data.data(), data.size(), never, deadline);
    CHECK(why && std::strcmp(why, "timeout") == 0);
    CHECK(c.now <= deadline + c.call_us);
    CHECK(c.got.size() < data.size());
}

// A waiting request preempts a slow send at the next short call, well
// before the per-piece deadline.
void test_waiting_request_preempts_blocked_send()
{
    Client c;
    c.per_call = 0;
    const std::string data(512, 'x');
    auto stop = [](Client& cl) -> const char* { return cl.now >= 5'000'000 ? "preempted" : nullptr; };
    const char* why = run(c, data.data(), data.size(), stop, 30'000'000);
    CHECK(why && std::strcmp(why, "preempted") == 0);
    CHECK(c.now <= 5'000'000 + kTimeoutUs);
}

// The same for a trickling client (progress on every call).
void test_waiting_request_preempts_trickle()
{
    Client c;
    c.per_call = 1;
    c.call_us = 200'000;
    const std::string data(512, 'x');
    auto stop = [](Client& cl) -> const char* { return cl.now >= 5'000'000 ? "preempted" : nullptr; };
    const char* why = run(c, data.data(), data.size(), stop, 30'000'000);
    CHECK(why && std::strcmp(why, "preempted") == 0);
    CHECK(c.now <= 5'000'000 + c.call_us);
}

void test_abort_and_hard_error()
{
    Client c;
    c.per_call = 0;
    const std::string data(64, 'x');
    auto abort_now = [](Client&) -> const char* { return "aborted"; };
    const char* why = run(c, data.data(), data.size(), abort_now, 30'000'000);
    CHECK(why && std::strcmp(why, "aborted") == 0);
    CHECK(c.calls == 0);   // checked before the first call

    Client e;
    e.fail_at = 0;
    why = run(e, data.data(), data.size(), never, 30'000'000);
    CHECK(why && std::strcmp(why, "send_error") == 0);
}

// A piece that completes on its last call is never cut, even when the
// deadline passes or a stop arrives during that call.
void test_complete_piece_not_cut()
{
    Client c;
    c.call_us = 40'000'000;
    const std::string data(16, 'x');
    auto stop = [](Client& cl) -> const char* { return cl.calls > 0 ? "preempted" : nullptr; };
    CHECK(run(c, data.data(), data.size(), stop, 30'000'000) == nullptr);
    CHECK(c.got == data);
}

// Review blocker 9: the stop is checked before every transport call, the
// first included, so a piece never starts once the thread is owed back, and
// a fast client (whole writes, no short write to trigger the old check) is
// stopped between calls too.
void test_stop_checked_before_every_call()
{
    Client c;
    const std::string data(64, 'x');
    auto stop_now = [](Client&) -> const char* { return "preempted"; };
    const char* why = run(c, data.data(), data.size(), stop_now, 30'000'000);
    CHECK(why && std::strcmp(why, "preempted") == 0);
    CHECK(c.calls == 0 && c.got.empty());

    // Progress on every call (8 B each), stop raised after the 3rd call:
    // exactly 3 calls go out.
    Client p;
    p.per_call = 8;
    auto stop_after3 = [](Client& cl) -> const char* { return cl.calls >= 3 ? "preempted" : nullptr; };
    why = run(p, data.data(), data.size(), stop_after3, 30'000'000);
    CHECK(why && std::strcmp(why, "preempted") == 0);
    CHECK(p.calls == 3 && p.got.size() == 24);

    // An expired deadline is also checked before the first call.
    Client d;
    d.now = 31'000'000;
    why = run(d, data.data(), data.size(), never, 30'000'000);
    CHECK(why && std::strcmp(why, "timeout") == 0);
    CHECK(d.calls == 0);
}

void test_chunk_header()
{
    char h[20];
    size_t n = bsend::chunk_header(0x1ff, h, sizeof(h));
    CHECK(n == 5 && std::memcmp(h, "1ff\r\n", 5) == 0);
    n = bsend::chunk_header(5, h, sizeof(h));
    CHECK(n == 3 && std::memcmp(h, "5\r\n", 3) == 0);
    n = bsend::chunk_header(0, h, sizeof(h));
    CHECK(n == 3 && std::memcmp(h, "0\r\n", 3) == 0);
    n = bsend::chunk_header(0xabcdef, h, sizeof(h));
    CHECK(n == 8 && std::memcmp(h, "abcdef\r\n", 8) == 0);
    CHECK(bsend::chunk_header(0x1ff, h, 4) == 0);
}

}  // namespace

int main()
{
    test_fast_client();
    test_partial_writes_complete_in_order();
    test_timeout_retries_same_bytes();
    test_stalled_client_hits_deadline();
    test_trickle_bounded_by_deadline();
    test_waiting_request_preempts_blocked_send();
    test_waiting_request_preempts_trickle();
    test_abort_and_hard_error();
    test_complete_piece_not_cut();
    test_stop_checked_before_every_call();
    test_chunk_header();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("bounded_send: all passed\n");
    return 0;
}
