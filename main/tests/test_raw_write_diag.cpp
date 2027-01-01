// Host tests for raw_write_diag: the PUT /api/heatpump/raw-write allowlist,
// body validation, the diagnostic event encoding (and that the v3.16.0 event
// reader still decodes and keeps it), the read-back gate and pause decisions.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <vector>

#include "esp_partition_fake.h"
#include "event_log.h"
#include "history_storage.h"
#include "macon_advanced_params.h"
#include "raw_write_diag.h"

static int g_failures = 0;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, \
                         __LINE__, #cond);                            \
            g_failures++;                                             \
        }                                                             \
    } while (0)

using raw_write_diag::validate;

static bool ok(double addr, double value)
{
    uint16_t a = 0;
    uint8_t v = 0;
    return validate(true, addr, true, value, &a, &v) == nullptr && a == (uint16_t)addr &&
           v == (uint8_t)value;
}

static bool rejected(bool has_addr, double addr, bool has_value, double value)
{
    uint16_t a = 0xBEEF;
    uint8_t v = 0xAA;
    const char* msg = validate(has_addr, addr, has_value, value, &a, &v);
    // A rejected body never fills the outputs.
    return msg != nullptr && msg[0] != '\0' && a == 0xBEEF && v == 0xAA;
}

int main()
{
    // The allowlist, exactly.
    CHECK(ok(35, 1));
    CHECK(ok(36, 1));
    CHECK(ok(37, 0));
    CHECK(ok(57, 255));
    for (int a = -1; a <= 300; ++a) {
        const bool allowed = a == 35 || a == 36 || a == 37 || a == 57;
        uint16_t oa;
        uint8_t ov;
        CHECK((validate(true, a, true, 1, &oa, &ov) == nullptr) == allowed);
    }
    CHECK(rejected(true, 35.5, true, 1));
    CHECK(rejected(true, 36 + 65536.0, true, 1));
    CHECK(rejected(true, NAN, true, 1));
    CHECK(rejected(true, INFINITY, true, 1));

    // Value 0-255 whole numbers only.
    CHECK(rejected(true, 36, true, -1));
    CHECK(rejected(true, 36, true, 256));
    CHECK(rejected(true, 36, true, 1.5));
    CHECK(rejected(true, 36, true, NAN));

    // Missing fields.
    CHECK(rejected(false, 0, true, 1));
    CHECK(rejected(true, 36, false, 0));

    // Event payload round trip, including an unknown old value.
    const uint32_t p = raw_write_diag::event_payload(36, true, 129, 1, 0);
    CHECK(raw_write_diag::event_addr(p) == 36);
    CHECK(raw_write_diag::event_old_known(p));
    CHECK(raw_write_diag::event_old(p) == 129);
    CHECK(raw_write_diag::event_value(p) == 1);
    CHECK(raw_write_diag::event_result(p) == 0);
    const uint32_t q = raw_write_diag::event_payload(57, false, 0, 96,
                                                     (unsigned)arctic::MaconResult::Nack);
    CHECK(!raw_write_diag::event_old_known(q));
    CHECK(raw_write_diag::event_addr(q) == 57);
    CHECK(raw_write_diag::event_value(q) == 96);
    CHECK(std::strcmp(raw_write_diag::result_key(raw_write_diag::event_result(q)), "nak") == 0);
    CHECK(std::strcmp(raw_write_diag::result_key((unsigned)arctic::MaconResult::Ok), "ack") == 0);
    CHECK(std::strcmp(raw_write_diag::result_key((unsigned)arctic::MaconResult::NoResponse),
                      "timeout") == 0);

    // pause-polling: whole seconds 1..300.
    uint32_t secs = 0;
    CHECK(raw_write_diag::validate_pause(true, 1, &secs) == nullptr && secs == 1);
    CHECK(raw_write_diag::validate_pause(true, 300, &secs) == nullptr && secs == 300);
    CHECK(raw_write_diag::validate_pause(true, 0, &secs) != nullptr);
    CHECK(raw_write_diag::validate_pause(true, 301, &secs) != nullptr);
    CHECK(raw_write_diag::validate_pause(true, -5, &secs) != nullptr);
    CHECK(raw_write_diag::validate_pause(true, 2.5, &secs) != nullptr);
    CHECK(raw_write_diag::validate_pause(true, NAN, &secs) != nullptr);
    CHECK(raw_write_diag::validate_pause(false, 20, &secs) != nullptr);

    // ---- Fix 1: events use EVENT_PARAM_CHANGED, which v3.16.0 decodes -----
    // The diag events add no event type: they reuse EVENT_PARAM_CHANGED (34),
    // below v3.16.0's EVENT_TYPE_COUNT of 35, so the v3.16.0 reader accepts
    // them. 3.17.0 adds type 35 (fault_capture_suppressed, #429), which the
    // 3.16.1+ reader skips; that is separate from these payloads.
    CHECK((int)EVENT_PARAM_CHANGED == 34);
    CHECK((int)EVENT_PARAM_CHANGED < 35);        // v3.16.0's EVENT_TYPE_COUNT
    CHECK((int)EVENT_FAULT_CAPTURE_SUPPRESSED == 35);
    // 3.19.0 (#461) appends 36/37; the 3.16.1+ reader skips unknown types.
    CHECK((int)EVENT_SETTINGS_MEMORY_DAMAGED == 36);
    CHECK((int)EVENT_SETTINGS_BACKUP_DOWNLOADED == 37);
    CHECK((int)EVENT_TYPE_COUNT == 38);
    {
        const uint32_t p = event_settings_memory_pack(EVENT_SETTINGS_MEMORY_DEFAULTS,
                                                      EVENT_SETTINGS_MEMORY_REASON_NEW_VERSION, 70000);
        CHECK(event_settings_memory_mode(p) == EVENT_SETTINGS_MEMORY_DEFAULTS);
        CHECK(event_settings_memory_reason(p) == EVENT_SETTINGS_MEMORY_REASON_NEW_VERSION);
        CHECK(event_settings_memory_lost(p) == 0xFFFF);  // clamped
        const uint32_t q = event_settings_memory_pack(EVENT_SETTINGS_MEMORY_RAM, 1, 3);
        CHECK(event_settings_memory_mode(q) == 1 && event_settings_memory_reason(q) == 1 &&
              event_settings_memory_lost(q) == 3);
    }
    const uint32_t diag[] = {
        raw_write_diag::event_payload(36, true, 129, 1, 0),
        raw_write_diag::event_payload(57, false, 0, 96, (unsigned)arctic::MaconResult::NoResponse),
        raw_write_diag::event_payload(35, true, 255, 255, (unsigned)arctic::MaconResult::UnsupportedRegister),
        raw_write_diag::pause_payload(300),
        raw_write_diag::resume_payload(20),
    };
    for (uint32_t p : diag) {
        // Same bits as v3.16.0's own packer, decoded by v3.16.0's unpackers.
        CHECK(p == event_param_changed_pack(event_param_ap(p), event_param_from(p), event_param_to(p)));
        // No real AP: v3.16.0 shows "APn" with null name / no unit / no options.
        const uint8_t ap = event_param_ap(p);
        CHECK(ap > arctic::ADV_AP_MAX);
        CHECK(arctic::advanced_param_lookup(ap) == nullptr);
        CHECK(arctic::advanced_enum_option_count(ap) == 0);
        CHECK(arctic::advanced_sign_flag(ap) == nullptr);
        CHECK(raw_write_diag::diag_kind(p) != raw_write_diag::DiagEvent::None);
    }
    CHECK(event_param_from(diag[0]) == 129 && (event_param_to(diag[0]) & 0xFF) == 1);
    CHECK(event_param_from(diag[1]) == EVENT_PARAM_UNKNOWN);
    CHECK(raw_write_diag::diag_kind(diag[3]) == raw_write_diag::DiagEvent::BusPaused);
    CHECK(raw_write_diag::event_seconds(diag[3]) == 300);
    CHECK(raw_write_diag::diag_kind(diag[4]) == raw_write_diag::DiagEvent::BusResumed);
    CHECK(raw_write_diag::event_seconds(diag[4]) == 20);
    // Real AP changes are not mistaken for diagnostic ones.
    for (int ap = 0; ap <= arctic::ADV_AP_MAX; ++ap) {
        CHECK(raw_write_diag::diag_kind(event_param_changed_pack((uint8_t)ap, -5, 40)) ==
              raw_write_diag::DiagEvent::None);
    }

    // The v3.16.0 journal keeps the diagnostic records AND what follows them
    // across a reboot (unknown types would be treated as a corrupt tail).
    {
        flash_fake::install_history_partition();
        CHECK(history_storage_init() == ESP_OK);
        uint32_t id = 1;
        std::vector<uint32_t> want;
        for (uint32_t p : diag) {
            event_entry_t e{};
            e.timestamp = 1000 + id;
            e.type = EVENT_PARAM_CHANGED;
            e.payload = p;
            CHECK(history_storage_append_event(id++, &e) == ESP_OK);
            want.push_back(p);
        }
        event_entry_t later{};
        later.timestamp = 5000;
        later.type = EVENT_SYSTEM_START;
        later.payload = 7;
        CHECK(history_storage_append_event(id++, &later) == ESP_OK);

        CHECK(history_storage_init() == ESP_OK);  // reboot
        std::vector<event_entry_t> out(32);
        std::vector<uint32_t> ids(32);
        size_t count = 0;
        uint32_t next_id = 0;
        CHECK(history_storage_load_events(out.data(), ids.data(), out.size(), &count, &next_id) == ESP_OK);
        CHECK(count == want.size() + 1);
        for (size_t i = 0; i < want.size() && i < count; ++i) {
            CHECK(out[i].type == EVENT_PARAM_CHANGED && out[i].payload == want[i]);
        }
        if (count == want.size() + 1) {
            CHECK(out[count - 1].type == EVENT_SYSTEM_START && out[count - 1].payload == 7);
        }
        CHECK(next_id == id);
    }

    // ---- Fix 4: `after` only after the register's window refreshed --------
    using raw_write_diag::kReadbackMaxUs;
    using raw_write_diag::kReadbackMinUs;
    CHECK(!raw_write_diag::readback_refreshed(10, 10));
    CHECK(raw_write_diag::readback_refreshed(11, 10));
    CHECK(raw_write_diag::readback_refreshed(0, 0xFFFFFFFFu));          // wraps
    CHECK(!raw_write_diag::readback_done(kReadbackMinUs - 1, 11, 10));   // too early
    CHECK(raw_write_diag::readback_done(kReadbackMinUs, 11, 10));
    CHECK(!raw_write_diag::readback_done(kReadbackMinUs + 500000, 10, 10)); // no refresh yet
    CHECK(raw_write_diag::readback_done(kReadbackMaxUs, 10, 10));        // gives up (after:null)
    CHECK(kReadbackMaxUs <= 3000 * 1000);

    // ---- Fix 3: a call while paused may shorten, never extend --------------
    using raw_write_diag::PauseDecision;
    using raw_write_diag::pause_decide;
    const int64_t S = 1000000;
    CHECK(pause_decide(100 * S, 0, false, 20) == PauseDecision::Start);             // idle
    CHECK(pause_decide(100 * S, 100 * S, false, 20) == PauseDecision::Start);       // just ended
    CHECK(pause_decide(100 * S, 120 * S, true, 10) == PauseDecision::Shorten);
    CHECK(pause_decide(100 * S, 120 * S, true, 20) == PauseDecision::Shorten);     // same deadline
    CHECK(pause_decide(100 * S, 120 * S, true, 21) == PauseDecision::RejectExtend);
    // A chain of shorten calls never pushes a pause past 300 s from its start.
    {
        const int64_t start = 0;
        int64_t until = start + 300 * S;
        for (int64_t now = S; now < until; now += 7 * S) {
            for (uint32_t s = 1; s <= 300; s += 13) {
                if (pause_decide(now, until, true, s) == PauseDecision::Shorten) {
                    CHECK(now + (int64_t)s * S <= start + 300 * S);
                }
            }
        }
    }

    // Fix (re-review 2): the deadline has passed but no poll has gone out yet
    // (resume pending): a new pause is refused until TX has really resumed.
    CHECK(pause_decide(120 * S, 120 * S, true, 300) == PauseDecision::RejectNotResumed);   // at expiry
    CHECK(pause_decide(125 * S, 120 * S, true, 1) == PauseDecision::RejectNotResumed);     // poll task still asleep
    CHECK(pause_decide(125 * S, 120 * S, false, 300) == PauseDecision::Start);             // after the first poll
    CHECK(pause_decide(120 * S - 1, 120 * S, true, 300) == PauseDecision::RejectExtend);   // just before expiry
    // Model the poll task + back-to-back pause requests: the bus is never
    // silent for more than kMaxPauseS (+ one poll interval) in a row.
    {
        int64_t until = 0;
        bool pending = false;
        int64_t silent_since = -1, longest = 0;
        for (int64_t now = 0; now < 2000 * S; now += S / 10) {
            // A client asks for the max pause every 100 ms.
            const PauseDecision d = pause_decide(now, until, pending, 300);
            if (d == PauseDecision::Start) {
                until = now + 300 * S;
                pending = true;
            }
            // The poll task polls once a second when not paused.
            const bool tx = (now % S == 0) && now >= until;
            if (tx) {
                pending = false;
                if (silent_since >= 0) longest = std::max(longest, now - silent_since);
                silent_since = -1;
            } else if (silent_since < 0) {
                silent_since = now;
            }
        }
        CHECK(longest <= 301 * S);
    }

    // ---- Fix (re-review 3): bounded body read ------------------------------
    using raw_write_diag::BodyVerdict;
    using raw_write_diag::body_verdict;
    CHECK(body_verdict(21, 21, 1000, 3000) == BodyVerdict::Ok);
    CHECK(body_verdict(5, 21, 1000, 3000) == BodyVerdict::Incomplete);      // peer closed
    CHECK(body_verdict(5, 21, 3000, 3000) == BodyVerdict::Timeout);
    CHECK(body_verdict(21, 21, 3001, 3000) == BodyVerdict::Timeout);        // complete but late: refused
    CHECK(raw_write_diag::close_after_reject(20, false));   // 401, body not consumed: close
    CHECK(!raw_write_diag::close_after_reject(20, true));   // 401, small body drained: keep
    CHECK(!raw_write_diag::close_after_reject(0, false));

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("raw_write_diag: all passed\n");
    return 0;
}
