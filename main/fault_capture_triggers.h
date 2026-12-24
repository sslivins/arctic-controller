/*
 * State-change pseudo-codes for fault capture (#449). Provisional: the
 * registers below come from one overnight raw log of HP2 and are not
 * verified on a second unit; they record captures only (no event types,
 * banners or alarms).
 *
 *   pseudo-code        register   edge
 *   lockout_set        @36 bit0   0 -> 1
 *   lockout_cleared    @36 bit0   1 -> 0
 *   freeze_protection  @3 == 2    entered (other -> 2)
 *
 * The first observation of a register after boot, or the first after a
 * reconnect, only sets the baseline: a state already active then is not a
 * trip. A reconnect is the boundary the telemetry "connected" flag uses: no
 * telemetry-window answer for more than kRebaselineMs (90 s, the telemetry
 * freshness; heatpump_controller.cpp asserts they match). Observations are
 * made only on refreshes where that window answered, so a gap between two
 * of them longer than that is exactly a disconnected spell; any shorter gap
 * keeps the baseline and an edge across it is a trip.
 *
 * Pure (no ESP-IDF): the native tests drive it directly.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fc {

class StateTriggers {
public:
    static constexpr uint16_t kLockoutReg = 36;
    static constexpr uint16_t kLockoutMask = 0x0001;
    static constexpr uint16_t kModeReg = 3;
    static constexpr uint16_t kModeFreezeProtection = 2;
    static constexpr uint32_t kRebaselineMs = 90000;
    static constexpr size_t kMaxSites = 3;

    // One image refresh. `have_*`: the register was read this refresh.
    // Writes the pseudo-code sites to trip into `sites` and returns how many.
    size_t observe(uint32_t now_ms, bool have_lockout, uint16_t lockout_reg, bool have_mode, uint16_t mode_reg,
                   uint16_t* sites);
    void reset() { lock_ = Track{}; mode_ = Track{}; }

private:
    struct Track {
        bool valid = false;
        bool on = false;
        uint32_t seen_ms = 0;
    };
    // Returns +1 on an off->on edge, -1 on on->off, 0 otherwise.
    static int step(Track& t, uint32_t now_ms, bool have, bool on);
    Track lock_;
    Track mode_;
};

}  // namespace fc
