// Native unit tests for main/history_storage.cpp -- the dual-bank event
// journal and the telemetry ring, run against a flash image with real NOR
// semantics.
//
// What existed before: tests/api/test_temperature_history.py, which opens
// history_storage.cpp as TEXT and asserts that certain strings appear in it.
// It would pass with the flash layout completely broken. Everything else was a
// black-box HTTP call to the one physical controller, which cannot erase and
// refill a 2 MB partition per assertion, and certainly cannot lose power in
// the middle of a compaction.
//
// The claims under test are the ones the header makes and nothing verified:
//   * "the old committed bank remains valid until the replacement bank is
//     fully written and committed"  (history_storage.h, replace_events)
//   * records survive a reboot, and a corrupt record is rejected rather than
//     returned as plausible garbage
//   * the telemetry ring wraps without losing the ordering guarantee
//
// HOW A REBOOT IS MODELLED (this matters -- see run_scenario below):
// history_storage.cpp holds its state in file-scope statics and its init()
// early-returns once s_partition is set. So calling init() a second time in
// the same process does nothing, and any "survives a reboot" assertion written
// that way passes vacuously -- it re-reads RAM, never flash. A reboot here is
// therefore a new process (fork, cold statics) over a flash image held in
// shared memory (the medium outlives the process, exactly like real hardware).
//
// Refs #217 (T10, T14).

#include "esp_crc.h"
#include "esp_partition_fake.h"
#include "heap_fake.h"
#include "history_storage.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define CHECK_ERR(expr, expected)                                              \
    do {                                                                       \
        esp_err_t e_ = (expr);                                                 \
        if (e_ != (expected)) {                                                \
            std::printf("  FAIL %s:%d: %s -> %s, expected %s\n", __FILE__,     \
                        __LINE__, #expr, esp_err_to_name(e_),                  \
                        esp_err_to_name(expected));                            \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

namespace {

constexpr size_t EVENT_REGION = HISTORY_EVENT_REGION_SIZE;

event_entry_t make_event(uint32_t ts, uint32_t payload) {
    event_entry_t e{};
    e.timestamp = ts;
    e.boot_id = 0xABCD1234;
    e.uptime_ms = ts * 1000ull;
    e.type = (event_type_t)1;
    e.payload = payload;
    return e;
}

history_telemetry_sample_t make_sample(uint32_t ts, uint32_t seq, int16_t inlet) {
    history_telemetry_sample_t s{};
    s.timestamp = ts;
    s.sequence = seq;
    s.inlet_deci_c = inlet;
    s.outlet_deci_c = (int16_t)(inlet + 20);
    s.setpoint_deci_c = 450;
    s.mode = HISTORY_TELEMETRY_MODE_HEATING;
    s.flags = HISTORY_TELEMETRY_CONNECTED | HISTORY_TELEMETRY_INLET_VALID;
    return s;
}

// First boot of a device whose history partition has never been written.
void fresh_device() {
    flash_fake::install_history_partition();
    CHECK_ERR(history_storage_init(), ESP_OK);
}

// A later boot: the image is whatever the previous phase left behind.
void boot() { CHECK_ERR(history_storage_init(), ESP_OK); }

struct LoadResult {
    std::vector<event_entry_t> entries;
    std::vector<uint32_t> ids;
    size_t count = 0;
    uint32_t next_id = 0;
};

LoadResult load_events(size_t capacity = 64) {
    LoadResult r;
    r.entries.resize(capacity);
    r.ids.resize(capacity);
    CHECK_ERR(history_storage_load_events(r.entries.data(), r.ids.data(), capacity,
                                          &r.count, &r.next_id),
              ESP_OK);
    return r;
}

size_t telemetry_count() {
    std::vector<history_telemetry_sample_t> out(4096);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    return count;
}

// ------------------------------------------------------------------------
// Initialisation
// ------------------------------------------------------------------------
void init_requires_the_partition() {
    // No partition installed at all.
    CHECK_ERR(history_storage_init(), ESP_ERR_NOT_FOUND);
}

void init_rejects_a_partition_that_is_too_small() {
    flash_fake::install("history", 0x40, EVENT_REGION - 4096);
    CHECK_ERR(history_storage_init(), ESP_ERR_INVALID_SIZE);
}

void blank_device_yields_an_empty_journal() {
    fresh_device();
    CHECK(load_events().count == 0);
}

void init_formats_the_journal_rather_than_trusting_erased_flash() {
    // A blank device must end up with a committed bank header, otherwise the
    // first append after a power cut would have nothing to attach to.
    fresh_device();
    CHECK(flash_fake::bytes_written() > 0);
    CHECK(!flash_fake::is_erased("history", 0, 32));
}

// ------------------------------------------------------------------------
// Append / reload
// ------------------------------------------------------------------------
void write_two_events() {
    fresh_device();
    event_entry_t a = make_event(1000, 11);
    event_entry_t b = make_event(2000, 22);
    CHECK_ERR(history_storage_append_event(1, &a), ESP_OK);
    CHECK_ERR(history_storage_append_event(2, &b), ESP_OK);
    CHECK(load_events().count == 2);
}

void expect_two_events_after_reboot() {
    boot();
    LoadResult r = load_events();
    CHECK(r.count == 2);
    if (r.count == 2) {
        CHECK(r.entries[0].timestamp == 1000 && r.entries[0].payload == 11);
        CHECK(r.entries[1].timestamp == 2000 && r.entries[1].payload == 22);
        CHECK(r.ids[0] == 1 && r.ids[1] == 2);
    }
}

void events_load_oldest_first() {
    fresh_device();
    for (uint32_t i = 1; i <= 5; ++i) {
        event_entry_t e = make_event(i * 100, i);
        CHECK_ERR(history_storage_append_event(i, &e), ESP_OK);
    }
    LoadResult r = load_events();
    CHECK(r.count == 5);
    for (size_t i = 0; i + 1 < r.count; ++i) {
        CHECK(r.entries[i].timestamp < r.entries[i + 1].timestamp);
    }
}

void write_event_then_backfill_its_timestamp() {
    // The header calls this out: updating an existing event reuses the event
    // ID so a timestamp backfill does not rewrite flash.
    fresh_device();
    event_entry_t e = make_event(0, 7);  // time not synced yet
    CHECK_ERR(history_storage_append_event(42, &e), ESP_OK);
    e.timestamp = 1700000000;            // backfilled after NTP
    CHECK_ERR(history_storage_append_event(42, &e), ESP_OK);
}

void expect_one_backfilled_event_after_reboot() {
    boot();
    LoadResult r = load_events();
    CHECK(r.count == 1);
    if (r.count == 1) {
        CHECK(r.ids[0] == 42);
        CHECK(r.entries[0].timestamp == 1700000000);
    }
}

void write_event_with_id_nine() {
    fresh_device();
    event_entry_t e = make_event(500, 1);
    CHECK_ERR(history_storage_append_event(9, &e), ESP_OK);
}

void expect_next_event_id_past_nine() {
    boot();
    CHECK(load_events().next_id > 9);
}

void load_respects_caller_capacity() {
    fresh_device();
    for (uint32_t i = 1; i <= 10; ++i) {
        event_entry_t e = make_event(i * 10, i);
        CHECK_ERR(history_storage_append_event(i, &e), ESP_OK);
    }
    CHECK(load_events(4).count <= 4);
}

// ------------------------------------------------------------------------
// Corruption
// ------------------------------------------------------------------------
void write_two_events_then_corrupt_the_first_record() {
    fresh_device();
    event_entry_t a = make_event(1000, 11);
    event_entry_t b = make_event(2000, 22);
    CHECK_ERR(history_storage_append_event(1, &a), ESP_OK);
    CHECK_ERR(history_storage_append_event(2, &b), ESP_OK);
    CHECK(load_events().count == 2);

    // Clear bits inside the first record. NOR can only clear bits, so this is
    // a physically possible corruption and the CRC must notice.
    for (size_t off = 4096; off < 4096 + 64; ++off) {
        flash_fake::corrupt_byte("history", off, 0x7f);
    }
}

void expect_corrupt_record_rejected_after_reboot() {
    boot();
    LoadResult r = load_events();
    // The corrupted record must not be handed back as if it were valid.
    CHECK(r.count < 2);
    for (size_t i = 0; i < r.count; ++i) {
        CHECK(r.entries[i].timestamp == 2000);
        CHECK(r.entries[i].payload == 22);
    }
}

// A record of an event type this build doesn't know (written by newer
// firmware before a rollback) is intact: it must be skipped, not treated as a
// corrupt tail that drops every later event.
void write_known_unknown_known_events() {
    fresh_device();
    event_entry_t a = make_event(1000, 11);
    event_entry_t future = make_event(1500, 99);
    future.type = (event_type_t)(EVENT_TYPE_COUNT + 3);
    event_entry_t b = make_event(2000, 22);
    CHECK_ERR(history_storage_append_event(1, &a), ESP_OK);
    CHECK_ERR(history_storage_append_event(2, &future), ESP_OK);
    CHECK_ERR(history_storage_append_event(3, &b), ESP_OK);
}

void expect_unknown_type_skipped_and_later_history_kept() {
    boot();
    LoadResult r = load_events();
    CHECK(r.count == 2);
    if (r.count == 2) {
        CHECK(r.ids[0] == 1 && r.entries[0].payload == 11);
        CHECK(r.ids[1] == 3 && r.entries[1].payload == 22);
    }
    CHECK(r.next_id > 3);  // the skipped record's id stays reserved
    // Appending continues after the last record instead of overwriting it.
    event_entry_t c = make_event(3000, 33);
    CHECK_ERR(history_storage_append_event(r.next_id, &c), ESP_OK);
    LoadResult r2 = load_events();
    CHECK(r2.count == 3);
    if (r2.count == 3) CHECK(r2.entries[2].payload == 33 && r2.entries[1].payload == 22);
}

void write_an_event_then_wipe_the_journal() {
    fresh_device();
    event_entry_t a = make_event(1000, 11);
    CHECK_ERR(history_storage_append_event(1, &a), ESP_OK);

    // Both bank headers destroyed, as after a bad flash or a factory erase.
    std::vector<uint8_t> blank(EVENT_REGION, 0xff);
    flash_fake::poke("history", 0, blank.data(), blank.size());
}

void expect_wiped_journal_reinitialises_and_is_usable() {
    boot();
    CHECK(load_events().count == 0);  // empty, but not broken
    event_entry_t b = make_event(3000, 33);
    CHECK_ERR(history_storage_append_event(1, &b), ESP_OK);
    CHECK(load_events().count == 1);
}

// ------------------------------------------------------------------------
// Compaction atomicity -- the claim that motivated this whole harness
// ------------------------------------------------------------------------
void compact_eight_events() {
    fresh_device();
    std::vector<event_entry_t> entries;
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 8; ++i) {
        entries.push_back(make_event(1000 + i, i));
        ids.push_back(i + 1);
    }
    CHECK_ERR(history_storage_replace_events(entries.data(), ids.data(),
                                             entries.size(), 0, entries.size()),
              ESP_OK);
    CHECK(load_events().count == 8);
}

void expect_eight_events_after_reboot() {
    boot();
    CHECK(load_events().count == 8);
}

void lose_power_partway_through_a_compaction() {
    // history_storage.h: "The old committed bank remains valid until the
    // replacement bank is fully written and committed."
    //
    // This is THE atomicity claim, and it is unreachable on hardware without
    // cutting power at an exact instant. Here it is one function call -- but a
    // SINGLE cut point is not enough. The first version of this test cut power
    // after exactly 2 flash operations, and a mutant that committed the
    // replacement bank before writing any records into it still passed,
    // because at that one instant the two behaved alike. The cut point is
    // swept by the caller (see HS_POWER_LOSS_AFTER) so every step of the
    // sequence is exercised.
    const char *env = getenv("HS_POWER_LOSS_AFTER");
    const int cut = env ? atoi(env) : 2;

    fresh_device();
    for (uint32_t i = 1; i <= 4; ++i) {
        event_entry_t e = make_event(i * 100, i);
        CHECK_ERR(history_storage_append_event(i, &e), ESP_OK);
    }
    CHECK(load_events().count == 4);

    std::vector<event_entry_t> entries;
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 4; ++i) {
        entries.push_back(make_event(9000 + i, 90 + i));
        ids.push_back(100 + i);
    }

    flash_fake::power_loss_after(cut);
    history_storage_replace_events(entries.data(), ids.data(), entries.size(), 0,
                                   entries.size());
}

void expect_old_bank_intact_after_interrupted_compaction() {
    boot();
    LoadResult r = load_events();

    // The four original events, or the four replacements -- never a mixture,
    // never a truncated journal, never an empty one.
    bool old_intact = (r.count == 4 && r.entries[0].timestamp == 100 &&
                       r.entries[3].timestamp == 400);
    bool new_committed = (r.count == 4 && r.entries[0].payload == 90 &&
                          r.entries[3].payload == 93);
    if (!old_intact && !new_committed) {
        const char *env = getenv("HS_POWER_LOSS_AFTER");
        std::printf("  FAIL: power lost after %s flash op(s): the journal held "
                    "%zu event(s); expected the old 4 or the new 4\n",
                    env ? env : "?", r.count);
        for (size_t i = 0; i < r.count && i < 8; ++i) {
            std::printf("        [%zu] ts=%u payload=%u\n", i,
                        (unsigned)r.entries[i].timestamp,
                        (unsigned)r.entries[i].payload);
        }
        ++g_failures;
    }
}

void fail_the_erase_that_starts_a_compaction() {
    fresh_device();
    for (uint32_t i = 1; i <= 3; ++i) {
        event_entry_t e = make_event(i * 100, i);
        CHECK_ERR(history_storage_append_event(i, &e), ESP_OK);
    }
    std::vector<event_entry_t> entries{make_event(7000, 70)};
    std::vector<uint32_t> ids{55};

    flash_fake::fail_next(flash_fake::Op::Erase, ESP_FAIL, -1);
    esp_err_t err =
        history_storage_replace_events(entries.data(), ids.data(), 1, 0, 1);
    flash_fake::clear_failures();
    CHECK(err != ESP_OK);  // the failure must be reported, not swallowed
}

void expect_three_events_after_failed_compaction() {
    boot();
    CHECK(load_events().count == 3);  // untouched
}

// ------------------------------------------------------------------------
// Telemetry ring
// ------------------------------------------------------------------------
void telemetry_round_trips() {
    fresh_device();
    for (uint32_t i = 0; i < 10; ++i) {
        history_telemetry_sample_t s =
            make_sample(1000 + i * 30, i + 1, (int16_t)(200 + i));
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    std::vector<history_telemetry_sample_t> out(64);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count == 10);
    for (size_t i = 0; i + 1 < count; ++i) {
        CHECK(out[i].timestamp <= out[i + 1].timestamp);
    }
}

// The tank reading lives in the record's old reserved word: it must round-trip
// when flagged, and a sample without the flag (as every pre-3.2.0 record is)
// must read back as "no tank reading", not the erased 0xFFFF.
void telemetry_tank_reading_round_trips() {
    fresh_device();
    history_telemetry_sample_t with_tank = make_sample(1000, 1, 200);
    with_tank.flags |= HISTORY_TELEMETRY_TANK_VALID;
    with_tank.tank_deci_c = 455;
    CHECK_ERR(history_storage_append_telemetry(&with_tank), ESP_OK);
    history_telemetry_sample_t without_tank = make_sample(1030, 2, 201);
    without_tank.tank_deci_c = 999;
    CHECK_ERR(history_storage_append_telemetry(&without_tank), ESP_OK);

    boot();
    std::vector<history_telemetry_sample_t> out(8);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count == 2);
    CHECK((out[0].flags & HISTORY_TELEMETRY_TANK_VALID) != 0);
    CHECK(out[0].tank_deci_c == 455);
    CHECK((out[1].flags & HISTORY_TELEMETRY_TANK_VALID) == 0);
    CHECK(out[1].tank_deci_c == 0);
    CHECK(out[1].inlet_deci_c == 201);
}

// The average power lives in the record's last spare word. Records written
// before it existed have neither the flag nor a value (erased 0xFFFF), and
// must read back as "no power reading".
void telemetry_power_round_trips() {
    fresh_device();
    history_telemetry_sample_t with_p = make_sample(1000, 1, 200);
    with_p.flags |= HISTORY_TELEMETRY_POWER_VALID;
    with_p.average_power_w = 3456;
    CHECK_ERR(history_storage_append_telemetry(&with_p), ESP_OK);
    history_telemetry_sample_t without_p = make_sample(1030, 2, 201);
    without_p.average_power_w = 999;
    CHECK_ERR(history_storage_append_telemetry(&without_p), ESP_OK);
    // The erased marker is never stored as a reading.
    history_telemetry_sample_t marker = make_sample(1060, 3, 202);
    marker.flags |= HISTORY_TELEMETRY_POWER_VALID;
    marker.average_power_w = 0xFFFF;
    CHECK_ERR(history_storage_append_telemetry(&marker), ESP_OK);

    boot();
    std::vector<history_telemetry_sample_t> out(8);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count == 3);
    CHECK((out[0].flags & HISTORY_TELEMETRY_POWER_VALID) != 0);
    CHECK(out[0].average_power_w == 3456);
    CHECK((out[1].flags & HISTORY_TELEMETRY_POWER_VALID) == 0);
    CHECK(out[1].average_power_w == 0);
    CHECK((out[2].flags & HISTORY_TELEMETRY_POWER_VALID) == 0);
    CHECK(out[2].average_power_w == 0);
}

// Heat out, COP and the outdoor temperatures are format 2 fields with their
// own validity bits; the erased marker never reads back as a reading.
void telemetry_performance_fields_round_trip() {
    fresh_device();
    history_telemetry_sample_t a = make_sample(1000, 1, 200);
    a.average_heat_w = 9876;
    a.average_cop_x100 = 342;
    a.outdoor_coil_deci_c = -123;
    a.outdoor_air_deci_c = -45;
    a.flags2 = HISTORY_TELEMETRY_HEAT_VALID | HISTORY_TELEMETRY_COP_VALID |
               HISTORY_TELEMETRY_OUTDOOR_COIL_VALID | HISTORY_TELEMETRY_OUTDOOR_AIR_VALID;
    CHECK_ERR(history_storage_append_telemetry(&a), ESP_OK);
    history_telemetry_sample_t b = make_sample(1030, 2, 201);
    b.average_heat_w = 0xFFFF;
    b.average_cop_x100 = 0xFFFF;
    b.outdoor_coil_deci_c = 77;  // no flag: not a reading
    b.flags2 = HISTORY_TELEMETRY_HEAT_VALID | HISTORY_TELEMETRY_COP_VALID;
    CHECK_ERR(history_storage_append_telemetry(&b), ESP_OK);

    boot();
    std::vector<history_telemetry_sample_t> out(8);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count == 2);
    CHECK(out[0].flags2 == a.flags2);
    CHECK(out[0].average_heat_w == 9876);
    CHECK(out[0].average_cop_x100 == 342);
    CHECK(out[0].outdoor_coil_deci_c == -123);
    CHECK(out[0].outdoor_air_deci_c == -45);
    CHECK(out[1].flags2 == 0);
    CHECK(out[1].average_heat_w == 0);
    CHECK(out[1].average_cop_x100 == 0);
    CHECK(out[1].outdoor_coil_deci_c == 0);
}

// ---- Format 1 sectors, as firmware up to 3.4 wrote them -------------------

struct V1Header {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t generation;
    uint32_t first_sequence;
    uint16_t record_size;
    uint16_t records_per_sector;
    uint32_t reserved;
    uint32_t crc32;
    uint32_t committed;
};
struct V1Record {
    uint32_t magic;
    uint32_t sequence;
    uint32_t timestamp;
    uint32_t sample_sequence;
    int16_t inlet_deci_c;
    int16_t outlet_deci_c;
    int16_t setpoint_deci_c;
    uint8_t mode;
    uint8_t flags;
    int16_t tank_deci_c;
    uint16_t average_power_w;
    uint32_t crc32;
};
static_assert(sizeof(V1Header) == 32 && sizeof(V1Record) == 32, "format 1 layout");

constexpr size_t V1_SLOTS = (4096 - 32) / 32;

// Writes a committed format 1 sector holding n samples 30 s apart.
void poke_v1_sector(size_t sector, uint32_t generation, uint32_t first_seq, uint32_t ts,
                    size_t n) {
    std::vector<uint8_t> img(4096, 0xFF);
    V1Header h;
    std::memset(&h, 0xFF, sizeof(h));
    h.magic = 0x48545331;
    h.version = 1;
    h.header_size = 32;
    h.generation = generation;
    h.first_sequence = first_seq;
    h.record_size = 32;
    h.records_per_sector = (uint16_t)V1_SLOTS;
    h.reserved = 0xFFFFFFFF;
    h.crc32 = esp_crc32_le(0, reinterpret_cast<const uint8_t*>(&h), offsetof(V1Header, crc32));
    h.committed = 0;
    std::memcpy(img.data(), &h, sizeof(h));
    for (size_t i = 0; i < n; ++i) {
        V1Record r;
        std::memset(&r, 0xFF, sizeof(r));
        r.magic = 0x48545231;
        r.sequence = r.sample_sequence = first_seq + (uint32_t)i;
        r.timestamp = ts + (uint32_t)i * 30;
        r.inlet_deci_c = (int16_t)(100 + i);
        r.outlet_deci_c = 150;
        r.setpoint_deci_c = 450;
        r.mode = HISTORY_TELEMETRY_MODE_HEATING;
        r.flags = HISTORY_TELEMETRY_CONNECTED | HISTORY_TELEMETRY_INLET_VALID |
                  HISTORY_TELEMETRY_POWER_VALID;
        r.average_power_w = 1500;
        r.crc32 = esp_crc32_le(0, reinterpret_cast<const uint8_t*>(&r), offsetof(V1Record, crc32));
        std::memcpy(img.data() + 32 + i * 32, &r, sizeof(r));
    }
    flash_fake::poke("history", EVENT_REGION + sector * 4096, img.data(), img.size());
}

std::vector<history_telemetry_sample_t> all_telemetry() {
    std::vector<history_telemetry_sample_t> out(4096);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    out.resize(count);
    return out;
}

// A device upgraded from format 1 firmware keeps its history and appends
// new samples in format 2 after it.
void upgrade_keeps_format_1_history() {
    flash_fake::install_history_partition();
    poke_v1_sector(0, 4, 1, 1000, V1_SLOTS);  // full
    poke_v1_sector(1, 5, 1 + V1_SLOTS, 1000 + V1_SLOTS * 30, 3);
    CHECK_ERR(history_storage_init(), ESP_OK);
    auto before = all_telemetry();
    CHECK(before.size() == V1_SLOTS + 3);
    if (!before.empty()) {
        CHECK(before[0].timestamp == 1000);
        CHECK(before[0].average_power_w == 1500);
        CHECK(before[0].flags2 == 0);
    }
    uint32_t latest = 0;
    CHECK_ERR(history_storage_latest_telemetry_timestamp(&latest), ESP_OK);
    CHECK(latest == 1000 + (V1_SLOTS + 2) * 30);

    history_telemetry_sample_t s = make_sample(latest + 30, 0, 500);
    s.average_cop_x100 = 300;
    s.flags2 = HISTORY_TELEMETRY_COP_VALID;
    CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
}

void after_upgrade_both_formats_read_back() {
    boot();
    auto all = all_telemetry();
    CHECK(all.size() == V1_SLOTS + 4);
    for (size_t i = 0; i + 1 < all.size(); ++i) {
        CHECK(all[i].timestamp < all[i + 1].timestamp);
        CHECK(all[i].sequence < all[i + 1].sequence);
    }
    if (!all.empty()) {
        CHECK(all.back().inlet_deci_c == 500);
        CHECK(all.back().average_cop_x100 == 300);
        CHECK(all.back().sequence == V1_SLOTS + 4);
    }
}

// Upgrade, roll back, upgrade again: the rolled-back firmware only sees its
// own format and keeps numbering from a lower generation, so the newest data
// sits in a format 1 sector with a lower generation than a stale format 2 one.
void reupgrade_after_rollback_continues_after_the_newest_data() {
    fresh_device();
    for (uint32_t i = 0; i < 5; ++i) {
        history_telemetry_sample_t s = make_sample(1000 + i * 30, 0, 200);
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    // What the older firmware then wrote in the next sector. Treating the
    // stale format 2 sector as active would wrap into this one and erase it.
    poke_v1_sector(1, 1, 50, 5000, 4);
}

void reupgraded_device_appends_after_the_rolled_back_samples() {
    boot();
    uint32_t latest = 0;
    CHECK_ERR(history_storage_latest_telemetry_timestamp(&latest), ESP_OK);
    CHECK(latest == 5000 + 3 * 30);
    const uint32_t n = 150;  // more than a format 2 sector holds
    for (uint32_t i = 0; i < n; ++i) {
        history_telemetry_sample_t s = make_sample(6000 + i * 30, 0, 600);
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    auto all = all_telemetry();
    CHECK(all.size() == 5 + 4 + n);
    size_t rolled_back = 0;
    for (const auto& s : all) rolled_back += (s.timestamp >= 5000 && s.timestamp < 6000);
    CHECK(rolled_back == 4);
    if (!all.empty()) {
        CHECK(all.back().timestamp == 6000 + (n - 1) * 30);
        CHECK(all[9].sequence > 53);
    }
}

void write_five_telemetry_samples() {
    fresh_device();
    for (uint32_t i = 0; i < 5; ++i) {
        history_telemetry_sample_t s =
            make_sample(5000 + i * 30, i + 1, (int16_t)(300 + i));
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    CHECK(telemetry_count() == 5);
}

void expect_five_telemetry_samples_after_reboot() {
    boot();
    CHECK(telemetry_count() == 5);
}

void telemetry_query_filters_by_time_window() {
    fresh_device();
    for (uint32_t i = 0; i < 20; ++i) {
        history_telemetry_sample_t s =
            make_sample(1000 + i * 30, i + 1, (int16_t)(100 + i));
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    std::vector<history_telemetry_sample_t> out(64);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(1300, 1450, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count > 0);
    CHECK(count < 20);  // it really filtered, rather than returning everything
    for (size_t i = 0; i < count; ++i) {
        CHECK(out[i].timestamp >= 1300 && out[i].timestamp <= 1450);
    }
}

void latest_telemetry_timestamp_tracks_the_newest_sample() {
    fresh_device();
    for (uint32_t i = 0; i < 6; ++i) {
        history_telemetry_sample_t s = make_sample(2000 + i * 30, i + 1, 150);
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    uint32_t ts = 0;
    CHECK_ERR(history_storage_latest_telemetry_timestamp(&ts), ESP_OK);
    CHECK(ts == 2000 + 5 * 30);
}

void telemetry_ring_wraps_without_losing_ordering() {
    // Fill past one page so the ring has to roll over. The failure this guards
    // against is a wrapped ring returning samples out of order, which renders
    // the history graph as a sawtooth.
    fresh_device();
    const uint32_t n = HISTORY_TELEMETRY_PAGE_CAPACITY + 250;
    for (uint32_t i = 0; i < n; ++i) {
        history_telemetry_sample_t s =
            make_sample(10000 + i * 30, i + 1, (int16_t)(100 + (i % 50)));
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    std::vector<history_telemetry_sample_t> out(n + 16);
    size_t count = 0;
    CHECK_ERR(history_storage_query_telemetry(0, 0xffffffff, out.data(), out.size(),
                                              &count),
              ESP_OK);
    CHECK(count > HISTORY_TELEMETRY_PAGE_CAPACITY);
    for (size_t i = 0; i + 1 < count; ++i) {
        CHECK(out[i].timestamp <= out[i + 1].timestamp);
    }
    // The newest sample must still be the newest after wrapping.
    if (count > 0) {
        CHECK(out[count - 1].timestamp == 10000 + (n - 1) * 30);
    }
}

void telemetry_write_failure_is_reported_not_swallowed() {
    fresh_device();
    flash_fake::fail_next(flash_fake::Op::Write, ESP_FAIL, -1);
    history_telemetry_sample_t s = make_sample(4000, 1, 210);
    esp_err_t err = history_storage_append_telemetry(&s);
    flash_fake::clear_failures();
    CHECK(err != ESP_OK);
}

// ------------------------------------------------------------------------
// Format 3 and the two partition geometries (#429)
// ------------------------------------------------------------------------
void current_geometry_is_detected() {
    flash_fake::install_current_history_partition();
    CHECK_ERR(history_storage_init(), ESP_OK);
    CHECK(history_storage_geometry() == HISTORY_GEOMETRY_CURRENT);
    CHECK(std::strcmp(history_storage_geometry_name(history_storage_geometry()), "current") == 0);
    CHECK(history_storage_partition_size() == 0x6F0000);
    CHECK(history_storage_telemetry_sectors() == 688);
    // 687 usable sectors x 63 records x 30 s = 15.03 days.
    CHECK(history_storage_telemetry_retention_s() == 43281u * 30u);
    const void* part = nullptr;
    size_t off = 0, size = 0;
    CHECK(history_storage_capture_region(&part, &off, &size));
    CHECK(part != nullptr);
    CHECK(off == 3008u * 1024u);
    CHECK(size == 4096u * 1024u);
    CHECK(off + size == 0x6F0000);
}

void legacy_geometry_has_no_capture_region() {
    flash_fake::install_history_partition();
    CHECK_ERR(history_storage_init(), ESP_OK);
    CHECK(history_storage_geometry() == HISTORY_GEOMETRY_LEGACY_2M);
    CHECK(std::strcmp(history_storage_geometry_name(history_storage_geometry()), "legacy_2m") == 0);
    CHECK(history_storage_telemetry_sectors() == 448);
    // 447 usable sectors x 63 records x 30 s = 9.78 days.
    CHECK(history_storage_telemetry_retention_s() == 28161u * 30u);
    const void* part = &part;
    size_t off = 1, size = 1;
    CHECK(!history_storage_capture_region(&part, &off, &size));
    CHECK(part == nullptr && off == 0 && size == 0);
}

void unknown_geometry_still_records_events() {
    flash_fake::install("history", 0x40, 1024 * 1024);
    CHECK_ERR(history_storage_init(), ESP_OK);
    CHECK(history_storage_geometry() == HISTORY_GEOMETRY_UNKNOWN);
    CHECK(!history_storage_capture_region(nullptr, nullptr, nullptr));
    event_entry_t e = make_event(100, 1);
    CHECK_ERR(history_storage_append_event(1, &e), ESP_OK);
}

history_telemetry_sample_t make_v3_sample(uint32_t ts, int16_t base) {
    history_telemetry_sample_t s = make_sample(ts, 0, base);
    s.flags3 = HISTORY_TELEMETRY_FLAGS3_ALL;
    s.suction_deci_c = (int16_t)(-200 + base);
    s.discharge_deci_c = (int16_t)(550 + base);
    s.ipm_deci_c = (int16_t)(400 + base);
    s.compressor_deci_hz = (uint16_t)(650 + base);
    s.fan_rpm = 720;
    s.eev_steps = 180;
    s.eev_aux_steps = 95;
    s.ac_deci_a = 123;
    s.dc_bus_deci_v = 3401;
    return s;
}

void v3_fields_round_trip_on_both_geometries() {
    for (int g = 0; g < 2; ++g) {
        // Separate children: init() latches the first partition it finds.
        std::fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            g_failures = 0;
            if (g == 0) flash_fake::install_current_history_partition();
            else flash_fake::install_history_partition();
            CHECK_ERR(history_storage_init(), ESP_OK);
            history_telemetry_sample_t a = make_v3_sample(1000, 5);
            history_telemetry_sample_t b = make_v3_sample(1030, 6);
            b.flags3 = HISTORY_TELEMETRY_SUCTION_VALID | HISTORY_TELEMETRY_DC_BUS_VALID;
            history_telemetry_sample_t c = make_sample(1060, 0, 7);   // no format 3 fields
            CHECK_ERR(history_storage_append_telemetry(&a), ESP_OK);
            CHECK_ERR(history_storage_append_telemetry(&b), ESP_OK);
            CHECK_ERR(history_storage_append_telemetry(&c), ESP_OK);
            auto all = all_telemetry();
            CHECK(all.size() == 3);
            if (all.size() == 3) {
                CHECK(all[0].flags3 == HISTORY_TELEMETRY_FLAGS3_ALL);
                CHECK(all[0].suction_deci_c == -195);
                CHECK(all[0].discharge_deci_c == 555);
                CHECK(all[0].ipm_deci_c == 405);
                CHECK(all[0].compressor_deci_hz == 655);
                CHECK(all[0].fan_rpm == 720);
                CHECK(all[0].eev_steps == 180);
                CHECK(all[0].eev_aux_steps == 95);
                CHECK(all[0].ac_deci_a == 123);
                CHECK(all[0].dc_bus_deci_v == 3401);
                // Only the flagged fields come back; the rest read as zero.
                CHECK(all[1].flags3 == (HISTORY_TELEMETRY_SUCTION_VALID | HISTORY_TELEMETRY_DC_BUS_VALID));
                CHECK(all[1].suction_deci_c == -194);
                CHECK(all[1].dc_bus_deci_v == 3401);
                CHECK(all[1].discharge_deci_c == 0);
                CHECK(all[1].compressor_deci_hz == 0);
                CHECK(all[2].flags3 == 0);
                CHECK(all[2].suction_deci_c == 0);
                CHECK(all[2].inlet_deci_c == 7);
            }
            std::fflush(stdout);
            _exit(g_failures == 0 ? 0 : 1);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        flash_fake::reset();
    }
}

// The ring must stop at the end of its range: the capture region after it
// belongs to the fault capture store.
void telemetry_ring_never_touches_the_capture_region() {
    flash_fake::install_current_history_partition();
    CHECK_ERR(history_storage_init(), ESP_OK);
    const uint32_t n = 688u * 63u + 200u;   // wraps the whole ring
    for (uint32_t i = 0; i < n; ++i) {
        history_telemetry_sample_t s = make_v3_sample(100000 + i * 30, (int16_t)(i % 40));
        CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
    }
    CHECK(flash_fake::is_erased("history", 3008u * 1024u, 4096u * 1024u));
    uint32_t latest = 0;
    CHECK_ERR(history_storage_latest_telemetry_timestamp(&latest), ESP_OK);
    CHECK(latest == 100000 + (n - 1) * 30);
}

// Format 2 sectors, as 3.5-3.16 wrote them.
struct V2Record {
    uint32_t sequence;
    uint32_t timestamp;
    int16_t inlet_deci_c;
    int16_t outlet_deci_c;
    int16_t setpoint_deci_c;
    uint8_t mode;
    uint8_t flags;
    int16_t tank_deci_c;
    uint16_t average_power_w;
    uint16_t average_heat_w;
    uint16_t average_cop_x100;
    int16_t outdoor_coil_deci_c;
    int16_t outdoor_air_deci_c;
    uint8_t flags2;
    uint8_t spare[7];
    uint32_t crc32;
};
static_assert(sizeof(V2Record) == 40, "format 2 layout");

void poke_v2_sector(size_t sector, uint32_t generation, uint32_t first_seq, uint32_t ts,
                    size_t n) {
    const size_t slots = (4096 - 32) / sizeof(V2Record);
    std::vector<uint8_t> img(4096, 0xFF);
    V1Header h;
    std::memset(&h, 0xFF, sizeof(h));
    h.magic = 0x48545331;
    h.version = 2;
    h.header_size = 32;
    h.generation = generation;
    h.first_sequence = first_seq;
    h.record_size = sizeof(V2Record);
    h.records_per_sector = (uint16_t)slots;
    h.reserved = 0xFFFFFFFF;
    h.crc32 = esp_crc32_le(0, reinterpret_cast<const uint8_t*>(&h), offsetof(V1Header, crc32));
    h.committed = 0;
    std::memcpy(img.data(), &h, sizeof(h));
    for (size_t i = 0; i < n && i < slots; ++i) {
        V2Record r;
        std::memset(&r, 0xFF, sizeof(r));
        r.sequence = first_seq + (uint32_t)i;
        r.timestamp = ts + (uint32_t)i * 30;
        r.inlet_deci_c = (int16_t)(200 + i);
        r.outlet_deci_c = 250;
        r.setpoint_deci_c = 450;
        r.mode = HISTORY_TELEMETRY_MODE_HEATING;
        r.flags = HISTORY_TELEMETRY_CONNECTED | HISTORY_TELEMETRY_INLET_VALID;
        r.tank_deci_c = 0;
        r.average_power_w = 0;
        r.average_heat_w = 0;
        r.average_cop_x100 = 0;
        r.outdoor_coil_deci_c = -100;
        r.outdoor_air_deci_c = -50;
        r.flags2 = HISTORY_TELEMETRY_OUTDOOR_COIL_VALID;
        r.crc32 = esp_crc32_le(0, reinterpret_cast<const uint8_t*>(&r), offsetof(V2Record, crc32));
        std::memcpy(img.data() + 32 + i * sizeof(V2Record), &r, sizeof(r));
    }
    flash_fake::poke("history", EVENT_REGION + sector * 4096, img.data(), img.size());
}

// A 3.16 unit upgraded in place (old table) keeps its format 2 history and
// appends format 3 after it.
void upgrade_keeps_format_2_history() {
    flash_fake::install_history_partition();
    poke_v2_sector(0, 7, 1, 2000, 10);
    CHECK_ERR(history_storage_init(), ESP_OK);
    history_telemetry_sample_t s = make_v3_sample(2000 + 10 * 30, 3);
    CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);
}

void after_upgrade_format_2_and_3_read_back() {
    boot();
    auto all = all_telemetry();
    CHECK(all.size() == 11);
    for (size_t i = 0; i + 1 < all.size(); ++i) {
        CHECK(all[i].timestamp < all[i + 1].timestamp);
    }
    if (all.size() == 11) {
        CHECK(all[0].inlet_deci_c == 200);
        CHECK(all[0].outdoor_coil_deci_c == -100);
        CHECK(all[0].flags3 == 0);
        CHECK(all[10].flags3 == HISTORY_TELEMETRY_FLAGS3_ALL);
        CHECK(all[10].dc_bus_deci_v == 3401);
    }
}

// ------------------------------------------------------------------------
// Shutdown paths
// ------------------------------------------------------------------------
void begin_reboot_stops_accepting_writes() {
    // The comment on history_storage_begin_reboot explains that an in-flight
    // SPI-flash op during esp_restart_noos() faults in ROM. So once it is
    // called, nothing may reach the medium again.
    fresh_device();
    history_telemetry_sample_t s = make_sample(6000, 1, 220);
    CHECK_ERR(history_storage_append_telemetry(&s), ESP_OK);

    size_t before = flash_fake::bytes_written();
    history_storage_begin_reboot();

    history_telemetry_sample_t s2 = make_sample(6030, 2, 221);
    history_storage_append_telemetry(&s2);
    event_entry_t e = make_event(6060, 5);
    history_storage_append_event(77, &e);

    CHECK(flash_fake::bytes_written() == before);
}

void no_leaks_across_a_full_cycle() {
    fresh_device();
    for (uint32_t i = 1; i <= 12; ++i) {
        event_entry_t e = make_event(i * 100, i);
        CHECK_ERR(history_storage_append_event(i, &e), ESP_OK);
    }
    std::vector<event_entry_t> entries;
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 6; ++i) {
        entries.push_back(make_event(20000 + i, i));
        ids.push_back(200 + i);
    }
    CHECK_ERR(history_storage_replace_events(entries.data(), ids.data(),
                                             entries.size(), 0, entries.size()),
              ESP_OK);
    (void)load_events();
    CHECK(heap_fake::outstanding() == 0);
}

using Phase = void (*)();

// Run one scenario. Each phase executes in its own forked child, so its
// firmware-side statics start cold, while the flash image (shared memory)
// carries over -- a genuine power cycle rather than a re-entrant init() call.
int run_scenario(const char *name, std::vector<Phase> phases) {
    flash_fake::reset();
    heap_fake::reset();

    for (size_t i = 0; i < phases.size(); ++i) {
        std::fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            g_failures = 0;
            phases[i]();
            std::fflush(stdout);
            _exit(g_failures == 0 ? 0 : 1);
        }
        if (pid < 0) {
            std::printf("FAIL [%s]: fork failed\n", name);
            return 1;
        }
        int status = 0;
        waitpid(pid, &status, 0);
        if (WIFSIGNALED(status)) {
            std::printf("FAIL [%s] phase %zu: crashed with signal %d\n", name, i + 1,
                        WTERMSIG(status));
            return 1;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::printf("FAIL [%s] phase %zu\n", name, i + 1);
            return 1;
        }
    }
    return 0;
}

}  // namespace

int main() {
    int failed = 0;
    int total = 0;

#define SCENARIO(name, ...)                              \
    do {                                                 \
        ++total;                                         \
        failed += run_scenario(name, {__VA_ARGS__});     \
    } while (0)

    SCENARIO("init requires the partition", init_requires_the_partition);
    SCENARIO("init rejects an undersized partition",
             init_rejects_a_partition_that_is_too_small);
    SCENARIO("blank device yields an empty journal",
             blank_device_yields_an_empty_journal);
    SCENARIO("init formats the journal",
             init_formats_the_journal_rather_than_trusting_erased_flash);

    SCENARIO("events survive a reboot", write_two_events,
             expect_two_events_after_reboot);
    SCENARIO("events load oldest first", events_load_oldest_first);
    SCENARIO("a timestamp backfill reuses the event id",
             write_event_then_backfill_its_timestamp,
             expect_one_backfilled_event_after_reboot);
    SCENARIO("next event id advances past what is stored",
             write_event_with_id_nine, expect_next_event_id_past_nine);
    SCENARIO("load respects caller capacity", load_respects_caller_capacity);

    SCENARIO("a corrupt record is rejected, not returned",
             write_two_events_then_corrupt_the_first_record,
             expect_corrupt_record_rejected_after_reboot);
    SCENARIO("an unknown event type is skipped, later history kept",
             write_known_unknown_known_events,
             expect_unknown_type_skipped_and_later_history_kept);
    SCENARIO("a wiped journal reinitialises instead of failing",
             write_an_event_then_wipe_the_journal,
             expect_wiped_journal_reinitialises_and_is_usable);

    SCENARIO("compaction moves events into the other bank", compact_eight_events,
             expect_eight_events_after_reboot);

    // Sweep the instant of power loss across the whole compaction sequence.
    // Any single cut point can accidentally agree with a broken
    // implementation; the invariant has to hold at every one of them.
    for (int cut = 0; cut <= 12; ++cut) {
        char value[8];
        std::snprintf(value, sizeof(value), "%d", cut);
        setenv("HS_POWER_LOSS_AFTER", value, 1);
        char name[96];
        std::snprintf(name, sizeof(name),
                      "power loss after %d flash op(s) keeps the old bank", cut);
        SCENARIO(name, lose_power_partway_through_a_compaction,
                 expect_old_bank_intact_after_interrupted_compaction);
    }
    unsetenv("HS_POWER_LOSS_AFTER");

    SCENARIO("a failed erase does not destroy the committed bank",
             fail_the_erase_that_starts_a_compaction,
             expect_three_events_after_failed_compaction);

    SCENARIO("telemetry round trips", telemetry_round_trips);
SCENARIO("telemetry tank reading round trips", telemetry_tank_reading_round_trips);
    SCENARIO("the average power reading round-trips", telemetry_power_round_trips);
    SCENARIO("performance and outdoor fields round-trip",
             telemetry_performance_fields_round_trip);
    SCENARIO("upgrading keeps format 1 telemetry", upgrade_keeps_format_1_history,
             after_upgrade_both_formats_read_back);
    SCENARIO("re-upgrading after a rollback appends after the newest data",
             reupgrade_after_rollback_continues_after_the_newest_data,
             reupgraded_device_appends_after_the_rolled_back_samples);
    SCENARIO("the current table is detected", current_geometry_is_detected);
    SCENARIO("the legacy table has no capture region", legacy_geometry_has_no_capture_region);
    SCENARIO("an unknown table still records events", unknown_geometry_still_records_events);
    SCENARIO("format 3 fields round-trip on both tables", v3_fields_round_trip_on_both_geometries);
    SCENARIO("the telemetry ring never touches the capture region",
             telemetry_ring_never_touches_the_capture_region);
    SCENARIO("upgrading keeps format 2 telemetry", upgrade_keeps_format_2_history,
             after_upgrade_format_2_and_3_read_back);
    SCENARIO("telemetry survives a reboot", write_five_telemetry_samples,
             expect_five_telemetry_samples_after_reboot);
    SCENARIO("telemetry query filters by time window",
             telemetry_query_filters_by_time_window);
    SCENARIO("latest telemetry timestamp tracks the newest sample",
             latest_telemetry_timestamp_tracks_the_newest_sample);
    SCENARIO("telemetry ring wraps without losing ordering",
             telemetry_ring_wraps_without_losing_ordering);
    SCENARIO("telemetry write failure is reported",
             telemetry_write_failure_is_reported_not_swallowed);

    SCENARIO("no leaks across a full cycle", no_leaks_across_a_full_cycle);
    SCENARIO("begin_reboot stops accepting writes",
             begin_reboot_stops_accepting_writes);

#undef SCENARIO

    if (failed) {
        std::printf("%d of %d history_storage scenario(s) failed\n", failed, total);
        return 1;
    }
    std::printf("history_storage: %d scenarios passed\n", total);
    return 0;
}
