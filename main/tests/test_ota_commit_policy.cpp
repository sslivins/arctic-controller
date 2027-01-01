// Native tests for main/ota_commit_policy.h (#461 review item 5).
//
// Matrix: running image pending / already valid x settings mode (flash, RAM
// copy, Defaults with a blank store, no store at all, newer-format hold) x
// commissioning latch (set, known clear, unknown). The newer-format hold must
// apply whether or not the snapshot or the blank store worked: nvs_guard sets
// it from the mount error alone (test/nvs_host covers that side).

#include <initializer_list>
#include "ota_commit_policy.h"

#include <stdio.h>
#include <string.h>

using namespace ota_commit_policy;

static int failures = 0;
static int checks = 0;

#define EXPECT(cond, ...)                         \
    do {                                          \
        ++checks;                                 \
        if (!(cond)) {                            \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                  \
            printf("\n");                         \
            ++failures;                           \
        }                                         \
    } while (0)

enum class Mode { Flash, Ram, DefaultsBlank, NoStore, NewVersion };
static const char* mode_name(Mode m)
{
    switch (m) {
        case Mode::Flash: return "flash";
        case Mode::Ram: return "ram";
        case Mode::DefaultsBlank: return "defaults-blank";
        case Mode::NoStore: return "no-store";
        case Mode::NewVersion: return "new-version";
    }
    return "?";
}

// What reading the latch looks like in each mode for a unit whose real
// (on-flash) latch is `latch` (Set, Clear = never written, Unknown = the
// entry is damaged).
static Read read_for(Mode m, Flag latch, uint8_t* value)
{
    *value = 1;
    switch (m) {
        case Mode::Flash:
        case Mode::Ram:  // the RAM copy holds what flash held
            if (latch == Flag::Set) return Read::Ok;
            if (latch == Flag::Clear) return Read::NotFound;
            return Read::Error;
        case Mode::DefaultsBlank:
        case Mode::NewVersion:  // blank RAM store: nothing is there
            return Read::NotFound;
        case Mode::NoStore:
            return Read::Error;  // nvs_open fails
    }
    return Read::Error;
}

static void test_classify()
{
    EXPECT(classify(true, Read::Ok, 1) == Flag::Set, "flash, read 1");
    EXPECT(classify(false, Read::Ok, 1) == Flag::Set, "ram, read 1");
    EXPECT(classify(true, Read::Ok, 0) == Flag::Clear, "read 0 is a known clear");
    EXPECT(classify(true, Read::NotFound, 0) == Flag::Clear, "flash, missing: never commissioned");
    EXPECT(classify(false, Read::NotFound, 0) == Flag::Unknown, "not flash, missing: unknown");
    // Review item 5: an unreadable flag is never "uncommissioned", even in flash mode.
    EXPECT(classify(true, Read::Error, 0) == Flag::Unknown, "flash, unreadable: unknown");
    EXPECT(classify(false, Read::Error, 0) == Flag::Unknown, "not flash, unreadable: unknown");
    EXPECT(commissioned(Flag::Set) && commissioned(Flag::Unknown) && !commissioned(Flag::Clear),
           "unknown counts as commissioned");
}

static void test_matrix()
{
    const Mode modes[] = {Mode::Flash, Mode::Ram, Mode::DefaultsBlank, Mode::NoStore,
                          Mode::NewVersion};
    const Flag latches[] = {Flag::Set, Flag::Clear, Flag::Unknown};
    for (bool pending : {true, false}) {
        for (Mode m : modes) {
            for (Flag latch : latches) {
                uint8_t v = 0;
                const Read r = read_for(m, latch, &v);
                const Flag f = classify(m == Mode::Flash, r, v);
                // Only flash mode with a cleanly missing latch is "never commissioned".
                const bool want_clear = m == Mode::Flash && latch == Flag::Clear;
                EXPECT((f == Flag::Clear) == want_clear, "%s latch %d -> flag %d", mode_name(m),
                       (int)latch, (int)f);

                for (bool net : {false, true}) {
                    for (bool grace : {false, true}) {
                        Inputs in{};
                        in.pending = pending;
                        in.ui_ready = true;
                        in.nvs_new_version = m == Mode::NewVersion;
                        in.network_seen = net;
                        in.commissioned = commissioned(f);
                        in.grace_over = grace;
                        const Decision d = decide(in);
                        const char* ctx = mode_name(m);
                        if (!pending) {
                            EXPECT(!d.commit && strcmp(d.status, "not_pending") == 0,
                                   "%s valid image: %s", ctx, d.status);
                            continue;
                        }
                        if (m == Mode::NewVersion) {
                            EXPECT(!d.commit && strcmp(d.status, "held_nvs_new_version") == 0,
                                   "%s net=%d grace=%d: %s", ctx, net, grace, d.status);
                            continue;
                        }
                        if (net) {
                            EXPECT(d.commit && strcmp(d.status, "committed") == 0,
                                   "%s net: %s", ctx, d.status);
                        } else if (want_clear) {
                            EXPECT(d.commit == grace, "%s uncommissioned grace=%d: %s", ctx, grace,
                                   d.status);
                        } else {
                            // Commissioned or unknown: never the UI-only path.
                            EXPECT(!d.commit && strcmp(d.status, "waiting_for_network") == 0,
                                   "%s latch %d no net grace=%d: %s", ctx, (int)latch, grace,
                                   d.status);
                        }
                    }
                }
            }
        }
    }
}

static void test_order()
{
    Inputs in{};
    in.pending = true;
    in.network_seen = true;
    in.commissioned = true;
    EXPECT(strcmp(decide(in).status, "waiting_for_ui") == 0, "UI first");
    in.ui_ready = true;
    in.test_hold = true;
    in.nvs_new_version = true;
    EXPECT(strcmp(decide(in).status, "held") == 0, "test hold before the NVS hold");
    in.test_hold = false;
    EXPECT(!decide(in).commit, "NVS hold blocks commit with network");
}

int main()
{
    test_classify();
    test_matrix();
    test_order();
    printf("ota_commit_policy: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
