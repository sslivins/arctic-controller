/*
 * Arctic Heat Pump Controller
 * OTA commit policy, as pure functions (#252, #461).
 *
 * ota_commit.cpp gathers the inputs (NVS, Wi-Fi, ota_manager, nvs_guard) and
 * asks these functions what to do, so the whole decision table can be tested
 * natively (main/tests/test_ota_commit_policy.cpp).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

namespace ota_commit_policy {

// What the "commissioned" latch (NVS ota_commit/commissioned) says this boot.
enum class Flag {
    Set,      // read as 1: this unit has been on a network
    Clear,    // known never commissioned: read as 0, or missing from settings loaded from flash
    Unknown,  // unreadable, or missing from settings that didn't load from flash (#461)
};

// How reading the latch went. NotFound covers both a missing namespace and a
// missing key; Error is anything else (I/O, a corrupt entry, no store).
enum class Read { Ok, NotFound, Error };

inline Flag classify(bool settings_persistent, Read read, uint8_t value)
{
    switch (read) {
        case Read::Ok: return value != 0 ? Flag::Set : Flag::Clear;
        case Read::NotFound: return settings_persistent ? Flag::Clear : Flag::Unknown;
        case Read::Error: break;
    }
    return Flag::Unknown;
}

// Unknown counts as commissioned: the image then needs UI + network to
// commit and can't take the UI-only path on a unit that may be in the field.
inline bool commissioned(Flag f) { return f != Flag::Clear; }

struct Inputs {
    bool pending;          // running image is PENDING_VERIFY
    bool ui_ready;
    bool test_hold;        // testfw commit hold
    bool nvs_new_version;  // settings written by a newer firmware (#461)
    bool network_seen;     // reachable at least once this boot
    bool commissioned;     // commissioned(flag), or latched this boot
    bool grace_over;       // UNCOMMISSIONED_GRACE_US elapsed since the first eval
};

struct Decision {
    const char* status;  // ota_commit_status() value
    bool commit;         // mark the image valid now
};

inline Decision decide(const Inputs& in)
{
    if (!in.pending) return {"not_pending", false};
    if (!in.ui_ready) return {"waiting_for_ui", false};
    if (in.test_hold) return {"held", false};
    // An older image than the one that wrote the settings: never mark it
    // valid, whatever the network or commissioning state. A restart rolls
    // back to the image that can read them.
    if (in.nvs_new_version) return {"held_nvs_new_version", false};
    if (in.network_seen) return {"committed", true};
    if (!in.commissioned) {
        if (!in.grace_over) return {"waiting_for_network_grace", false};
        return {"committed", true};
    }
    return {"waiting_for_network", false};
}

}  // namespace ota_commit_policy
