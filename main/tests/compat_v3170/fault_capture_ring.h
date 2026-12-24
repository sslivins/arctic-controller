/*
 * Fault capture pre-window ring: a fixed array of register frames in PSRAM.
 *
 * One producer (the bus poll / demo task, at most one frame per image
 * refresh) and one consumer (the history writer task). The producer never
 * waits and never touches flash: it claims a slot by CAS and, if the slot is
 * being read, drops the frame and counts it. The consumer claims a READY slot
 * by CAS, copies it out and puts it back READY, so a slot can be read again
 * by a later, overlapping capture until it is overwritten.
 *
 * Header-only and free of IDF dependencies so the host tests can run it
 * under ThreadSanitizer.
 */
#pragma once

#include "fault_capture_format.h"

#include <atomic>
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fc {

struct RingSlot {
    std::atomic<uint32_t> tag;   // (seq << 2) | state
    uint32_t pad;
    uint64_t t_ms;
    uint8_t mask;
    uint8_t connected;
    uint16_t base;
    uint16_t count;
    uint16_t after_drop;         // a frame was dropped just before this one
    uint16_t regs[kMaxRegs];
};

class FrameRing {
public:
    enum : uint32_t { kFree = 0, kWriting = 1, kReady = 2, kReading = 3 };

    // `slots` must hold `n` RingSlot objects (PSRAM on the device). n must be
    // a power of two.
    void init(RingSlot* slots, uint32_t n) {
        slots_ = slots;
        n_ = n;
        for (uint32_t i = 0; i < n; ++i) {
            new (&slots_[i].tag) std::atomic<uint32_t>(kFree);
        }
        head_.store(0, std::memory_order_relaxed);
        producer_drops_.store(0, std::memory_order_relaxed);
    }

    uint32_t capacity() const { return n_; }

    // Producer. Returns false (and counts a drop) if the slot is busy.
    bool push(uint64_t t_ms, uint8_t mask, bool connected, uint16_t base, uint16_t count,
              const uint16_t* regs) {
        if (!slots_) return false;
        if (count > kMaxRegs) count = kMaxRegs;
        const uint32_t seq = head_.load(std::memory_order_relaxed);
        RingSlot& s = slots_[seq & (n_ - 1)];
        uint32_t old = s.tag.load(std::memory_order_acquire);
        if ((old & 3) == kReading || (old & 3) == kWriting ||
            !s.tag.compare_exchange_strong(old, (seq << 2) | kWriting, std::memory_order_acq_rel)) {
            producer_drops_.fetch_add(1, std::memory_order_relaxed);
            pending_gap_.store(true, std::memory_order_relaxed);
            return false;
        }
        s.t_ms = t_ms;
        s.mask = mask;
        s.connected = connected ? 1 : 0;
        s.base = base;
        s.count = count;
        // The drop is attributed to this frame (the next one stored), so the
        // writer can record the missing sample where it happened.
        s.after_drop = pending_gap_.exchange(false, std::memory_order_relaxed) ? 1 : 0;
        memcpy(s.regs, regs, count * sizeof(uint16_t));
        s.tag.store((seq << 2) | kReady, std::memory_order_release);
        head_.store(seq + 1, std::memory_order_release);
        return true;
    }

    // Next sequence number the producer will write.
    uint32_t head() const { return head_.load(std::memory_order_acquire); }
    // Oldest sequence number that may still be present.
    uint32_t oldest() const {
        const uint32_t h = head();
        return h > n_ ? h - n_ : 0;
    }

    enum class Read { Ok, NotYet, Overwritten, Busy };

    // Consumer. Copies frame `seq` into `out` if it is still present.
    Read read(uint32_t seq, RegFrame* out) {
        if (!slots_) return Read::NotYet;
        if ((int32_t)(seq - head()) >= 0) return Read::NotYet;
        RingSlot& s = slots_[seq & (n_ - 1)];
        uint32_t expect = (seq << 2) | kReady;
        if (!s.tag.compare_exchange_strong(expect, (seq << 2) | kReading,
                                           std::memory_order_acq_rel)) {
            // Either overwritten by a newer sequence or being written for one.
            if ((expect >> 2) != (seq & 0x3FFFFFFF)) return Read::Overwritten;
            return Read::Busy;
        }
        out->t_ms = s.t_ms;
        out->mask = s.mask;
        out->connected = s.connected != 0;
        out->base = s.base;
        out->count = s.count;
        out->after_drop = s.after_drop != 0;
        memcpy(out->regs, s.regs, s.count * sizeof(uint16_t));
        s.tag.store((seq << 2) | kReady, std::memory_order_release);
        return Read::Ok;
    }

    // Time of frame `seq` without copying registers; false if gone.
    bool time_of(uint32_t seq, uint64_t* t_ms) {
        if (!slots_ || (int32_t)(seq - head()) >= 0) return false;
        RingSlot& s = slots_[seq & (n_ - 1)];
        uint32_t expect = (seq << 2) | kReady;
        if (!s.tag.compare_exchange_strong(expect, (seq << 2) | kReading,
                                           std::memory_order_acq_rel)) {
            return false;
        }
        *t_ms = s.t_ms;
        s.tag.store((seq << 2) | kReady, std::memory_order_release);
        return true;
    }

    uint32_t producer_drops() const { return producer_drops_.load(std::memory_order_relaxed); }
    bool take_pending_gap() { return pending_gap_.exchange(false, std::memory_order_relaxed); }

private:
    RingSlot* slots_ = nullptr;
    uint32_t n_ = 0;
    std::atomic<uint32_t> head_{0};
    std::atomic<uint32_t> producer_drops_{0};
    std::atomic<bool> pending_gap_{false};
};

}  // namespace fc
