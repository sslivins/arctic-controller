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
#include "fault_capture_triggers.h"
#include "fc_test_stream.h"
#include "ota_gate.h"

#include "esp_rom_crc.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <memory>
#include <mutex>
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
    // Called for each write that reaches the medium, before it lands
    // (false: the write fails, nothing lands), and after it landed.
    std::function<bool(uint32_t off, const void* src, size_t n)> pre_write;
    std::function<void(uint32_t off, size_t n)> post_write;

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
        if (pre_write && !pre_write(off, src, n)) {
            failed_writes++;
            return false;
        }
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
        if (post_write) post_write(off, len);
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
    std::vector<uint16_t> suppressed_sites;   // every on_suppressed() site
#ifndef FC_OLD
    std::mutex producer;
    void producer_lock() override { producer.lock(); }
    void producer_unlock() override { producer.unlock(); }
#endif
    uint32_t unix_now() override { return unix_s; }
    uint32_t load_next_id() override { return nvs_next; }
    bool store_next_id(uint32_t next) override {
        nvs_next = next;
        return true;
    }
    std::vector<std::pair<uint32_t, uint8_t>> deletes;   // (file id, DeleteReason)
    std::function<void(uint32_t, uint8_t)> delete_hook;  // the soak oracle
    uint8_t code_idx(uint16_t site) override {
        const uint8_t p = pseudo_code_idx(site);
        if (p != 0xFF) return p;
        return site < kCodeUnknown ? (uint8_t)site : kCodeUnknown;
    }
    void on_suppressed(uint16_t site) override {
        suppressed_calls++;
        suppressed_sites.push_back(site);
    }
    void on_delete(uint32_t id, uint8_t why) override {
        deletes.push_back({id, why});
        if (delete_hook) delete_hook(id, why);
    }
    const char* fw_version() override { return "3.17.0-test"; }
};

void* test_alloc(size_t n) { return std::calloc(1, n); }

// ---------------------------------------------------------------------------
// Register stream shaped like HP2 during the P06 repro (fc_test_stream.h)
// ---------------------------------------------------------------------------
using fcstream::fill_frame;
using fcstream::kRegs;
using fcstream::mix;
using fcstream::reg_value;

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

    uint32_t noisy = 0;       // nonzero: every register changes every frame (worst case)

    void push(uint64_t t) {
        uint16_t regs[kRegs];
        fill_frame(t, regs);
        if (noisy) {
            for (uint16_t i = 0; i < kRegs; ++i) regs[i] = (uint16_t)mix(i + noisy, (uint32_t)(t / 100));
        }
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
        CHECK(f.nrecords == 3);   // episode tag, trigger, ledger
        CHECK(f.fmt == kFmtEpisodes);
        CHECK(f.newest && f.role == kRoleOnset && f.verified);
        CHECK(f.episode == f.id);
        CHECK(f.ngroups == 1 && f.groups[0].code == 6 && f.groups[0].ord_min == 1 &&
              (f.groups[0].flags & kGrpLedger) && f.groups[0].led_trips == 1 && f.groups[0].led_dropped == 0);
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
    // P06 tag, trigger, extend; E49 tag, marker; one ledger per group.
    CHECK(f.nrecords == 7);
    CHECK(f.ngroups == 2);
    // Any trip extends: 20 s pre + post to 60 + 20 = 80 s.
    CHECK(f.frames >= 59 && f.frames <= 61);
    Download d = download(*rig.st, f.id);
    CHECK(d.mismatches == 0);
    CHECK(d.markers == 2);
    CHECK(d.last_t >= 78 * 1000 && d.last_t <= 81 * 1000);
    // The marker code has the file too, so it is that code's newest.
    CHECK(f.newest);
    // #454: each trip record keeps its own trip time (what the download's
    // header.trips[].t_ms reports), not its slot number: tags and ledgers
    // take slots too, so slot order is not marker order.
    std::vector<std::pair<uint8_t, int64_t>> trips;
    for (uint32_t s = 0; s < f.nrecords && s < kMaxTripRecords; ++s) {
        if (f.rec_grp[s] >= f.ngroups || f.rec_ord[s] == kOrdinalUnknown) continue;
        const int64_t t_rel = (int64_t)(f.base_mono + f.rec_off[s]) - (int64_t)f.trip_mono;
        trips.push_back({f.groups[f.rec_grp[s]].code, t_rel});
    }
    std::sort(trips.begin(), trips.end(),
              [](const std::pair<uint8_t, int64_t>& a, const std::pair<uint8_t, int64_t>& b) {
                  return a.second < b.second;
              });
    CHECK(trips.size() == 3);
    if (trips.size() == 3) {
        CHECK(trips[0].first == 6 && trips[0].second == 0);
        CHECK(trips[1].first == 6 && trips[1].second >= 14000 && trips[1].second <= 16000);
        CHECK(trips[2].first == 9 && trips[2].second >= 19000 && trips[2].second <= 21000);
    }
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
    cfg.quiet_s = 3600;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(110 * 1000, {{100 * 1000, 2}});
    CHECK(rig.st->open_active());
    const uint32_t first = rig.st->open_file_id();
    // Without settling the next trip is only a marker in the open file.
    rig.run(130 * 1000, {{120 * 1000, 6}});
    CHECK(rig.st->open_active() && rig.st->open_file_id() == first);
    CHECK(rig.files().size() == 1);
    CHECK(rig.st->code_trips(2) == 1);

    const uint32_t gen = rig.st->request_settle();
    CHECK(!rig.st->settle_acked(gen));
    CHECK(settle_until_acked(rig, gen));
    CHECK(!rig.st->code_episode_active(2) && !rig.st->code_valve_over(2));
    CHECK(!rig.st->open_active());
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.size() == 1) {
        CHECK(files[0].id == first && !files[0].open && files[0].complete && !files[0].damaged);
        CHECK(download(*rig.st, first).mismatches == 0);
    }
    // After settling, code 2's next trip starts a new episode in its own file.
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
    CHECK(!rig.st->code_episode_active(2) && !rig.st->code_valve_over(2));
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
        CHECK(!rig.st->code_episode_active((uint8_t)code));
        // Cut at the settle, not after the full post window.
        CHECK(rig.now - asked < (uint64_t)cfg.post_s * 1000);
    }
    std::printf("  settle behind a reclaim-held trip: %d cases\n", held);
    CHECK(held > 0);
    CHECK(flash.violations == 0);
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
    CHECK(c.dropped + c.unstored_no_space > 0);   // runs out of space: not stored, never hangs
    // At most kMaxReclaimEvictions per allocation the writer waited on, and
    // the trip queue kept draining (no stuck writer).
    CHECK(evicted <= 4 * (trips + 1));
    CHECK(rig.st->busy() == false || rig.st->counters().op_errors > 0);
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
    NorFlash flash(tiny ? 12 : 64);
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
            for (int i = 0; i < 10; ++i) trips.push_back({(110 + 25 * i) * 1000ull, (uint16_t)(i < 6 ? 10 : 12)});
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
        if (!got) {
            const Counters c = rig.st->counters();
            std::printf("  cut %ld: base %u free %u files %zu unstored %u dropped %u evictions %u\n", cut,
                        (unsigned)base_sectors(cfg), (unsigned)rig.st->free_sectors(), rig.files().size(),
                        (unsigned)c.unstored_no_space, (unsigned)c.dropped, (unsigned)c.early_evictions);
            for (const auto& f : rig.files()) {
                std::printf("    id %u code %u role %s hard %d sec %u complete %d verified %d groups %u\n",
                            (unsigned)f.id, f.code_idx, role_name(f.role), f.hard, f.sectors, f.complete,
                            f.verified, f.ngroups);
            }
        }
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
    std::printf("  power cut sweep (%s region): %ld cut points, %d bad\n", tiny ? "12-sector" : "64-sector",
                total + 1, bad);
}

// ---------------------------------------------------------------------------
// #449: episodes, onset + latest, ledgers, fair eviction, the valve
// ---------------------------------------------------------------------------
using Trips = std::vector<std::pair<uint64_t, uint16_t>>;

Trips every(uint64_t start_s, uint32_t n, uint32_t gap_s, uint16_t code) {
    Trips t;
    for (uint32_t i = 0; i < n; ++i) t.push_back({(start_s + (uint64_t)i * gap_s) * 1000, code});
    return t;
}

Trips merge(Trips a, const Trips& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Trip ordinals of `code` recorded in the listed files (all episodes, or ep).
std::vector<uint16_t> captured(const std::vector<FileSummary>& v, uint8_t code, uint32_t ep = 0) {
    std::vector<uint16_t> out;
    for (const auto& f : v) {
        for (uint32_t s = 0; s < kMaxTripRecords; ++s) {
            if (f.rec_grp[s] == 0xFF || f.rec_ord[s] == kOrdinalUnknown || f.rec_grp[s] >= f.ngroups) continue;
            const GroupSummary& g = f.groups[f.rec_grp[s]];
            if (g.code == code && (!ep || g.ep_id == ep)) out.push_back(f.rec_ord[s]);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

const GroupSummary* group_of(const FileSummary& f, uint8_t code) {
    for (uint8_t k = 0; k < f.ngroups; ++k) {
        if (f.groups[k].code == code) return &f.groups[k];
    }
    return nullptr;
}

int count_role(const std::vector<FileSummary>& v, uint8_t code, uint8_t role) {
    int n = 0;
    for (const auto& f : v) {
        for (uint8_t k = 0; k < f.ngroups; ++k) n += f.groups[k].code == code && f.groups[k].role == role;
    }
    return n;
}

const FileSummary* find(const std::vector<FileSummary>& v, uint32_t id) {
    for (const auto& f : v) {
        if (f.id == id) return &f;
    }
    return nullptr;
}

// find(rig.files(), id): the list is a temporary, so keep it alive until the
// next such call instead of returning a pointer into a destroyed vector.
const FileSummary* find(std::vector<FileSummary>&& v, uint32_t id) {
    static thread_local std::vector<FileSummary> kept;
    kept = std::move(v);
    return find(static_cast<const std::vector<FileSummary>&>(kept), id);
}

// The file whose `code` group holds ordinal `ord`.
const FileSummary* file_with_ord(const std::vector<FileSummary>& v, uint8_t code, uint16_t ord) {
    for (const auto& f : v) {
        for (uint32_t s = 0; s < kMaxTripRecords; ++s) {
            if (f.rec_grp[s] < f.ngroups && f.groups[f.rec_grp[s]].code == code && f.rec_ord[s] == ord) return &f;
        }
    }
    return nullptr;
}

// file_with_ord(rig.files(), ...): keep the temporary alive, as find() does.
const FileSummary* file_with_ord(std::vector<FileSummary>&& v, uint8_t code, uint16_t ord) {
    static thread_local std::vector<FileSummary> kept;
    kept = std::move(v);
    return file_with_ord(static_cast<const std::vector<FileSummary>&>(kept), code, ord);
}

size_t count_deletes(const TestEnv& env, uint8_t why) {
    size_t n = 0;
    for (const auto& d : env.deletes) n += d.second == why;
    return n;
}

// Every listed file downloads whole and decodes against the generator.
void check_downloads(Rig& rig) {
    for (const auto& f : rig.files()) {
        if (f.open) continue;
        Download d = download(*rig.st, f.id);
        CHECK(d.last == Store::Step::End);
        CHECK(d.mismatches == 0 || rig.noisy);
        CHECK(d.frames == f.frames);
    }
}

void drain(Rig& rig, uint64_t extra_s = 60) {
    rig.run(rig.now + extra_s * 1000);
    for (int i = 0; i < 2000 && rig.st->busy(); ++i) rig.st->service(rig.now);
}

// Rewrites a 3.17.1 file as 3.17.0 wrote it: descriptor fmt erased, no tags
// or ledgers, trip ordinals unknown (a rollback that wrote newer files).
void make_legacy(NorFlash& fl, uint16_t head) {
    uint8_t* h = fl.mem.data() + (size_t)head * kSectorSize;
    Descriptor d;
    std::memcpy(&d, h + kHeadDescOff, sizeof d);
    d.fmt = kFmtLegacy;
    std::memset(d.fw, 0, sizeof d.fw);
    std::snprintf(d.fw, sizeof d.fw, "3.17.0");
    seal_descriptor(&d);
    std::memcpy(h + kHeadDescOff, &d, sizeof d);
    std::vector<TripRecord> keep;
    for (uint32_t s = 0; s < kMaxTripRecords; ++s) {
        TripRecord r;
        std::memcpy(&r, h + kHeadTripOff + s * kTripRecordSize, sizeof r);
        if (record_erased(&r, sizeof r) || !trip_valid(r)) continue;
        r.ordinal = kOrdinalUnknown;
        seal_trip(&r);
        keep.push_back(r);
    }
    std::memset(h + kHeadTripOff, 0xFF, kMaxTripRecords * kTripRecordSize);
    for (size_t i = 0; i < keep.size(); ++i) std::memcpy(h + kHeadTripOff + i * kTripRecordSize, &keep[i], 16);
}

// Spec example (HP2, 2026-12-22, stretched to 20 trips): trips 1-3 and the
// latest survive, the ledger counts all 20, and a reboot continues the count.
void test_p06_flood_keeps_onset_and_latest() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 3600;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run((40 + 60 * 20) * 1000, every(40, 20, 60, 6));
        drain(rig);
        auto files = rig.files();
        const std::vector<uint16_t> want = {1, 2, 3, 20};
        CHECK(captured(files, 6) == want);
        CHECK(files.size() == 4);
        CHECK(count_role(files, 6, kRoleOnset) == 3);
        CHECK(count_role(files, 6, kRoleLatest) == 1);
        const FileSummary* l = file_with_ord(files, 6, 20);
        CHECK(l && l->role == kRoleLatest && l->verified && l->complete);
        const GroupSummary* g = l ? group_of(*l, 6) : nullptr;
        CHECK(g && (g->flags & kGrpLedger) && g->led_trips == 20 && g->led_dropped == 0);
        uint32_t ep = g ? g->ep_id : 0;
        for (const auto& f : files) CHECK(group_of(f, 6) && group_of(f, 6)->ep_id == ep);
        CHECK(count_deletes(env, kDelStale) == 16);
        CHECK(count_deletes(env, kDelEvicted) == 0);
        CHECK(rig.st->code_trips(6) == 20);
        check_downloads(rig);
        CHECK(flash.violations == 0);
    }
    {
        Rig rig(&flash, &env, cfg, 2, true, 50);
        CHECK(rig.st->code_trips(6) == 20);   // synced: the episode continues
        rig.run(rig.now + 60 * 1000, {{rig.now + 25 * 1000, 6}});
        drain(rig);
        auto files = rig.files();
        const std::vector<uint16_t> want = {1, 2, 3, 21};
        CHECK(captured(files, 6) == want);
        CHECK(count_deletes(env, kDelStale) == 17);
        const FileSummary* l = file_with_ord(files, 6, 21);
        CHECK(l && l->role == kRoleLatest);
    }
}

// Trips 1-3 inside one post window: one onset file, then a latest.
void test_onset_trips_in_one_file() {
    NorFlash flash(128);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    Rig rig(&flash, &env, cfg, 1);
    rig.run(300 * 1000, {{40 * 1000, 6}, {45 * 1000, 6}, {50 * 1000, 6}, {200 * 1000, 6}});
    drain(rig);
    auto files = rig.files();
    CHECK(files.size() == 2);
    if (files.size() != 2) return;
    const GroupSummary* a = group_of(files[0], 6);
    const GroupSummary* b = group_of(files[1], 6);
    CHECK(a && a->role == kRoleOnset && a->ord_min == 1 && a->ord_max == 3);
    CHECK(b && b->role == kRoleLatest && b->ord_min == 4 && b->ord_max == 4);
    rig.run(rig.now + 100 * 1000, {{rig.now + 30 * 1000, 6}});
    drain(rig);
    files = rig.files();
    const std::vector<uint16_t> want = {1, 2, 3, 5};
    CHECK(captured(files, 6) == want);
    CHECK(count_deletes(env, kDelStale) == 1);
}

// Two episodes of one code in one file (quiet_s shorter than the post window).
void test_two_episodes_in_one_file() {
    NorFlash flash(128);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 5;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(200 * 1000, {{40 * 1000, 6}, {50 * 1000, 6}});
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.size() != 1) return;
        const FileSummary& f = files[0];
        CHECK(f.ngroups == 2);
        if (f.ngroups != 2) return;
        CHECK(f.groups[0].code == 6 && f.groups[1].code == 6);
        CHECK(f.groups[0].ep_id != f.groups[1].ep_id);
        CHECK(f.groups[0].ord_min == 1 && f.groups[1].ord_min == 1);
        CHECK((f.groups[0].flags & kGrpLedger) && (f.groups[1].flags & kGrpLedger));
        CHECK(f.groups[0].role == kRoleOnset && f.groups[1].role == kRoleOnset);
    }
    Rig rig(&flash, &env, cfg, 2, true, 50);
    auto files = rig.files();
    CHECK(files.size() == 1 && files[0].ngroups == 2);
    rig.run(rig.now + 60 * 1000, {{rig.now + 25 * 1000, 6}});
    drain(rig);
    files = rig.files();
    CHECK(files.size() == 2);
    if (files.size() == 2) {
        const GroupSummary* g = group_of(files[1], 6);
        CHECK(g && g->ord_min == 1 && g->role == kRoleOnset);
    }
}

// A trip that would be a 9th (code, episode) group in the open file gets its
// own capture (the open file closes trip-records-full); nothing is dropped.
void test_ninth_group_rare_code_gets_own_file() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.post_s = 100;
    Rig rig(&flash, &env, cfg, 1);
    Trips t = {{40 * 1000, 6}};
    for (uint16_t c = 7; c <= 14; ++c) t.push_back({(40 + 5 * (c - 6)) * 1000ull, c});
    rig.run(400 * 1000, t);
    drain(rig);
    auto files = rig.files();
    CHECK(files.size() == 2);
    if (files.size() != 2) return;
    CHECK(files[0].ngroups == 8);
    CHECK(files[0].close_reason == kCloseTripRecordsFull);
    CHECK(files[1].code_idx == 14 && files[1].complete && files[1].verified);
    const GroupSummary* g = group_of(files[1], 14);
    CHECK(g && g->ord_min == 1 && g->role == kRoleOnset);
    CHECK(group_of(files[0], 14) == nullptr);
    CHECK(rig.st->counters().unstored_no_space == 0 && rig.st->counters().dropped == 0);
    check_downloads(rig);
}

// Bit rot in a ledger or an episode tag: the file still lists and downloads;
// the group loses its ledger / becomes untagged and counts are rebuilt from
// what is left.
void test_torn_tag_and_missing_ledger() {
    NorFlash flash(128);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 3600;
    uint32_t a = 0, b = 0;
    uint16_t ha = 0, hb = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(200 * 1000, {{40 * 1000, 6}, {120 * 1000, 7}});
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 2);
        if (files.size() != 2) return;
        a = files[0].id;
        b = files[1].id;
        ha = rig.st->file_by_id(a)->head;
        hb = rig.st->file_by_id(b)->head;
        CHECK(files[0].nrecords == 3 && files[1].nrecords == 3);
    }
    // Slots: 0 tag, 1 trigger, 2 ledger.
    flash.mem[(size_t)ha * kSectorSize + kHeadTripOff + 2 * kTripRecordSize + 4] ^= 0x01;   // a: ledger
    flash.mem[(size_t)hb * kSectorSize + kHeadTripOff + 0 * kTripRecordSize + 4] ^= 0x01;   // b: tag
    Rig rig(&flash, &env, cfg, 2, true, 50);
    auto files = rig.files();
    CHECK(files.size() == 2);
    if (files.size() != 2) return;
    const GroupSummary* ga = group_of(files[0], 6);
    const GroupSummary* gb = group_of(files[1], 7);
    CHECK(ga && !(ga->flags & kGrpLedger) && ga->ord_min == 1 && ga->role == kRoleOnset);
    CHECK(gb && (gb->flags & kGrpUntagged));
    CHECK(rig.st->counters().orphan_ledgers >= 1);
    CHECK(files[0].complete && files[1].complete);
    check_downloads(rig);
    // Code 6 continues from its trigger ordinal; code 7 has no tagged episode.
    CHECK(rig.st->code_trips(6) == 1);
    rig.run(rig.now + 100 * 1000, {{rig.now + 25 * 1000, 6}, {rig.now + 70 * 1000, 7}});
    drain(rig);
    files = rig.files();
    const std::vector<uint16_t> w6 = {1, 2};
    CHECK(captured(files, 6) == w6);
    const FileSummary* n7 = files.empty() ? nullptr : &files.back();
    CHECK(n7 && n7->code_idx == 7 && group_of(*n7, 7) && group_of(*n7, 7)->ord_min == 1);
    CHECK(find(files, b) != nullptr);   // the untagged file is never stale-swept
}

// Unsynced clock: a reboot cannot place the next trip in the old episode,
// so it starts a new one (ordinal 1); synced is in the P06 flood test.
void test_reboot_rebuild_unsynced_starts_new_episode() {
    NorFlash flash(128);
    TestEnv env;   // unix 0 throughout
    Config cfg = small_cfg();
    cfg.quiet_s = 3600;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(400 * 1000, every(40, 4, 60, 6));
        drain(rig);
        auto files = rig.files();
        CHECK(count_role(files, 6, kRoleOnset) == 3 && count_role(files, 6, kRoleLatest) == 1);
    }
    Rig rig(&flash, &env, cfg, 2, true, 50);
    CHECK(!rig.st->code_episode_active(6));
    auto before = rig.files();
    CHECK(count_role(before, 6, kRoleOnset) == 3 && count_role(before, 6, kRoleLatest) == 1);
    rig.run(rig.now + 100 * 1000, {{rig.now + 25 * 1000, 6}});
    drain(rig);
    auto files = rig.files();
    CHECK(files.size() == 5);
    const GroupSummary* g = files.empty() ? nullptr : group_of(files.back(), 6);
    CHECK(g && g->ord_min == 1 && g->role == kRoleOnset && files.back().hard);
    // The old episode keeps its latest (its own episode's roles are unchanged).
    CHECK(count_role(files, 6, kRoleLatest) == 1);
}

// The safety valve: past valve_trips_per_h in a window, a code opens at most
// one capture per valve_gap_s; other codes and markers are unaffected.
void test_valve_threshold_cooldown_and_markers() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 5000;
    cfg.valve_trips_per_h = 3;
    cfg.valve_window_s = 200;
    cfg.valve_gap_s = 100;
    Rig rig(&flash, &env, cfg, 1);
    // Window 40..240: 40, 70, 100 open; 130 is the 4th (over) and 160 too are
    // suppressed (last open 100). Code 7 opens at 165 meanwhile, code 6's
    // 175 is a marker in it; 220 opens (120 s after the last open).
    Trips t = {{40000, 6}, {70000, 6}, {100000, 6}, {130000, 6}, {160000, 6}, {165000, 7}, {175000, 6}, {220000, 6}};
    rig.run(260 * 1000, t);
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[6].suppressed == 2);
    CHECK(cs[7].suppressed == 0);
    CHECK(rig.st->code_valve_over(6));
    CHECK(!rig.st->code_valve_over(7));
    CHECK(env.suppressed_calls == 1);   // once per window
    auto files = rig.files();
    const FileSummary* f7 = nullptr;
    for (const auto& f : files) {
        if (f.code_idx == 7) f7 = &f;
    }
    CHECK(f7 && group_of(*f7, 6) && group_of(*f7, 6)->ord_min == 6);   // the marker
    const std::vector<uint16_t> want = {1, 2, 3, 6, 7};
    CHECK(captured(files, 6) == want);
    // 280: a new window (the last one had 7 trips: still over) and 280 - 220
    // < 100: suppressed, logged again for the new window.
    rig.run(400 * 1000, {{280000, 6}});
    rig.st->code_stats(cs);
    CHECK(cs[6].suppressed == 3);
    CHECK(env.suppressed_calls == 2);
    CHECK(rig.st->code_valve_over(6));
    // 700: the window from 280 had 1 trip: the valve clears, the trip opens.
    rig.run(800 * 1000, {{700000, 6}});
    drain(rig);
    CHECK(!rig.st->code_valve_over(6));
    rig.st->code_stats(cs);
    CHECK(cs[6].suppressed == 3);
    files = rig.files();
    const std::vector<uint16_t> want2 = {1, 2, 3, 6, 9};   // 6: the marker in code 7's file
    CHECK(captured(files, 6) == want2);
    const FileSummary* l = file_with_ord(files, 6, 9);
    const GroupSummary* g = l ? group_of(*l, 6) : nullptr;
    CHECK(g && g->led_trips == 9 && g->led_dropped == 3);
    CHECK(rig.st->counters().suppressed == 3);
    CHECK(rig.st->counters().unstored_no_space == 0);
    CHECK(rig.st->counters().trip_queue_drops == 0);
}

// Queue admission (review item 4): 28 P06 pending, every other bucket still
// gets a slot (63 pending), further repeats are refused and carried.
void test_queue_admission_saturation() {
    NorFlash flash(1024);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 3600;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(30 * 1000);
    const uint64_t t0 = rig.now;
    for (int i = 0; i < 40; ++i) rig.st->trip(6, t0, env.unix_s);
    CHECK(rig.st->trips_queued() == 28);
    CHECK(rig.st->code_pending(6) == 28);
    for (uint16_t site = 0; site < 32; ++site) {
        if (site != 6) rig.st->trip(site, t0, env.unix_s);
    }
    rig.st->trip(0xFFF0, t0, env.unix_s);              // Unknown
    rig.st->trip(kSiteLockoutSet, t0, env.unix_s);
    rig.st->trip(kSiteLockoutCleared, t0, env.unix_s);
    rig.st->trip(kSiteFreezeProtection, t0, env.unix_s);
    CHECK(rig.st->trips_queued() == 63);
    CHECK(rig.st->code_pending(9) == 1);   // E49
    rig.st->trip(9, t0 + 1000, env.unix_s);   // a repeat of any code is refused
    rig.st->trip(6, t0 + 2000, env.unix_s);
    CHECK(rig.st->trips_queued() == 63);
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[6].queue_drops == 13);
    CHECK(cs[9].queue_drops == 1);
    CHECK(rig.st->counters().trip_queue_drops == 14);
    drain(rig, 120);
    CHECK(rig.st->trips_queued() == 0);
    CHECK(rig.st->code_trips(6) == 28);
    CHECK(rig.st->code_trips(9) == 1);
    // The next admitted entries carry the summaries.
    rig.run(rig.now + 60 * 1000, {{rig.now + 10 * 1000, 6}, {rig.now + 11 * 1000, 9}});
    drain(rig, 120);
    CHECK(rig.st->code_trips(6) == 28 + 13 + 1);
    CHECK(rig.st->code_dropped(6) >= 13);
    CHECK(rig.st->code_trips(9) == 3);
    CHECK(rig.st->code_dropped(9) >= 1);
    // E49's trip is in a verified file (a marker: P06 opened first).
    bool e49 = false;
    for (const auto& f : rig.files()) {
        if (group_of(f, 9) && f.verified) {
            e49 = true;
            Download d = download(*rig.st, f.id);
            CHECK(d.last == Store::Step::End && d.mismatches == 0);
        }
    }
    CHECK(e49);
}

// Fills the queue with code 6 so further code 6 trips are refused.
void fill_queue(Rig& rig, uint64_t t) {
    while (rig.st->trips_queued() < kTripQueueShared) rig.st->trip(6, t, rig.env->unix_s);
}

// A drop run whose first and last refused trips are quiet_s or more apart is
// unattributed as a whole; a short run joins the episode.
void test_drop_run_long_short_gaps() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 100;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(30 * 1000);
    fill_queue(rig, rig.now);
    // Refused every 10 s over 150 s (> quiet_s), no gap of quiet_s inside.
    for (int i = 0; i <= 15; ++i) rig.st->trip(6, rig.now + i * 10000ull, env.unix_s);
    drain(rig, 200);
    rig.run(rig.now + 60 * 1000, {{rig.now + 5 * 1000, 6}});   // carries the run
    drain(rig);
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[6].queue_drops == 16);
    CHECK(cs[6].unattributed_drops == 16);
    CHECK(rig.st->counters().unattributed_drops == 16);
    // Short run: 5 refused over 40 s join the episode as dropped trips.
    const uint32_t before = rig.st->code_trips(6);
    fill_queue(rig, rig.now);
    for (int i = 0; i < 5; ++i) rig.st->trip(6, rig.now + i * 10000ull, env.unix_s);
    drain(rig, 20);
    rig.run(rig.now + 30 * 1000, {{rig.now + 5 * 1000, 6}});
    drain(rig);
    rig.st->code_stats(cs);
    CHECK(cs[6].unattributed_drops == 16);
    CHECK(rig.st->code_trips(6) >= before + 5 + 1);
    CHECK(rig.st->code_dropped(6) >= 5);
}

// The whole drop run feeds the valve once, as n trips in one window.
void test_drop_run_feeds_valve_once() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 3600;
    cfg.valve_trips_per_h = 60;
    cfg.valve_window_s = 3600;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(30 * 1000);
    fill_queue(rig, rig.now);   // 28 trips
    for (int i = 0; i < 61; ++i) rig.st->trip(6, rig.now + i * 1000ull, env.unix_s);
    drain(rig, 80);
    CHECK(!rig.st->code_valve_over(6));   // 28 counted so far
    rig.run(rig.now + 20 * 1000, {{rig.now + 5 * 1000, 6}});
    CHECK(rig.st->code_valve_over(6));    // 28 + 61 + 1 > 60
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[6].queue_drops == 61 && cs[6].unattributed_drops == 0);
}

// Distinct codes until a new capture cannot get space without breaking
// protection. Returns the codes used.
std::vector<uint16_t> fill_with_codes(Rig& rig, uint16_t first, uint16_t last, uint32_t spacing_s) {
    std::vector<uint16_t> used;
    for (uint16_t c = first; c <= last; ++c) {
        const uint32_t ns = rig.st->counters().unstored_no_space;
        rig.run(rig.now + spacing_s * 1000, {{rig.now + 10 * 1000, c}});
        drain(rig, 5);
        if (rig.st->counters().unstored_no_space != ns) break;
        used.push_back(c);
    }
    return used;
}

// Review ruling (i): a region full of protected files from many codes. A
// new code's trip is counted in RAM only (unstored list + counter); a code
// with a latest gets a durable ledger append. Protection is never broken.
void test_protected_set_full_many_codes_ledger_only() {
    NorFlash flash(14);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    uint32_t latest6 = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(250 * 1000, every(40, 4, 50, 6));   // code 6: onset x3 + latest
        drain(rig);
        const FileSummary* l = file_with_ord(rig.files(), 6, 4);
        CHECK(l && l->role == kRoleLatest);
        if (!l) return;
        latest6 = l->id;
        auto used = fill_with_codes(rig, 10, 31, 40);
        std::printf("  base %u sectors, %zu codes filled the 14-sector region\n", (unsigned)base_sectors(cfg),
                    used.size());
        CHECK(used.size() >= 2);
        const uint32_t ns = rig.st->counters().unstored_no_space;
        CHECK(ns == 1);
        // Every file left is protected; code 6 kept its onset 1 and latest.
        size_t deletes_before = env.deletes.size();
        auto files = rig.files();
        for (const auto& f : files) CHECK(f.hard);
        CHECK(find(files, latest6) != nullptr);
        CHECK(file_with_ord(files, 6, 1) != nullptr);
        Unstored u[kCodeBuckets];
        size_t nu = rig.st->unstored(u, kCodeBuckets);
        CHECK(nu == 1);
        if (nu == 1) CHECK(u[0].code == used.back() + 1 && u[0].trips == 1 && u[0].unstored_no_space == 1);
        // Code 6 trips again: no room, its latest gets a ledger append.
        rig.run(rig.now + 80 * 1000, {{rig.now + 10 * 1000, 6}});
        drain(rig, 5);
        CHECK(rig.st->counters().unstored_no_space == ns + 1);
        CHECK(env.deletes.size() == deletes_before);
        files = rig.files();
        const FileSummary* lf = find(files, latest6);
        CHECK(lf && lf->role == kRoleLatest);
        const GroupSummary* g = lf ? group_of(*lf, 6) : nullptr;
        CHECK(g && g->led_trips == 5 && g->led_dropped == 1);
        CHECK(rig.st->counters().ledger_appends >= 1);
        nu = rig.st->unstored(u, kCodeBuckets);
        CHECK(nu == 1);   // code 6 has a file: not in the RAM-only list
        CHECK(flash.violations == 0);
    }
    Rig rig(&flash, &env, cfg, 2, true, 50);
    Unstored u[kCodeBuckets];
    CHECK(rig.st->unstored(u, kCodeBuckets) == 0);   // RAM only: gone at a reboot
    CHECK(rig.st->code_trips(6) == 5);              // the appended ledger survives
    const FileSummary* lf = find(rig.files(), latest6);
    const GroupSummary* g = lf ? group_of(*lf, 6) : nullptr;
    CHECK(g && g->led_trips == 5 && g->led_dropped == 1);
}

// Ruling (i): an extension that cannot get a sector without breaking
// protection closes the file complete at its current length.
void test_extension_at_protected_boundary_truncates() {
    NorFlash flash(24);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    cfg.extend_cap_s = 1800;
    Rig rig(&flash, &env, cfg, 1);
    const uint32_t base = base_sectors(cfg);
    // Distinct codes while there is still room for more than one base window.
    for (uint16_t c = 10; c < 31 && rig.st->free_sectors() >= 2 * base; ++c) {
        rig.run(rig.now + 40 * 1000, {{rig.now + 10 * 1000, c}});
        drain(rig, 5);
    }
    const size_t files_before = rig.files().size();
    const size_t deletes_before = env.deletes.size();
    std::printf("  truncation: %zu protected files, %u free, base %u\n", files_before,
                (unsigned)rig.st->free_sectors(), base);
    CHECK(rig.st->free_sectors() >= base);
    // Code 6 floods with noisy frames: every trip extends until the region is out.
    rig.noisy = 7;
    rig.run(rig.now + 600 * 1000, every(rig.now / 1000 + 10, 100, 5, 6));
    rig.noisy = 0;
    drain(rig);
    const Counters c = rig.st->counters();
    CHECK(c.truncated_no_space == 1);
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[6].truncated_no_space == 1);
    CHECK(env.deletes.size() == deletes_before);   // nothing protected was deleted
    const FileSummary* t = nullptr;
    for (const auto& f : rig.files()) {
        if (f.code_idx == 6 && !t) t = &f;
    }
    auto files = rig.files();
    t = nullptr;
    for (const auto& f : files) {
        if (f.code_idx == 6) {
            t = &f;
            break;
        }
    }
    CHECK(t && t->close_reason == kCloseTruncatedNoSpace && t->complete && t->verified);
    if (t) {
        Download d = download(*rig.st, t->id);
        CHECK(d.last == Store::Step::End && d.frames == t->frames);
    }
    CHECK(files.size() == files_before + 1);
}

// Pressure from distinct codes, one trip each (each file its code's newest,
// so hard): only `victim` codes can pay. Calls on_round after each trip;
// stops when it returns true or the codes run out.
void pressure_with_codes(Rig& rig, uint16_t first, const std::function<bool()>& done) {
    for (uint16_t c = first; c < 32 && !done(); ++c) {
        rig.run(rig.now + 40 * 1000, {{rig.now + 10 * 1000, c}});
        drain(rig, 5);
    }
}

// Pressure order inside one code: onset 2/3, then other, then the latest,
// then the episode's first file; the newest episode stays.
void test_pressure_order() {
    NorFlash flash(20);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 300;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(260 * 1000, every(40, 4, 50, 6));   // E1: 1, 2, 3 onset, 4 latest
    drain(rig);
    auto files = rig.files();
    std::map<uint32_t, uint16_t> ord;
    for (uint16_t o = 1; o <= 4; ++o) {
        const FileSummary* f = file_with_ord(files, 6, o);
        CHECK(f);
        if (f) ord[f->id] = o;
    }
    rig.run(rig.now + 400 * 1000, {{rig.now + 350 * 1000, 6}});   // E2
    drain(rig);
    files = rig.files();
    const uint32_t e2 = files.back().id;
    std::vector<uint16_t> order;
    pressure_with_codes(rig, 10, [&] {
        order.clear();
        for (const auto& d : env.deletes) {
            auto it = ord.find(d.first);
            if (it != ord.end()) {
                CHECK(d.second == kDelEvicted);
                order.push_back(it->second);
            }
        }
        return order.size() >= 4;
    });
    const std::vector<uint16_t> want = {2, 3, 4, 1};
    CHECK(order == want);
    if (order != want) {
        std::printf("  order:");
        for (auto o : order) std::printf(" %u", o);
        std::printf("\n");
    }
    // Code 6's newest episode is all that is left of it, and it stays.
    pressure_with_codes(rig, 25, [] { return false; });
    files = rig.files();
    CHECK(find(files, e2) != nullptr);
    for (const auto& f : files) CHECK(f.hard);
    CHECK(rig.st->counters().unstored_no_space > 0);
}
// A P06+E49 file is E49's only capture: P06 pressure cannot take it (veto),
// even though P06 is the top user.
void test_shared_file_veto_holds() {
    NorFlash flash(24);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 30;   // every P06 trip is its own episode
    Rig rig(&flash, &env, cfg, 1);
    rig.run(100 * 1000, {{40 * 1000, 6}, {45 * 1000, 9}});
    drain(rig);
    auto files = rig.files();
    CHECK(files.size() == 1);
    if (files.empty()) return;
    const uint32_t shared = files[0].id;
    CHECK(files[0].ngroups == 2);
    rig.run(rig.now + 3000 * 1000, every(rig.now / 1000 + 50, 60, 50, 6));
    drain(rig);
    CHECK(rig.st->counters().early_evictions > 0);
    files = rig.files();
    CHECK(find(files, shared) != nullptr);
    for (const auto& d : env.deletes) CHECK(d.first != shared);
    CHECK(rig.st->counters().unstored_no_space == 0);
}

// Fairness: E49 trips during a P06 flood with a queue backlog, at the byte
// limit and at the 256-file limit. E49 is admitted and captured; P06 pays.
void fairness_run(bool file_limit) {
    NorFlash flash(file_limit ? 1024 : 32);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = file_limit ? 2 : 8;
    cfg.post_s = file_limit ? 2 : 8;
    cfg.quiet_s = file_limit ? 5 : 20;   // every P06 trip its own episode
    cfg.valve_trips_per_h = 100000;   // the valve is tested separately
    Rig rig(&flash, &env, cfg, 1);
    const uint32_t n = file_limit ? 300 : 80;
    const uint32_t gap = file_limit ? 8 : 25;
    rig.run(rig.now + (n * gap + 100) * 1000, every(20, n, gap, 6));
    const size_t files_full = rig.files().size();
    if (file_limit) CHECK(files_full >= kMaxFiles - 2);
    // Backlog: 28 P06 queued, then E49, all at the same instant.
    fill_queue(rig, rig.now + 1000);
    rig.st->trip(9, rig.now + 1000, env.unix_s);
    CHECK(rig.st->code_pending(9) == 1);
    drain(rig, 120);
    auto files = rig.files();
    const FileSummary* e = nullptr;
    for (const auto& f : files) {
        if (group_of(f, 9)) e = &f;
    }
    CHECK(e && e->complete && e->verified);
    if (e) {
        Download d = download(*rig.st, e->id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0);
    }
    for (const auto& d : env.deletes) {
        if (d.second == kDelEvicted) CHECK(d.first < (e ? e->id : 0));
    }
    CodeStats cs[kCodeBuckets];
    rig.st->code_stats(cs);
    CHECK(cs[9].unstored_no_space == 0 && cs[9].queue_drops == 0);
    CHECK(files.size() <= kMaxFiles);
    std::printf("  fairness (%s): %zu files, %u evictions\n", file_limit ? "256-file limit" : "byte limit",
                files.size(), (unsigned)rig.st->counters().early_evictions);
    CHECK(rig.st->counters().early_evictions > 0);
}

// Expiry deletes onset and latest files alike, except a code's newest
// verified file while its replacement is open or unverified.
void test_expiry_with_hard_exception() {
    NorFlash flash(128);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.post_s = 100;
    cfg.quiet_s = 3600;
    cfg.expiry_s = 400;
    Rig rig(&flash, &env, cfg, 1);
    // Ords 1-4 at 40, 190, 340, 490: they expire at about 440, 590, 740, 890.
    rig.run(700 * 1000, every(40, 4, 150, 6));
    auto files = rig.files();
    const FileSummary* l = file_with_ord(files, 6, 4);
    CHECK(l && l->role == kRoleLatest);
    if (!l) return;
    const uint32_t latest = l->id;
    CHECK(count_deletes(env, kDelExpired) >= 1);   // onset 1 went regardless of its role
    // Trip 5 at 880 keeps a file open until ~980; the latest's expiry (890)
    // must wait until the replacement is verified.
    const uint64_t t5 = 880 * 1000;
    uint32_t newid = 0;
    bool gone = false, premature = false;
    while (rig.now < 1100 * 1000) {
        rig.run(rig.now + 1000, {{t5, 6}});
        if (!newid && rig.st->open_file_id()) newid = rig.st->open_file_id();
        if (!gone && !rig.st->file_by_id(latest)) {
            gone = true;
            const FileInfo* n = newid ? rig.st->file_by_id(newid) : nullptr;
            premature = !(n && n->verified && n->complete && !n->open);
            if (premature) std::printf("  latest deleted at %llu s before its replacement verified\n",
                                       (unsigned long long)(rig.now / 1000));
        }
    }
    CHECK(gone);
    CHECK(!premature);
    CHECK(count_deletes(env, kDelExpired) >= 3);
    files = rig.files();
    CHECK(newid && find(files, newid) && file_with_ord(files, 6, 5));
    CHECK(file_with_ord(files, 6, 1) == nullptr);
}
// Pseudo-codes from the register image during a P06 flood: their onset
// captures survive the flood.
void test_pseudo_codes_survive_p06_flood() {
    NorFlash flash(32);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    Rig rig(&flash, &env, cfg, 1);
    StateTriggers tr;
    const Trips p06 = every(30, 40, 30, 6);
    uint16_t lock = 0;
    std::set<uint16_t> fired;
    while (rig.now < 1400 * 1000) {
        const uint64_t s = rig.now / 1000 + 1;
        if (s == 300) lock = 1;     // lockout set
        if (s == 900) lock = 0;     // cleared (by freeze protection on HP2)
        uint16_t sites[StateTriggers::kMaxSites];
        const size_t n = tr.observe((uint32_t)(s * 1000), true, lock, sites);
        Trips now;
        for (size_t i = 0; i < n; ++i) {
            now.push_back({s * 1000, sites[i]});
            fired.insert(sites[i]);
        }
        // Freeze protection is no longer a trigger (#454); a 3.17.x unit
        // wrote these trips, and the store still records and lists them.
        if (s == 900) {
            now.push_back({s * 1000, kSiteFreezeProtection});
            fired.insert(kSiteFreezeProtection);
        }
        for (const auto& t : p06) {
            if (t.first == s * 1000) now.push_back(t);
        }
        rig.run(s * 1000, now);
    }
    drain(rig);
    CHECK(fired.size() == 3);
    auto files = rig.files();
    for (uint8_t c : {kCodeLockoutSet, kCodeLockoutCleared, kCodeFreezeProtection}) {
        bool have = false;
        for (const auto& f : files) {
            const GroupSummary* g = group_of(f, c);
            have = have || (g && g->ord_min == 1);
        }
        CHECK(have);
    }
    // P06's own files: onset 1-3 and the latest. P06 trips that landed in a
    // pseudo-code's file stay there as markers (that file is protected).
    std::vector<FileSummary> own;
    for (const auto& f : files) {
        if (f.code_idx == 6) own.push_back(f);
    }
    const std::vector<uint16_t> want = {1, 2, 3, 40};
    CHECK(captured(own, 6) == want);
    for (const auto& f : files) {
        if (f.code_idx == kCodeLockoutSet) CHECK(f.site == kSiteLockoutSet);
    }
}

// Trigger table: baseline, edges, no repeat, missing reads, re-baseline.
void test_state_triggers() {
    StateTriggers tr;
    uint16_t s[StateTriggers::kMaxSites];
    // Baseline: a lockout already active at boot.
    CHECK(tr.observe(1000, true, 0x0001, s) == 0);
    CHECK(tr.observe(2000, true, 0x0001, s) == 0);   // 1 -> 1: no repeat
    CHECK(tr.observe(3000, true, 0x0000, s) == 1 && s[0] == kSiteLockoutCleared);
    CHECK(tr.observe(4000, true, 0x0081, s) == 1 && s[0] == kSiteLockoutSet);   // bit 7 ignored
    CHECK(tr.observe(5000, true, 0x0080, s) == 1 && s[0] == kSiteLockoutCleared);
    CHECK(tr.observe(6000, true, 0x0080, s) == 0);
    // Not read this refresh: no edge, and the old state stays.
    CHECK(tr.observe(7000, false, 0x0001, s) == 0);
    CHECK(tr.observe(8000, true, 0x0001, s) == 1 && s[0] == kSiteLockoutSet);
    // A gap longer than kRebaselineMs (bus out, reconnect) only re-baselines.
    CHECK(tr.observe(8000 + StateTriggers::kRebaselineMs + 1000, true, 0x0000, s) == 0);
    CHECK(tr.observe(8000 + StateTriggers::kRebaselineMs + 2000, true, 0x0001, s) == 1);
    // A short gap still sees the edge.
    CHECK(tr.observe(8000 + StateTriggers::kRebaselineMs + 20000, true, 0x0000, s) == 1);
    tr.reset();
    CHECK(tr.observe(100000, true, 0x0000, s) == 0);
    // Review item 5: the re-baseline is the reconnect boundary (telemetry
    // freshness), not a slow poll. A 60 s gap between reads still edges.
    CHECK(tr.observe(160000, true, 0x0001, s) == 1 && s[0] == kSiteLockoutSet);
    CHECK(tr.observe(250000, true, 0x0000, s) == 1 && s[0] == kSiteLockoutCleared);   // 90 s
    CHECK(tr.observe(250000 + StateTriggers::kRebaselineMs + 1, true, 0x0001, s) == 0);
}

// #454: freeze protection (@3 == 2) no longer opens a capture. The tracker
// sees only @36, so entering and leaving freeze protection trips nothing;
// only the lockout edges do.
void test_freeze_protection_is_not_a_trigger() {
    static_assert(StateTriggers::kMaxSites == 1, "only the lockout register is watched");
    StateTriggers tr;
    uint16_t s[StateTriggers::kMaxSites];
    CHECK(tr.observe(1000, true, 0x0000, s) == 0);   // baseline, @3 = 1
    CHECK(tr.observe(2000, true, 0x0000, s) == 0);   // @3 -> 2 (freeze protection)
    CHECK(tr.observe(3000, true, 0x0000, s) == 0);   // still in it
    CHECK(tr.observe(4000, true, 0x0000, s) == 0);   // @3 -> 1 (left it)
    CHECK(tr.observe(5000, true, 0x0001, s) == 1 && s[0] == kSiteLockoutSet);
    CHECK(tr.observe(6000, true, 0x0000, s) == 1 && s[0] == kSiteLockoutCleared);   // cleared by freeze
    // The pseudo-code itself stays known, so 3.17.x files still list.
    CHECK(pseudo_code_idx(kSiteFreezeProtection) == kCodeFreezeProtection);
    CHECK(is_pseudo_code(kCodeFreezeProtection));
    const PseudoCode* p = pseudo_code_for_site(kSiteFreezeProtection);
    CHECK(p && std::string(p->code) == "freeze_protection");
}

// Review ruling 1: victims are ordered by file id whatever the format; a
// legacy episode written after a rollback is newer than a 3.17.1 one.
// E1 (3.17.1, 4 files), E2 (legacy, 2 files), E3 (3.17.1, newest).
void test_mixed_format_rollback_order() {
    NorFlash flash(22);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 300;
    std::vector<uint32_t> e1, legacy;
    uint32_t e3 = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(260 * 1000, every(40, 4, 50, 6));
        drain(rig);
        for (uint16_t o = 1; o <= 4; ++o) {
            const FileSummary* f = file_with_ord(rig.files(), 6, o);
            CHECK(f);
            if (f) e1.push_back(f->id);
        }
        rig.run(rig.now + 800 * 1000, {{rig.now + 400 * 1000, 6}, {rig.now + 450 * 1000, 6}});
        drain(rig);
        rig.run(rig.now + 800 * 1000, {{rig.now + 400 * 1000, 6}});
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 7);
        if (files.size() != 7) return;
        legacy = {files[4].id, files[5].id};
        e3 = files[6].id;
        for (uint32_t id : legacy) make_legacy(flash, rig.st->file_by_id(id)->head);
    }
    Rig rig(&flash, &env, cfg, 2, true, 50);
    for (const auto& f : rig.files()) {
        const bool leg = f.id == legacy[0] || f.id == legacy[1];
        CHECK(leg == (f.fmt != kFmtEpisodes));
        if (leg) CHECK(f.role == kRoleLegacy && f.nrecords == 1);
    }
    std::vector<uint32_t> evicted;
    pressure_with_codes(rig, 10, [&] {
        evicted.clear();
        for (const auto& d : env.deletes) {
            if (d.first <= e3) evicted.push_back(d.first);
        }
        return evicted.size() >= 6;
    });
    // E1 pays first (in its own order: onset 2, 3, latest, onset 1), then the
    // newer legacy episode as a whole, oldest file first. E3 stays.
    const std::vector<uint32_t> want = {e1[1], e1[2], e1[3], e1[0], legacy[0], legacy[1]};
    CHECK(evicted == want);
    if (evicted != want) {
        std::printf("  evicted:");
        for (auto id : evicted) std::printf(" %u", (unsigned)id);
        std::printf("  (e1 %u-%u, legacy %u %u, e3 %u)\n", (unsigned)e1[0], (unsigned)e1[3], (unsigned)legacy[0],
                    (unsigned)legacy[1], (unsigned)e3);
    }
    CHECK(find(rig.files(), e3) != nullptr);
}
// base_sectors() bounds what the packer really uses for a base window,
// even when every register changes every frame.
void test_base_sectors_bounds_packer() {
    struct Case {
        const char* name;
        Config cfg;
    };
    Config def;
    Config small = small_cfg();
    Config zero = small_cfg();
    zero.min_frame_ms = 0;
    const Case cases[] = {{"default", def}, {"small", small}, {"min_frame_ms 0", zero}};
    for (const Case& k : cases) {
        NorFlash flash(1024);
        TestEnv env;
        env.unix_s = 1766400000;
        Rig rig(&flash, &env, k.cfg, 1, true, 1000, 1024);
        rig.noisy = 3;
        const uint64_t trip = (k.cfg.pre_s + 5) * 1000ull;
        rig.run(trip + (k.cfg.post_s + 30) * 1000ull, {{trip, 6}});
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 1);
        if (files.empty()) continue;
        std::printf("  base_sectors(%s) = %u, worst-case capture used %u (%u frames, %.0f B/frame)\n", k.name,
                    (unsigned)base_sectors(k.cfg), files[0].sectors, files[0].frames,
                    files[0].frames ? (double)files[0].bytes / files[0].frames : 0.0);
        CHECK(files[0].sectors <= base_sectors(k.cfg));
        CHECK(files[0].complete);
    }
}

// Ruling (i): with the default config and the HP2-shaped stream, six active
// buckets (each with a fully extended latest and its onset) leave room for
// another capture. Logs the measured break-even next to the formula one.
void test_six_bucket_default_workload_fits() {
    NorFlash flash(1024);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg;   // defaults
    Rig rig(&flash, &env, cfg, 1, true, 1000, 512);
    const uint16_t codes[6] = {6, 9, 10, (uint16_t)kSiteLockoutSet, (uint16_t)kSiteLockoutCleared,
                               (uint16_t)kSiteFreezeProtection};
    uint64_t t = 400;
    for (uint16_t c : codes) {
        // Trips 250 s apart for 2400 s: onsets, then extended captures up to
        // the cap, so the latest is as large as a capture gets.
        rig.run((t + 2400 + 700) * 1000, every(t, 10, 250, c));
        t += 2400 + 700;
    }
    drain(rig, 700);
    const Counters c = rig.st->counters();
    CHECK(c.truncated_no_space == 0 && c.unstored_no_space == 0 && c.early_evictions == 0);
    uint32_t hard = 0, max_file = 0;
    for (const auto& f : rig.files()) {
        if (f.hard) hard += f.sectors;
        max_file = std::max<uint32_t>(max_file, f.sectors);
    }
    const uint32_t per_bucket = (hard + 5) / 6;
    const uint32_t room = rig.st->region_sectors() - max_file - base_sectors(cfg);
    std::printf("  6 buckets: protected %u sectors (%u per bucket), largest file %u; measured break-even "
                "%u buckets (36 exist)\n",
                hard, per_bucket, max_file, per_bucket ? room / per_bucket : 0);
    std::printf("  formula worst case: base_sectors %u, cap %u per file -> break-even %u buckets\n",
                (unsigned)base_sectors(cfg), (unsigned)kMaxFileSectors,
                (unsigned)((1024 - kMaxFileSectors - base_sectors(cfg)) / (2 * kMaxFileSectors)));
    CHECK(rig.st->free_sectors() >= base_sectors(cfg));
    CHECK(per_bucket * 6 + max_file + base_sectors(cfg) <= rig.st->region_sectors());
}

// ---------------------------------------------------------------------------
// #449 latest swap: power cut at every flash op of the swap and of recovery
// ---------------------------------------------------------------------------
Config swap_cfg() {
    Config c = small_cfg();
    c.pre_s = 8;
    c.post_s = 8;
    c.quiet_s = 300;
    c.flush_bytes = 64;   // many ops per capture
    return c;
}

// Code 6's episode after a cut: onsets 1-3 intact, at most one (after a
// drain exactly one) verified-complete non-onset file, every file whole.
int swap_latests(Rig& rig) {
    int n = 0;
    for (const auto& f : rig.files()) {
        const GroupSummary* g = group_of(f, 6);
        if (!g || g->role == kRoleOnset || f.open) continue;
        n += f.verified && f.complete;
    }
    return n;
}

void check_swap_state(Rig& rig, const std::vector<uint32_t>& onset) {
    auto files = rig.files();
    for (uint32_t id : onset) {
        const FileSummary* f = find(files, id);
        CHECK(f && f->complete && f->verified && group_of(*f, 6) && group_of(*f, 6)->role == kRoleOnset);
    }
    for (const auto& f : files) {
        if (f.open) continue;
        Download d = download(*rig.st, f.id);
        CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames == f.frames);
    }
    CHECK(swap_latests(rig) == 1);
    const std::vector<uint16_t> head = {1, 2, 3};
    auto got = captured(files, 6);
    CHECK(got.size() >= 4 && std::vector<uint16_t>(got.begin(), got.begin() + 3) == head);
}

// recovery == false: cut at op `cut` of the trip-5 swap (boot 2).
// recovery == true: boot 2 loses power just as the old latest is stale-
// deleted (two latests left on flash); cut at op `cut` of the boot that
// recovers from that. Returns the number of ops in the swept phase.
long swap_run(long cut, bool recovery, int* failures) {
    const int before = g_failures;
    NorFlash flash(64);
    TestEnv env;
    env.unix_s = 1766400000;
    const Config cfg = swap_cfg();
    std::vector<uint32_t> onset;
    uint32_t old_latest = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(260 * 1000, every(40, 4, 50, 6));
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 4);
        if (files.size() != 4) return 0;
        for (int i = 0; i < 3; ++i) onset.push_back(files[i].id);
        old_latest = files[3].id;
        CHECK(files[3].role == kRoleLatest);
    }
    long swept = 0;
    uint32_t max_opened = 0;
    {
        const long base = flash.ops;
        Rig rig(&flash, &env, cfg, 2, true, 50);
        if (!recovery && cut >= 0) flash.cut_at = base + cut;
        if (recovery) {
            env.delete_hook = [&](uint32_t id, uint8_t why) {
                if (id == old_latest && why == kDelStale) flash.dead = true;
            };
        }
        rig.run(rig.now + 25 * 1000);
        rig.st->trip(6, rig.now, env.unix_s);
        drain(rig, 60);
        max_opened = env.nvs_next;
        swept = flash.ops - base;
        env.delete_hook = nullptr;
        if (recovery) CHECK(flash.dead);
    }
    flash.dead = false;
    flash.cut_at = -1;
    if (recovery) {
        const long base = flash.ops;
        if (cut >= 0) flash.cut_at = base + cut;
        Rig rig(&flash, &env, cfg, 3, false, 50);
        if (cut < 0) {
            // Two verified latests of one episode on flash.
            auto files = rig.files();
            CHECK(find(files, old_latest) != nullptr);
            CHECK(swap_latests(rig) == 2);
        }
        rig.st->open_gate(rig.now);
        drain(rig, 30);
        swept = flash.ops - base;
        flash.dead = false;
        flash.cut_at = -1;
    }
    {
        Rig rig(&flash, &env, cfg, 4, true, 50);
        CHECK(swap_latests(rig) >= 1);   // never zero, even before the drain
        drain(rig, 30);
        check_swap_state(rig, onset);
        CHECK(rig.st->next_id() >= max_opened);
        const uint32_t trips = rig.st->code_trips(6);
        CHECK(trips == 4 || trips == 5);
        rig.run(rig.now + 60 * 1000, {{rig.now + 25 * 1000, 6}});
        drain(rig);
        check_swap_state(rig, onset);
        const FileSummary* l = file_with_ord(rig.files(), 6, (uint16_t)(trips + 1));
        CHECK(l && l->role == kRoleLatest && l->complete && l->verified);
        const GroupSummary* g = l ? group_of(*l, 6) : nullptr;
        CHECK(g && g->led_trips == trips + 1);
    }
    {
        Rig rig(&flash, &env, cfg, 5, true, 50);
        check_swap_state(rig, onset);
    }
    CHECK(flash.violations == 0);
    *failures = g_failures - before;
    return swept;
}

void test_swap_cut_sweep(bool recovery) {
    int f = 0;
    const long total = swap_run(-1, recovery, &f);
    CHECK(f == 0);
    CHECK(recovery ? total >= 2 : total > 10);   // recovery: the stale delete (tomb + head)
    int bad = 0;
    for (long cut = 0; cut <= total; ++cut) {
        int fails = 0;
        swap_run(cut, recovery, &fails);
        if (fails) {
            if (bad < 5) std::printf("  cut at op %ld/%ld: %d failure(s)\n", cut, total, fails);
            bad++;
        }
    }
    std::printf("  %s cut sweep: %ld cut points, %d bad\n", recovery ? "recovery" : "swap", total + 1, bad);
}

// ---------------------------------------------------------------------------
// #449 code review fixes: one regression test per item
// ---------------------------------------------------------------------------
// The newest file id among live data-sector headers on flash.
uint32_t newest_data_file(const NorFlash& fl) {
    uint32_t best = 0;
    for (size_t s = 0; s < fl.mem.size() / kSectorSize; ++s) {
        SectorHeader h;
        std::memcpy(&h, fl.mem.data() + s * kSectorSize, sizeof h);
        if (sector_header_live(h) && h.kind == kKindData && h.file_id > best) best = h.file_id;
    }
    return best;
}

// Item 1 (a): a 3.17.1 file is never listed complete before its read-back
// passed, checked after every writer pass of an onset + latest episode.
void test_never_complete_before_readback() {
    NorFlash flash(64);
    TestEnv env;
    env.unix_s = 1766400000;
    Rig rig(&flash, &env, swap_cfg(), 1);
    rig.noisy = 1;
    const Trips trips = every(40, 4, 50, 6);
    std::vector<FileSummary> v(kMaxFiles);
    int early = 0, window = 0;
    auto check = [&] {
        const size_t n = rig.st->list(v.data(), v.size());
        for (size_t i = 0; i < n; ++i) {
            if (v[i].fmt != kFmtEpisodes || v[i].open) continue;
            if (v[i].complete && !v[i].verified) early++;
            if (v[i].close_reason == kClosePostDone && !v[i].verified) window++;
        }
    };
    while (rig.now < 300 * 1000) {
        rig.now += 1000;
        rig.push(rig.now);
        for (const auto& t : trips) {
            if (t.first == rig.now) rig.st->trip(t.second, rig.now, env.unix_s);
        }
        for (int i = 0; i < 50; ++i) {
            const uint32_t w = rig.st->service(rig.now + (uint64_t)i * 20);
            check();
            if (w >= 1000) break;
        }
        env.unix_s++;
    }
    std::printf("  %d passes between commit and read-back, %d listed complete early\n", window, early);
    CHECK(window > 0);   // the window exists...
    CHECK(early == 0);   // ...and nothing is reported complete inside it
    CHECK(rig.files().size() == 4);
    for (const auto& f : rig.files()) CHECK(f.complete && f.verified);
}

// Item 1 (b): the live read-back checks the committed sector list against
// the sector headers on flash, as the boot scan does. A data sector whose
// header no longer checks out (here: a flipped file_id bit, found after the
// data was written and before the commit) fails the read-back, so the file
// never replaces the latest and the latest is never stale-deleted for it.
void test_readback_checks_sector_headers() {
    NorFlash flash(64);
    TestEnv env;
    env.unix_s = 1766400000;
    const Config cfg = swap_cfg();
    uint32_t old_latest = 0;
    std::set<uint16_t> heads;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.noisy = 1;
        rig.run(260 * 1000, every(40, 4, 50, 6));
        drain(rig);
        auto files = rig.files();
        CHECK(files.size() == 4);
        if (files.size() != 4) return;
        old_latest = files[3].id;
        CHECK(files[3].role == kRoleLatest);
        for (const auto& f : files) heads.insert(rig.st->file_by_id(f.id)->head);
    }
    uint32_t hit = 0;
    flash.pre_write = [&](uint32_t off, const void*, size_t) {
        if (hit || off % kSectorSize != kHeadCommitWordOff || heads.count((uint16_t)(off / kSectorSize))) return true;
        const uint32_t id = newest_data_file(flash);
        for (size_t s = 0; s < flash.mem.size() / kSectorSize && !hit; ++s) {
            SectorHeader h;
            std::memcpy(&h, flash.mem.data() + s * kSectorSize, sizeof h);
            if (sector_header_live(h) && h.kind == kKindData && h.file_id == id && id > old_latest) {
                flash.mem[s * kSectorSize + 8] ^= 0x01;   // the header's file_id
                hit = id;
            }
        }
        return true;
    };
    {
        Rig rig(&flash, &env, cfg, 2, true, 50);
        rig.noisy = 1;
        rig.run(rig.now + 25 * 1000);
        rig.st->trip(6, rig.now, env.unix_s);
        drain(rig, 60);
        flash.pre_write = nullptr;
        CHECK(hit != 0);
        auto files = rig.files();
        const FileSummary* nf = find(files, hit);
        CHECK(nf && !nf->complete && !nf->verified);
        const FileSummary* ol = find(files, old_latest);
        CHECK(ol && ol->role == kRoleLatest && ol->complete && ol->verified);
        for (const auto& d : env.deletes) CHECK(d.first != old_latest);
        CHECK(swap_latests(rig) == 1);
    }
    Rig rig(&flash, &env, cfg, 3, true, 50);
    drain(rig, 10);
    const FileSummary* ol = find(rig.files(), old_latest);
    CHECK(ol && ol->role == kRoleLatest && ol->complete && ol->verified);
    CHECK(swap_latests(rig) == 1);
}

// Item 2 (a): a reservation is not capped by an eviction count. A rare
// code needs more than 32 evictions of eligible (unprotected) files to open
// its capture; it gets them.
void test_reserve_evicts_until_room() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 300;
    auto setup = [&](NorFlash& flash, TestEnv& env, std::unique_ptr<Rig>* out) {
        env.unix_s = 1766400000;
        out->reset(new Rig(&flash, &env, cfg, 1));
        Rig& rig = **out;
        for (int e = 0; e < 11; ++e) {
            for (uint16_t c = 1; c <= 4; ++c) {
                rig.run(rig.now + 700 * 1000, {{rig.now + 350 * 1000, c}});
            }
        }
        drain(rig);
        uint32_t used = 0;
        for (const auto& f : rig.files()) used += f.sectors;
        return used;
    };
    uint32_t used = 0;
    {
        NorFlash probe(256);
        TestEnv env;
        std::unique_ptr<Rig> rig;
        used = setup(probe, env, &rig);
        CHECK(rig->files().size() == 44);
    }
    NorFlash flash(used + base_sectors(cfg));
    TestEnv env;
    std::unique_ptr<Rig> rigp;
    setup(flash, env, &rigp);
    Rig& rig = *rigp;
    CHECK(rig.st->counters().early_evictions == 0);
    const uint32_t free0 = rig.st->free_sectors();
    Config big = cfg;
    while (base_sectors(big) < free0 + 36) big.post_s++;
    const uint32_t need = base_sectors(big) - free0;
    rig.st->set_config(big);
    const Counters before = rig.st->counters();
    rig.run(rig.now + (big.post_s + 60) * 1000ull, {{rig.now + 20 * 1000, 20}});
    drain(rig);
    const Counters after = rig.st->counters();
    std::printf("  rare code needed %u sectors: %u evictions, unstored %u\n", (unsigned)need,
                (unsigned)(after.early_evictions - before.early_evictions), (unsigned)after.unstored_no_space);
    CHECK(need > 32);
    CHECK(after.unstored_no_space == before.unstored_no_space);
    CHECK(after.early_evictions - before.early_evictions > 32);
    CHECK(after.opened == before.opened + 1);
    bool have = false;
    for (const auto& f : rig.files()) have = have || (f.code_idx == 20 && f.complete);
    CHECK(have);
}

// Item 2 (b): the payer is chosen by the sectors a code's files hold now.
// Code 6's open, extending capture counts its allocated sectors, not its
// walk limit (kMaxFileSectors), so code 7 (more old files) pays while code
// 6 records, although code 6 has an old file it could give up.
void test_payer_uses_owned_sectors() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 300;
    std::vector<uint32_t> b_ids;
    auto setup = [&](NorFlash& flash, TestEnv& env, std::unique_ptr<Rig>* out) {
        env.unix_s = 1766400000;
        out->reset(new Rig(&flash, &env, cfg, 1));
        Rig& rig = **out;
        for (int e = 0; e < 20; ++e) rig.run(rig.now + 700 * 1000, {{rig.now + 350 * 1000, 7}});
        // Two old episodes of code 6: the first one's file is a legal victim.
        rig.run(rig.now + 700 * 1000, {{rig.now + 350 * 1000, 6}});
        rig.run(rig.now + 700 * 1000, {{rig.now + 350 * 1000, 6}});
        drain(rig);
        b_ids.clear();
        uint32_t used = 0;
        for (const auto& f : rig.files()) {
            used += f.sectors;
            if (f.code_idx == 7) b_ids.push_back(f.id);
        }
        return used;
    };
    uint32_t used = 0;
    {
        NorFlash probe(256);
        TestEnv env;
        std::unique_ptr<Rig> rig;
        used = setup(probe, env, &rig);
    }
    NorFlash flash(used + base_sectors(cfg) + 2);
    TestEnv env;
    std::unique_ptr<Rig> rigp;
    setup(flash, env, &rigp);
    Rig& rig = *rigp;
    CHECK(b_ids.size() == 20);
    std::vector<uint32_t> during;   // evictions while code 6's capture is open
    env.delete_hook = [&](uint32_t id, uint8_t why) {
        if (why == kDelEvicted && rig.st->open_active()) during.push_back(id);
    };
    rig.noisy = 5;
    rig.run(rig.now + 400 * 1000, every(rig.now / 1000 + 10, 60, 5, 6));
    rig.noisy = 0;
    drain(rig);
    env.delete_hook = nullptr;
    CHECK(!during.empty());
    if (!during.empty()) {
        CHECK(std::find(b_ids.begin(), b_ids.end(), during[0]) != b_ids.end());
    }
}

// Item 3: a file a paying code may take must not split another code's
// unprotected legacy episode. Y (code 3) has a legacy episode F1-F2-F3
// whose ends are more than quiet_s apart (F2 is no mid_ok file); X (code
// 4) shares F2 and is the top user. X pays with its own tagged files and
// F2 stays.
void test_legacy_secondary_never_split() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 600;
    const Trips trips = {{100000, 3}, {600000, 3}, {605000, 4}, {1100000, 3}, {2000000, 3},
                         {2700000, 4}, {3400000, 4}, {4100000, 4}, {4800000, 4}, {5500000, 4}};
    std::vector<uint32_t> ids;
    auto setup = [&](NorFlash& flash, TestEnv& env) {
        env.unix_s = 1766400000;
        Rig rig(&flash, &env, cfg, 1);
        rig.run(5600 * 1000, trips);
        drain(rig);
        auto files = rig.files();
        ids.clear();
        uint32_t used = 0;
        for (const auto& f : files) {
            ids.push_back(f.id);
            used += f.sectors;
        }
        if (files.size() == 9) {
            for (int i = 0; i < 3; ++i) make_legacy(flash, rig.st->file_by_id(files[i].id)->head);
        }
        return used;
    };
    uint32_t used = 0;
    {
        NorFlash probe(256);
        TestEnv env;
        used = setup(probe, env);
    }
    NorFlash flash(used + base_sectors(cfg));
    TestEnv env;
    setup(flash, env);
    CHECK(ids.size() == 9);
    if (ids.size() != 9) return;
    const uint32_t f2 = ids[1];
    Rig rig(&flash, &env, cfg, 2, true, 50);
    {
        const FileSummary* s = find(rig.files(), f2);
        CHECK(s && s->ngroups == 2 && s->fmt != kFmtEpisodes);
    }
    std::vector<uint32_t> evicted;
    pressure_with_codes(rig, 20, [&] {
        evicted.clear();
        for (const auto& d : env.deletes) {
            if (d.second == kDelEvicted) evicted.push_back(d.first);
        }
        return !evicted.empty();
    });
    CHECK(!evicted.empty());
    if (!evicted.empty()) CHECK(evicted[0] == ids[4]);   // X's oldest tagged file
    CHECK(find(rig.files(), f2) != nullptr);
}

// Item 4: an extension whose very first append (frame, GAP or marker) finds
// no sector closes truncated_no_space, complete, never no_space. With the
// reservation's slack this needs a region no larger than base_sectors (the
// reservation then asks for the whole region, which the base window can
// fill exactly). Trips at half seconds put the last base frame before
// base_end; region size, window and frame noise are swept so the region
// runs out on that first extension append.
void test_first_extension_append_truncates() {
    int runs = 0, hits = 0, nospace_full_base = 0, bad = 0;
    for (uint32_t n = 2; n <= 6; ++n) {
        for (uint32_t win = 6; win <= 16; ++win) {
            for (uint32_t noisy = 1; noisy <= 6; ++noisy) {
                NorFlash flash(n);
                TestEnv env;
                env.unix_s = 1766400000;
                Config cfg = small_cfg();
                cfg.pre_s = win;
                cfg.post_s = win;
                cfg.quiet_s = 3600;
                cfg.flush_bytes = 64 + 32 * noisy;
                uint32_t id = 0;
                {
                    Rig rig(&flash, &env, cfg, 1);
                    rig.noisy = noisy;
                    rig.run(rig.now + (win + 5) * 1000);
                    for (int k = 0; k < 40 && !rig.st->counters().truncated_no_space && !flash.violations; ++k) {
                        rig.st->trip(6, rig.now - 500, env.unix_s);
                        rig.run(rig.now + 3000);
                    }
                    rig.noisy = 0;
                    drain(rig);
                    for (const auto& f : rig.files()) {
                        if (f.code_idx != 6) continue;
                        runs++;
                        id = f.id;
                        const uint64_t base_end = f.trip_mono + (uint64_t)f.post_s * 1000;
                        Download d = download(*rig.st, f.id);
                        if (d.last != Store::Step::End || d.frames != f.frames) bad++;
                        if (f.close_reason == kCloseNoSpace && d.last_t + 1000 >= base_end) nospace_full_base++;
                        if (f.close_reason != kCloseTruncatedNoSpace) continue;
                        if (!f.complete || !f.verified) bad++;
                        if (d.last_t < base_end) hits++;
                    }
                    if (flash.violations) bad++;
                }
                if (!id) continue;
                Rig rig(&flash, &env, cfg, 2, true, 50);
                const FileSummary* f = find(rig.files(), id);
                if (!f || (f->close_reason == kCloseTruncatedNoSpace && !(f->complete && f->verified))) bad++;
            }
        }
    }
    std::printf("  %d captures: %d closed at the first extension append, %d no_space with the whole base, %d bad\n",
                runs, hits, nospace_full_base, bad);
    CHECK(runs > 50);
    CHECK(hits >= 1);
    CHECK(nospace_full_base == 0);
    CHECK(bad == 0);
}

// Re-review 2: the bus goes out inside the base window, a second trip extends
// the window, and the close path's trailing GAP (last frame .. extended
// post_end) is the append that finds no sector. Both the last frame and the
// marker are before base_end, but the GAP stands for time past it: the file
// must commit truncated_no_space (complete, verified, marker kept), never
// no_space. Deterministic replays sweep where the frames stop: noisy frames
// claim the whole region, then small frames fill its last sector second by
// second, so one stop point leaves room for the marker but not the GAP.
void test_trailing_gap_without_frames_truncates() {
    int runs = 0, hits = 0, bad_nospace = 0, bad = 0;
    for (uint32_t n = 2; n <= 4; ++n) {
        for (uint32_t win = 8; win <= 12; win += 2) {
            for (uint32_t noisy_ms = 0; noisy_ms < win * 1000; noisy_ms += 1000) {
                for (uint32_t stop_ms = noisy_ms + 1000; stop_ms + 1000 < win * 1000; stop_ms += 1000) {
                    NorFlash flash(n);
                    TestEnv env;
                    env.unix_s = 1766400000;
                    Config cfg = small_cfg();
                    cfg.pre_s = win;
                    cfg.post_s = win;
                    cfg.quiet_s = 3600;
                    cfg.flush_bytes = 64;
                    Rig rig(&flash, &env, cfg, 1);
                    rig.noisy = 6;
                    rig.run(rig.now + (win + 5) * 1000);
                    rig.st->trip(6, rig.now - 500, env.unix_s);
                    rig.run(rig.now + noisy_ms);
                    rig.noisy = 0;
                    rig.run(rig.now + (stop_ms - noisy_ms));   // the last frame is before base_end
                    const bool full = rig.st->free_sectors() == 0;
                    rig.bus = false;
                    rig.st->trip(6, rig.now - 500, env.unix_s);   // extends the window past base_end
                    rig.run(rig.now + (2 * win + 5) * 1000);   // past the extended post_end
                    rig.bus = true;
                    if (flash.violations) bad++;
                    if (!full) continue;
                    const uint32_t id = newest_data_file(flash);
                    const FileSummary* f = id ? find(rig.files(), id) : nullptr;
                    if (!f || f->code_idx != 6 || f->open) continue;
                    runs++;
                    Download d = download(*rig.st, f->id);
                    if (d.last != Store::Step::End) bad++;
                    if (d.markers == 0) continue;            // the marker itself ran out: base incomplete
                    if (f->close_reason == kCloseNoSpace) bad_nospace++;
                    if (f->close_reason == kCloseTruncatedNoSpace) {
                        hits++;
                        if (!f->complete || !f->verified) bad++;
                        const GroupSummary* g = group_of(*f, 6);
                        if (!g || !(g->flags & kGrpLedger) || g->led_trips != 2) bad++;   // both trips
                    }
                }
            }
        }
    }
    std::printf("  %d captures on a full region: %d truncated at the trailing GAP, %d no_space with the marker stored, %d bad\n",
                runs, hits, bad_nospace, bad);
    CHECK(runs > 20);
    CHECK(hits + bad_nospace >= 1);   // the sweep reaches the case at all
    CHECK(bad_nospace == 0);
    CHECK(bad == 0);
}

// Re-review 3: reclaim cancels a queued late ledger append. The episode's
// latest has a full slot table, so the append goes to its trip-2 onset,
// which another code's capture evicts before the append runs. The
// cancelled append must leave the counts owed, so a retry lands on a
// surviving file of the episode. Replays sweep the region size and the
// other code's trip time; the sweep must hit the window at least once.
void test_cancelled_ledger_append_retried() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    cfg.onset_n = 2;
    cfg.valve_trips_per_h = 3;
    cfg.valve_window_s = 3600;
    cfg.valve_gap_s = 100000;
    cfg.ledger_gap_s = 1;
    int hits = 0, bad = 0, runs = 0;
    for (uint32_t n = 6; n <= 24; ++n) {
        for (uint32_t d = 1; d <= 4; ++d) {
            NorFlash flash(n);
            TestEnv env;
            env.unix_s = 1766400000;
            Rig rig(&flash, &env, cfg, 1);
            // Trips 1, 2 (onsets), 3 (latest, complete), then trips the valve
            // keeps from opening captures, each past the latest's window: one
            // late ledger append each, until the latest's slot table is full.
            Trips t = every(20, 2, 30, 6);
            uint64_t last = 0;
            for (uint32_t i = 0; i < 200; ++i) {
                last = (90 + 12 * i) * 1000;
                t.push_back({last, 6});
            }
            uint64_t stop = 0;
            for (const auto& x : t) {
                rig.run(x.first - 1000);
                rig.run(x.first, {x});
                rig.run(x.first + 1000);
                auto files = rig.files();
                const FileSummary* l = file_with_ord(files, 6, 3);
                if (x.first >= 90 * 1000 && l && !l->open && l->complete && l->nrecords >= kMaxTripRecords) {
                    stop = x.first;
                    break;
                }
            }
            if (!stop) continue;
            // One more suppressed trip: its append goes to the trip-2 onset.
            auto files = rig.files();
            const FileSummary* o2 = file_with_ord(files, 6, 2);
            if (getenv("FC_DBG")) {
                std::printf("n=%u d=%u stop=%llu free=%u\n", (unsigned)n, (unsigned)d, (unsigned long long)stop,
                            (unsigned)rig.st->free_sectors());
                for (const auto& f : files) {
                    std::printf("  id=%u code=%u role=%u nrec=%u sec=%u open=%d hard=%d pub/ver/cmp=%d%d ng=%u cr=%u\n",
                                (unsigned)f.id, (unsigned)f.code_idx, (unsigned)f.role, (unsigned)f.nrecords,
                                (unsigned)f.sectors, (int)f.open, (int)f.hard, (int)f.verified, (int)f.complete,
                                (unsigned)f.ngroups, (unsigned)f.close_reason);
                }
            }
            if (!o2) continue;
            const uint32_t o2_id = o2->id;
            const uint64_t tt = rig.now + 1000;
            rig.run(tt + 60 * 1000, {{tt, 6}, {tt + d * 1000, 7}});
            runs++;
            files = rig.files();
            const bool hit = !find(files, o2_id) && file_with_ord(files, 7, 1);
            if (getenv("FC_DBG")) {
                std::printf(" after: hit=%d trips=%u t7=%u nospace=%u evict=%u susp=%u\n", (int)hit,
                            (unsigned)rig.st->code_trips(6), (unsigned)rig.st->code_trips(7),
                            (unsigned)rig.st->counters().unstored_no_space,
                            (unsigned)rig.st->counters().early_evictions, (unsigned)rig.st->counters().suppressed);
                for (const auto& f : files) {
                    std::printf("  id=%u code=%u role=%u nrec=%u sec=%u\n", (unsigned)f.id, (unsigned)f.code_idx,
                                (unsigned)f.role, (unsigned)f.nrecords, (unsigned)f.sectors);
                }
            }
            if (hit) hits++;
            uint32_t best = 0;
            for (const auto& f : files) {
                const GroupSummary* g = group_of(f, 6);
                if (g && (g->flags & kGrpLedger) && g->led_trips > best) best = g->led_trips;
            }
            if (best != rig.st->code_trips(6)) {
                if (bad++ < 3) {
                    std::printf("  n=%u d=%u: ledger %u, trips %u, trip-2 onset %s\n", (unsigned)n, (unsigned)d,
                                (unsigned)best, (unsigned)rig.st->code_trips(6), hit ? "evicted" : "kept");
                }
            }
        }
    }
    std::printf("  %d replays, %d evicted the append's target, %d with the ledger behind\n", runs, hits, bad);
    CHECK(hits > 0);
    CHECK(bad == 0);
}

// Item 5 (a): trips from two producer tasks at once (the bus poll task's
// pseudo-codes, a fault report from another task) all reach the episode
// count: none lost, none doubled, the queue consistent.
void test_concurrent_producers() {
    NorFlash flash(256);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.quiet_s = 1000000;
    Rig rig(&flash, &env, cfg, 1);
    rig.run(30 * 1000);
    const int kN = 20000;
    std::atomic<bool> stop{false};
    const uint64_t now = rig.now;
    auto prod = [&](uint16_t site) {
        for (int i = 0; i < kN; ++i) rig.st->trip(site, now, env.unix_s);
    };
    std::thread cons([&] {
        while (!stop.load()) rig.st->service(now);
    });
    std::thread a(prod, (uint16_t)6), b(prod, (uint16_t)kSiteLockoutSet);
    a.join();
    b.join();
    stop = true;
    cons.join();
    for (int i = 0; i < 1000 && rig.st->trips_queued(); ++i) rig.st->service(now);
    rig.run(rig.now + 2000);
    // One more each carries any drop run still held by the producer side.
    rig.st->trip(6, rig.now, env.unix_s);
    rig.st->trip(kSiteLockoutSet, rig.now, env.unix_s);
    drain(rig, 30);
    std::printf("  code 6: %u trips, lockout_set: %u trips (want %d each), %u queue drops\n",
                (unsigned)rig.st->code_trips(6), (unsigned)rig.st->code_trips(kCodeLockoutSet), kN + 1,
                (unsigned)rig.st->counters().trip_queue_drops);
    CHECK(rig.st->code_trips(6) == (uint32_t)kN + 1);
    CHECK(rig.st->code_trips(kCodeLockoutSet) == (uint32_t)kN + 1);
    CHECK(rig.st->trips_queued() == 0);
    for (uint8_t c = 0; c < kCodeBuckets; ++c) CHECK(rig.st->code_pending(c) == 0);
}

// Item 6 (a): a late ledger append that fails is not reported: the listed
// ledger and ledger_appends stay, the counts stay owed, and the retry goes
// to a fresh slot.
void test_failed_ledger_append_not_reported() {
    NorFlash flash(64);
    TestEnv env;
    env.unix_s = 1766400000;
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    cfg.valve_trips_per_h = 4;
    cfg.valve_window_s = 3000;
    cfg.valve_gap_s = 100000;
    cfg.ledger_gap_s = 60;
    uint32_t latest = 0;
    {
        Rig rig(&flash, &env, cfg, 1);
        rig.run(200 * 1000, every(40, 4, 30, 6));   // 40, 70, 100 onset; 130 latest
        drain(rig, 10);
        const FileSummary* l = file_with_ord(rig.files(), 6, 4);
        CHECK(l && l->role == kRoleLatest);
        if (!l) return;
        latest = l->id;
        const uint16_t head = rig.st->file_by_id(latest)->head;
        const uint32_t lo = head * kSectorSize + kHeadTripOff, hi = lo + kMaxTripRecords * kTripRecordSize;
        int failed = 0;
        std::vector<uint32_t> landed;
        flash.pre_write = [&](uint32_t off, const void*, size_t) {
            if (off < lo || off >= hi) return true;
            if (!failed) {
                failed++;
                return false;
            }
            landed.push_back(off);
            return true;
        };
        const Counters c0 = rig.st->counters();
        rig.run(rig.now + 30 * 1000, {{rig.now + 5 * 1000, 6}, {rig.now + 10 * 1000, 6}});   // valve: 5, 6
        auto files = rig.files();
        const FileSummary* f = find(files, latest);
        const GroupSummary* g = f ? group_of(*f, 6) : nullptr;
        CHECK(failed == 1);
        CHECK(g && g->led_trips == 4);   // the failed append is not listed
        CHECK(rig.st->counters().ledger_appends == c0.ledger_appends);
        CHECK(rig.st->counters().op_errors == c0.op_errors + 1);
        rig.run(rig.now + 90 * 1000);   // past ledger_gap_s: the retry
        files = rig.files();
        f = find(files, latest);
        g = f ? group_of(*f, 6) : nullptr;
        CHECK(g && g->led_trips == 6 && g->led_dropped == 2);
        CHECK(rig.st->counters().ledger_appends == c0.ledger_appends + 1);
        CHECK(landed.size() == 1);
        if (landed.size() == 1) CHECK(landed[0] > lo);   // not the failed slot
        flash.pre_write = nullptr;
    }
    Rig rig(&flash, &env, cfg, 2, true, 50);
    CHECK(rig.st->code_trips(6) == 6);
    const FileSummary* f = find(rig.files(), latest);
    const GroupSummary* g = f ? group_of(*f, 6) : nullptr;
    CHECK(g && g->led_trips == 6 && g->led_dropped == 2);
}

// Item 6 (b): an abandoned capture (its head write failed) leaves its
// trips unrecorded. The episode's only file: the code is listed unstored and
// the episode counts as uncaptured once over. A replacement: the episode's
// ledger counts its trip as not recorded.
void test_abandoned_capture_counts_unstored() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 300;
    auto fail_next_head = [](NorFlash& fl, int* n) {
        fl.pre_write = [&fl, n](uint32_t off, const void* src, size_t len) {
            (void)fl;
            if (*n || off % kSectorSize || len < sizeof(SectorHeader)) return true;
            SectorHeader h;
            std::memcpy(&h, src, sizeof h);
            if (!sector_header_live(h) || h.kind != kKindHead) return true;
            (*n)++;
            return false;
        };
    };
    {
        NorFlash flash(64);
        TestEnv env;
        env.unix_s = 1766400000;
        Rig rig(&flash, &env, cfg, 1);
        int n = 0;
        fail_next_head(flash, &n);
        rig.run(100 * 1000, {{40 * 1000, 6}});
        drain(rig, 10);
        flash.pre_write = nullptr;
        CHECK(n == 1);
        CHECK(rig.files().empty());
        CHECK(count_deletes(env, kDelAbandoned) == 1);
        Unstored u[kCodeBuckets];
        const size_t nu = rig.st->unstored(u, kCodeBuckets);
        CHECK(nu == 1 && u[0].code == 6 && u[0].trips == 1);
        rig.run(rig.now + 400 * 1000);
        CHECK(rig.st->counters().episodes_uncaptured == 1);
    }
    {
        NorFlash flash(64);
        TestEnv env;
        env.unix_s = 1766400000;
        Rig rig(&flash, &env, cfg, 1);
        rig.run(260 * 1000, every(40, 4, 50, 6));
        drain(rig, 10);
        const FileSummary* l = file_with_ord(rig.files(), 6, 4);
        CHECK(l && l->role == kRoleLatest);
        if (!l) return;
        const uint32_t latest = l->id;
        int n = 0;
        fail_next_head(flash, &n);
        rig.run(rig.now + 30 * 1000, {{rig.now + 10 * 1000, 6}});   // trip 5: abandoned
        flash.pre_write = nullptr;
        drain(rig, 120);
        CHECK(n == 1);
        CHECK(count_deletes(env, kDelAbandoned) == 1);
        Unstored u[kCodeBuckets];
        CHECK(rig.st->unstored(u, kCodeBuckets) == 0);   // the episode still has files
        const FileSummary* f = find(rig.files(), latest);
        const GroupSummary* g = f ? group_of(*f, 6) : nullptr;
        CHECK(f && f->role == kRoleLatest);
        CHECK(g && g->led_trips == 5 && g->led_dropped == 1);
    }
}

#ifndef FC_OLD
// Item 7: the download's captured list is the exact union of an episode's
// ordinals, whatever the number of records (more than 256 here).
void test_episode_totals_exact_union() {
    std::vector<FileSummary> v(6);
    std::set<uint16_t> want;
    for (size_t i = 0; i < v.size(); ++i) {
        FileSummary& f = v[i];
        f = FileSummary{};
        f.id = (uint32_t)(i + 1);
        f.ngroups = 2;
        f.groups[0] = GroupSummary{};
        f.groups[0].code = 6;
        f.groups[0].ep_id = 1234;
        f.groups[1] = GroupSummary{};
        f.groups[1].code = 6;
        f.groups[1].ep_id = 999;   // another episode: not counted
        std::memset(f.rec_grp, 0xFF, sizeof f.rec_grp);
        for (uint32_t s = 0; s < kMaxTripRecords; ++s) {
            f.rec_grp[s] = s == 63 ? 1 : 0;
            f.rec_ord[s] = (uint16_t)(1 + i * 60 + s);   // overlaps the next file by 3
            if (f.rec_grp[s] == 0) want.insert(f.rec_ord[s]);
        }
    }
    v[5].groups[0].flags = kGrpLedger;
    v[5].groups[0].led_trips = 500;
    v[5].groups[0].led_dropped = 7;
    v[5].groups[0].led_unix = 1766400000;
    std::unique_ptr<OrdinalSet> ords(new OrdinalSet());
    const EpisodeTotals t = episode_totals(v.data(), v.size(), 6, 1234, ords.get());
    CHECK(want.size() > 256);
    CHECK(ords->count() == want.size());
    for (uint16_t o : want) CHECK(ords->has(o));
    CHECK(!ords->has(0) && !ords->has(364));   // 364 is only in episode 999
    CHECK(t.trips == 500 && t.dropped == 7 && t.last_unix == 1766400000);
    ords->clear();
    CHECK(ords->count() == 0);
}
#endif

// UX ruling: the pseudo-codes never produce a user event, also when the
// valve suppresses them or there is no space. A real code still does.
void test_pseudo_codes_log_no_user_event() {
    const uint16_t pseudo[] = {kSiteLockoutSet, kSiteLockoutCleared, kSiteFreezeProtection};
    auto any_pseudo = [&](const TestEnv& env) {
        for (uint16_t s : env.suppressed_sites) {
            for (uint16_t p : pseudo) {
                if (s == p) return true;
            }
        }
        return false;
    };
    {
        NorFlash flash(256);
        TestEnv env;
        env.unix_s = 1766400000;
        Config cfg = small_cfg();
        cfg.quiet_s = 5000;
        cfg.valve_trips_per_h = 2;
        cfg.valve_window_s = 400;
        cfg.valve_gap_s = 1000;
        Rig rig(&flash, &env, cfg, 1);
        // One code at a time, 30 s apart (no file of one holds another's
        // trip as a marker): trips 3-5 of each are over the valve.
        Trips t;
        uint64_t at = 40;
        for (uint16_t p : pseudo) {
            t = merge(t, every(at, 5, 30, p));
            at += 600;
        }
        t = merge(t, every(at, 5, 30, 6));
        rig.run((at + 300) * 1000, t);
        drain(rig);
        CodeStats cs[kCodeBuckets];
        rig.st->code_stats(cs);
        for (uint8_t c = kCodeLockoutSet; c <= kCodeFreezeProtection; ++c) {
            CHECK(cs[c].suppressed > 0);
        }
        CHECK(!any_pseudo(env));
        CHECK(std::count(env.suppressed_sites.begin(), env.suppressed_sites.end(), (uint16_t)6) == 1);
    }
    {
        NorFlash flash(14);
        TestEnv env;
        env.unix_s = 1766400000;
        Config cfg = small_cfg();
        cfg.pre_s = 8;
        cfg.post_s = 8;
        cfg.quiet_s = 3600;
        Rig rig(&flash, &env, cfg, 1);
        auto used = fill_with_codes(rig, 10, 31, 40);
        const uint32_t ns = rig.st->counters().unstored_no_space;
        CHECK(ns >= 1);
        const size_t before = env.suppressed_sites.size();
        for (uint16_t p : pseudo) {
            rig.run(rig.now + 40 * 1000, {{rig.now + 10 * 1000, p}});
            drain(rig, 5);
        }
        CHECK(rig.st->counters().unstored_no_space == ns + 3);
        CHECK(!any_pseudo(env));
        CHECK(env.suppressed_sites.size() == before);
        (void)used;
    }
}

// ---------------------------------------------------------------------------
// #449 randomized soak: seeded and reproducible, invariants after every step
// FC_SOAK_SEED (default 449), FC_SOAK_STEPS (default 5000).
// ---------------------------------------------------------------------------
struct SoakRng {
    uint64_t s;
    explicit SoakRng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return (uint32_t)(s >> 16);
    }
    uint32_t below(uint32_t n) { return n ? next() % n : 0; }
};

struct SoakCov {
    uint32_t trips = 0, bursts = 0, reboots = 0, cuts = 0, unsync = 0, idle = 0;
    uint32_t evicted = 0, stale = 0, expired = 0, abandoned = 0, resurrected = 0;
};

void test_randomized_soak() {
    const char* se = std::getenv("FC_SOAK_SEED");
    const char* ne = std::getenv("FC_SOAK_STEPS");
    const uint64_t seed = se ? std::strtoull(se, nullptr, 0) : 449;
    const uint32_t steps = ne ? (uint32_t)std::strtoul(ne, nullptr, 0) : 5000;
    SoakRng rng(seed);
    NorFlash flash(40);
    TestEnv env;
    uint32_t wall = 1766400000;
    env.unix_s = wall;
    Config cfg = swap_cfg();
    cfg.quiet_s = 180;
    cfg.valve_trips_per_h = 8;
    cfg.valve_window_s = 900;
    cfg.valve_gap_s = 300;
    cfg.expiry_s = 6 * 3600;
    const uint16_t sites[] = {6, 6, 6, 9, 12, 20, 25, kSiteLockoutSet, kSiteFreezeProtection};
    uint32_t boot = 1;
    std::unique_ptr<Rig> rig(new Rig(&flash, &env, cfg, boot));
    SoakCov cov;
    std::set<uint32_t> deleted;
    std::set<uint32_t> undurable;   // deleted, kills possibly not yet on flash
    bool cut = false;               // this step ended in a power cut
    std::vector<FileSummary> snap = rig->files();
    std::map<uint8_t, std::pair<uint32_t, uint32_t>> led;   // code -> (episode, trips) this boot
    const int fails_before = g_failures;
    uint32_t step = 0;
    std::string what;

    auto snap_find = [&](uint32_t id) -> const FileSummary* { return find(snap, id); };
    // Deletion oracle: every deletion has a valid reason given the state
    // before the step and the files that exist after it.
    std::vector<std::pair<uint32_t, uint8_t>> step_deletes;
    env.delete_hook = [&](uint32_t id, uint8_t why) { step_deletes.push_back({id, why}); };

    auto advance = [&](uint32_t secs, const Trips& trips) {
        const uint64_t until = rig->now + (uint64_t)secs * 1000;
        const uint64_t t0 = rig->now;
        rig->run(until, trips);
        const uint32_t done = (uint32_t)((rig->now - t0) / 1000);
        wall += done;
        if (env.unix_s) env.unix_s = wall;
    };
    auto reboot = [&](bool clean) {
        if (clean) rig->st->shutdown(rig->now, 4000);

        rig.reset();
        flash.dead = false;
        flash.cut_at = -1;
        led.clear();
        wall += 5 + rng.below(30);
        if (env.unix_s || rng.below(4)) env.unix_s = wall;
        rig.reset(new Rig(&flash, &env, cfg, ++boot, true, 50 + rng.below(400)));   // ms phase < 500: download() rounds to the second
        cov.reboots++;
    };

    auto check = [&]() {
        const int before = g_failures;
        CHECK(flash.violations == 0);
        auto files = rig->files();
        CHECK(files.size() <= kMaxFiles);
        CHECK(rig->st->free_sectors() <= rig->st->region_sectors());
        // No id comes back, except one whose deletion was still in flight
        // (kills queued) when the power was cut: the scan finds it whole
        // and the policy judges it again.
        for (const auto& d : step_deletes) {
            undurable.insert(d.first);
            deleted.insert(d.first);
        }
        for (const auto& f : files) {
            if (deleted.count(f.id) && cut && undurable.count(f.id)) {
                deleted.erase(f.id);
                cov.resurrected++;
                continue;
            }
            CHECK(!deleted.count(f.id));
        }
        if (cut) undurable.clear();
        for (const auto& d : step_deletes) {
            const FileSummary* v = snap_find(d.first);
            switch (d.second) {
            case kDelEvicted:
                cov.evicted++;
                // A protected (hard) file pays only once its protection moved
                // on for each of its codes.
                if (v && v->hard) {
                    for (uint8_t k = 0; k < v->ngroups; ++k) {
                        const GroupSummary& g = v->groups[k];
                        bool first = true;
                        for (const auto& o : snap) {
                            for (uint8_t j = 0; j < o.ngroups; ++j) {
                                if (o.id < v->id && o.groups[j].code == g.code && o.groups[j].ep_id == g.ep_id) {
                                    first = false;
                                }
                            }
                        }
                        // The hard set of a code (compute_roles): its open
                        // files, its newest file, its newest verified-complete
                        // file and the first file of its newest episode. The
                        // victim must have left each of those it held.
                        bool newer = false, newer_vc = false, newer_ep = false;
                        for (const auto& o : files) {
                            const GroupSummary* og = group_of(o, g.code);
                            if (!og || o.id <= v->id) continue;
                            newer = true;
                            newer_vc = newer_vc || (o.verified && o.complete && !o.open);
                            newer_ep = newer_ep || og->ep_id != g.ep_id;
                        }
                        const bool was_vc = v->verified && v->complete;
                        const bool moved = newer && (!was_vc || newer_vc) && (!first || newer_ep);
                        CHECK(moved);
                        if (!moved) {
                            std::printf("  step %u: evicted %u code %u ep %u role %u (file role %u newest %d)\n", step, (unsigned)v->id, g.code, (unsigned)g.ep_id, g.role, v->role, (int)v->newest);
                            for (const auto& o : snap) if (group_of(o, g.code)) std::printf("    before %u ep %u role %u hard %d vc %d%d open %d\n", (unsigned)o.id, (unsigned)group_of(o, g.code)->ep_id, group_of(o, g.code)->role, o.hard, o.verified, o.complete, o.open);
                            for (const auto& o : files) if (group_of(o, g.code)) std::printf("    after  %u ep %u role %u hard %d vc %d%d open %d\n", (unsigned)o.id, (unsigned)group_of(o, g.code)->ep_id, group_of(o, g.code)->role, o.hard, o.verified, o.complete, o.open);
                        }
                    }
                }
                break;
            case kDelStale:
                cov.stale++;
                // Superseded by a newer verified-complete file of each episode.
                if (v) {
                    for (uint8_t k = 0; k < v->ngroups; ++k) {
                        const GroupSummary& g = v->groups[k];
                        CHECK(g.role != kRoleOnset);
                        bool newer = false;
                        for (const auto& o : files) {
                            for (uint8_t j = 0; j < o.ngroups; ++j) {
                                newer = newer || (o.id > v->id && o.groups[j].code == g.code &&
                                                  o.groups[j].ep_id == g.ep_id && o.verified && o.complete);
                            }
                        }
                        CHECK(newer);
                    }
                }
                break;
            case kDelExpired:
                cov.expired++;
                if (v) {
                    const uint32_t since = v->trip_unix ? v->trip_unix : v->first_synced;
                    CHECK(since && env.unix_s >= since && env.unix_s - since >= cfg.expiry_s);
                }
                break;
            case kDelAbandoned:
                cov.abandoned++;
                break;
            default:
                CHECK(false);
            }
        }
        // Never zero: a code that had a verified-complete file still has
        // one, unless expiry took them.
        for (uint8_t c = 0; c < kCodeBuckets; ++c) {
            bool had = false, has = false, exp = false;
            for (const auto& f : snap) had = had || (group_of(f, c) && f.verified && f.complete);
            if (!had) continue;
            for (const auto& f : files) has = has || (group_of(f, c) && f.verified && f.complete);
            for (const auto& d : step_deletes) {
                const FileSummary* v = snap_find(d.first);
                exp = exp || (d.second == kDelExpired && v && group_of(*v, c));
            }
            CHECK(has || exp);
        }
        // Each trip ordinal of an episode is stored once; at most one latest
        // group per episode; every closed file downloads whole.
        std::map<std::pair<uint8_t, uint32_t>, std::set<uint16_t>> ords;
        std::map<std::pair<uint8_t, uint32_t>, int> latests;
        for (const auto& f : files) {
            for (uint32_t sl = 0; sl < kMaxTripRecords; ++sl) {
                if (f.rec_grp[sl] >= f.ngroups || f.rec_ord[sl] == kOrdinalUnknown) continue;
                const GroupSummary& g = f.groups[f.rec_grp[sl]];
                const bool fresh = ords[std::make_pair(g.code, g.ep_id)].insert(f.rec_ord[sl]).second;
                CHECK(fresh);
            }
            for (uint8_t k = 0; k < f.ngroups; ++k) latests[{f.groups[k].code, f.groups[k].ep_id}] += f.groups[k].role == kRoleLatest;
            if (f.open) continue;
            // Review item 1: complete only after the read-back, which is the
            // boot scan's own check (a reboot would agree).
            if (f.fmt == kFmtEpisodes) CHECK(!f.complete || f.verified);
            Download d = download(*rig->st, f.id);
            CHECK(d.last == Store::Step::End && d.mismatches == 0 && d.frames == f.frames);
        }
        for (const auto& l : latests) CHECK(l.second <= 1);
        // The ledger count of an episode never goes backwards within a boot.
        for (uint8_t c = 0; c < kCodeBuckets; ++c) {
            const uint32_t ep = rig->st->code_episode(c), n = rig->st->code_trips(c);
            auto it = led.find(c);
            // ep 0: an episode with no file yet (RAM only); a new one may follow.
            if (ep && it != led.end() && it->second.first == ep) {
                CHECK(n >= it->second.second);
                if (n < it->second.second) std::printf("  code %u ep %u trips %u -> %u active %d\n", c, (unsigned)ep, (unsigned)it->second.second, (unsigned)n, (int)rig->st->code_episode_active(c));
            }
            led[c] = {ep, n};
        }
        if (!rig->st->busy()) undurable.clear();   // every queued kill is on flash
        step_deletes.clear();
        snap = std::move(files);
        if (g_failures != before && g_failures - fails_before <= 20) {
            std::printf("  soak seed %llu: step %u (%s) broke an invariant (reproduce: FC_SOAK_SEED=%llu)\n",
                        (unsigned long long)seed, step, what.c_str(), (unsigned long long)seed);
        }
    };

    for (step = 0; step < steps; ++step) {
        const long ops0 = flash.ops;
        cut = false;
        const uint32_t r = rng.below(100);
        if (r < 55) {
            what = "trips";
            const uint32_t secs = 1 + rng.below(90);
            Trips t;
            const uint32_t n = rng.below(4);
            for (uint32_t i = 0; i < n; ++i) {
                t.push_back({rig->now + (1 + rng.below(secs)) * 1000ull, sites[rng.below(9)]});
                cov.trips++;
            }
            advance(secs, t);
        } else if (r < 63) {
            what = "burst";
            // Many trips in one instant: queue pressure, one code flooding.
            const uint16_t flood = sites[rng.below(9)];
            const uint32_t n = 10 + rng.below(80);
            for (uint32_t i = 0; i < n; ++i) {
                rig->st->trip(rng.below(3) ? flood : sites[rng.below(9)], rig->now, env.unix_s);
            }
            cov.trips += n;
            cov.bursts++;
            advance(1 + rng.below(20), {});
        } else if (r < 78) {
            what = "idle";
            advance(rng.below(8) ? 30 + rng.below(600) : 1800 + rng.below(3600), {});
            cov.idle++;
        } else if (r < 83) {
            what = "time sync flip";
            env.unix_s = env.unix_s ? 0 : wall;
            cov.unsync++;
            advance(1 + rng.below(30), {});
        } else if (r < 88) {
            what = "clean reboot";
            reboot(true);
        } else if (r < 94) {
            what = "power cut";
            flash.cut_at = flash.ops + rng.below(40);
            Trips t;
            for (uint32_t i = 0, n = rng.below(3); i < n; ++i) t.push_back({rig->now + (1 + rng.below(60)) * 1000ull, sites[rng.below(9)]});
            advance(60, t);
            cov.cuts += flash.dead;
            cut = flash.dead;
            reboot(false);
        } else {
            what = "drain";
            const uint64_t t0 = rig->now;
            drain(*rig, 1 + rng.below(60));
            wall += (uint32_t)((rig->now - t0) / 1000);
            if (env.unix_s) env.unix_s = wall;
        }
        if (std::getenv("FC_SOAK_DEBUG")) std::printf("  step %u %s: %ld ops, %zu deletes, busy %d, unix %u, files %zu\n", step, what.c_str(), flash.ops - ops0, step_deletes.size(), (int)rig->st->busy(), env.unix_s, rig->files().size());
        check();
        if (g_failures - fails_before > 20) break;
    }
    env.delete_hook = nullptr;
    const Counters c = rig->st->counters();
    std::printf("  soak seed %llu: %u steps, %u trips (%u bursts), %u reboots, %u power cuts, %u unsync flips\n",
                (unsigned long long)seed, step, cov.trips, cov.bursts, cov.reboots, cov.cuts, cov.unsync);
    std::printf("  soak deletes: %u evicted, %u stale, %u expired, %u abandoned, %u resurrected by a cut; last boot: %u suppressed, %u queue drops, %u unstored\n",
                cov.evicted, cov.stale, cov.expired, cov.abandoned, cov.resurrected, (unsigned)c.suppressed,
                (unsigned)c.trip_queue_drops, (unsigned)c.unstored_no_space);
    // Coverage: the soak reached the paths it exists for.
    if (steps >= 2000) {
        CHECK(cov.evicted > 0);
        CHECK(cov.stale > 0);
        CHECK(cov.expired > 0);
        CHECK(cov.cuts > 0);
        CHECK(cov.reboots > 0);
    }
}

// ---------------------------------------------------------------------------
// #449 rollback compatibility with 3.17.0 (ctest fixtures, see
// test_fc_compat_v3170.cpp): --write-image, then 3.17.0 reads and writes,
// then --legacy-read.
// ---------------------------------------------------------------------------
Config compat_cfg() {
    Config cfg = small_cfg();
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.quiet_s = 3600;
    return cfg;
}

unsigned long long file_digest(Store& st, uint32_t id, Store::Step* last) {
    std::unique_ptr<Store::Walk> w(new Store::Walk());
    *last = Store::Step::Fail;
    if (!st.dl_begin(id, w.get())) return 0;
    std::vector<uint8_t> buf(kSectorSize);
    uint64_t h = 0;
    for (;;) {
        uint16_t len = 0;
        uint8_t flags = 0;
        *last = st.dl_next(w.get(), buf.data(), &len, &flags);
        if (*last != Store::Step::Chunk) break;
        h = fcstream::digest(h, buf.data(), len);
    }
    return h;
}

// A 3.17.1 region with every new kind of content: a pseudo-code file, a
// two-group file, onset/latest/ledgers, a truncated_no_space close.
int compat_write_image(const char* img, const char* manifest) {
    NorFlash flash(24);
    TestEnv env;
    env.unix_s = 1766400000;
    const Config cfg = compat_cfg();
    Rig rig(&flash, &env, cfg, 1);
    rig.run(40 * 1000, {{10 * 1000, kSiteLockoutSet}});
    drain(rig, 5);
    rig.run(rig.now + 40 * 1000, {{rig.now + 10 * 1000, 12}, {rig.now + 13 * 1000, 9}});
    drain(rig, 5);
    const uint32_t base = base_sectors(cfg);
    for (uint16_t c = 13; c < 31 && rig.st->free_sectors() >= 2 * base; ++c) {
        rig.run(rig.now + 40 * 1000, {{rig.now + 10 * 1000, c}});
        drain(rig, 5);
    }
    rig.noisy = 7;
    rig.run(rig.now + 600 * 1000, every(rig.now / 1000 + 10, 100, 5, 6));
    rig.noisy = 0;
    drain(rig);
    CHECK(rig.st->counters().truncated_no_space == 1);
    FILE* f = std::fopen(manifest, "w");
    CHECK(f != nullptr);
    if (!f) return 1;
    std::fprintf(f, "unix %u\n", env.unix_s);
    auto files = rig.files();
    for (const auto& s : files) {
        CHECK(!s.open && s.fmt == kFmtEpisodes);
        Store::Step last;
        const unsigned long long d = file_digest(*rig.st, s.id, &last);
        CHECK(last == Store::Step::End);
        std::fprintf(f, "%u %u %u %u %u %llx\n", s.id, s.site, (unsigned)s.complete, s.close_reason, s.frames, d);
    }
    std::fclose(f);
    CHECK(fcstream::save_image(img, flash.mem, env.nvs_next));
    std::printf("  wrote %zu files (%u-sector region)\n", files.size(), (unsigned)(flash.mem.size() / kSectorSize));
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

// 3.17.1 after a rollback to 3.17.0 and back: its own files unchanged, the
// 3.17.0 file listed as legacy and whole, and the next trip works.
int compat_legacy_read(const char* img, const char* manifest) {
    std::vector<uint8_t> mem;
    uint32_t next = 0;
    CHECK(fcstream::load_image(img, &mem, &next));
    FILE* mf = std::fopen(manifest, "r");
    CHECK(mf != nullptr);
    if (!mf || mem.empty()) return 1;
    uint32_t unix_s = 0;
    CHECK(std::fscanf(mf, "unix %u\n", &unix_s) == 1);
    std::map<uint32_t, unsigned long long> digests;
    uint32_t id, site, complete, reason, frames;
    unsigned long long d;
    while (std::fscanf(mf, "%u %u %u %u %u %llx\n", &id, &site, &complete, &reason, &frames, &d) == 6) digests[id] = d;
    std::fclose(mf);
    NorFlash flash((uint32_t)(mem.size() / kSectorSize));
    flash.mem = mem;
    TestEnv env;
    env.unix_s = unix_s + 300;
    env.nvs_next = next;
    Rig rig(&flash, &env, compat_cfg(), 0x3171, true, 50);
    auto files = rig.files();
    int legacy = 0, kept = 0;
    for (const auto& f : files) {
        auto it = digests.find(f.id);
        if (it != digests.end()) {
            kept++;
            CHECK(f.fmt == kFmtEpisodes);
            Store::Step last;
            CHECK(file_digest(*rig.st, f.id, &last) == it->second);
            CHECK(last == Store::Step::End);
        } else {
            legacy++;
            CHECK(f.fmt != kFmtEpisodes && f.role == kRoleLegacy && f.complete && f.code_idx == 6);
            Download dl = download(*rig.st, f.id);
            CHECK(dl.last == Store::Step::End && dl.mismatches == 0 && dl.frames == f.frames && dl.frames > 0);
        }
    }
    CHECK(legacy == 1);
    std::printf("  3.17.1 lists %zu files: %d of its own (of %zu), %d legacy\n", files.size(), kept, digests.size(),
                legacy);
    rig.run(rig.now + 60 * 1000, {{rig.now + 25 * 1000, 7}});
    drain(rig);
    bool got = false;
    for (const auto& f : rig.files()) {
        if (f.code_idx == 7 && f.id >= next) {
            got = f.fmt == kFmtEpisodes && f.complete && f.verified;
            Download dl = download(*rig.st, f.id);
            CHECK(dl.last == Store::Step::End && dl.mismatches == 0);
        }
    }
    CHECK(got);
    CHECK(flash.violations == 0);
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "--write-image") == 0) return compat_write_image(argv[2], argv[3]);
    if (argc == 4 && std::strcmp(argv[1], "--legacy-read") == 0) return compat_legacy_read(argv[2], argv[3]);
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
        {"settle closes the open file and clears the limiter", test_settle_closes_open_file_and_clears_limiter},
        {"settle handles trips queued before it", test_settle_handles_trips_queued_before_it},
        {"settle cuts the window after a queued extension", test_settle_cuts_window_after_queued_extension},
        {"settle waits for a trip held by reclaim", test_settle_waits_for_a_trip_held_by_reclaim},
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
        {"overrun resumes at the oldest frame", test_overrun_resumes_at_the_oldest_frame},
        {"a producer drop is a gap at short spacing", test_producer_drop_is_a_gap_at_short_spacing},
        {"bus out leaves a trailing gap", test_bus_out_leaves_a_trailing_gap},
        {"power cut at every op", [] { test_power_cut_sweep(false); }},
        {"power cut at every op, eviction", [] { test_power_cut_sweep(true); }},
        {"p06 flood keeps onset 1-3 and the latest", test_p06_flood_keeps_onset_and_latest},
        {"onset trips in one file", test_onset_trips_in_one_file},
        {"two episodes in one file", test_two_episodes_in_one_file},
        {"a ninth group gets its own file", test_ninth_group_rare_code_gets_own_file},
        {"torn tag and missing ledger", test_torn_tag_and_missing_ledger},
        {"reboot rebuild: unsynced starts a new episode", test_reboot_rebuild_unsynced_starts_new_episode},
        {"valve: threshold, cooldown, markers", test_valve_threshold_cooldown_and_markers},
        {"queue admission saturation", test_queue_admission_saturation},
        {"drop runs: long and short", test_drop_run_long_short_gaps},
        {"a drop run feeds the valve once", test_drop_run_feeds_valve_once},
        {"protected set full: ledger only", test_protected_set_full_many_codes_ledger_only},
        {"extension at the protected boundary truncates", test_extension_at_protected_boundary_truncates},
        {"pressure order", test_pressure_order},
        {"shared file veto holds", test_shared_file_veto_holds},
        {"fairness at the byte limit", [] { fairness_run(false); }},
        {"fairness at the 256-file limit", [] { fairness_run(true); }},
        {"expiry with the hard exception", test_expiry_with_hard_exception},
        {"pseudo-codes survive a p06 flood", test_pseudo_codes_survive_p06_flood},
        {"state triggers", test_state_triggers},
        {"freeze protection is not a trigger", test_freeze_protection_is_not_a_trigger},
        {"mixed format rollback order", test_mixed_format_rollback_order},
        {"base_sectors bounds the packer", test_base_sectors_bounds_packer},
        {"six buckets fit at the default config", test_six_bucket_default_workload_fits},
        {"latest swap: cut at every op", [] { test_swap_cut_sweep(false); }},
        {"latest swap recovery: cut at every op", [] { test_swap_cut_sweep(true); }},
        {"review 1: never complete before read-back", test_never_complete_before_readback},
        {"review 1: read-back checks sector headers", test_readback_checks_sector_headers},
        {"review 2: reserve evicts until room", test_reserve_evicts_until_room},
        {"review 2: payer by owned sectors", test_payer_uses_owned_sectors},
        {"review 3: legacy secondary never split", test_legacy_secondary_never_split},
        {"review 4: first extension append truncates", test_first_extension_append_truncates},
        {"re-review 2: trailing GAP without frames truncates", test_trailing_gap_without_frames_truncates},
        {"re-review 3: cancelled ledger append retried", test_cancelled_ledger_append_retried},
        {"review 5: concurrent producers", test_concurrent_producers},
        {"review 6: failed ledger append not reported", test_failed_ledger_append_not_reported},
        {"review 6: abandoned capture counts unstored", test_abandoned_capture_counts_unstored},
#ifndef FC_OLD
        {"review 7: episode totals exact union", test_episode_totals_exact_union},
#endif
        {"pseudo-codes log no user event", test_pseudo_codes_log_no_user_event},
        {"randomized soak", test_randomized_soak},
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
