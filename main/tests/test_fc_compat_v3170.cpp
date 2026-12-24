// Rollback compatibility (#449): the 3.17.0 fault-capture store, vendored
// unchanged in compat_v3170/, reads a region written by 3.17.1 and writes to
// it. Driven by ctest fixtures:
//
//   fc_compat_write        test_fault_capture --write-image   (3.17.1 writes)
//   fc_compat_3170         this binary                         (3.17.0 reads, then writes)
//   fc_compat_legacy_read  test_fault_capture --legacy-read   (3.17.1 reads both)
//
// usage: test_fc_compat_v3170 <v2.img> <manifest> <legacy.img>
//
// Checks: the scan with the gate closed writes nothing; every 3.17.1 file is
// listed with its site, frame count and payload digest; complete is what
// 3.17.0 can know (post-window closes only: a truncated_no_space close reads
// as incomplete); pseudo-code sites land in the Unknown bucket; then 3.17.0
// opens the gate, captures a trip and the image is handed back.

#include "fault_capture_format.h"
#include "fault_capture_ring.h"
#include "fault_capture_store.h"
#include "fc_test_stream.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

using namespace fc;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            ++g_failures;                                                  \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                  \
    } while (0)

namespace {

struct MemFlash : Flash {
    std::vector<uint8_t> mem;
    long ops = 0;
    bool read(uint32_t off, void* dst, size_t n) override {
        if (off + n > mem.size()) return false;
        std::memcpy(dst, mem.data() + off, n);
        return true;
    }
    bool write(uint32_t off, const void* src, size_t n) override {
        if (off + n > mem.size()) return false;
        ops++;
        const uint8_t* s = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < n; ++i) mem[off + i] &= s[i];
        return true;
    }
    bool erase_sector(uint32_t sector) override {
        if ((size_t)(sector + 1) * kSectorSize > mem.size()) return false;
        ops++;
        std::memset(mem.data() + (size_t)sector * kSectorSize, 0xFF, kSectorSize);
        return true;
    }
};

// 3.17.0's environment: the MaconFaultId bucket, Unknown (32) for anything
// it does not know, which is every pseudo-code site.
struct Env3170 : Env {
    uint32_t unix_s = 0;
    uint32_t next = 0;
    uint32_t unix_now() override { return unix_s; }
    uint32_t load_next_id() override { return next; }
    bool store_next_id(uint32_t n) override {
        next = n;
        return true;
    }
    uint8_t code_idx(uint16_t site) override { return site < 32 ? (uint8_t)site : 32; }
    const char* fw_version() override { return "3.17.0"; }
};

struct Entry {
    uint32_t id, site, complete, close_reason, frames;
    unsigned long long digest;
};

bool load_manifest(const char* path, std::vector<Entry>* out, uint32_t* unix_s) {
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    if (std::fscanf(f, "unix %u\n", unix_s) != 1) {
        std::fclose(f);
        return false;
    }
    Entry e;
    while (std::fscanf(f, "%u %u %u %u %u %llx\n", &e.id, &e.site, &e.complete, &e.close_reason, &e.frames,
                       &e.digest) == 6) {
        out->push_back(e);
    }
    std::fclose(f);
    return true;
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

void* alloc(size_t n) { return std::calloc(1, n); }

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::printf("usage: %s <v2.img> <manifest> <legacy.img>\n", argv[0]);
        return 2;
    }
    MemFlash flash;
    Env3170 env;
    uint32_t next_id = 0;
    std::vector<Entry> man;
    if (!fcstream::load_image(argv[1], &flash.mem, &next_id) || !load_manifest(argv[2], &man, &env.unix_s)) {
        std::printf("cannot read %s / %s\n", argv[1], argv[2]);
        return 2;
    }
    env.next = next_id;
    const uint32_t sectors = (uint32_t)(flash.mem.size() / kSectorSize);
    std::unique_ptr<RingSlot[]> slots(new RingSlot[512]);
    FrameRing ring;
    ring.init(slots.get(), 512);
    std::unique_ptr<Store> st(new Store());
    Config cfg;
    cfg.pre_s = 8;
    cfg.post_s = 8;
    cfg.keyframe_s = 10;
    cfg.flush_bytes = 256;
    cfg.flush_age_ms = 3000;
    CHECK(st->init(&flash, &env, &ring, cfg, sectors, 0x3170, alloc));
    uint64_t now = 1000;
    st->scan(now);
    CHECK(st->scanned());
    CHECK(flash.ops == 0);   // a closed gate never writes, whatever it found

    std::vector<FileSummary> files(kMaxFiles);
    files.resize(st->list(files.data(), files.size()));
    std::printf("  3.17.0 lists %zu files (manifest %zu)\n", files.size(), man.size());
    CHECK(files.size() == man.size());
    int pseudo = 0, truncated = 0;
    for (const Entry& e : man) {
        const FileSummary* f = nullptr;
        for (const auto& s : files) {
            if (s.id == e.id) f = &s;
        }
        CHECK(f != nullptr);
        if (!f) {
            std::printf("  missing id %u\n", e.id);
            continue;
        }
        CHECK(f->site == e.site);
        CHECK(f->frames == e.frames);
        CHECK(f->close_reason == e.close_reason);
        CHECK(f->complete == (e.complete && e.close_reason == kClosePostDone));
        CHECK(!f->damaged);
        if (e.site >= 0x8000) {
            CHECK(f->code_idx == 32);
            pseudo++;
        }
        truncated += e.close_reason == 7;
        Store::Step last;
        const unsigned long long d = file_digest(*st, e.id, &last);
        CHECK(last == Store::Step::End);
        CHECK(d == e.digest);
        if (d != e.digest) std::printf("  id %u: digest %llx, manifest %llx\n", e.id, d, e.digest);
    }
    CHECK(pseudo > 0);
    CHECK(truncated > 0);

    // 3.17.0 runs on it: a P06 trip is captured as 3.17.0 writes it. The
    // 3.17.1 image is full of files 3.17.0 also protects (each is its code's
    // newest), where 3.17.0 drops a trip rather than evict; 16 erased sectors
    // past the end give it room. The 3.17.1 files are not touched.
    flash.mem.resize(flash.mem.size() + 16 * kSectorSize, 0xFF);
    st.reset(new Store());
    CHECK(st->init(&flash, &env, &ring, cfg, sectors + 16, 0x3170, alloc));
    st->scan(now);
    CHECK(flash.ops == 0);
    st->open_gate(now);
    uint16_t regs[fcstream::kRegs];
    uint32_t new_id = 0;
    for (int s = 0; s < 120; ++s) {
        now += 1000;
        fcstream::fill_frame(now, regs);
        ring.push(now, 3, true, 0, fcstream::kRegs, regs);
        if (s == 20) st->trip(6, now, env.unix_s);
        for (int i = 0; i < 50; ++i) {
            if (st->service(now + (uint64_t)i * 20) >= 1000) break;
        }
        env.unix_s++;
    }
    st->shutdown(now, 4000);
    files.resize(kMaxFiles);
    files.resize(st->list(files.data(), files.size()));
    for (const auto& s : files) {
        if (s.id >= next_id && s.code_idx == 6) new_id = s.id;
    }
    CHECK(new_id != 0);
    {
        const Counters& k = st->counters();
        std::printf("  3.17.0 counters: opened %u dropped %u suppressed %u evictions %u reclaim waits %u op_errors %u read_errors %u ops %ld\n", (unsigned)k.opened, (unsigned)k.dropped, (unsigned)k.suppressed, (unsigned)k.early_evictions, (unsigned)k.reclaim_waits, (unsigned)k.op_errors, (unsigned)k.read_errors, flash.ops);
    }
    for (const auto& s : files) {
        if (s.id == new_id) CHECK(s.complete && s.kind == kFileFull);
    }
    std::printf("  3.17.0 wrote file %u (%zu files now)\n", new_id, files.size());
    CHECK(fcstream::save_image(argv[3], flash.mem, env.next));
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
