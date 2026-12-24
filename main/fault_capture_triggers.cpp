#include "fault_capture_triggers.h"

#include "fault_capture_store.h"

namespace fc {

int StateTriggers::step(Track& t, uint32_t now_ms, bool have, bool on) {
    if (!have) return 0;
    const bool baseline = !t.valid || (uint32_t)(now_ms - t.seen_ms) > kRebaselineMs;
    const bool was = t.on;
    t.valid = true;
    t.on = on;
    t.seen_ms = now_ms;
    if (baseline || was == on) return 0;
    return on ? 1 : -1;
}

size_t StateTriggers::observe(uint32_t now_ms, bool have_lockout, uint16_t lockout_reg, bool have_mode,
                              uint16_t mode_reg, uint16_t* sites) {
    size_t n = 0;
    const int l = step(lock_, now_ms, have_lockout, (lockout_reg & kLockoutMask) != 0);
    if (l > 0) sites[n++] = kSiteLockoutSet;
    else if (l < 0) sites[n++] = kSiteLockoutCleared;
    if (step(mode_, now_ms, have_mode, mode_reg == kModeFreezeProtection) > 0) sites[n++] = kSiteFreezeProtection;
    return n;
}

}  // namespace fc
