// Download request handshake (#429 review, blocker 9): a completion that lands
// after its requester stopped waiting must never satisfy the next request;
// timeout at the completion boundary, cancellation and retry.

#include "fault_capture_handshake.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>

using fc::RequestSlot;

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

// A binary semaphore, like FreeRTOS xSemaphoreCreateBinary.
class BinarySem {
public:
    void give() {
        std::lock_guard<std::mutex> l(m_);
        set_ = true;
        cv_.notify_one();
    }
    bool take(uint32_t ms) {
        std::unique_lock<std::mutex> l(m_);
        if (!cv_.wait_for(l, std::chrono::milliseconds(ms), [&] { return set_; })) return false;
        set_ = false;
        return true;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool set_ = false;
};

static uint32_t now_ms() {
    using namespace std::chrono;
    return (uint32_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// A fake clock for deterministic tests: each take() advances it by `ms`.
struct FakeClock {
    uint32_t t = 0;
};

static void test_round_trip() {
    RequestSlot slot;
    CHECK(slot.idle());
    const uint32_t gen = slot.submit();
    uint32_t seen = 0;
    CHECK(slot.poll(&seen) == RequestSlot::kPending && seen == gen);
    CHECK(slot.complete(gen) == RequestSlot::Outcome::Done);
    FakeClock c;
    CHECK(fc::await_request(slot, gen, 100, [&](uint32_t ms) { c.t += ms; }, [&] { return c.t; }));
    slot.finish(gen);
    CHECK(slot.idle());
}

static void test_late_completion_does_not_satisfy_next_request() {
    // The review's sequence: request 1 completes (word -> Done) but its
    // wake-up is given only after the requester has returned and request 2
    // has been submitted. Request 2 must not return until its own completion.
    RequestSlot slot;
    BinarySem sem;
    const uint32_t g1 = slot.submit();
    CHECK(slot.complete(g1) == RequestSlot::Outcome::Done);   // give() delayed
    FakeClock c;
    CHECK(fc::await_request(slot, g1, 0, [&](uint32_t ms) { c.t += ms; }, [&] { return c.t; }));
    slot.finish(g1);

    const uint32_t g2 = slot.submit();
    CHECK(g2 != g1);
    sem.give();                               // request 1's late wake-up
    int wakes = 0;
    const bool ok = fc::await_request(
        slot, g2, 50,
        [&](uint32_t ms) {
            if (sem.take(0)) {
                ++wakes;                      // the stale give: no completion
            } else {
                c.t += ms;
            }
        },
        [&] { return c.t; });
    CHECK(wakes == 1);
    CHECK(!ok);                               // timed out, not satisfied
    uint32_t seen = 0;
    CHECK(slot.poll(&seen) == RequestSlot::kAbandoned && seen == g2);
    // The writer still owns the slot until it frees it.
    CHECK(slot.complete(g2) == RequestSlot::Outcome::Abandoned);
    slot.release(g2);
    CHECK(slot.idle());
}

static void test_timeout_at_completion_boundary() {
    // The writer completes between the requester's last check and its
    // abandon attempt: the request counts as done, results are valid.
    RequestSlot slot;
    const uint32_t gen = slot.submit();
    FakeClock c;
    const bool ok = fc::await_request(
        slot, gen, 10,
        [&](uint32_t ms) {
            c.t += ms;                        // the wait runs out...
            slot.complete(gen);               // ...as the writer finishes
        },
        [&] { return c.t; });
    CHECK(ok);
    CHECK(slot.done(gen));
    slot.finish(gen);
    CHECK(slot.idle());
}

static void test_cancel_before_writer_and_retry() {
    // The requester gives up before the writer looks: the writer finds the
    // request abandoned, frees it, and a retry gets a fresh generation.
    RequestSlot slot;
    const uint32_t g1 = slot.submit();
    FakeClock c;
    CHECK(!fc::await_request(slot, g1, 5, [&](uint32_t ms) { c.t += ms; }, [&] { return c.t; }));
    uint32_t seen = 0;
    CHECK(slot.poll(&seen) == RequestSlot::kAbandoned && seen == g1);
    slot.release(seen);
    CHECK(slot.idle());

    const uint32_t g2 = slot.submit();
    CHECK(g2 != g1);
    CHECK(slot.complete(g2) == RequestSlot::Outcome::Done);
    CHECK(fc::await_request(slot, g2, 5, [&](uint32_t ms) { c.t += ms; }, [&] { return c.t; }));
    slot.finish(g2);
    CHECK(slot.idle());
}

static void test_abandon_while_writer_serves() {
    // Abandoned mid-operation: the writer's completion reports Abandoned and
    // frees the slot; it never reports Done to a requester that left.
    RequestSlot slot;
    const uint32_t gen = slot.submit();
    uint32_t seen = 0;
    CHECK(slot.poll(&seen) == RequestSlot::kPending);
    CHECK(slot.abandon(gen));
    CHECK(slot.complete(gen) == RequestSlot::Outcome::Abandoned);
    slot.release(gen);
    CHECK(slot.idle());
    CHECK(!slot.done(gen));
}

static void test_threaded_stress() {
    // A writer thread serving with random latency, a requester with a short
    // timeout. Every successful wait must see its own request's result, and
    // every abandoned one must be freed by the writer before the next submit.
    RequestSlot slot;
    BinarySem sem;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> result{0};      // the "download buffer"
    std::atomic<bool> busy{false};
    std::mt19937 rng(429);
    std::thread writer([&] {
        std::mt19937 wr(7);
        while (!stop.load()) {
            uint32_t gen = 0;
            const auto st = slot.poll(&gen);
            if (st == RequestSlot::kPending) {
                std::this_thread::sleep_for(std::chrono::microseconds(wr() % 3000));
                result.store(gen);
                if (slot.complete(gen) == RequestSlot::Outcome::Done) {
                    std::this_thread::sleep_for(std::chrono::microseconds(wr() % 2000));
                    sem.give();           // possibly long after the requester left
                } else {
                    slot.release(gen);
                    busy.store(false);
                }
            } else if (st == RequestSlot::kAbandoned) {
                slot.release(gen);
                busy.store(false);
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    });
    int ok = 0, abandoned = 0, mismatched = 0;
    for (int i = 0; i < 3000; ++i) {
        while (busy.load()) std::this_thread::yield();
        busy.store(true);
        const uint32_t gen = slot.submit();
        const bool done = fc::await_request(slot, gen, 1 + rng() % 3,
                                            [&](uint32_t ms) { sem.take(ms); }, now_ms);
        if (done) {
            ++ok;
            if (result.load() != gen) ++mismatched;
            slot.finish(gen);
            busy.store(false);
        } else {
            ++abandoned;
        }
    }
    while (busy.load()) std::this_thread::yield();
    stop.store(true);
    writer.join();
    CHECK(mismatched == 0);
    CHECK(ok > 0);
    CHECK(abandoned > 0);
    std::printf("stress: %d completed, %d abandoned, %d mismatched\n", ok, abandoned, mismatched);
}

int main() {
    test_round_trip();
    test_late_completion_does_not_satisfy_next_request();
    test_timeout_at_completion_boundary();
    test_cancel_before_writer_and_retry();
    test_abandon_while_writer_serves();
    test_threaded_stress();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("fc_handshake: all tests passed\n");
    return 0;
}
