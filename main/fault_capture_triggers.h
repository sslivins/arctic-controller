/*
 * State-change pseudo-codes for fault capture (#449). Provisional: the
 * register below comes from one overnight raw log of HP2 and is not
 * verified on a second unit; it records captures only (no event types,
 * banners or alarms).
 *
 *   pseudo-code        register   edge
 *   lockout_set        @36 bit0   0 -> 1
 *   lockout_cleared    @36 bit0   1 -> 0
 *
 * Freeze protection (@3 == 2) was a trigger in 3.17.x and no longer is
 * (#454): it is routine water-side anti-freeze, not a fault. Its pseudo-code
 * stays defined (fault_capture_store.h) so captures already on flash still
 * list, decode and expire.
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
    static constexpr uint32_t kRebaselineMs = 90000;
    static constexpr size_t kMaxSites = 1;

    // One image refresh. `have_lockout`: the register was read this refresh.
    // Writes the pseudo-code sites to trip into `sites` and returns how many.
    size_t observe(uint32_t now_ms, bool have_lockout, uint16_t lockout_reg, uint16_t* sites);
    void reset() { lock_ = Track{}; }

private:
    struct Track {
        bool valid = false;
        bool on = false;
        uint32_t seen_ms = 0;
    };
    // Returns +1 on an off->on edge, -1 on on->off, 0 otherwise.
    static int step(Track& t, uint32_t now_ms, bool have, bool on);
    Track lock_;
};

}  // namespace fc
