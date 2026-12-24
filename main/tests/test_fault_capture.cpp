// Native tests for the fault capture core (#429): the FCS1 on-flash format and
// frame codec, the OTA capture gate, and the store (allocator, writer state
// machine, extension/markers, rate limit, eviction, recovery), including a
// power cut at every flash operation of a capture.
//
// The store is pure C++ over a Flash interface, so the medium here is an
// in-memory NOR image with real semantics: erase sets 0xFF, a write can only
// clear bits, and a write that would need to set a bit is counted as a
// violation (the store must never rely on rewriting programmed bytes).
//
// A reboot is a new Store over the same image and the same "NVS" (Env): the
// store keeps no statics, so this is a cold start.
//
// The capture-size measurement at the end uses a register stream shaped like
// HP2's P06 repro (#429, 2026-12-22): six fast registers changing every
// 2-7 s, four slow ones every 20-30 s, a few status words every 2 min, the
// rest constant.

#include "fault_capture_format.h"
#include "fault_capture_ring.h"
#include "fault_capture_store.h"
#include "ota_gate.h"

#include "esp_rom_crc.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <thread>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

using namespace fc;

namespace {

// ---------------------------------------------------------------------------
// NOR flash with a power cut
// ---------------------------------------------------------------------------
struct NorFlash : Flash {
    std::vector<uint8_t> mem;
    long ops = 0;             // writes + erases that reached the medium
    long cut_at = -1;         // the op with this index is torn, then power is gone
    bool dead = false;
    long violations = 0;      // writes that needed a 0 -> 1 transition
    long fail_write_at = -1;  // this write op returns false (no power cut)
    long fail_read_sector = -1;   // reads touching this sector fail
    bool writes_fail = false;     // every write/erase returns false (nothing lands)
    long failed_writes = 0;
    bool fail_kills = false;      // invalidation writes (zeroed header, tombstone) fail

    explicit NorFlash(uint32_t sectors) : mem((size_t)sectors * kSectorSize, 0xFF) {}

    static bool is_kill(uint32_t off, const void* src, size_t n) {
        const uint8_t* s = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < n; ++i) {
            if (s[i]) return false;
        }
        const uint32_t in = off % kSectorSize;
        return (in == 0 && n == 24) || (in == kTombOff && n == 4);
    }

    bool read(uint32_t off, void* dst, size_t n) override {
        if (off + n > mem.size()) return false;
        if (fail_read_sector >= 0 && n > 0 && (long)(off / kSectorSize) <= fail_read_sector &&
            (long)((off + n - 1) / kSectorSize) >= fail_read_sector) {
            return false;
        }
        std::memcpy(dst, mem.data() + off, n);
        return true;
    }
    bool write(uint32_t off, const void* src, size_t n) override {
        if (dead) return true;
        if (off + n > mem.size()) return false;
        if (writes_fail) {
            failed_writes++;
            return false;
        }
        if (fail_kills && is_kill(off, src, n)) {
            failed_writes++;
            return false;
        }
        const long me = ops++;
        if (me == fail_write_at) return false;
        const uint8_t* s = static_cast<const uint8_t*>(src);
        size_t len = n;
        if (me == cut_at) {
            len = n / 2;   // torn: the first half reached the cells
            dead = true;
        }
        for (size_t i = 0; i < len; ++i) {
            uint8_t& c = mem[off + i];
            if ((c & s[i]) != s[i]) violations++;
            c &= s[i];
        }
        return true;
    }
    bool erase_sector(uint32_t sector) override {
        if (dead) return true;
        if ((size_t)(sector + 1) * kSectorSize > mem.size()) return false;
        if (writes_fail) {
            failed_writes++;
            return false;
        }
        const long me = ops++;
        size_t len = kSectorSize;
        if (me == cut_at) {
            len = kSectorSize / 2;   // interrupted erase: half the sector
            dead = true;
        }
        std::memset(mem.data() + (size_t)sector * kSectorSize, 0xFF, len);
        return true;
    }
};

struct TestEnv : Env {
    uint32_t unix_s = 0;
    uint32_t nvs_next = 0;
    int suppressed_calls = 0;
    uint32_t unix_now() override { return unix_s; }
    uint32_t load_next_id() override { return nvs_next; }
    bool store_next_id(uint32_t next) override {
        nvs_next = next;
        return true;
    }
    uint8_t code_idx(uint16_t site) override { return site < kCodeBuckets ? (uint8_t)site : kCodeBuckets - 1; }
    void on_suppressed(uint16_t) override { suppressed_calls++; }
    const char* fw_version() override { return "3.17.0-test"; }
};

void* test_alloc(size_t n) { return std::calloc(1, n); }

// ---------------------------------------------------------------------------
// Register stream shaped like HP2 during the P06 repro
// ---------------------------------------------------------------------------
uint32_t mix(uint32_t a, uint32_t b) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u + (a << 6) + (a >> 2));
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return h;
}

constexpr uint16_t kRegs = 160;

uint16_t reg_value(uint16_t i, uint64_t t_ms) {
    const uint32_t s = (uint32_t)(t_ms / 1000);
    static const uint32_t fast_period[6] = {2, 3, 4, 5, 6, 7};
    if (i < 6) {
        // compressor Hz, DC bus (wide), AC current, suction, discharge, inlet
        const uint32_t h = mix(i, s / fast_period[i]);
        if (i == 1) return (uint16_t)(320 + h % 40);
        return (uint16_t)(20 + h % 80);
    }
    if (i < 10) {
        // EEVs, outdoor coil, IPM: every 20-30 s
        const uint32_t h = mix(i, s / (20 + (i - 6) * 3));
        return (uint16_t)(i < 8 ? 150 + h % 200 : 30 + h % 40);
    }
    if (i < 14) return (uint16_t)(mix(i, s / 120) & 0x0F0F);   // status words
    if (i % 7 == 0) return (uint16_t)(400 + i);                // constant, wide
    return (uint16_t)(i & 0x3F);                               // constant
}

void fill_frame(uint64_t t_ms, uint16_t* regs) {
    for (uint16_t i = 0; i < kRegs; ++i) regs[i] = reg_value(i, t_ms);
}

// ---------------------------------------------------------------------------
// Rig: one boot of the controller
// ---------------------------------------------------------------------------
struct Rig {
    NorFlash* flash;
    TestEnv* env;
    std::unique_ptr<RingSlot[]> slots;
    FrameRing ring;
    std::unique_ptr<Store> st;
    uint64_t now = 0;
    uint32_t boot_id;
    bool bus = true;          // false: the bus is out, no frames are pushed

    Rig(NorFlash* f, TestEnv* e, const Config& cfg, uint32_t boot, bool open = true,
        uint64_t start_ms = 1000, uint32_t ring_slots = 512)
        : flash(f), env(e), slots(new RingSlot[ring_slots]), st(new Store()), now(start_ms), boot_id(boot) {
        ring.init(slots.get(), ring_slots);
        const bool ok = st->init(flash, env, &ring, cfg, (uint32_t)(flash->mem.size() / kSectorSize),
                                 boot, test_alloc);
        CHECK(ok);
        st->scan(now);
        if (open) st->open_gate(now);
    }

    void push(uint64_t t) {
        uint16_t regs[kRegs];
        fill_frame(t, regs);
        ring.push(t, 3, true, 0, kRegs, regs);
    }

    // Advances to `until` one second at a time, pushing a frame each second,
    // tripping at the listed times and servicing as the writer task would
    // (another pass 20 ms later while work is queued). Stops early at a
    // power cut.
    void run(uint64_t until, const std::vector<std::pair<uint64_t, uint16_t>>& trips = {}) {
        while (now < until && !flash->dead) {
            now += 1000;
            if (bus) push(now);
            for (const auto& t : trips) {
                if (t.first == now) st->trip(t.second, now, env->unix_s ? env->unix_s : 0);
            }
            for (int i = 0; i < 50 && !flash->dead; ++i) {
                if (st->service(now + (uint64_t)i * 20) >= 1000) break;
            }
            if (env->unix_s) env->unix_s++;
        }
    }

    std::vector<FileSummary> files() {
        std::vector<FileSummary> v(kMaxFiles);
        v.resize(st->list(v.data(), v.size()));
        return v;
    }
};

// Downloads a file, decodes every frame and checks each register frame
// against the generator. Returns the walk's last step.
struct Download {
    Store::Step last = Store::Step::Fail;
    uint32_t frames = 0;
    uint32_t gaps = 0;
    uint32_t markers = 0;
    uint32_t bytes = 0;
    uint32_t mismatches = 0;
    bool first_is_key = false;
    uint64_t first_t = 0;
    uint64_t last_t = 0;
    std::vector<uint64_t> times;                       // register frames
    std::vector<std::pair<uint64_t, uint8_t>> gap_at;  // (t_ms, reason)
};

Download download(Store& st, uint32_t id) {
    Download d;
    FileSummary s{};
    if (!st.summary(id, &s, nullptr)) return d;
    std::unique_ptr<Store::Walk> w(new Store::Walk());
    if (!st.dl_begin(id, w.get())) return d;
    std::unique_ptr<Decoder> dec(new Decoder());
    dec->reset(s.base_mono);
    std::vector<uint8_t> buf(kSectorSize);
    bool first = true;
    for (;;) {
        uint16_t len = 0;
        uint8_t flags = 0;
        d.last = st.dl_next(w.get(), buf.data(), &len, &flags);
        if (d.last != Store::Step::Chunk) break;
        d.bytes += kChunkHeaderSize + len;
        size_t p = 0;
        while (p < len) {
            DecodedFrame f;
            const size_t k = dec->decode(buf.data() + p, len - p, &f);
            if (!k) {
                d.mismatches++;
                return d;
            }
            if (first) {
                d.first_is_key = f.kind == kFrameKey;
                first = false;
            }
            if (f.kind <= kFrameBitmap) {
                d.frames++;
                if (!d.first_t) d.first_t = f.t_ms;
                d.last_t = f.t_ms;
                d.times.push_back(f.t_ms);
                const uint64_t t = (f.t_ms + 500) / 1000 * 1000;
                if (f.count != kRegs) d.mismatches++;
                for (uint16_t i = 0; i < f.count && i < kRegs; ++i) {
                    if (f.regs[i] != reg_value(i, t)) {
                        d.mismatches++;
                        break;
                    }
                }
            } else if (f.kind == kFrameGap) {
                d.gaps++;
                d.gap_at.push_back({f.t_ms, f.gap_reason});
            } else {
                d.markers++;
            }
            p += k;
        }
    }
    return d;
}

Config small_cfg() {
    Config c;
    c.pre_s = 20;
    c.post_s = 20;
    c.keyframe_s = 10;
    c.flush_bytes = 256;
    c.flush_age_ms = 3000;
    c.quiet_s = 600;
    c.rate_window_s = 3600;
    c.max_full_starts = 100;
    return c;
}

// ---------------------------------------------------------------------------
// Format
// ---------------------------------------------------------------------------
void test_varints() {
    const uint32_t vals[] = {0, 1, 127, 128, 300, 16383, 16384, 0x0FFFFFFF, 0xFFFFFFFF};
    for (uint32_t v : vals) {
        uint8_t b[8];
        const size_t n = varint_put(b, v);
        uint32_t r = 0;
        CHECK(varint_get(b, n, &r) == n);
        CHECK(r == v);
        CHECK(varint_get(b, n - 1, &r) == 0);   // truncated
    }
    const uint8_t too_long[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x1F};
    uint32_t r = 0;
    CHECK(varint_get(too_long, sizeof(too_long), &r) == 0);
}

void test_records_seal_and_reject_bit_flips() {
    SectorHeader h{};
    h.kind = kKindHead;
    h.file_id = 7;
    h.boot_id = 9;
    seal_sector_header(&h);
    CHECK(sector_header_valid(h));
    CHECK(sector_header_live(h));
    SectorHeader t = h;
    t.tomb = 0;
    CHECK(sector_header_valid(t));
    CHECK(!sector_header_live(t));
    t = h;
    t.file_id ^= 1;
    CHECK(!sector_header_valid(t));

    Descriptor d{};
    d.file_id = 7;
    d.kind = kFileFull;
    d.pre_s = 300;
    seal_descriptor(&d);
    CHECK(descriptor_valid(d));
    d.pre_s = 301;
    CHECK(!descriptor_valid(d));

    PrewRecord p{};
    p.sector_index = 1;
    p.byte_offset = 100;
    seal_prew(&p);
    CHECK(prew_valid(p));
    p.byte_offset = 101;
    CHECK(!prew_valid(p));

    SyncRecord s{};
    s.unix_s = 1700000000;
    seal_sync(&s);
    CHECK(sync_valid(s));
    s.unix_s++;
    CHECK(!sync_valid(s));

    CommitRecord c{};
    c.sector_count = 2;
    c.payload_bytes = 1234;
    seal_commit(&c);
    CHECK(commit_valid(c));
    c.frames = 1;
    CHECK(!commit_valid(c));

    TripRecord tr{};
    tr.kind = kTripTrigger;
    tr.site = 5;
    seal_trip(&tr);
    CHECK(trip_valid(tr));
    tr.site = 6;
    CHECK(!trip_valid(tr));

    uint8_t erased[16];
    std::memset(erased, 0xFF, sizeof(erased));
    CHECK(record_erased(erased, sizeof(erased)));
    erased[15] = 0xFE;
    CHECK(!record_erased(erased, sizeof(erased)));
}

// Pins the wire format that tools/fault_capture.py decodes.
void test_codec_golden_bytes() {
    Encoder e;
    e.reset(10000, 60000);
    RegFrame f{};
    f.t_ms = 11000;
    f.mask = 1;
    f.connected = true;
    f.base = 0;
    f.count = 3;
    f.regs[0] = 1;
    f.regs[1] = 2;
    f.regs[2] = 0x0300;
    uint8_t out[kMaxFrameBytes];
    size_t n = e.encode_regs(f, out);
    const uint8_t key[] = {0x68, 0x64, 0x00, 0x03, 0x01, 0x00, 0x02, 0x00, 0x00, 0x03};
    CHECK(n == sizeof(key) && std::memcmp(out, key, n) == 0);

    f.t_ms = 12000;
    f.regs[1] = 5;
    n = e.encode_regs(f, out);
    const uint8_t bitmap[] = {0x2A, 0x64, 0x02, 0x05};
    CHECK(n == sizeof(bitmap) && std::memcmp(out, bitmap, n) == 0);

    n = e.encode_gap(12000, 4500, kGapNoFrames, out);
    const uint8_t gap[] = {0x03, 0x00, 0xC2, 0x03, 0x03};
    CHECK(n == sizeof(gap) && std::memcmp(out, gap, n) == 0);

    n = e.encode_trip(12010, kTripMarker, 0x0102, out);
    const uint8_t trip[] = {0x04, 0x01, 0x03, 0x02, 0x01};
    CHECK(n == sizeof(trip) && std::memcmp(out, trip, n) == 0);

    // A 160-register frame with one change far in is SPARSE.
    Encoder e2;
    e2.reset(0, 60000);
    RegFrame g{};
    g.count = 160;
    g.t_ms = 1000;
    e2.encode_regs(g, out);
    g.t_ms = 2000;
    g.regs[100] = 9;
    n = e2.encode_regs(g, out);
    const uint8_t sparse[] = {0x01, 0x64, 0x01, 0x64, 0x09};
    CHECK(n == sizeof(sparse) && std::memcmp(out, sparse, n) == 0);
}

void test_codec_round_trip() {
    Encoder e;
    Decoder d;
    e.reset(5000, 10000);
    d.reset(5000);
    std::vector<uint8_t> stream;
    std::vector<RegFrame> sent;
    uint8_t out[kMaxFrameBytes];
    uint32_t keys = 0;
    for (int i = 0; i < 200; ++i) {
        RegFrame f{};
        f.t_ms = 5000 + (uint64_t)i * 1000 + (i % 3) * 7;   // jitter, rounds to 10 ms
        f.mask = (uint8_t)(i % 4);
        f.connected = i % 5 != 0;
        f.base = 0;
        f.count = i < 150 ? kRegs : 120;                    // a count change forces a KEY
        fill_frame((uint64_t)i * 1000, f.regs);
        if (i % 17 == 0) f.regs[i % f.count] = 0xFFFF;
        const size_t n = e.encode_regs(f, out);
        if ((out[0] & 7) == kFrameKey) keys++;
        stream.insert(stream.end(), out, out + n);
        sent.push_back(f);
        if (i == 60) {
            const size_t k = e.encode_trip(f.t_ms, kTripExtend, 3, out);
            stream.insert(stream.end(), out, out + k);
        }
    }
    // KEY at the start, every 10 s, and at the count change.
    CHECK(keys >= 20 && keys <= 22);
    size_t p = 0, idx = 0;
    int trips = 0;
    while (p < stream.size()) {
        DecodedFrame f;
        const size_t k = d.decode(stream.data() + p, stream.size() - p, &f);
        CHECK(k > 0);
        if (!k) break;
        p += k;
        if (f.kind == kFrameTrip) {
            trips++;
            CHECK(f.trip_kind == kTripExtend && f.trip_site == 3);
            continue;
        }
        const RegFrame& s = sent[idx++];
        CHECK(f.count == s.count);
        CHECK(f.mask == s.mask);
        CHECK(f.connected == s.connected);
        CHECK(std::memcmp(f.regs, s.regs, s.count * 2) == 0);
        const int64_t dt = (int64_t)f.t_ms - (int64_t)s.t_ms;
        CHECK(dt >= -5 && dt <= 5);   // nearest 10 ms, no drift
    }
    CHECK(idx == sent.size());
    CHECK(trips == 1);
}

void test_codec_rejects_malformed_input() {
    Decoder d;
    d.reset(0);
    DecodedFrame f;
    // A delta before any KEY.
    const uint8_t sparse[] = {0x01, 0x64, 0x01, 0x00, 0x09};
    CHECK(d.decode(sparse, sizeof(sparse), &f) == 0);
    // A truncated KEY.
    const uint8_t key[] = {0x68, 0x64, 0x00, 0x03, 0x01, 0x00, 0x02, 0x00, 0x00, 0x03};
    for (size_t n = 0; n < sizeof(key); ++n) CHECK(d.decode(key, n, &f) == 0);
    CHECK(d.decode(key, sizeof(key), &f) == sizeof(key));
    // Index past the frame.
    const uint8_t bad_idx[] = {0x01, 0x64, 0x01, 0x05, 0x09};
    CHECK(d.decode(bad_idx, sizeof(bad_idx), &f) == 0);
    // Bitmap bits past count.
    const uint8_t bad_bits[] = {0x02, 0x64, 0x08};
    CHECK(d.decode(bad_bits, sizeof(bad_bits), &f) == 0);
    // Unknown kind.
    const uint8_t bad_kind[] = {0x07, 0x00, 0x00};
    CHECK(d.decode(bad_kind, sizeof(bad_kind), &f) == 0);
    // A malformed frame leaves the state alone: the next good delta applies.
    const uint8_t good[] = {0x2A, 0x64, 0x02, 0x05};
    CHECK(d.decode(good, sizeof(good), &f) == sizeof(good));
    CHECK(f.regs[0] == 1 && f.regs[1] == 5 && f.regs[2] == 0x0300);
}

// ---------------------------------------------------------------------------
// Ring
// ---------------------------------------------------------------------------
void test_ring_basics() {
    std::unique_ptr<RingSlot[]> slots(new RingSlot[8]);
    FrameRing r;
    r.init(slots.get(), 8);
    RegFrame out{};
    CHECK(r.read(0, &out) == FrameRing::Read::NotYet);
    uint16_t regs[kRegs];
    for (uint32_t i = 0; i < 12; ++i) {
        fill_frame(i * 1000, regs);
        CHECK(r.push(i * 1000, 3, true, 0, kRegs, regs));
    }
    CHECK(r.head() == 12);
    CHECK(r.oldest() == 4);
    CHECK(r.read(3, &out) == FrameRing::Read::Overwritten);
    CHECK(r.read(4, &out) == FrameRing::Read::Ok);
    CHECK(out.t_ms == 4000 && out.count == kRegs && out.regs[0] == reg_value(0, 4000));
    // A slot stays readable by a second, overlapping capture.
    CHECK(r.read(4, &out) == FrameRing::Read::Ok);
    uint64_t t = 0;
    CHECK(r.time_of(11, &t) && t == 11000);
    CHECK(r.read(12, &out) == FrameRing::Read::NotYet);
    CHECK(r.producer_drops() == 0);
}

// One producer that never waits, one consumer: every frame the consumer gets
// must be internally consistent (no torn copy), and drops must be counted.
void test_ring_concurrent() {
    std::unique_ptr<RingSlot[]> slots(new RingSlot[16]);
    FrameRing r;
    r.init(slots.get(), 16);
    const uint32_t n = 200000;
    std::atomic<bool> done{false};
    std::thread prod([&] {
        uint16_t regs[kRegs];
        for (uint32_t i = 0; i < n; ++i) {
            for (uint16_t k = 0; k < kRegs; ++k) regs[k] = (uint16_t)(i + k);
            r.push(i, 0, true, 0, kRegs, regs);
        }
        done.store(true);
    });
    uint32_t got = 0, torn = 0, overwritten = 0;
    uint32_t seq = 0;
    std::unique_ptr<RegFrame> f(new RegFrame());
    while (!done.load() || seq < r.head()) {
        const FrameRing::Read res = r.read(seq, f.get());
        if (res == FrameRing::Read::Ok) {
            got++;
            for (uint16_t k = 0; k < f->count; ++k) {
                if (f->regs[k] != (uint16_t)(f->t_ms + k)) {
                    torn++;
                    break;
                }
            }
            seq++;
        } else if (res == FrameRing::Read::Overwritten) {
            overwritten++;
            seq = r.oldest();
        } else if (res == FrameRing::Read::Busy) {
            continue;
        } else if (done.load()) {
            break;
        }
    }
    prod.join();
    CHECK(torn == 0);
    CHECK(got > 0);
    CHECK(r.head() + r.producer_drops() == n);
    std::printf("  ring: %u read, %u overrun resyncs, %u producer drops\n", got, overwritten,
                r.producer_drops());
}

// ---------------------------------------------------------------------------
// OTA gate
// ---------------------------------------------------------------------------
OtaSelectEntry entry(uint32_t seq, uint32_t state) {
    OtaSelectEntry e;
    std::memset(&e, 0xFF, sizeof(e));
    e.ota_seq = seq;
    e.ota_state = state;
    e.crc = esp_rom_crc32_le(UINT32_MAX, (const uint8_t*)&e.ota_seq, 4);
    return e;
}

OtaSelectEntry erased_entry() {
    OtaSelectEntry e;
    std::memset(&e, 0xFF, sizeof(e));
    return e;
}

GateState gate(bool read_ok, bool all_erased, OtaSelectEntry a, OtaSelectEntry b, int slot) {
    GateInput in{};
    in.read_ok = read_ok;
    in.all_erased = all_erased;
    in.entry[0] = a;
    in.entry[1] = b;
    in.running_slot = slot;
    return ota_gate_evaluate(in);
}

void test_ota_gate() {
    const auto E = erased_entry();
    CHECK(gate(false, false, E, E, 0) == GateState::OtadataError);
    CHECK(gate(true, true, E, E, 0) == GateState::UsbInitial);
    CHECK(gate(true, true, E, E, 1) == GateState::OtadataMismatch);
    CHECK(gate(true, false, E, E, 0) == GateState::OtadataCorrupt);
    // seq 1 -> ota_0, seq 2 -> ota_1
    CHECK(gate(true, false, entry(1, kOtaImgValid), E, 0) == GateState::Valid);
    CHECK(gate(true, false, entry(1, kOtaImgValid), E, 1) == GateState::OtadataMismatch);
    CHECK(gate(true, false, E, entry(2, kOtaImgValid), 1) == GateState::Valid);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgPendingVerify), 1) ==
          GateState::PendingVerify);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgNew), 1) == GateState::PendingVerify);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgUndefined), 1) ==
          GateState::PendingVerify);
    // A rollback: the newer entry is aborted, we run the older slot -> mismatch.
    CHECK(gate(true, false, entry(3, kOtaImgValid), entry(2, kOtaImgAborted), 0) == GateState::Valid);
    // A newer rejected (ABORTED / INVALID) record never selects: like the
    // bootloader, the older valid entry decides, so a failed OTA doesn't
    // shadow the committed slot we run.
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgAborted), 0) == GateState::Valid);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgInvalid), 0) == GateState::Valid);
    CHECK(gate(true, false, entry(2, kOtaImgInvalid), entry(3, kOtaImgValid), 0) == GateState::Valid);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgAborted), 1) ==
          GateState::OtadataMismatch);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgInvalid), 1) ==
          GateState::OtadataMismatch);
    CHECK(gate(true, false, entry(3, kOtaImgInvalid), entry(2, kOtaImgValid), 1) == GateState::Valid);
    // Only rejected records left: closed.
    CHECK(gate(true, false, entry(1, kOtaImgAborted), entry(2, kOtaImgInvalid), 0) == GateState::OtaState);
    CHECK(gate(true, false, entry(1, kOtaImgAborted), E, 0) == GateState::OtaState);
    CHECK(!ota_entry_selectable(entry(2, kOtaImgAborted)) && ota_entry_valid(entry(2, kOtaImgAborted)));
    // A corrupt CRC on the newer entry falls back to the older one.
    OtaSelectEntry bad = entry(2, kOtaImgValid);
    bad.crc ^= 1;
    CHECK(gate(true, false, entry(1, kOtaImgValid), bad, 0) == GateState::Valid);
    CHECK(gate(true, false, entry(1, kOtaImgValid), entry(2, kOtaImgValid), -1) ==
          GateState::OtadataMismatch);

    CHECK(ota_gate_open(GateState::UsbInitial) && ota_gate_open(GateState::Valid));
    CHECK(!ota_gate_open(GateState::PendingVerify) && !ota_gate_open(GateState::OtadataError));
    CHECK(ota_gate_retry(GateState::PendingVerify));
    CHECK(!ota_gate_retry(GateState::OtaState) && !ota_gate_retry(GateState::OtadataMismatch) &&
          !ota_gate_retry(GateState::OtadataCorrupt) && !ota_gate_retry(GateState::OtadataError));
    CHECK(std::strcmp(ota_gate_name(GateState::Valid), "valid") == 0);
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------
void test_full_capture_round_trips_and_survives_reboot() {
    NorFlash flash(1024);   // the real 4 MiB region
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg;             // production defaults: 300 s + 300 s, KEY every 60 s
    uint32_t id = 0;
    {
        Rig rig(&flash, &env, cfg, 0x1111);
        rig.run(400 * 1000);
        CHECK(rig.files().empty());
        CHECK(flash.ops == 0);   // nothing is written until a trip
        rig.run(1000 * 1000, {{401 * 1000, 6}});
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.size() != 1) return;
        const FileSummary& f = files[0];
        id = f.id;
        CHECK(f.kind == kFileFull);
        CHECK(f.complete && !f.damaged && !f.open);
        CHECK(f.close_reason == kClosePostDone);
        CHECK(f.pre_s == 300 && f.post_s == 300);
        CHECK(f.frames >= 598 && f.frames <= 602);
        CHECK(f.trip_unix != 0);
        CHECK(f.nrecords == 1);
        CHECK(f.newest && (f.role & kEpisodeFirst) && (f.role & kEpisodeLatest));
        CHECK(f.episode == f.id);
        Download d = download(*rig.st, id);
        CHECK(d.last == Store::Step::End);
        CHECK(d.mismatches == 0);
        CHECK(d.first_is_key);
        CHECK(d.frames == f.frames);
        CHECK(d.gaps == 0);
        CHECK(d.first_t >= 100 * 1000 && d.first_t <= 102 * 1000);
        CHECK(d.last_t >= 699 * 1000 && d.last_t <= 701 * 1000);
        std::printf("  capture size (HP2-shaped, 160 regs, 1 Hz, 300+300 s): %u frames, %u payload "
                    "bytes, %u sectors (%u KiB on flash), %.1f B/frame\n",
                    f.frames, f.bytes, f.sectors, f.sectors * 4, (double)f.bytes / f.frames);
        CHECK(f.sectors < 60);   // far inside the 192-sector budget
        CHECK(flash.violations == 0);
        CHECK(!rig.st->busy());
    }
    {
        Rig rig(&flash, &env, cfg, 0x2222, true, 50);
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.empty()) return;
        CHECK(files[0].id == id && files[0].complete && !files[0].damaged);
        Download d = download(*rig.st, id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames == files[0].frames);
        CHECK(rig.st->next_id() == id + 1);
    }
}

void test_closed_gate_never_writes() {
    NorFlash flash(64);
    TestEnv env;
    Rig rig(&flash, &env, small_cfg(), 1, /*open=*/false);
    rig.run(120 * 1000, {{50 * 1000, 6}, {90 * 1000, 7}});
    CHECK(flash.ops == 0);
    CHECK(rig.files().empty());
    CHECK(rig.st->counters().gate_dropped == 2);
    CHECK(env.nvs_next == 0);
}

void test_same_code_extends_other_code_marks() {
    NorFlash flash(256);
    TestEnv env;
    Config cfg = small_cfg();
    cfg.extend_cap_s = 1800;
    Rig rig(&flash, &env, cfg, 1);
    // P06 at 40 s, again at 55 s (extends), E49 at 60 s (marker, extends to 80 s).
    rig.run(200 * 1000, {{40 * 1000, 6}, {55 * 1000, 6}, {60 * 1000, 9}});
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.size() != 1) return;
    const FileSummary& f = files[0];
    CHECK(f.complete);
    CHECK(f.nrecords == 3);
    // Any trip extends: 20 s pre + post to 60 + 20 = 80 s.
    CHECK(f.frames >= 59 && f.frames <= 61);
    Download d = download(*rig.st, f.id);
    CHECK(d.mismatches == 0);
    CHECK(d.markers == 2);
    CHECK(d.last_t >= 78 * 1000 && d.last_t <= 81 * 1000);
    // The marker code has the file too, so it is that code's newest.
    CHECK(f.newest);
}

void test_extension_is_capped() {
    NorFlash flash(256);
    TestEnv env;
    Config cfg = small_cfg();
    cfg.extend_cap_s = 50;
    Rig rig(&flash, &env, cfg, 1);
    std::vector<std::pair<uint64_t, uint16_t>> trips;
    for (uint64_t t = 40; t <= 160; t += 10) trips.push_back({t * 1000, 6});
    rig.run(300 * 1000, trips);
    auto files = rig.files();
    CHECK(!files.empty());
    if (files.empty()) return;
    Download d = download(*rig.st, files[0].id);
    // The first file ends at first trip + 50 s however long the trips go on.
    CHECK(d.last_t <= 91 * 1000);
    CHECK(d.mismatches == 0);
}

void test_rate_limit_summary_then_suppress_then_quiet() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.max_full_starts = 3;
    cfg.quiet_s = 600;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(500 * 1000, {{100 * 1000, 6}, {200 * 1000, 6}, {300 * 1000, 6}, {400 * 1000, 6}});
        auto files = rig.files();
        CHECK(files.size() == 4);
        if (files.size() != 4) return;
        CHECK(files[0].kind == kFileFull && files[1].kind == kFileFull && files[2].kind == kFileFull);
        CHECK(files[3].kind == kFileSummary);
        CHECK(files[3].pre_s <= 10 && files[3].post_s == 20);
        CHECK(env.suppressed_calls == 1);
        CHECK(rig.st->code_latched(6));
        // While latched, a trip opens nothing.
        rig.run(600 * 1000, {{550 * 1000, 6}});
        CHECK(rig.files().size() == 4);
        CHECK(rig.st->counters().suppressed == 2);
        CHECK(env.suppressed_calls == 1);
        // Another code is not limited.
        rig.run(700 * 1000, {{650 * 1000, 9}});
        CHECK(rig.files().size() == 5);
    }
    {
        // The limiter is rebuilt from the synced trip records after a reboot.
        Rig rig(&flash, &env, cfg, 2);
        CHECK(rig.st->code_latched(6));
        rig.run(rig.now + 100 * 1000, {{rig.now + 50 * 1000, 6}});
        CHECK(rig.files().size() == 5);
        // 600 s with no P06 clears the latch, but the three full starts are
        // still inside the hour, so the next trip is a summary again.
        const uint64_t t = rig.now + 700 * 1000;
        rig.run(t + 100 * 1000, {{t, 6}});
        auto files = rig.files();
        CHECK(files.size() == 6);
        if (files.size() == 6) CHECK(files[5].kind == kFileSummary);
        CHECK(rig.st->code_latched(6));
        CHECK(env.suppressed_calls == 2);
    }
}

void test_quiet_latch_clears_and_window_expires() {
    NorFlash flash(256);
    TestEnv env;
    Config cfg = small_cfg();
    cfg.max_full_starts = 2;
    cfg.rate_window_s = 300;
    cfg.quiet_s = 200;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(400 * 1000, {{100 * 1000, 6}, {160 * 1000, 6}, {220 * 1000, 6}});
    auto files = rig.files();
    CHECK(files.size() == 3);
    if (files.size() == 3) CHECK(files[2].kind == kFileSummary);
    CHECK(rig.st->code_latched(6));
    // 200 s quiet clears the latch; by 800 s the window holds no starts.
    rig.run(900 * 1000, {{800 * 1000, 6}});
    CHECK(!rig.st->code_latched(6));
    files = rig.files();
    CHECK(files.size() == 4);
    if (files.size() == 4) CHECK(files[3].kind == kFileFull);
}

// Runs the rig a second at a time until the settle generation is
// acknowledged (bounded). False if it never was.
static bool settle_until_acked(Rig& rig, uint32_t gen, int max_s = 120) {
    for (int i = 0; i < max_s && !rig.st->settle_acked(gen); ++i) rig.run(rig.now + 1000);
    return rig.st->settle_acked(gen);
}

// The device tests' "settle" hook: a capture left open with a long post
// window (an earlier test's trip with the production windows) absorbs every
// later trip as a marker, and a rate-limited code opens nothing. Settling cuts
// the post window to now, the file closes through the normal post-window path
// (complete), and the limiter starts empty, so the next trip opens its own
// full file.
void test_settle_closes_open_file_and_clears_limiter() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.post_s = 300;
    cfg.max_full_starts = 1;
    cfg.quiet_s = 3600;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(110 * 1000, {{100 * 1000, 2}});
    CHECK(rig.st->open_active());
    const uint32_t first = rig.st->open_file_id();
    // Without settling the next trip is only a marker in the open file.
    rig.run(130 * 1000, {{120 * 1000, 6}});
    CHECK(rig.st->open_active() && rig.st->open_file_id() == first);
    CHECK(rig.files().size() == 1);
    CHECK(rig.st->code_starts(2) == 1);

    const uint32_t gen = rig.st->request_settle();
    CHECK(!rig.st->settle_acked(gen));
    CHECK(settle_until_acked(rig, gen));
    CHECK(rig.st->code_starts(2) == 0 && !rig.st->code_latched(2));
    CHECK(!rig.st->open_active());
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.size() == 1) {
        CHECK(files[0].id == first && !files[0].open && files[0].complete && !files[0].damaged);
        CHECK(download(*rig.st, first).mismatches == 0);
    }
    // Code 2 had used its one full start; after settling it gets a full file.
    const uint64_t t = rig.now + 10 * 1000;
    rig.run(t + 5 * 1000, {{t, 2}});
    CHECK(rig.st->open_active() && rig.st->open_file_id() != first);
    files = rig.files();
    CHECK(files.size() == 2);
    if (files.size() == 2) CHECK(files[1].kind == kFileFull);
    CHECK(env.suppressed_calls == 0);
    // Nothing open: settling only clears the limiter.
    rig.run(rig.now + 400 * 1000);
    CHECK(!rig.st->open_active());
    // Nothing open and nothing queued: the next pass acknowledges.
    const uint32_t gen2 = rig.st->request_settle();
    rig.run(rig.now + 1000);
    CHECK(rig.st->settle_acked(gen2));
    CHECK(rig.files().size() == 2);
}

// A trip queued for the writer but not yet handled when settle is requested
// is handled first (it opens its capture), then the settle cuts that capture
// and clears the limiter. The acknowledgement comes only after it closed.
void test_settle_handles_trips_queued_before_it() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.post_s = 300;
    cfg.max_full_starts = 1;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(100 * 1000);
    CHECK(!rig.st->open_active());
    rig.st->trip(2, rig.now, env.unix_s);           // queued, not serviced
    const uint32_t gen = rig.st->request_settle();
    CHECK(!rig.st->settle_acked(gen));
    // One writer pass: the trip is handled and its capture opens, but the
    // settle can't be acknowledged while that capture is open.
    rig.st->service(rig.now);
    CHECK(rig.st->open_active());
    CHECK(!rig.st->settle_acked(gen));
    CHECK(settle_until_acked(rig, gen));
    CHECK(!rig.st->open_active());
    CHECK(rig.st->code_starts(2) == 0 && !rig.st->code_latched(2));
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.size() == 1) {
        CHECK(files[0].kind == kFileFull && !files[0].open && files[0].complete && !files[0].damaged);
        CHECK(download(*rig.st, files[0].id).mismatches == 0);
    }
    // Nothing reopens after the acknowledgement.
    rig.run(rig.now + 30 * 1000);
    CHECK(!rig.st->open_active());
    CHECK(rig.files().size() == 1);
}

// A same-code trip queued behind an open capture would extend its post
// window. Settle handles it first and then cuts the window, so the capture
// is closed at the acknowledgement instead of staying open for the extension.
void test_settle_cuts_window_after_queued_extension() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.post_s = 300;
    cfg.extend_cap_s = 1200;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(110 * 1000, {{100 * 1000, 2}});
    CHECK(rig.st->open_active());
    const uint32_t first = rig.st->open_file_id();
    const uint64_t end_before = rig.st->open_post_end();
    rig.st->trip(2, rig.now, env.unix_s);           // would extend; not serviced
    const uint32_t gen = rig.st->request_settle();
    CHECK(settle_until_acked(rig, gen));
    CHECK(!rig.st->open_active());
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.size() == 1) {
        CHECK(files[0].id == first && !files[0].open && files[0].complete && !files[0].damaged);
        CHECK(download(*rig.st, first).mismatches == 0);
    }
    CHECK(rig.now < end_before);                    // closed well before even the original end
    rig.run(rig.now + 30 * 1000);
    CHECK(!rig.st->open_active());
    CHECK(rig.files().size() == 1);
}

// A full region: a trip that needs a new file waits in the queue across
// writer passes while space is reclaimed. A settle requested behind it must
// not apply (or ack) until that trip is handled, or the trip would open its
// capture after the cut with the limiter already cleared.
void test_settle_waits_for_a_trip_held_by_reclaim() {
    NorFlash flash(48);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 60;
    cfg.post_s = 60;
    cfg.quiet_s = 30;
    cfg.max_full_starts = 100;
    Rig rig(&flash, &env, cfg, 1);
    int held = 0;
    for (uint64_t t = 100; t < 6000 && held < 3; t += 200) {
        rig.run(t * 1000, {});
        if (rig.st->open_active()) continue;
        const uint16_t code = (uint16_t)(6 + (t / 200) % 2);
        rig.st->trip(code, rig.now, env.unix_s);
        const uint32_t gen = rig.st->request_settle();
        rig.st->service(rig.now);
        if (rig.st->trips_queued() == 0) {
            CHECK(settle_until_acked(rig, gen));
            continue;
        }
        // The trip is held for reclaim: no ack while it is queued.
        ++held;
        const uint64_t asked = rig.now;
        for (int i = 0; i < 200 && rig.st->trips_queued(); ++i) {
            CHECK(!rig.st->settle_acked(gen));
            rig.st->service(rig.now + (uint64_t)(i + 1) * 20);
        }
        CHECK(settle_until_acked(rig, gen));
        CHECK(!rig.st->open_active());
        CHECK(rig.st->code_starts((uint8_t)code) == 0 && !rig.st->code_latched((uint8_t)code));
        // Cut at the settle, not after the full post window.
        CHECK(rig.now - asked < (uint64_t)cfg.post_s * 1000);
    }
    std::printf("  settle behind a reclaim-held trip: %d cases\n", held);
    CHECK(held > 0);
    CHECK(flash.violations == 0);
}

// Fills a small region with episodes and checks what eviction keeps.
void test_eviction_keeps_episode_ends_and_newest() {
    NorFlash flash(24);
    TestEnv env;
    Config cfg = small_cfg();
    cfg.pre_s = 10;
    cfg.post_s = 10;
    cfg.quiet_s = 100;
    Rig rig(&flash, &env, cfg, 1);
    // Code 6: one episode of four files (trips 40 s apart, < quiet).
    rig.run(200 * 1000, {{40 * 1000, 6}, {80 * 1000, 6}, {120 * 1000, 6}, {160 * 1000, 6}});
    auto files = rig.files();
    CHECK(files.size() == 4);
    if (files.size() != 4) return;
    const uint32_t first = files[0].id, mid1 = files[1].id, mid2 = files[2].id, last = files[3].id;
    CHECK(files[0].role == kEpisodeFirst);
    CHECK(files[1].role == 0 && files[2].role == 0);
    CHECK(files[3].role == kEpisodeLatest && files[3].newest);
    // The episode id is the id of its first file.
    for (const auto& f : files) CHECK(f.episode == first);
    // Code 9: separate episodes until the region is full several times over.
    std::vector<std::pair<uint64_t, uint16_t>> trips;
    for (uint64_t t = 400; t < 4000; t += 150) trips.push_back({t * 1000, 9});
    uint32_t prev_evictions = 0;
    bool mid_went_first = true;
    for (const auto& tr : trips) {
        rig.run(tr.first + 60 * 1000, {tr});
        const uint32_t ev = rig.st->counters().early_evictions;
        if (ev > prev_evictions && prev_evictions == 0) {
            // The very first eviction must take a mid-episode file.
            mid_went_first = rig.st->file_by_id(mid1) == nullptr && rig.st->file_by_id(first) != nullptr &&
                             rig.st->file_by_id(last) != nullptr;
        }
        prev_evictions = ev;
        CHECK(rig.st->usage().used_bytes <= 24u * kSectorSize);
    }
    CHECK(prev_evictions > 0);
    CHECK(mid_went_first);
    // mid1 goes; mid2 then bridges first (40 s) and last (160 s), 120 s >=
    // quiet apart, so deleting it would split an episode that holds code 6's
    // newest file: it stays.
    CHECK(rig.st->file_by_id(mid1) == nullptr && rig.st->file_by_id(mid2) != nullptr);
    CHECK(rig.st->file_by_id(first) != nullptr);
    // The newest file of every code is never evicted.
    files = rig.files();
    bool newest6 = false, newest9 = false;
    for (const auto& f : files) {
        if (f.code_idx == 6 && f.newest) newest6 = true;
        if (f.code_idx == 9 && f.newest) newest9 = true;
        Download d = download(*rig.st, f.id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0);
    }
    CHECK(newest6);
    CHECK(newest9);
    CHECK(rig.st->file_by_id(last) != nullptr);
    CHECK(flash.violations == 0);
    // Ids are never reused, even after eviction and a reboot.
    const uint32_t next = rig.st->next_id();
    Rig again(&flash, &env, cfg, 2);
    CHECK(again.st->next_id() >= next);
    for (const auto& f : again.files()) {
        Download d = download(*again.st, f.id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0);
    }
}

void test_expiry_needs_a_clock_and_uses_first_synced() {
    NorFlash flash(128);
    TestEnv env;   // clock not synced
    Config cfg = small_cfg();
    cfg.expiry_s = 1000;
    uint32_t id = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(200 * 1000, {{40 * 1000, 6}});
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.empty()) return;
        id = files[0].id;
        CHECK(files[0].trip_unix == 0);
        CHECK(files[0].first_synced == 0);
        // The clock syncs: the file gets a first-synced stamp.
        env.unix_s = 1766400000;
        rig.run(rig.now + 5 * 1000);
        const FileInfo* fi = rig.st->file_by_id(id);
        CHECK(fi && fi->first_synced >= 1766400000);
    }
    {
        Rig rig(&flash, &env, cfg, 2);
        const FileInfo* fi = rig.st->file_by_id(id);
        CHECK(fi && fi->first_synced >= 1766400000);   // durable across a reboot
        env.unix_s += 2000;
        rig.run(rig.now + 70 * 1000);
        CHECK(rig.st->file_by_id(id) == nullptr);
        CHECK(rig.st->counters().expired == 1);
    }
}

void test_unpublished_capture_is_discarded_at_boot() {
    // Power goes before the pre-window boundary is durable: nothing is listed.
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(40 * 1000);
        rig.st->trip(6, rig.now, 0);
        rig.st->service(rig.now);   // the head write only
        rig.st->service(rig.now + 20);
    }
    Rig rig(&flash, &env, cfg, 2);
    CHECK(rig.files().empty());
    CHECK(rig.st->next_id() >= 2);   // the id stays consumed
    rig.run(rig.now + 80 * 1000, {{rig.now + 30 * 1000, 6}});
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (!files.empty()) CHECK(files[0].complete && files[0].id >= 2);
}

void test_write_error_closes_published_file_as_error() {
    // Fail one write at each point after the pre-window is published: a chunk
    // failure must close the file as "error" at its last durable chunk, a
    // commit failure leaves a torn file, and either way the walk verifies,
    // a reboot agrees, and the store keeps capturing.
    int saw_error_close = 0;
    int saw_torn = 0;
    for (int k = 1; k <= 30; ++k) {
        NorFlash flash(128);
        TestEnv env;
        Config cfg = small_cfg();
        cfg.flush_bytes = 64;
        std::vector<FileSummary> files;
        {
            Rig rig(&flash, &env, cfg, 1);
            rig.run(41 * 1000, {{30 * 1000, 6}});
            flash.fail_write_at = flash.ops + k;
            rig.run(120 * 1000);
            files = rig.files();
            CHECK(rig.st->counters().op_errors >= 1 || flash.fail_write_at >= flash.ops);
            for (const auto& f : files) {
                CHECK(!f.open);
                Download d = download(*rig.st, f.id);
                CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames == f.frames);
                if (!f.complete) {
                    CHECK(f.close_reason == kCloseError || f.close_reason == kCloseNone);
                    CHECK(!f.damaged);
                    if (f.close_reason == kCloseError) saw_error_close++;
                    else saw_torn++;
                }
            }
            flash.fail_write_at = -1;
            rig.run(rig.now + 80 * 1000, {{rig.now + 30 * 1000, 9}});
            bool got9 = false;
            for (const auto& f : rig.files()) got9 |= f.code_idx == 9 && f.complete;
            CHECK(got9);
        }
        Rig again(&flash, &env, cfg, 2);
        for (const auto& f : files) {
            const FileInfo* fi = again.st->file_by_id(f.id);
            CHECK(fi != nullptr);
            if (!fi) continue;
            auto rb = again.files();
            for (const auto& r : rb) {
                if (r.id != f.id) continue;
                CHECK(r.complete == f.complete && r.close_reason == f.close_reason && r.frames == f.frames);
            }
        }
    }
    std::printf("  write error sweep: %d closed as error, %d torn commits\n", saw_error_close, saw_torn);
    CHECK(saw_error_close > 0);
    CHECK(saw_torn > 0);
}

void test_planned_reboot_publishes_incomplete() {
    NorFlash flash(128);
    TestEnv env;
    Config cfg = small_cfg();
    uint32_t id = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(35 * 1000, {{30 * 1000, 6}});   // 5 s into the post window
        rig.st->shutdown(rig.now, 64);
        CHECK(!rig.st->busy());
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (!files.empty()) id = files[0].id;
    }
    Rig rig(&flash, &env, cfg, 2);
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    CHECK(files[0].id == id);
    CHECK(!files[0].complete && !files[0].damaged);
    CHECK(files[0].close_reason == kCloseReboot);
    Download d = download(*rig.st, id);
    CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames >= 20);
}

void test_bit_rot_is_detected_on_download() {
    NorFlash flash(128);
    TestEnv env;
    Config cfg = small_cfg();
    Rig rig(&flash, &env, cfg, 1);
    rig.run(120 * 1000, {{30 * 1000, 6}});
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    // Flip a bit in the middle of the payload of a data sector.
    const FileInfo* fi = rig.st->file_by_id(files[0].id);
    CHECK(fi != nullptr);
    if (!fi) return;
    CHECK(files[0].bytes > 200);
    flash.mem[(size_t)fi->head * kSectorSize + kHeadPayloadOff + 100] ^= 0x01;
    Download d = download(*rig.st, files[0].id);
    CHECK(d.last == Store::Step::Fail);
    CHECK(d.mismatches == 0);   // everything handed out was verified
    auto after = rig.files();
    CHECK(after.size() == 1 && after[0].damaged && !after[0].complete);
    // A reboot agrees.
    Rig again(&flash, &env, cfg, 2);
    auto rb = again.files();
    CHECK(rb.size() == 1 && rb[0].damaged && !rb[0].complete);
}

// Review #429 finding 3: a sector whose ownership can't be read is never
// written, erased or reused; the gate stays closed until a scan completes.
void test_unreadable_sector_keeps_the_store_read_only() {
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    uint32_t id = 0;
    uint16_t head = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(100 * 1000, {{30 * 1000, 6}});
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.empty()) return;
        id = files[0].id;
        head = rig.st->file_by_id(id)->head;
    }
    for (int which = 0; which < 2; ++which) {
        // 0: an erased sector far from the file; 1: the file's head.
        flash.fail_read_sector = which == 0 ? 50 : head;
        const long ops = flash.ops;
        Rig rig(&flash, &env, cfg, 2 + which);
        CHECK(!rig.st->scan_complete());
        CHECK(!rig.st->gate_open());
        CHECK(rig.st->counters().read_errors > 0);
        CHECK(rig.st->sector_bad((uint16_t)flash.fail_read_sector));
        rig.run(rig.now + 80 * 1000, {{rig.now + 20 * 1000, 7}});
        CHECK(flash.ops == ops);   // nothing written or erased
        CHECK(rig.st->counters().gate_dropped == 1);
        // The readable file is still listed when its head was readable.
        CHECK((rig.st->file_by_id(id) != nullptr) == (which == 0));
        // Once reads work again, a rescan completes and the gate can open.
        flash.fail_read_sector = -1;
        rig.st->scan(rig.now);
        CHECK(rig.st->scan_complete());
        rig.st->open_gate(rig.now);
        CHECK(rig.st->gate_open());
        auto files = rig.files();
        CHECK(files.size() == 1 && !files.empty() && files[0].id == id && files[0].complete);
    }
}

// Review #429 finding 3: a deletion whose head writes don't land leaves the
// file's sectors Dying (not reused this boot), and the file comes back whole
// at the next boot.
void test_failed_delete_keeps_the_file_and_its_sectors() {
    NorFlash flash(64);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.expiry_s = 1000;
    uint32_t a = 0, b = 0;
    uint16_t head_a = 0;
    uint32_t frames_a = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(100 * 1000, {{30 * 1000, 6}});
        rig.run(700 * 1000, {{600 * 1000, 9}});   // a neighbour that must stay untouched
        auto files = rig.files();
        CHECK(files.size() == 2);
        if (files.size() != 2) return;
        a = files[0].id;
        b = files[1].id;
        frames_a = files[0].frames;
        head_a = rig.st->file_by_id(a)->head;
        // Expire only A (the expiry pass runs once a minute), with every
        // write failing.
        env.unix_s += 340;
        flash.writes_fail = true;
        rig.run(rig.now + 70 * 1000);
        CHECK(rig.st->file_by_id(a) == nullptr);
        CHECK(rig.st->file_by_id(b) != nullptr);
        CHECK(flash.failed_writes >= 2);
        CHECK(rig.st->sector_dying(head_a));
        // Writes work again: a new capture never takes A's sectors.
        flash.writes_fail = false;
        cfg.expiry_s = 1000000;
        rig.st->set_config(cfg);
        rig.run(rig.now + 80 * 1000, {{rig.now + 30 * 1000, 7}});
        CHECK(rig.st->sector_dying(head_a));
        for (const auto& f : rig.files()) {
            CHECK(rig.st->file_by_id(f.id)->head != head_a);
            Download d = download(*rig.st, f.id);
            CHECK(d.last == Store::Step::End && d.mismatches == 0);
        }
    }
    Rig rig(&flash, &env, cfg, 2);
    const FileInfo* fa = rig.st->file_by_id(a);
    CHECK(fa != nullptr);
    if (!fa) return;
    CHECK(fa->complete && !fa->damaged);
    Download d = download(*rig.st, a);
    CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames == frames_a);
    Download db = download(*rig.st, b);
    CHECK(db.last == Store::Step::End && db.mismatches == 0);
}

// Review #429 finding 3: a commit whose length ends inside a chunk never
// hands out the chunk; the neighbour is untouched.
void test_commit_bound_inside_a_chunk_fails_the_walk() {
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    uint32_t a = 0, b = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(100 * 1000, {{30 * 1000, 6}});
        rig.run(200 * 1000, {{150 * 1000, 9}});
        auto files = rig.files();
        CHECK(files.size() == 2);
        if (files.size() != 2) return;
        a = files[0].id;
        b = files[1].id;
        // Rewrite A's commit record (a fake flash: bits may be set) with a
        // length 1 byte short, sealed so it verifies.
        const size_t at = (size_t)rig.st->file_by_id(a)->head * kSectorSize + kHeadCommitOff;
        CommitRecord c;
        std::memcpy(&c, flash.mem.data() + at, sizeof(c));
        CHECK(commit_valid(c));
        c.payload_bytes -= 1;
        seal_commit(&c);
        std::memcpy(flash.mem.data() + at, &c, sizeof(c));
    }
    Rig rig(&flash, &env, cfg, 2);
    auto files = rig.files();
    CHECK(files.size() == 2);
    const FileInfo* fa = rig.st->file_by_id(a);
    CHECK(fa && fa->damaged && !fa->complete);
    if (fa) {
        Download d = download(*rig.st, a);
        CHECK(d.mismatches == 0);
        CHECK(d.bytes < fa->payload_bytes);   // never past the committed length
    }
    Download db = download(*rig.st, b);
    CHECK(db.last == Store::Step::End && db.mismatches == 0);
}

// Review #429 finding 6: overlapping episodes with a marker-only code and
// unsynced keys. Eviction never splits an episode that holds a newest file.
void test_eviction_never_splits_a_protected_episode() {
    NorFlash flash(24);
    TestEnv env;   // unsynced: keys are boot-relative
    Config cfg = small_cfg();
    cfg.pre_s = 10;
    cfg.post_s = 10;
    cfg.quiet_s = 100;
    Rig rig(&flash, &env, cfg, 1);
    // Code 6 episode A, B, C (40 s apart); a code 8 marker lands in B only.
    rig.run(200 * 1000, {{40 * 1000, 6}, {80 * 1000, 6}, {85 * 1000, 8}, {120 * 1000, 6}});
    auto files = rig.files();
    CHECK(files.size() == 3);
    if (files.size() != 3) return;
    const uint32_t A = files[0].id, B = files[1].id, C = files[2].id;
    for (const auto& f : files) CHECK(f.episode == A);
    CHECK(files[1].role != 0);   // B is code 8's whole episode
    CHECK(files[1].newest);
    // Code 9 episodes until the region has wrapped several times.
    for (uint64_t t = 400; t < 5000; t += 150) rig.run((t + 60) * 1000, {{t * 1000, 9}});
    CHECK(rig.st->counters().early_evictions > 0);
    CHECK(rig.st->file_by_id(A) && rig.st->file_by_id(B) && rig.st->file_by_id(C));
    // Episode ids are durable: a reboot computes the same ones.
    Rig again(&flash, &env, cfg, 2);
    for (const auto& f : again.files()) {
        if (f.id == A || f.id == B || f.id == C) CHECK(f.episode == A);
    }
}

// Review #429 delta, item 3: reclaim is spread over writer passes. A full
// store keeps every service() call to at most one flash write or erase while
// it evicts, including when the invalidations themselves fail, and failed
// invalidations evict at most a bounded number of files per allocation.
struct PassStats {
    long max_ops = 0;
    long calls = 0;
};

void run_measured(Rig& rig, uint64_t until, const std::vector<std::pair<uint64_t, uint16_t>>& trips,
                  PassStats* ps) {
    NorFlash& fl = *rig.flash;
    while (rig.now < until) {
        rig.now += 1000;
        rig.push(rig.now);
        for (const auto& t : trips) {
            if (t.first == rig.now) rig.st->trip(t.second, rig.now, rig.env->unix_s);
        }
        for (int i = 0; i < 50; ++i) {
            const long before = fl.ops + fl.failed_writes;
            const uint32_t d = rig.st->service(rig.now + (uint64_t)i * 20);
            const long n = fl.ops + fl.failed_writes - before;
            if (n > ps->max_ops) ps->max_ops = n;
            ps->calls++;
            if (d >= 1000) break;
        }
        if (rig.env->unix_s) rig.env->unix_s++;
    }
}

void test_full_store_reclaim_is_bounded_per_pass() {
    NorFlash flash(48);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 60;
    cfg.post_s = 60;
    cfg.quiet_s = 30;
    Rig rig(&flash, &env, cfg, 1);
    PassStats ps;
    // Two codes alternating, long enough to wrap the region many times.
    for (uint64_t t = 100; t < 6000; t += 200) {
        run_measured(rig, (t + 150) * 1000, {{t * 1000, (uint16_t)(6 + (t / 200) % 2)}}, &ps);
    }
    const Counters c = rig.st->counters();
    std::printf("  full store: %ld passes, max %ld flash ops/pass, %u evictions, %u reclaim waits, %u dropped\n",
                ps.calls, ps.max_ops, (unsigned)c.early_evictions, (unsigned)c.reclaim_waits,
                (unsigned)c.dropped);
    CHECK(c.early_evictions + c.expired > 0);
    CHECK(c.reclaim_waits > 0);
    CHECK(ps.max_ops <= 1);
    CHECK(flash.violations == 0);
    // The newest file downloads whole.
    auto files = rig.files();
    CHECK(!files.empty());
    if (!files.empty()) {
        Download d = download(*rig.st, files.back().id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0);
    }
}

void test_failed_invalidations_do_not_cascade() {
    NorFlash flash(48);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 60;
    cfg.post_s = 60;
    cfg.quiet_s = 30;
    Rig rig(&flash, &env, cfg, 1);
    PassStats ps;
    uint64_t t = 100;
    // Fill the store until it has to evict.
    for (; t < 20000 && rig.st->counters().early_evictions + rig.st->counters().expired == 0; t += 200) {
        run_measured(rig, (t + 150) * 1000, {{t * 1000, (uint16_t)(6 + (t / 200) % 2)}}, &ps);
    }
    CHECK(rig.st->counters().early_evictions + rig.st->counters().expired > 0);
    const size_t before_files = rig.files().size();
    const uint32_t ev0 = rig.st->counters().early_evictions + rig.st->counters().expired;
    flash.fail_kills = true;   // nothing evicted from now on ever becomes reusable
    uint32_t trips = 0;
    for (const uint64_t end = t + 2000; t < end; t += 200) {
        run_measured(rig, (t + 150) * 1000, {{t * 1000, (uint16_t)(6 + (t / 200) % 2)}}, &ps);
        trips++;
    }
    const Counters c = rig.st->counters();
    const uint32_t evicted = c.early_evictions + c.expired - ev0;
    std::printf("  failed kills: %u trips, %u evictions (of %u files), max %ld flash ops/pass, %u dropped\n",
                (unsigned)trips, (unsigned)evicted, (unsigned)before_files, ps.max_ops, (unsigned)c.dropped);
    CHECK(ps.max_ops <= 1);
    CHECK(flash.failed_writes > 0);
    CHECK(c.dropped > 0);                         // runs out of space: drops, never hangs
    // At most kMaxReclaimEvictions per allocation the writer waited on, and
    // the trip queue kept draining (no stuck writer).
    CHECK(evicted <= 4 * (trips + 1));
    CHECK(rig.st->busy() == false || rig.st->counters().op_errors > 0);
}

// Review #429 finding 6: the limiter rebuild sees every trip record, not the
// first 1024 in index order.
void test_limiter_rebuild_past_1024_records() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.max_full_starts = 1;
    cfg.quiet_s = 7200;
    cfg.rate_window_s = 7200;
    cfg.extend_cap_s = 3600;
    cfg.post_s = 5;
    {
        Rig rig(&flash, &env, cfg, 1);
        uint64_t t = 20;
        for (int i = 0; i < 20; ++i) {
            std::vector<std::pair<uint64_t, uint16_t>> trips;
            trips.push_back({t * 1000, (uint16_t)(10 + i)});
            for (int k = 1; k < 60; ++k) trips.push_back({(t + k) * 1000, 31});
            rig.run((t + 80) * 1000, trips);
            t += 100;
        }
        size_t recs = 0;
        for (const auto& f : rig.files()) recs += f.nrecords;
        CHECK(recs > 1024);
        rig.run((t + 60) * 1000, {{t * 1000, 6}});
        rig.run((t + 160) * 1000, {{(t + 100) * 1000, 6}});
        CHECK(rig.st->code_latched(6));
        std::printf("  limiter rebuild: %zu trip records before the P06 pair\n", recs);
    }
    Rig rig(&flash, &env, cfg, 2);
    CHECK(rig.st->code_latched(6));
}

// Review #429 finding 7: after a ring overrun the writer resumes at the
// oldest frame still in the ring (nothing it could have kept is skipped).
void test_overrun_resumes_at_the_oldest_frame() {
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    cfg.pre_s = 5;
    cfg.post_s = 100;
    Rig rig(&flash, &env, cfg, 1, true, 1000, 16);
    rig.run(40 * 1000, {{30 * 1000, 6}});
    // The writer stalls for 40 frames (ring of 16).
    for (int i = 0; i < 40; ++i) {
        rig.now += 1000;
        rig.push(rig.now);
    }
    // The next run() step pushes one more frame before the writer runs, so
    // the oldest frame still in the ring is then stall_end - 14 s.
    const uint64_t oldest = rig.now - 14 * 1000;
    rig.run(200 * 1000);
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    Download d = download(*rig.st, files[0].id);
    CHECK(d.last == Store::Step::End && d.mismatches == 0);
    CHECK(d.gap_at.size() == 1);
    if (d.gap_at.size() != 1) return;
    CHECK(d.gap_at[0].second == kGapRingOverrun);
    auto it = std::upper_bound(d.times.begin(), d.times.end(), d.gap_at[0].first);
    CHECK(it != d.times.end());
    if (it != d.times.end()) {
        const uint64_t resumed = (*it + 500) / 1000 * 1000;
        CHECK(resumed == oldest);
        if (resumed != oldest) std::printf("  resumed at %llu, oldest %llu\n", (unsigned long long)resumed,
                                           (unsigned long long)oldest);
    }
    // Contiguous 1 s frames after the resume.
    for (; it != d.times.end() && it + 1 != d.times.end(); ++it) {
        const int64_t dt = (int64_t)*(it + 1) - (int64_t)*it;
        CHECK(dt >= 990 && dt <= 1010);
    }
}

// Review #429 finding 7: a producer drop is recorded where it happened, even
// when the next frame comes inside the normal gap threshold.
void test_producer_drop_is_a_gap_at_short_spacing() {
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    Rig rig(&flash, &env, cfg, 1);
    rig.run(40 * 1000, {{30 * 1000, 6}});
    // The slot the producer needs next is held by a reader: the push drops.
    RingSlot& sl = rig.slots[rig.ring.head() & 511];
    const uint32_t tag = sl.tag.load();
    sl.tag.store((tag & ~3u) | FrameRing::kReading);
    rig.now += 1000;
    rig.push(rig.now);
    sl.tag.store(tag);
    CHECK(rig.ring.producer_drops() == 1);
    const uint64_t drop_t = rig.now;
    rig.run(120 * 1000);   // next frame 1 s later: 2 s spacing < gap_ms
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    Download d = download(*rig.st, files[0].id);
    CHECK(d.last == Store::Step::End && d.mismatches == 0);
    CHECK(d.gap_at.size() == 1);
    if (!d.gap_at.empty()) {
        CHECK(d.gap_at[0].second == kGapProducerDrop);
        CHECK(d.gap_at[0].first + 1500 >= drop_t && d.gap_at[0].first <= drop_t + 1500);
    }
}

// Review #429 finding 7: when the bus goes quiet in the post window, the
// file ends with a gap to its window end, not a silent short file.
void test_bus_out_leaves_a_trailing_gap() {
    NorFlash flash(64);
    TestEnv env;
    Config cfg = small_cfg();
    Rig rig(&flash, &env, cfg, 1);
    rig.run(40 * 1000, {{30 * 1000, 6}});   // post window ends at 50 s
    rig.bus = false;
    rig.run(120 * 1000);
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    CHECK(!files[0].open);
    Download d = download(*rig.st, files[0].id);
    CHECK(d.last == Store::Step::End && d.mismatches == 0);
    CHECK(!d.gap_at.empty());
    if (!d.gap_at.empty()) {
        CHECK(d.gap_at.back().second == kGapNoFrames);
        CHECK(d.gap_at.back().first >= d.last_t);
    }
    CHECK(d.last_t <= 41 * 1000);
}

// ---------------------------------------------------------------------------
// Power cut at every flash operation
// ---------------------------------------------------------------------------
struct CutResult {
    long ops = 0;
    int failures = 0;
};

// Phase 1 (no cut) writes a committed file of code 9. Phase 2 captures a
// code 6 trip, with power cut at `cut` ops into phase 2 (-1: never). Then a
// cold boot must list only verifiable files, keep the code 9 file intact
// (unless `tiny` made eviction legitimately take it), never reuse an id, and
// capture the next trip completely.
long power_cut_run(long cut, bool tiny, int* failures) {
    const int before = g_failures;
    NorFlash flash(tiny ? 10 : 64);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = tiny ? 8 : 20;
    cfg.post_s = tiny ? 8 : 20;
    // Small chunks so a capture is many flash operations.
    cfg.flush_bytes = 64;
    uint32_t first_id = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(80 * 1000, {{30 * 1000, 9}});
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (!files.empty()) first_id = files[0].id;
        if (tiny) {
            // Fill the region so phase 2 has to evict.
            std::vector<std::pair<uint64_t, uint16_t>> trips;
            for (int i = 0; i < 10; ++i) trips.push_back({(110 + 25 * i) * 1000ull, (uint16_t)(10 + (i & 1))});
            rig.run(400 * 1000, trips);
        }
    }
    const long base_ops = flash.ops;
    uint32_t max_opened = 0;
    {
        Rig rig(&flash, &env, cfg, 2);
        if (cut >= 0) flash.cut_at = base_ops + cut;
        rig.run(25 * 1000);
        rig.st->trip(6, rig.now, env.unix_s);
        rig.run(rig.now + 120 * 1000);
        max_opened = env.nvs_next;
        if (cut < 0 && tiny) {
            const Counters& c = rig.st->counters();
            std::printf("  tiny phase 2: %u early evictions, %u dropped\n", (unsigned)c.early_evictions,
                        (unsigned)c.dropped);
            CHECK(c.early_evictions > 0);
        }
    }
    const long phase2_ops = flash.ops - base_ops;
    flash.dead = false;
    flash.cut_at = -1;
    {
        Rig rig(&flash, &env, cfg, 3);
        auto files = rig.files();
        bool first_present = false;
        for (const auto& f : files) {
            CHECK(!f.open);
            Download d = download(*rig.st, f.id);
            CHECK(d.last == Store::Step::End);
            CHECK(d.mismatches == 0);
            CHECK(d.frames == f.frames);
            if (f.frames) CHECK(d.first_is_key);
            if (f.complete) CHECK(f.close_reason == kClosePostDone && !f.damaged);
            if (f.id == first_id) {
                first_present = true;
                CHECK(f.complete && !f.damaged);
            }
        }
        if (!tiny) CHECK(first_present);
        CHECK(rig.st->next_id() >= max_opened);
        const uint32_t next = rig.st->next_id();
        rig.run(rig.now + 60 * 1000, {{rig.now + 25 * 1000, 7}});
        bool got = false;
        for (const auto& f : rig.files()) {
            if (f.code_idx == 7) {
                got = f.complete && f.id >= next;
                Download d = download(*rig.st, f.id);
                CHECK(d.last == Store::Step::End && d.mismatches == 0);
            }
        }
        CHECK(got);
    }
    CHECK(flash.violations == 0);
    *failures = g_failures - before;
    return phase2_ops;
}

void test_power_cut_sweep(bool tiny) {
    int f = 0;
    const long total = power_cut_run(-1, tiny, &f);
    CHECK(total > 10);
    int bad = 0;
    for (long cut = 0; cut <= total; ++cut) {
        int fails = 0;
        power_cut_run(cut, tiny, &fails);
        if (fails) {
            if (bad < 5) std::printf("  power cut at op %ld/%ld: %d failure(s)\n", cut, total, fails);
            bad++;
        }
    }
    std::printf("  power cut sweep (%s region): %ld cut points, %d bad\n", tiny ? "10-sector" : "64-sector",
                total + 1, bad);
}

}  // namespace

int main() {
    struct T {
        const char* name;
        void (*fn)();
    };
    const T tests[] = {
        {"varints", test_varints},
        {"records seal and reject bit flips", test_records_seal_and_reject_bit_flips},
        {"codec golden bytes", test_codec_golden_bytes},
        {"codec round trip", test_codec_round_trip},
        {"codec rejects malformed input", test_codec_rejects_malformed_input},
        {"ring basics", test_ring_basics},
        {"ring under a concurrent producer", test_ring_concurrent},
        {"ota gate", test_ota_gate},
        {"a full capture round-trips and survives a reboot", test_full_capture_round_trips_and_survives_reboot},
        {"a closed gate never writes", test_closed_gate_never_writes},
        {"same code extends, other code marks", test_same_code_extends_other_code_marks},
        {"extension is capped", test_extension_is_capped},
        {"rate limit: summary, suppress, rebuild", test_rate_limit_summary_then_suppress_then_quiet},
        {"quiet clears the latch", test_quiet_latch_clears_and_window_expires},
        {"settle closes the open file and clears the limiter", test_settle_closes_open_file_and_clears_limiter},
        {"settle handles trips queued before it", test_settle_handles_trips_queued_before_it},
        {"settle cuts the window after a queued extension", test_settle_cuts_window_after_queued_extension},
        {"settle waits for a trip held by reclaim", test_settle_waits_for_a_trip_held_by_reclaim},
        {"eviction keeps episode ends and newest", test_eviction_keeps_episode_ends_and_newest},
        {"expiry needs a clock", test_expiry_needs_a_clock_and_uses_first_synced},
        {"an unpublished capture is discarded", test_unpublished_capture_is_discarded_at_boot},
        {"a write error closes the file", test_write_error_closes_published_file_as_error},
        {"a planned reboot publishes complete:false", test_planned_reboot_publishes_incomplete},
        {"bit rot is caught on download", test_bit_rot_is_detected_on_download},
        {"an unreadable sector keeps the store read-only", test_unreadable_sector_keeps_the_store_read_only},
        {"a failed delete keeps the file and its sectors", test_failed_delete_keeps_the_file_and_its_sectors},
        {"a commit bound inside a chunk fails the walk", test_commit_bound_inside_a_chunk_fails_the_walk},
        {"eviction never splits a protected episode", test_eviction_never_splits_a_protected_episode},
        {"full store: reclaim bounded per pass", test_full_store_reclaim_is_bounded_per_pass},
        {"failed invalidations do not cascade", test_failed_invalidations_do_not_cascade},
        {"limiter rebuild past 1024 records", test_limiter_rebuild_past_1024_records},
        {"overrun resumes at the oldest frame", test_overrun_resumes_at_the_oldest_frame},
        {"a producer drop is a gap at short spacing", test_producer_drop_is_a_gap_at_short_spacing},
        {"bus out leaves a trailing gap", test_bus_out_leaves_a_trailing_gap},
        {"power cut at every op", [] { test_power_cut_sweep(false); }},
        {"power cut at every op, eviction", [] { test_power_cut_sweep(true); }},
    };
    int failed = 0;
    for (const T& t : tests) {
        const int before = g_failures;
        std::printf("[ RUN  ] %s\n", t.name);
        std::fflush(stdout);
        t.fn();
        const bool ok = g_failures == before;
        std::printf("[ %s ] %s\n", ok ? " OK " : "FAIL", t.name);
        if (!ok) failed++;
    }
    std::printf("%d/%zu tests passed, %d checks, %d failures\n", (int)(sizeof(tests) / sizeof(tests[0])) - failed,
                sizeof(tests) / sizeof(tests[0]), g_checks, g_failures);
    return failed ? 1 : 0;
}
