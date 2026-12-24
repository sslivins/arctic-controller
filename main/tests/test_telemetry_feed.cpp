// Ingest-to-API telemetry fixture (#429): real MaconImage windows through
// TelemetryFeed (per-field freshness and the 30 s averages), the cut-to-sample
// conversion and the API JSON. The unit's two read windows are polled
// independently, so each one goes missing in turn here, and a dead feed
// expires part-way through an interval.

#include "telemetry_feed.h"
#include "telemetry_sample.h"

#include "macon_image.h"
#include "macon_registers.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace arctic;

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_EQ_L(actual, expected)                                         \
    do {                                                                     \
        long long a_ = (long long)(actual);                                  \
        long long e_ = (long long)(expected);                                \
        if (a_ != e_) {                                                      \
            std::fprintf(stderr, "%s:%d: %s == %lld, expected %lld\n",       \
                         __FILE__, __LINE__, #actual, a_, e_);               \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

static void check_json_has(const std::string& json, const char* frag, int line) {
    if (json.find(frag) == std::string::npos) {
        std::fprintf(stderr, "%s:%d: JSON lacks %s in %s\n", __FILE__, line, frag, json.c_str());
        ++g_failures;
    }
}
#define CHECK_JSON(json, frag) check_json_has(json, frag, __LINE__)

enum Window : uint8_t { kTelemetry = 1, kHolding = 2, kBoth = 3 };

// A unit (src) whose windows reach the controller's image (dst) as the master
// would deliver them, decoded and fed to a TelemetryFeed like
// applyMaconMapping() does.
struct Rig {
    MaconImage src;
    MaconImage dst;
    TelemetryFeed feed;
    MaconState ms{};

    Rig() {
        src.set_temp(MaconField::SuctionTemp, -12);
        src.set_temp(MaconField::DischargeTemp, 55);
        src.set_temp(MaconField::IpmTemp, 41);
        src.set_value(MaconField::CompressorFreq, 62);
        src.set_value(MaconField::FanLevel, 600);
        src.set_value(MaconField::AcCurrent, 12);
        src.set_value(MaconField::DcVoltage, 320);
        src.set_value(MaconField::PrimaryEev, 240);
        src.set_value(MaconField::AuxEev, 120);
        src.set_value(MaconField::RealtimePower, 3000);
    }

    void deliver(uint8_t windows, uint32_t now) {
        uint16_t buf[256] = {};
        uint16_t base = 0;
        const uint16_t n = src.raw(&base, buf, 256);
        MaconCoverage cov{false, false, 0};
        auto window = [&](uint16_t first, uint16_t count) {
            CHECK(first >= base && first + count <= base + n);
            cov.merge(dst.ingest(first, buf + (first - base), count));
        };
        if (windows & kTelemetry) window(TELEMETRY_FIRST, TELEMETRY_COUNT);
        if (windows & kHolding) window(HOLDING_FIRST, HOLDING_COUNT);
        dst.decode(&ms);
        feed.ingest(&cov, false, ms, true, 9000, now);
    }

    // A local write echo: no bus data, no new reading.
    void echo(uint32_t now) {
        dst.decode(&ms);
        feed.ingest(nullptr, false, ms, true, 9000, now);
    }

    // The cut at `deadline`, as cutIfDueLocked() builds it, through to JSON.
    std::string cut(uint32_t deadline, history_telemetry_sample_t* out) {
        TelemetryCut c;
        c.unix_s = 1'800'000'000u + deadline / 1000u;
        c.snap.connected = feed.fresh(MaconField::CompressorFreq, deadline);
        feed.fill_snapshot(TelemetryFeed::readings_from(ms), deadline, &c.snap);
        feed.take(deadline, &c);
        telemetry_cut_to_sample(c, out);
        char line[512];
        const int n = telemetry_sample_json(*out, true, line, sizeof(line));
        return std::string(line, (size_t)n);
    }

    // Each window every second over [from, to).
    void run(uint8_t windows, uint32_t from, uint32_t to) {
        for (uint32_t t = from; t < to; t += 1000) deliver(windows, t);
    }
};

static constexpr uint16_t kTel = HISTORY_TELEMETRY_SUCTION_VALID | HISTORY_TELEMETRY_DISCHARGE_VALID |
                                 HISTORY_TELEMETRY_IPM_VALID | HISTORY_TELEMETRY_COMPRESSOR_HZ_VALID |
                                 HISTORY_TELEMETRY_EEV_VALID;
static constexpr uint16_t kHold = HISTORY_TELEMETRY_FAN_VALID | HISTORY_TELEMETRY_EEV_AUX_VALID |
                                  HISTORY_TELEMETRY_AC_CURRENT_VALID | HISTORY_TELEMETRY_DC_BUS_VALID;

static void test_window_layout() {
    // The fixture's premise: the nine fields split across the two windows.
    auto in = [](MaconField f, uint16_t first, uint16_t count) {
        const uint16_t a = macon_field_address(f);
        return a >= first && a < first + count;
    };
    for (MaconField f : {MaconField::SuctionTemp, MaconField::DischargeTemp, MaconField::IpmTemp,
                         MaconField::CompressorFreq, MaconField::PrimaryEev, MaconField::RealtimePower})
        CHECK(in(f, TELEMETRY_FIRST, TELEMETRY_COUNT));
    for (MaconField f : {MaconField::FanLevel, MaconField::AuxEev, MaconField::AcCurrent,
                         MaconField::DcVoltage})
        CHECK(in(f, HOLDING_FIRST, HOLDING_COUNT));
}

static void test_both_windows() {
    Rig r;
    r.run(kBoth, 1000, 30000);
    history_telemetry_sample_t s;
    const std::string json = r.cut(30000, &s);
    CHECK_EQ_L(s.flags3, kTel | kHold);
    CHECK_EQ_L(s.suction_deci_c, -120);
    CHECK_EQ_L(s.discharge_deci_c, 550);
    CHECK_EQ_L(s.ipm_deci_c, 410);
    CHECK_EQ_L(s.compressor_deci_hz, 620);
    CHECK_EQ_L(s.fan_rpm, r.ms.fan_level);
    CHECK_EQ_L(s.eev_steps, r.ms.primary_eev);
    CHECK_EQ_L(s.eev_aux_steps, r.ms.aux_eev);
    CHECK_EQ_L(s.ac_deci_a, 120);
    CHECK_EQ_L(s.dc_bus_deci_v, 3200);
    CHECK(s.flags & HISTORY_TELEMETRY_POWER_VALID);
    CHECK_EQ_L(s.average_power_w, 3000);
    CHECK_JSON(json, "\"suc\":-120,\"dis\":550,\"ipm\":410,\"hz\":620,");
    CHECK_JSON(json, "\"amps\":120,\"vdc\":3200}");
    CHECK_JSON(json, "\"p\":3000,");
}

static void test_holding_window_missing() {
    // Only the telemetry window answers: its fields stay valid, the holding
    // window's fields go null (they were never received).
    Rig r;
    r.run(kTelemetry, 1000, 30000);
    history_telemetry_sample_t s;
    const std::string json = r.cut(30000, &s);
    CHECK_EQ_L(s.flags3, kTel);
    CHECK_EQ_L(s.compressor_deci_hz, 620);
    CHECK_JSON(json, "\"hz\":620,\"fan\":null,");
    CHECK_JSON(json, "\"eev2\":null,\"amps\":null,\"vdc\":null}");
    CHECK(s.flags & HISTORY_TELEMETRY_POWER_VALID);
}

static void test_telemetry_window_missing() {
    // Only the holding window answers. Its fields are valid; the telemetry
    // window's are null, and so is power (the unit reads as disconnected).
    Rig r;
    r.run(kHolding, 1000, 30000);
    history_telemetry_sample_t s;
    const std::string json = r.cut(30000, &s);
    CHECK_EQ_L(s.flags3, kHold);
    CHECK_EQ_L(s.ac_deci_a, 120);
    CHECK_EQ_L(s.dc_bus_deci_v, 3200);
    CHECK(!(s.flags & HISTORY_TELEMETRY_POWER_VALID));
    CHECK_JSON(json, "\"suc\":null,\"dis\":null,\"ipm\":null,\"hz\":null,");
    CHECK_JSON(json, "\"amps\":120,\"vdc\":3200}");
}

static void test_holding_window_stops() {
    // Both windows, then the holding window stops while the telemetry window
    // (compressor frequency) keeps answering. The holding fields must expire
    // on their own window: the compressor window must not keep them alive.
    Rig r;
    r.run(kBoth, 1000, 2000);           // holding last seen at 1000
    for (uint32_t t = 2000; t < 150000; t += 1000) {
        r.deliver(kTelemetry, t);
        r.echo(t + 500);                // write echoes bring no reading
    }
    history_telemetry_sample_t s;
    r.cut(120000, &s);                  // drains the earlier intervals
    // Interval 120..150 s: the AC current reading expired at 91 s.
    const std::string json = r.cut(150000, &s);
    CHECK_EQ_L(s.flags3, kTel);
    CHECK_JSON(json, "\"amps\":null,\"vdc\":null}");
    CHECK_JSON(json, "\"hz\":620,\"fan\":null,");
}

static void test_expiry_inside_interval() {
    // Both windows until 70 s, then silence. Readings expire 90 s after their
    // window, at 160 s: inside the 150..180 s interval.
    Rig r;
    r.run(kBoth, 1000, 71000);          // last delivery at 70 s
    history_telemetry_sample_t s;
    r.cut(150000, &s);                  // drains everything up to 150 s
    CHECK_EQ_L(s.flags3, kTel | kHold);

    // At 180 s the unit reads as disconnected. Hz and current were valid for
    // part of the interval (150..160 s), so they keep that part's average;
    // power, heat and COP keep their contract (null when disconnected at the
    // deadline); the instantaneous fields are stale, so null.
    std::string json = r.cut(180000, &s);
    CHECK(!(s.flags & HISTORY_TELEMETRY_CONNECTED));
    CHECK(!(s.flags & HISTORY_TELEMETRY_POWER_VALID));
    CHECK(!(s.flags2 & HISTORY_TELEMETRY_COP_VALID));
    CHECK_EQ_L(s.flags3, HISTORY_TELEMETRY_COMPRESSOR_HZ_VALID | HISTORY_TELEMETRY_AC_CURRENT_VALID);
    CHECK_EQ_L(s.compressor_deci_hz, 620);
    CHECK_EQ_L(s.ac_deci_a, 120);
    CHECK_JSON(json, "\"conn\":false,\"p\":null,");
    CHECK_JSON(json, "\"suc\":null,\"dis\":null,\"ipm\":null,\"hz\":620,\"fan\":null,");

    // The next interval has no valid time at all.
    json = r.cut(210000, &s);
    CHECK_EQ_L(s.flags3, 0);
    CHECK_JSON(json, "\"hz\":null,");
    CHECK_JSON(json, "\"amps\":null,");
}

static void test_time_weighted_average() {
    // 15 s at 60 Hz then 15 s at 80 Hz: the sample is the time average.
    Rig r;
    r.src.set_value(MaconField::CompressorFreq, 60);
    r.run(kBoth, 0, 15000);
    r.src.set_value(MaconField::CompressorFreq, 80);
    r.run(kBoth, 15000, 30000);
    history_telemetry_sample_t s;
    r.cut(30000, &s);
    CHECK_EQ_L(s.compressor_deci_hz, 700);
}

// #429 review item 8: applyMaconMapping() stamps its reading before it decodes
// and takes the state lock, so the recorder can cut at B while a mapping
// stamped B-500 is in flight. The late reading must start at B: the 500 ms
// before B must not be counted again in the next interval, and the closed
// sample keeps the value it had.
static void test_late_mapping_after_cut() {
    Rig r;
    r.run(kBoth, 1000, 30000);                 // 62 Hz up to the deadline
    history_telemetry_sample_t s;
    r.cut(30000, &s);
    CHECK_EQ_L(s.compressor_deci_hz, 620);
    r.src.set_value(MaconField::CompressorFreq, 80);
    r.deliver(kBoth, 29500);                    // in flight across the cut
    CHECK_EQ_L(r.feed.accepted_ms(29500), 30000);
    CHECK_EQ_L(r.feed.accepted_ms(30001), 30001);
    // Freshness is stamped at the accepted time too (30 s + 90 s).
    CHECK(r.feed.fresh(MaconField::CompressorFreq, 29500 + TelemetryFeed::kFreshnessMs + 300));
    r.run(kBoth, 30500, 45000);                 // 80 Hz over [30, 45) s
    r.src.set_value(MaconField::CompressorFreq, 40);
    r.run(kBoth, 45000, 60000);                 // 40 Hz over [45, 60) s
    r.cut(60000, &s);
    // Exactly 15 s at each value. Integrating the late reading from 29.5 s
    // would weight 80 Hz by 15.5 s and give 603.
    CHECK_EQ_L(s.compressor_deci_hz, 600);
}

int main() {
    test_late_mapping_after_cut();
    test_window_layout();
    test_both_windows();
    test_holding_window_missing();
    test_telemetry_window_missing();
    test_holding_window_stops();
    test_expiry_inside_interval();
    test_time_weighted_average();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("telemetry_feed: all tests passed\n");
    return 0;
}
