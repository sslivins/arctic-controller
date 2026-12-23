// Host tests for raw_write_diag: the PUT /api/heatpump/raw-write allowlist,
// body validation and the register_written event payload.

#include <cmath>
#include <cstdio>
#include <cstring>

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

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("raw_write_diag: all passed\n");
    return 0;
}
