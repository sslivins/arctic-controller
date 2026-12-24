#pragma once

// Download request handshake between the slow_req worker (requester) and the
// history writer task (#429). Pure: the wake-up signal is a template
// parameter, so the host tests drive it with threads.
//
// One atomic word holds the request generation and its state. Every request
// gets a new generation, and completion is judged only by the word reaching
// {that generation, Done}: the semaphore is just a wake-up. So a completion
// that lands after its requester stopped waiting can never satisfy the next
// request (it carries the old generation, and the requester re-checks the word
// after every wake-up).

#include <atomic>
#include <stdint.h>

namespace fc {

// The requester re-checks its stop predicate at least this often while it
// waits on the writer task.
constexpr uint32_t kWaitSliceMs = 50;

class RequestSlot {
public:
    enum State : uint32_t { kIdle = 0, kPending = 1, kDone = 2, kAbandoned = 3 };
    enum class Outcome : uint8_t { Done, Abandoned };

    // Requester: start a request. The slot must be idle (one download at a
    // time; the caller's busy flag guarantees it). Returns its generation.
    uint32_t submit() {
        const uint32_t gen = (gen_of(word_.load(std::memory_order_relaxed)) + 1) & kGenMask;
        word_.store(pack(gen, kPending), std::memory_order_release);
        return gen;
    }

    bool done(uint32_t gen) const {
        return word_.load(std::memory_order_acquire) == pack(gen, kDone);
    }

    // Requester gave up waiting. True if the request was abandoned (the writer
    // frees the slot); false if it had already completed (use the result).
    bool abandon(uint32_t gen) {
        uint32_t expect = pack(gen, kPending);
        return word_.compare_exchange_strong(expect, pack(gen, kAbandoned),
                                             std::memory_order_acq_rel);
    }

    // Requester: finished with a completed request.
    void finish(uint32_t gen) {
        uint32_t expect = pack(gen, kDone);
        word_.compare_exchange_strong(expect, pack(gen, kIdle), std::memory_order_acq_rel);
    }

    // Writer: what to do now. Returns kPending with its generation, kAbandoned
    // (free the slot with release()), or kIdle/kDone (nothing to do).
    State poll(uint32_t* gen) const {
        const uint32_t w = word_.load(std::memory_order_acquire);
        *gen = gen_of(w);
        return static_cast<State>(w & kStateMask);
    }

    // Writer: the request `gen` has been served (its results are written).
    // Done: give the wake-up. Abandoned: the requester left; release().
    Outcome complete(uint32_t gen) {
        uint32_t expect = pack(gen, kPending);
        if (word_.compare_exchange_strong(expect, pack(gen, kDone), std::memory_order_acq_rel))
            return Outcome::Done;
        return Outcome::Abandoned;
    }

    // Writer: free an abandoned request.
    void release(uint32_t gen) {
        uint32_t expect = pack(gen, kAbandoned);
        word_.compare_exchange_strong(expect, pack(gen, kIdle), std::memory_order_acq_rel);
    }

    bool idle() const { return (word_.load(std::memory_order_acquire) & kStateMask) == kIdle; }

private:
    static constexpr uint32_t kStateMask = 3u;
    static constexpr uint32_t kGenMask = 0x3FFFFFFFu;
    static uint32_t pack(uint32_t gen, State s) { return (gen << 2) | s; }
    static uint32_t gen_of(uint32_t w) { return w >> 2; }
    std::atomic<uint32_t> word_{0};
};

// Requester side: wait up to `timeout_ms` for request `gen`, in slices of at
// most `slice_ms`. `take(ms)` blocks on the wake-up (any result; the word is
// re-checked), `now_ms()` is a monotonic clock, and `stop()` is checked
// before every slice: true gives up at once (another request is owed the
// worker, or it is shutting down), so a stop is noticed within one slice.
// True: completed, results valid. False: abandoned; the writer frees the
// slot and the requester must not touch it again.
template <class Take, class Now, class Stop>
bool await_request(RequestSlot& slot, uint32_t gen, uint32_t timeout_ms, uint32_t slice_ms,
                   Take take, Now now_ms, Stop stop) {
    const uint32_t start = now_ms();
    for (;;) {
        if (slot.done(gen)) return true;
        const uint32_t spent = now_ms() - start;
        if (spent >= timeout_ms || stop()) break;
        uint32_t ms = timeout_ms - spent;
        if (slice_ms && ms > slice_ms) ms = slice_ms;
        take(ms);
    }
    if (slot.abandon(gen)) return false;
    return slot.done(gen);   // completed just as the wait ran out
}

template <class Take, class Now>
bool await_request(RequestSlot& slot, uint32_t gen, uint32_t timeout_ms, Take take, Now now_ms) {
    return await_request(slot, gen, timeout_ms, 0, take, now_ms, [] { return false; });
}

}  // namespace fc
