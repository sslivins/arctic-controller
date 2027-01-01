// Native unit tests for main/boot_evidence_store.cpp (#459, Stage 1).
//
// Stage 1 only records evidence: each boot saves what the LP STORE15 reset
// marker held before it was armed, plus the reset codes, OTA state and image.
// These tests cover the parts that have to be right before field data can be
// trusted: the stored format survives a reboot, corrupt or unreadable history
// is never mistaken for real history, a failed write is reported honestly,
// and the pin keeps the *first* candidate power-loss boot, only under the
// conservative rule the review agreed.
//
// A "boot" is reset_for_test() (RAM forgotten) + nvs_fake::reset_volatile()
// (uncommitted writes lost) + store_boot().

#include "esp_system.h"
#include "nvs_fake.h"

#include <cstdio>
#include <cstring>
#include <thread>
#include <atomic>
#include <vector>

#include "boot_evidence_store.h"

using namespace boot_evidence;

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                         #cond);                                           \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define CHECK_EQ_INT(actual, expected)                                      \
    do {                                                                    \
        long a_ = (long)(actual);                                           \
        long e_ = (long)(expected);                                         \
        if (a_ != e_) {                                                     \
            std::fprintf(stderr, "  FAIL %s:%d: %s -> %ld, expected %ld\n", \
                         __FILE__, __LINE__, #actual, a_, e_);              \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

static const char* NS = "boot_stats";
static const char* KEY = "boot_ring";

// A normal armed boot of image `sha` (first byte) from ota_0.
static BootRecord armed(uint8_t raw = 0x03, uint8_t idf = ESP_RST_SW, uint8_t sha = 0xA1)
{
    BootRecord r;
    r.boot_id = 0x1000 + raw;
    r.store15_pre = kMarkerMagic;
    r.store15_readback = kMarkerMagic;
    r.raw_reset = raw;
    r.idf_reason = idf;
    r.ota_state = kOtaValid;
    r.slot = 0x10;  // ota_0
    r.flags = kFlagWriteAttempted | kFlagReadbackOk | kFlagOtaReadOk;
    std::memset(r.elf_sha8, sha, sizeof(r.elf_sha8));
    std::strncpy(r.version, "3.19.0", sizeof(r.version) - 1);
    return r;
}

// The candidate: raw 0x07 OTHER_WDT that found the marker cleared.
static BootRecord blip(uint8_t sha = 0xA1)
{
    BootRecord r = armed(kRawCoreMwdt, ESP_RST_WDT, sha);
    r.store15_pre = 0;
    return r;
}

static void boot(const BootRecord& r)
{
    reset_for_test();
    nvs_fake::reset_volatile();
    store_boot(r);
}

static Snapshot snap()
{
    Snapshot s;
    snapshot(&s);
    return s;
}

static void fresh()
{
    nvs_fake::reset();
    reset_for_test();
}

static void test_encode_decode_round_trip()
{
    State st;
    for (int i = 0; i < 3; ++i) append(st, armed());
    append(st, blip());
    uint8_t buf[kBlobSize];
    encode(st, buf);
    State back;
    CHECK(decode(buf, sizeof(buf), &back));
    CHECK_EQ_INT(back.ring_len, 4);
    CHECK_EQ_INT(back.head, 4);
    CHECK_EQ_INT(back.next_seq, 5);
    CHECK_EQ_INT(back.pin_state, 1);
    CHECK_EQ_INT(back.pin[1].seq, 4);
    CHECK_EQ_INT(back.pin[0].seq, 3);
    CHECK_EQ_INT(ring_at(back, 3).raw_reset, kRawCoreMwdt);
    CHECK(std::strcmp(ring_at(back, 0).version, "3.19.0") == 0);
}

static void test_first_boot_and_reload()
{
    fresh();
    boot(armed(0x01, ESP_RST_POWERON));
    Snapshot s = snap();
    CHECK(s.history == History::Empty);
    CHECK(s.current_saved == SaveState::Saved);
    CHECK_EQ_INT(s.state.ring_len, 1);
    CHECK_EQ_INT(s.current.seq, 1);

    boot(armed());
    s = snap();
    CHECK(s.history == History::Ok);
    CHECK_EQ_INT(s.state.ring_len, 2);
    CHECK_EQ_INT(s.current.seq, 2);
    CHECK_EQ_INT(ring_at(s.state, 0).raw_reset, 0x01);
}

static void test_full_ring_reload_and_wrap()
{
    fresh();
    for (int i = 0; i < kRingSize + 3; ++i) boot(armed());
    Snapshot s = snap();
    CHECK(s.history == History::Ok);
    CHECK_EQ_INT(s.state.ring_len, kRingSize);
    // Oldest first: seq 4..11.
    for (int i = 0; i < kRingSize; ++i) CHECK_EQ_INT(ring_at(s.state, i).seq, 4 + i);
    // Reload a full ring from flash: same order, same next seq.
    reset_for_test();
    nvs_fake::reset_volatile();
    boot(armed());
    s = snap();
    CHECK_EQ_INT(ring_at(s.state, 0).seq, 5);
    CHECK_EQ_INT(ring_at(s.state, kRingSize - 1).seq, 12);
}

static void expect_invalid_recovery(const std::vector<uint8_t>& stored)
{
    nvs_fake::reset();
    reset_for_test();
    nvs_fake::seed_blob(NS, KEY, stored);
    boot(armed());
    Snapshot s = snap();
    CHECK(s.history == History::Invalid);
    CHECK(s.current_saved == SaveState::Saved);
    CHECK(s.stored == Stored::Saved);
    CHECK_EQ_INT(s.state.ring_len, 1);
    CHECK_EQ_INT(s.current.seq, 1);
    CHECK_EQ_INT(s.state.pin_state, 0);
    // No side counter any more: the blob is the only key written.
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetU32), 0);
    // The rewritten blob is valid again.
    boot(armed());
    CHECK(snap().history == History::Ok);
}

static void test_invalid_header_recovery()
{
    State st;
    for (int i = 0; i < 5; ++i) append(st, armed());
    std::vector<uint8_t> good(kBlobSize);
    encode(st, good.data());

    std::vector<uint8_t> b = good;
    b[0] = 9;  // version
    expect_invalid_recovery(b);

    b = good;
    b[1] = 55;  // record size
    expect_invalid_recovery(b);

    b = good;
    b[3] = 2;  // head inconsistent with a partial ring
    expect_invalid_recovery(b);

    b = good;
    b[2] = 9;  // ring_len > kRingSize
    expect_invalid_recovery(b);

    b = good;
    b[100] ^= 0x40;  // record byte: CRC mismatch
    expect_invalid_recovery(b);

    b = good;
    b.resize(kBlobSize - 8);  // shorter blob
    expect_invalid_recovery(b);

    b = good;
    b.resize(kBlobSize + 8);  // longer blob (get_blob: INVALID_LENGTH)
    expect_invalid_recovery(b);
}

static void test_unreadable_history_is_left_alone()
{
    fresh();
    boot(armed());
    boot(armed());
    std::vector<uint8_t> before;
    CHECK(nvs_fake::peek_blob(NS, KEY, &before));

    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::GetBlob, ESP_FAIL);
    const int sets = nvs_fake::call_count(nvs_fake::Op::SetBlob);
    store_boot(blip());
    Snapshot s = snap();
    CHECK(s.history == History::Unavailable);
    CHECK(s.current_saved == SaveState::Failed);
    CHECK(s.stored == Stored::Unknown);
    CHECK(s.pin_stored == Stored::Unknown);
    CHECK_EQ_INT(s.state.ring_len, 0);  // nothing confirmed to show
    CHECK(s.has_current);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetBlob), sets);
    std::vector<uint8_t> after;
    CHECK(nvs_fake::peek_blob(NS, KEY, &after));
    CHECK(before == after);
    // Clearing the pin must not rewrite an unread history either.
    const ClearResult cr = clear_pin();
    CHECK(cr.pin == ClearPin::Unavailable);
    CHECK(cr.err == ESP_ERR_INVALID_STATE);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetBlob), sets);

    // nvs_open failure: same, nothing written.
    reset_for_test();
    nvs_fake::fail_next(nvs_fake::Op::Open, ESP_FAIL);
    store_boot(armed());
    CHECK(snap().history == History::Unavailable);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetBlob), sets);
}

static void test_write_failures_are_uncertain()
{
    fresh();
    boot(armed());
    boot(armed());

    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    store_boot(armed());
    Snapshot s = snap();
    CHECK(s.current_saved == SaveState::Uncertain);
    CHECK(s.current_err == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    // Only confirmed history is published: the attempted record isn't in it.
    CHECK(s.stored == Stored::Uncertain);
    CHECK_EQ_INT(s.state.ring_len, 2);
    CHECK(s.pin_stored == Stored::Saved);  // no pin either way

    // The next boot reloads what is really on flash: 2 records.
    boot(armed());
    s = snap();
    CHECK(s.history == History::Ok);
    CHECK_EQ_INT(s.state.ring_len, 3);
    CHECK_EQ_INT(s.current.seq, 3);

    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    store_boot(armed());
    CHECK(snap().current_saved == SaveState::Uncertain);
    boot(armed());
    CHECK_EQ_INT(snap().current.seq, 4);
}

static void test_pin_rule_negatives()
{
    const BootRecord p = [] { BootRecord r = armed(); r.seq = 7; return r; }();
    auto c0 = [] { BootRecord r = blip(); r.seq = 8; return r; };

    CHECK(pin_eligible(p, c0()));

    BootRecord c = c0();
    c.raw_reset = 0x10;  // SYS_RWDT
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.raw_reset = 0x09;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.idf_reason = ESP_RST_INT_WDT;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.store15_pre = kMarkerMagic;  // marker survived: not a power loss
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.store15_pre = 0xDEADBEEF;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.ota_state = kOtaPendingVerify;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.flags &= (uint8_t)~kFlagOtaReadOk;  // state unknown
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.ota_state = kOtaUndefined;  // factory / no otadata: accepted
    CHECK(pin_eligible(p, c));
    c = c0();
    c.slot = 0x11;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.elf_sha8[7] ^= 1;
    CHECK(!pin_eligible(p, c));
    c = c0();
    c.seq = 9;  // gap in saved records
    CHECK(!pin_eligible(p, c));

    BootRecord q = p;
    q.ota_state = kOtaPendingVerify;
    CHECK(!pin_eligible(q, c0()));
    q = p;
    q.ota_state = kOtaUnknown;
    q.flags &= (uint8_t)~kFlagOtaReadOk;
    CHECK(!pin_eligible(q, c0()));
    q = p;
    q.flags &= (uint8_t)~kFlagReadbackOk;
    CHECK(!pin_eligible(q, c0()));
    q = p;
    q.flags &= (uint8_t)~kFlagWriteAttempted;  // write-disabled build
    q.store15_readback = 0;
    CHECK(!pin_eligible(q, c0()));
    q = p;
    q.store15_readback = 0x12345678;
    CHECK(!pin_eligible(q, c0()));
}

static void test_first_pair_wins_and_hits_count()
{
    fresh();
    boot(armed());
    boot(blip());
    Snapshot s = snap();
    CHECK_EQ_INT(s.state.pin_state, 1);
    CHECK_EQ_INT(s.state.pin_hits, 0);
    CHECK(s.pin_stored == Stored::Saved);
    CHECK_EQ_INT(s.state.pin[0].seq, 1);
    CHECK_EQ_INT(s.state.pin[1].seq, 2);

    // A blip right after a blip: predecessor's readback is magic (it armed),
    // so it counts as another hit; the pin itself doesn't move.
    boot(blip());
    s = snap();
    CHECK_EQ_INT(s.state.pin_hits, 1);
    CHECK_EQ_INT(s.state.pin[1].seq, 2);

    // Restarts and non-eligible watchdog boots leave hits alone.
    for (int i = 0; i < 12; ++i) boot(armed());
    BootRecord rtc = blip();
    rtc.raw_reset = 0x10;
    boot(rtc);
    s = snap();
    CHECK_EQ_INT(s.state.pin_hits, 1);
    CHECK_EQ_INT(s.state.pin[1].seq, 2);  // survives ring wrap
    CHECK_EQ_INT(s.state.ring_len, kRingSize);

    boot(armed());
    boot(blip());
    CHECK_EQ_INT(snap().state.pin_hits, 2);
}

static void test_clear_pin()
{
    fresh();
    boot(armed());
    boot(blip());
    CHECK_EQ_INT(snap().state.pin_state, 1);

    // Write failure: the pin stays shown (flash may still hold it), uncertain.
    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_FAIL);
    ClearResult r = clear_pin();
    CHECK(r.pin == ClearPin::Uncertain && r.err == ESP_FAIL);
    Snapshot s = snap();
    CHECK_EQ_INT(s.state.pin_state, 1);
    CHECK(s.pin_stored == Stored::Uncertain);
    CHECK(s.pin_err == ESP_FAIL);
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(clear_pin().pin == ClearPin::Uncertain);
    CHECK_EQ_INT(snap().state.pin_state, 1);
    // Open failure: nothing written this time; still uncertain from before.
    nvs_fake::fail_next(nvs_fake::Op::Open, ESP_FAIL);
    r = clear_pin();
    CHECK(r.pin == ClearPin::Failed && r.err == ESP_FAIL);
    CHECK(snap().pin_stored == Stored::Uncertain);
    boot(armed());  // none of the writes committed: flash still has the pin
    s = snap();
    CHECK_EQ_INT(s.state.pin_state, 1);
    CHECK(s.pin_stored == Stored::Saved);
    CHECK(s.pin_err == ESP_OK);

    // Success: cleared and persisted; the ring is kept.
    r = clear_pin();
    CHECK(r.pin == ClearPin::Cleared && r.err == ESP_OK);
    s = snap();
    CHECK_EQ_INT(s.state.pin_state, 0);
    CHECK_EQ_INT(s.state.pin_hits, 0);
    CHECK(s.pin_stored == Stored::Saved);
    CHECK_EQ_INT(s.state.ring_len, 3);
    boot(armed());
    s = snap();
    CHECK_EQ_INT(s.state.pin_state, 0);
    CHECK_EQ_INT(s.state.ring_len, 4);

    // A new candidate after the clear pins again.
    boot(blip());
    CHECK_EQ_INT(snap().state.pin_state, 1);
    CHECK_EQ_INT(snap().state.pin[1].seq, 5);
}

static void test_clear_known_empty_writes_nothing()
{
    fresh();
    boot(armed());
    boot(armed());
    const int opens = nvs_fake::call_count(nvs_fake::Op::Open);
    const int sets = nvs_fake::call_count(nvs_fake::Op::SetBlob);
    // An NVS that would fail is never even opened.
    nvs_fake::fail_next(nvs_fake::Op::Open, ESP_FAIL);
    ClearResult r = clear_pin();
    nvs_fake::clear_failures();
    CHECK(r.pin == ClearPin::AlreadyEmpty && r.err == ESP_OK);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::Open), opens);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetBlob), sets);
    char buf[320];
    CHECK_EQ_INT(format_clear_response(ESP_OK, r, buf, sizeof(buf)), 200);
    CHECK(std::strstr(buf, "\"pin\":\"already_empty\"") != nullptr);
    CHECK(std::strstr(buf, "\"pin_cleared\":true") != nullptr);

    // Same after a failed append with nothing to pin: neither possible flash
    // state has a pin, so there is nothing to clear.
    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_FAIL);
    store_boot(armed());
    CHECK(clear_pin().pin == ClearPin::AlreadyEmpty);
    CHECK(snap().current_saved == SaveState::Uncertain);  // nothing rewrote it
}

static void test_failed_append_keeps_saved_pin()
{
    fresh();
    boot(armed());
    boot(blip());
    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    store_boot(armed());
    Snapshot s = snap();
    CHECK(s.current_saved == SaveState::Uncertain);
    CHECK(s.stored == Stored::Uncertain);
    CHECK_EQ_INT(s.state.ring_len, 2);     // confirmed history only
    CHECK_EQ_INT(s.state.pin_state, 1);    // the pin from flash
    CHECK(s.pin_stored == Stored::Saved);  // same pin in both possible states
    CHECK(s.pin_err == ESP_OK);            // no pin write failed

    // Clearing writes the full attempted history, so this boot's record lands
    // too, and every published status describes that one write.
    CHECK(clear_pin().pin == ClearPin::Cleared);
    s = snap();
    CHECK(s.stored == Stored::Saved);
    CHECK(s.current_saved == SaveState::Saved);
    CHECK(s.current_err == ESP_OK);
    CHECK_EQ_INT(s.state.ring_len, 3);
    CHECK_EQ_INT(ring_at(s.state, 2).seq, s.current.seq);
    CHECK_EQ_INT(s.state.pin_state, 0);
    boot(armed());
    CHECK_EQ_INT(snap().state.ring_len, 4);
    CHECK_EQ_INT(snap().state.pin_state, 0);
}

static void test_uncertain_first_pin_not_published()
{
    fresh();
    boot(armed());
    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    store_boot(blip());
    Snapshot s = snap();
    CHECK(s.current_saved == SaveState::Uncertain);
    CHECK_EQ_INT(s.state.pin_state, 0);  // the attempted pin isn't shown as saved
    CHECK(s.pin_stored == Stored::Uncertain);
    CHECK(s.pin_err == ESP_FAIL);
    // Clearing is a real write (flash may hold the pin) and settles both.
    CHECK(clear_pin().pin == ClearPin::Cleared);
    s = snap();
    CHECK(s.pin_stored == Stored::Saved && s.stored == Stored::Saved);
    CHECK(s.current_saved == SaveState::Saved);
    CHECK_EQ_INT(s.state.pin_state, 0);
    CHECK_EQ_INT(s.state.ring_len, 2);
}

static void test_uncertain_clear_keeps_possible_pin()
{
    // Uncertain first-pin append, then an uncertain clear, then a retry. Flash
    // may still hold the pin from the append (IDF: the new value can be written
    // before an error), so the retry must write, never answer already_empty.
    fresh();
    boot(armed());
    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    store_boot(blip());
    CHECK(snap().pin_stored == Stored::Uncertain);

    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    ClearResult r = clear_pin();
    CHECK(r.pin == ClearPin::Uncertain);
    Snapshot s = snap();
    CHECK(s.pin_stored == Stored::Uncertain);  // the appended pin is still possible
    CHECK(s.stored == Stored::Uncertain);

    // A retry that can't open NVS writes nothing and settles nothing.
    nvs_fake::fail_next(nvs_fake::Op::Open, ESP_FAIL);
    CHECK(clear_pin().pin == ClearPin::Failed);
    CHECK(snap().pin_stored == Stored::Uncertain);

    const int sets = nvs_fake::call_count(nvs_fake::Op::SetBlob);
    r = clear_pin();
    CHECK(r.pin == ClearPin::Cleared && r.err == ESP_OK);
    CHECK_EQ_INT(nvs_fake::call_count(nvs_fake::Op::SetBlob), sets + 1);
    s = snap();
    CHECK(s.pin_stored == Stored::Saved && s.stored == Stored::Saved);
    CHECK(s.current_saved == SaveState::Saved);
    CHECK_EQ_INT(s.state.ring_len, 2);
    // Now it is settled: a further clear has nothing to do.
    CHECK(clear_pin().pin == ClearPin::AlreadyEmpty);
    boot(armed());
    CHECK_EQ_INT(snap().state.pin_state, 0);
    CHECK_EQ_INT(snap().state.ring_len, 3);

    // A reload settles it too: uncertain append + uncertain clear, then reboot
    // with the clear never committed. Flash still has the pre-append history.
    fresh();
    boot(armed());
    reset_for_test();
    nvs_fake::reset_volatile();
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    store_boot(blip());
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(clear_pin().pin == ClearPin::Uncertain);
    boot(armed());
    s = snap();
    CHECK(s.pin_stored == Stored::Saved);
    CHECK_EQ_INT(s.state.pin_state, 0);
    CHECK(clear_pin().pin == ClearPin::AlreadyEmpty);
}

static void test_saved_pin_reload_is_saved()
{
    fresh();
    boot(armed());
    boot(blip());
    for (int i = 0; i < 3; ++i) boot(armed());
    Snapshot s = snap();
    CHECK_EQ_INT(s.state.pin_state, 1);
    CHECK(s.pin_stored == Stored::Saved);
    CHECK(s.stored == Stored::Saved);
    CHECK(s.pin_err == ESP_OK);
}

static void test_clear_response()
{
    char buf[320];
    const ClearResult ok{ClearPin::Cleared, ESP_OK};
    CHECK_EQ_INT(format_clear_response(ESP_OK, ok, buf, sizeof(buf)), 200);
    CHECK(std::strcmp(buf, "{\"success\":true,\"counters_cleared\":true,\"pin_cleared\":true,"
                           "\"pin\":\"cleared\"}") == 0);

    // Counter save failed, pin fine: reported separately.
    CHECK_EQ_INT(format_clear_response(ESP_ERR_NVS_NOT_ENOUGH_SPACE, ok, buf, sizeof(buf)), 500);
    CHECK(std::strstr(buf, "\"success\":false,\"counters_cleared\":false,\"pin_cleared\":true") !=
          nullptr);
    CHECK(std::strstr(buf, "cleared counters (ESP_ERR_NVS_NOT_ENOUGH_SPACE)") != nullptr);
    CHECK(std::strstr(buf, "boot evidence") == nullptr);

    // Pin failed, counters fine.
    const ClearResult bad{ClearPin::Uncertain, ESP_FAIL};
    CHECK_EQ_INT(format_clear_response(ESP_OK, bad, buf, sizeof(buf)), 500);
    CHECK(std::strstr(buf, "\"counters_cleared\":true,\"pin_cleared\":false,\"pin\":\"uncertain\"") !=
          nullptr);
    CHECK(std::strstr(buf, "saved boot evidence (ESP_FAIL)") != nullptr);
    CHECK(std::strstr(buf, "counters (") == nullptr);

    // Both, with an unreadable history.
    const ClearResult un{ClearPin::Unavailable, ESP_ERR_INVALID_STATE};
    CHECK_EQ_INT(format_clear_response(ESP_FAIL, un, buf, sizeof(buf)), 500);
    CHECK(std::strstr(buf, "\"pin\":\"unavailable\"") != nullptr);
    CHECK(std::strstr(buf, "counters (ESP_FAIL); Could not clear") != nullptr);
    CHECK(buf[std::strlen(buf) - 1] == '}');

    const ClearResult empty{ClearPin::AlreadyEmpty, ESP_OK};
    CHECK_EQ_INT(format_clear_response(ESP_OK, empty, buf, sizeof(buf)), 200);
    CHECK(std::strstr(buf, "\"success\":true") != nullptr);
}

static void test_snapshot_consistent_during_clear()
{
    fresh();
    boot(armed());
    boot(blip());
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::thread reader([&] {
        while (!stop.load()) {
            Snapshot s;
            snapshot(&s);
            // Pin and its records always agree.
            if (s.state.pin_state == 1 && s.state.pin[1].raw_reset != kRawCoreMwdt) ++bad;
            if (s.state.pin_state == 0 && s.state.pin[1].seq != 0) ++bad;
        }
    });
    for (int i = 0; i < 200; ++i) {
        clear_pin();
        boot(armed());
        boot(blip());
    }
    stop = true;
    reader.join();
    CHECK_EQ_INT(bad.load(), 0);
}

static void test_boot_stats_untouched()
{
    // Stage 1 must not change classification: the evidence store never writes
    // the boot_stats counters it shares a namespace with.
    fresh();
    nvs_fake::seed_u32(NS, "bo_count", 3);
    nvs_fake::seed_u32(NS, "wdt_cnt", 5);
    nvs_fake::seed_u32(NS, "panic_strk", 1);
    boot(armed());
    boot(blip());
    clear_pin();
    uint32_t v = 0;
    CHECK(nvs_fake::peek_u32(NS, "bo_count", &v));
    CHECK_EQ_INT(v, 3);
    CHECK(nvs_fake::peek_u32(NS, "wdt_cnt", &v));
    CHECK_EQ_INT(v, 5);
    CHECK(nvs_fake::peek_u32(NS, "panic_strk", &v));
    CHECK_EQ_INT(v, 1);
}

// #461: outside flash mode the store neither opens, reads nor writes NVS, and
// a clear is refused; the next flash-mode boot sees the untouched history.
static int nvs_ops()
{
    using nvs_fake::Op;
    return nvs_fake::call_count(Op::Open) + nvs_fake::call_count(Op::GetBlob) +
           nvs_fake::call_count(Op::SetBlob) + nvs_fake::call_count(Op::Commit);
}

static void test_not_persistent_touches_nothing()
{
    fresh();
    boot(armed());
    boot(armed());
    boot(blip());  // a pin on flash
    std::vector<uint8_t> before;
    CHECK(nvs_fake::peek_blob(NS, KEY, &before));
    const int ops = nvs_ops();

    reset_for_test();
    nvs_fake::reset_volatile();
    store_boot(blip(), false);
    Snapshot s = snap();
    CHECK(s.history == History::NotPersistent);
    CHECK(s.has_current);
    CHECK(s.current_saved == SaveState::Failed);
    CHECK(s.current_err == ESP_ERR_INVALID_STATE);
    CHECK(s.stored == Stored::Unknown);
    CHECK_EQ_INT(s.state.ring_len, 0);

    ClearResult c = clear_pin(false);
    CHECK(c.pin == ClearPin::NotPersistent);
    CHECK(std::strcmp(clear_pin_name(c.pin), "not_persistent") == 0);
    CHECK_EQ_INT(nvs_ops(), ops);
    std::vector<uint8_t> after;
    CHECK(nvs_fake::peek_blob(NS, KEY, &after));
    CHECK(before == after);

    char body[320];
    CHECK_EQ_INT(format_not_persistent_response(body, sizeof(body)), 409);
    CHECK(std::strstr(body, "\"success\":false") != nullptr);
    CHECK(std::strstr(body, "\"pin\":\"not_persistent\"") != nullptr);
    CHECK(std::strstr(body, "\"counters_cleared\":false") != nullptr);

    // Back in flash mode: the history and pin from before are intact.
    boot(armed());
    s = snap();
    CHECK(s.history == History::Ok);
    CHECK_EQ_INT(s.state.ring_len, 4);
    CHECK_EQ_INT(s.state.pin_state, 1);
}

int main()
{
    struct {
        const char* name;
        void (*fn)();
    } tests[] = {
        {"encode_decode_round_trip", test_encode_decode_round_trip},
        {"first_boot_and_reload", test_first_boot_and_reload},
        {"full_ring_reload_and_wrap", test_full_ring_reload_and_wrap},
        {"invalid_header_recovery", test_invalid_header_recovery},
        {"unreadable_history_is_left_alone", test_unreadable_history_is_left_alone},
        {"write_failures_are_uncertain", test_write_failures_are_uncertain},
        {"pin_rule_negatives", test_pin_rule_negatives},
        {"first_pair_wins_and_hits_count", test_first_pair_wins_and_hits_count},
        {"clear_pin", test_clear_pin},
        {"clear_known_empty_writes_nothing", test_clear_known_empty_writes_nothing},
        {"failed_append_keeps_saved_pin", test_failed_append_keeps_saved_pin},
        {"uncertain_first_pin_not_published", test_uncertain_first_pin_not_published},
        {"uncertain_clear_keeps_possible_pin", test_uncertain_clear_keeps_possible_pin},
        {"saved_pin_reload_is_saved", test_saved_pin_reload_is_saved},
        {"clear_response", test_clear_response},
        {"snapshot_consistent_during_clear", test_snapshot_consistent_during_clear},
        {"boot_stats_untouched", test_boot_stats_untouched},
        {"not_persistent_touches_nothing", test_not_persistent_touches_nothing},
    };
    for (auto& t : tests) {
        const int before = g_failures;
        t.fn();
        std::printf("%s %s\n", g_failures == before ? "PASS" : "FAIL", t.name);
    }
    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
