/*
 * #461 stage 1 host harness: the real main/nvs_guard.cpp and the vendored
 * components/nvs_flash on the IDF Linux target (esp_partition emulator).
 *
 * One case per process (NVS_CASE env var), so every case is a fresh "boot"
 * with fresh guard state and a blank emulated flash. run_tests.sh runs them.
 *
 * Fixtures are made by the real IDF NVS: keys are written until garbage
 * collection erases its first victim page. The erase seam copies the
 * partition at that instant (victim marked FREEING, its live items already
 * copied to the new page) and fails the erase. Torn-erase masks are applied to
 * copies of those bytes. An independent oracle (every value the test wrote,
 * per key, in order) checks what the rescue store returns.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <string>
#include <vector>

#include "esp_err.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "nvs_guard.h"
#include "nvs_partition.hpp"
#include "nvs_raw_scan.h"

#include <time.h>

// esp_timer is header-only on the Linux target.
extern "C" int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

// ---------------------------------------------------------------------------
// Flash seams (-Wl,--wrap)
// ---------------------------------------------------------------------------

extern "C" {
esp_err_t __real_esp_partition_erase_range(const esp_partition_t* p, size_t off, size_t len);
esp_err_t __real_esp_partition_read_raw(const esp_partition_t* p, size_t off, void* dst, size_t len);
esp_err_t __real_esp_partition_write(const esp_partition_t* p, size_t off, const void* src, size_t len);
esp_err_t __real_esp_partition_write_raw(const esp_partition_t* p, size_t off, const void* src,
                                         size_t len);
}

namespace {

struct Seam {
    // Counters for the "nvs" partition (programs and erases since reset).
    size_t writes = 0;
    size_t erases = 0;
    // GC capture.
    bool capture_armed = false;
    bool captured = false;
    size_t victim_off = 0;
    std::vector<uint8_t> image;
    // Erase-verify injection on "scratch".
    int erase_calls = 0;
    int dirty_attempts = 0;      // first N erases leave a non-FF byte at dirty_off
    size_t dirty_off = 0;
    esp_err_t erase_err = ESP_OK;
    esp_err_t read_err = ESP_OK;
};
Seam g;

bool is_nvs(const esp_partition_t* p) { return p && strcmp(p->label, "nvs") == 0; }
bool is_scratch(const esp_partition_t* p) { return p && strcmp(p->label, "scratch") == 0; }

}  // namespace

extern "C" esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t* p, size_t off, size_t len)
{
    if (is_nvs(p)) {
        if (g.capture_armed) {
            if (!g.captured) {
                g.captured = true;
                g.victim_off = off;
                g.image.resize(p->size);
                __real_esp_partition_read_raw(p, 0, g.image.data(), p->size);
            }
            return ESP_FAIL;  // "power lost": nothing more reaches flash
        }
        ++g.erases;
    }
    if (is_scratch(p)) {
        ++g.erase_calls;
        if (g.erase_err != ESP_OK) return g.erase_err;
    }
    return __real_esp_partition_erase_range(p, off, len);
}

extern "C" esp_err_t __wrap_esp_partition_read_raw(const esp_partition_t* p, size_t off, void* dst,
                                                   size_t len)
{
    if (is_scratch(p) && g.read_err != ESP_OK) return g.read_err;
    esp_err_t err = __real_esp_partition_read_raw(p, off, dst, len);
    if (err == ESP_OK && is_scratch(p) && g.erase_calls <= g.dirty_attempts && g.dirty_off >= off &&
        g.dirty_off < off + len) {
        static_cast<uint8_t*>(dst)[g.dirty_off - off] = 0x00;
    }
    return err;
}

extern "C" esp_err_t __wrap_esp_partition_write(const esp_partition_t* p, size_t off, const void* src,
                                                size_t len)
{
    if (is_nvs(p)) {
        if (g.capture_armed && g.captured) return ESP_FAIL;  // after the cut
        ++g.writes;
    }
    return __real_esp_partition_write(p, off, src, len);
}

extern "C" esp_err_t __wrap_esp_partition_write_raw(const esp_partition_t* p, size_t off,
                                                    const void* src, size_t len)
{
    if (is_nvs(p)) {
        if (g.capture_armed && g.captured) return ESP_FAIL;  // after the cut
        ++g.writes;
    }
    return __real_esp_partition_write_raw(p, off, src, len);
}

// ---------------------------------------------------------------------------
// Test helpers
// ---------------------------------------------------------------------------

namespace {

int g_fail = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            ++g_fail;                                                       \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);          \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

const esp_partition_t* nvs_part()
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
}

std::vector<uint8_t> read_flash()
{
    const esp_partition_t* p = nvs_part();
    std::vector<uint8_t> v(p->size);
    __real_esp_partition_read_raw(p, 0, v.data(), v.size());
    return v;
}

void write_flash(const std::vector<uint8_t>& img)
{
    const esp_partition_t* p = nvs_part();
    __real_esp_partition_erase_range(p, 0, p->size);
    __real_esp_partition_write_raw(p, 0, img.data(), img.size());
}

// Oracle: every value written per (ns, key), oldest first. 's' = string, 'b' = blob.
struct Oracle {
    struct Item {
        char type;
        std::vector<std::string> history;  // every attempt, oldest first
        int committed = -1;                 // index of the last attempt that returned ESP_OK
    };
    std::map<std::string, Item> items;  // "ns/key"

    esp_err_t set(const char* ns, const char* key, char type, const std::string& v)
    {
        nvs_handle_t h;
        esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
        if (err != ESP_OK) return err;
        err = type == 's' ? nvs_set_str(h, key, v.c_str()) : nvs_set_blob(h, key, v.data(), v.size());
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
        // Recorded even on failure: a torn write may or may not have landed.
        Item& it = items[std::string(ns) + "/" + key];
        it.type = type;
        it.history.push_back(v);
        if (err == ESP_OK) it.committed = static_cast<int>(it.history.size()) - 1;
        return err;
    }
};

struct Verdict {
    int current = 0, stale = 0, absent = 0, wrong = 0;
};

// Reads every oracle key from the mounted store. A value must be the latest
// written, an older written one (the accepted stale risk) or absent; anything
// else (a corrupt value) is wrong.
Verdict check_oracle(const Oracle& o, bool verbose)
{
    Verdict v;
    for (const auto& [name, it] : o.items) {
        const size_t slash = name.find('/');
        const std::string ns = name.substr(0, slash), key = name.substr(slash + 1);
        nvs_handle_t h;
        std::string got;
        bool found = false;
        if (nvs_open(ns.c_str(), NVS_READONLY, &h) == ESP_OK) {
            size_t len = 0;
            esp_err_t err = it.type == 's' ? nvs_get_str(h, key.c_str(), nullptr, &len)
                                           : nvs_get_blob(h, key.c_str(), nullptr, &len);
            if (err == ESP_OK) {
                got.resize(len);
                err = it.type == 's' ? nvs_get_str(h, key.c_str(), got.data(), &len)
                                     : nvs_get_blob(h, key.c_str(), got.data(), &len);
                if (it.type == 's' && len > 0) got.resize(len - 1);
                found = err == ESP_OK;
                if (!found) {
                    ++v.wrong;
                    printf("  read error %s: %s\n", name.c_str(), esp_err_to_name(err));
                }
            } else if (err != ESP_ERR_NVS_NOT_FOUND) {
                ++v.wrong;
                printf("  lookup error %s: %s\n", name.c_str(), esp_err_to_name(err));
            }
            nvs_close(h);
        }
        if (!found && it.committed < 0) {
            ++v.current;  // never committed, so absent is right
            continue;
        }
        if (!found) {
            ++v.absent;
            if (verbose) printf("  absent %s\n", name.c_str());
            continue;
        }
        // Current: the last committed value, or a later attempt that failed at
        // the cut but may have landed. Stale: an older committed value.
        int match = -1;
        for (int j = static_cast<int>(it.history.size()) - 1; j >= 0 && match < 0; --j) {
            if (it.history[j] == got) match = j;
        }
        if (match >= 0 && match >= it.committed) {
            ++v.current;
            continue;
        }
        if (match >= 0) {
            ++v.stale;
            if (verbose) printf("  stale %s\n", name.c_str());
        } else {
            ++v.wrong;
            printf("  WRONG value for %s (%zu bytes)\n", name.c_str(), got.size());
        }
    }
    printf("  oracle: %d current, %d stale, %d absent, %d wrong (of %zu)\n", v.current, v.stale,
           v.absent, v.wrong, o.items.size());
    return v;
}

std::string hexstr(size_t n, unsigned seed)
{
    static const char d[] = "0123456789abcdef";
    std::string s(n, '0');
    for (size_t i = 0; i < n; ++i) s[i] = d[(seed * 2654435761u + i * 40503u) >> 7 & 15];
    return s;
}

std::string blob_pattern(size_t n, unsigned seed)
{
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 31 + seed * 7) & 0xff);
    return s;
}

// Writes the settings a real unit has, plus a multi-chunk blob and churn, until
// GC erases its first victim. Leaves the captured image in g.image.
void build_gc_fixture(Oracle& o, bool bad_wifi)
{
    CHECK(nvs_flash_init() == ESP_OK, "fresh init");
    CHECK(o.set("auth", "username", 's', "admin") == ESP_OK, "auth");
    CHECK(o.set("auth", "pass_hash", 'b', blob_pattern(32, 1)) == ESP_OK, "auth");
    CHECK(o.set("auth", "api_key", 's', hexstr(32, 2)) == ESP_OK, "auth");
    CHECK(o.set("wifi_creds", "ssid", 's', bad_wifi ? "" : "bench-ap") == ESP_OK, "wifi");
    CHECK(o.set("wifi_creds", "password", 's', "correct horse") == ESP_OK, "wifi");
    CHECK(o.set("big", "blob", 'b', blob_pattern(6000, 3)) == ESP_OK, "blob");
    for (int i = 0; i < 8; ++i) {
        char k[16];
        snprintf(k, sizeof(k), "p%d", i);
        CHECK(o.set("prefs", k, 's', "pref-" + std::to_string(i)) == ESP_OK, "prefs");
    }

    g.capture_armed = true;
    for (unsigned i = 0; i < 100000 && !g.captured; ++i) {
        char k[16];
        snprintf(k, sizeof(k), "k%u", i % 40);
        const esp_err_t e = o.set("fill", k, 's', "v" + std::to_string(i) + "-" + hexstr(48, i));
        if (e != ESP_OK && !g.captured) {
            printf("  churn write %u failed before any GC erase: %s\n", i, esp_err_to_name(e));
            break;
        }
        if (i % 16 == 5) {
            // Long-lived keys on every page, so the GC victim still holds live
            // items that GC must copy (the case that can end with no free page).
            char pk[16];
            snprintf(pk, sizeof(pk), "s%u", i);
            o.set("keep", pk, 's', "keep-" + std::to_string(i));
        }
        // No blob rewrites here: they leave whole pages erased, and GC picks a
        // page with no live items first (that tear leaves a free page and IDF
        // mounts it normally; see freeing_is_repaired).
    }
    g.capture_armed = false;
    CHECK(g.captured, "GC never erased a victim");
    nvs_flash_deinit();
    const nvs_raw::PageSummary ps = nvs_raw::summarize(g.image.data(), g.image.size());
    printf("  GC victim page %zu captured: %" PRIu32 " uninit, %" PRIu32 " active, %" PRIu32
           " full, %" PRIu32 " freeing\n",
           g.victim_off / 4096, ps.uninitialized, ps.active, ps.full, ps.freeing);
    // The victim held live items, so GC had already opened the last free page.
    CHECK(ps.uninitialized == 0 && ps.freeing == 1, "fixture is not the no-free-page shape");
}

uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
void wr32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

enum class Tear { State, Bitmap, Data };

std::vector<uint8_t> tear(std::vector<uint8_t> img, size_t victim_off, Tear t)
{
    uint8_t* pg = img.data() + victim_off;
    CHECK(rd32(pg) == nvs_raw::kPageFreeing, "victim state 0x%08" PRIx32, rd32(pg));
    // A partial erase only sets bits: FREEING (..F8) reads back as FULL (..FC).
    wr32(pg, nvs_raw::kPageFull);
    if (t == Tear::Bitmap) {
        // First 64 entry states (2 bits each) read EMPTY again.
        memset(pg + nvs_raw::kEntryTableOffset, 0xff, 16);
    } else if (t == Tear::Data) {
        // Entries 0..39: high nibble of the CRC and of a key byte set to 1s.
        for (int e = 0; e < 40; ++e) {
            uint8_t* en = pg + nvs_raw::kEntryDataOffset + e * nvs_raw::kEntrySize;
            en[4] |= 0xf0;
            en[9] |= 0xf0;
        }
    }
    return img;
}

// Boots the guard on `img` and checks the stage 1 promises. Returns the oracle verdict.
Verdict boot_rescue(const std::vector<uint8_t>& img, const Oracle& o, nvs_store_mode_t want_mode,
                    nvs_guard_reason_t want_reason)
{
    write_flash(img);
    g.writes = g.erases = 0;
    nvs_guard_init();
    const size_t init_writes = g.writes, init_erases = g.erases;
    printf("  mode %s, reason %s; flash ops in failed init: %zu programs, %zu erases\n",
           nvs_guard_mode_key(nvs_guard_mode()), nvs_guard_reason_key(nvs_guard_reason()),
           init_writes, init_erases);
    CHECK(nvs_guard_mode() == want_mode, "mode %s", nvs_guard_mode_key(nvs_guard_mode()));
    CHECK(nvs_guard_reason() == want_reason, "reason %s", nvs_guard_reason_key(nvs_guard_reason()));
    CHECK(!nvs_guard_persistent(), "rescue must not be persistent");

    // The export source is the flash as the failed mount left it, and flash
    // never changes after that.
    const std::vector<uint8_t> after_init = read_flash();
    size_t snap_len = 0;
    const uint8_t* snap = nvs_guard_snapshot(&snap_len);
    CHECK(snap != nullptr && snap_len == after_init.size() &&
              memcmp(snap, after_init.data(), snap_len) == 0,
          "snapshot differs from flash");
    CHECK(init_erases == 0, "the firmware erased the settings partition");

    const nvs_guard_metrics_t* m = nvs_guard_metrics();
    printf("  metrics: total %" PRIu32 " us, snapshot %" PRIu32 " us, mount %" PRIu32
           " us, PSRAM kept %" PRIu32 " B, lost %" PRIu32 ", groups reset %" PRIu32 "\n",
           m->total_us, m->snapshot_us, m->mount_us, m->psram_retained, nvs_guard_lost_count(),
           nvs_guard_dropped_group_count());
    for (uint32_t i = 0; i < nvs_guard_lost_name_count(); ++i) {
        printf("  not loaded: %s\n", nvs_guard_lost_name(i));
    }

    Verdict v = check_oracle(o, false);

    // 1,000 writes (enough to garbage-collect inside the RAM store) reach RAM only.
    g.writes = g.erases = 0;
    if (nvs_guard_has_store()) {
        nvs_handle_t h;
        CHECK(nvs_open("churn", NVS_READWRITE, &h) == ESP_OK, "open in RAM store");
        int ok = 0;
        for (int i = 0; i < 1000; ++i) {
            char k[16];
            snprintf(k, sizeof(k), "c%d", i % 30);
            const std::string val = hexstr(100, i);
            if (nvs_set_str(h, k, val.c_str()) == ESP_OK && nvs_commit(h) == ESP_OK) ++ok;
        }
        nvs_close(h);
        CHECK(ok == 1000, "%d of 1000 RAM writes succeeded", ok);
    }
    CHECK(g.writes == 0 && g.erases == 0, "flash touched after the rescue: %zu programs, %zu erases",
          g.writes, g.erases);
    CHECK(read_flash() == after_init, "flash bytes changed after the rescue");
    return v;
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

void case_flash_ok()
{
    Oracle o;
    CHECK(nvs_flash_init() == ESP_OK, "init");
    o.set("auth", "username", 's', "admin");
    o.set("prefs", "p0", 's', "x");
    nvs_flash_deinit();
    nvs_guard_init();
    CHECK(nvs_guard_mode() == NVS_STORE_FLASH, "mode");
    CHECK(nvs_guard_persistent(), "persistent");
    size_t n = 1;
    CHECK(nvs_guard_snapshot(&n) == nullptr && n == 0, "no snapshot in FLASH mode");
    CHECK(nvs_guard_metrics()->psram_retained == 0, "no PSRAM in FLASH mode");
    Verdict v = check_oracle(o, true);
    CHECK(v.current == 2 && v.wrong == 0, "values");
}

void case_torn(Tear t, const char* name)
{
    Oracle o;
    build_gc_fixture(o, false);
    std::vector<uint8_t> img = tear(g.image, g.victim_off, t);
    printf("  tear: %s\n", name);
    Verdict v = boot_rescue(img, o, NVS_STORE_RAM, NVS_GUARD_REASON_NO_FREE_PAGES);
    CHECK(v.wrong == 0, "a corrupt value was served");
    CHECK(nvs_guard_dropped_group_count() == 0, "a valid critical group was reset");
    if (t == Tear::State) {
        // Every live item on the victim was already copied, so nothing is lost.
        CHECK(v.absent == 0 && v.stale == 0, "state-only tear lost or aged data");
    }
    // Critical settings must come through as written.
    nvs_handle_t h;
    char user[16] = {};
    size_t len = sizeof(user);
    CHECK(nvs_open("auth", NVS_READONLY, &h) == ESP_OK && nvs_get_str(h, "username", user, &len) == ESP_OK &&
              strcmp(user, "admin") == 0,
          "auth username");
    nvs_close(h);
}

void case_stock_no_free_pages()
{
    // The same torn image on the stock path: IDF refuses it (this is the error
    // 3.18 and older answer with a blind erase).
    Oracle o;
    build_gc_fixture(o, false);
    write_flash(tear(g.image, g.victim_off, Tear::State));
    const nvs_raw::PageSummary ps = nvs_raw::summarize(g.image.data(), g.image.size());
    printf("  captured image: %" PRIu32 " pages, %" PRIu32 " uninit, %" PRIu32 " active, %" PRIu32
           " full, %" PRIu32 " freeing, %" PRIu32 " bad\n",
           ps.pages, ps.uninitialized, ps.active, ps.full, ps.freeing, ps.bad_header);
    esp_err_t err = nvs_flash_init();
    nvs_stats_t st = {};
    nvs_get_stats(nullptr, &st);
    printf("  stock nvs_flash_init: %s (entries used %zu free %zu total %zu)\n", esp_err_to_name(err),
           st.used_entries, st.free_entries, st.total_entries);
    CHECK(err == ESP_ERR_NVS_NO_FREE_PAGES, "stock mount: %s", esp_err_to_name(err));
}

void case_freeing_is_repaired()
{
    // Control: without the tear (victim still FREEING) IDF finishes the GC
    // itself on the next mount. FLASH mode, repairs allowed, nothing lost.
    Oracle o;
    build_gc_fixture(o, false);
    write_flash(g.image);
    nvs_guard_init();
    CHECK(nvs_guard_mode() == NVS_STORE_FLASH, "mode %s", nvs_guard_mode_key(nvs_guard_mode()));
    Verdict v = check_oracle(o, false);
    CHECK(v.wrong == 0 && v.absent == 0 && v.stale == 0, "repaired store values");
}

void case_bad_wifi_group()
{
    Oracle o;
    build_gc_fixture(o, true);
    Verdict v = boot_rescue(tear(g.image, g.victim_off, Tear::State), o, NVS_STORE_RAM,
                            NVS_GUARD_REASON_NO_FREE_PAGES);
    CHECK(v.wrong == 0, "wrong values");
    CHECK(nvs_guard_dropped_group_count() == 1 && strcmp(nvs_guard_dropped_group(0), "wifi") == 0,
          "wifi group reset");
    nvs_handle_t h;
    size_t len = 0;
    CHECK(nvs_open("wifi_creds", NVS_READONLY, &h) == ESP_OK, "open wifi_creds");
    CHECK(nvs_get_str(h, "ssid", nullptr, &len) == ESP_ERR_NVS_NOT_FOUND, "ssid cleared");
    CHECK(nvs_get_str(h, "password", nullptr, &len) == ESP_ERR_NVS_NOT_FOUND, "password cleared with it");
    nvs_close(h);
    CHECK(nvs_open("auth", NVS_READONLY, &h) == ESP_OK && nvs_get_str(h, "username", nullptr, &len) == ESP_OK,
          "auth group kept");
    nvs_close(h);
}

void case_new_version()
{
    Oracle o;
    CHECK(nvs_flash_init() == ESP_OK, "init");
    o.set("auth", "username", 's', "admin");
    o.set("prefs", "p0", 's', "x");
    nvs_flash_deinit();
    std::vector<uint8_t> img = read_flash();
    CHECK(nvs_raw::make_newer_version(img.data(), img.size()), "make newer");
    boot_rescue(img, o, NVS_STORE_DEGRADED, NVS_GUARD_REASON_NEW_VERSION);
    CHECK(nvs_guard_new_version(), "new_version flag");
    CHECK(nvs_guard_has_store(), "blank store");
    CHECK(read_flash() == img, "flash differs from the newer-format image");
    nvs_handle_t h;
    size_t len = 0;
    esp_err_t err = nvs_open("auth", NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_str(h, "username", nullptr, &len);
        nvs_close(h);
    }
    CHECK(err == ESP_ERR_NVS_NOT_FOUND, "defaults store must not have the saved username: %s",
          esp_err_to_name(err));
}

void case_bad_header_crc()
{
    // A page with a bad header CRC: IDF's normal mount handles it (repairs are
    // allowed). The unit stays in FLASH mode and never serves a corrupt value.
    Oracle o;
    CHECK(nvs_flash_init() == ESP_OK, "init");
    for (int i = 0; i < 300; ++i) {
        char k[16];
        snprintf(k, sizeof(k), "k%d", i % 60);
        o.set("fill", k, 's', hexstr(40, i));
    }
    nvs_flash_deinit();
    std::vector<uint8_t> img = read_flash();
    img[28] ^= 0x01;  // page 0 header CRC
    write_flash(img);
    nvs_guard_init();
    CHECK(nvs_guard_mode() == NVS_STORE_FLASH, "mode %s", nvs_guard_mode_key(nvs_guard_mode()));
    Verdict v = check_oracle(o, false);
    CHECK(v.wrong == 0, "corrupt value served");
}

// ---------------------------------------------------------------------------
// Vendored erase-verify fix (components/nvs_flash/src/nvs_partition.cpp)
// ---------------------------------------------------------------------------

void ev_case(const char* name, int dirty_attempts, size_t dirty_off, esp_err_t erase_err,
             esp_err_t read_err, esp_err_t want, int want_erases)
{
    const esp_partition_t* p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "scratch");
    nvs::NVSPartition part(p);
    g.erase_calls = 0;
    g.dirty_attempts = dirty_attempts;
    g.dirty_off = dirty_off;
    g.erase_err = erase_err;
    g.read_err = read_err;
    esp_err_t err = part.erase_range(0, 4096);
    g.dirty_attempts = 0;
    g.erase_err = g.read_err = ESP_OK;
    printf("  %-34s -> %s after %d erases\n", name, esp_err_to_name(err), g.erase_calls);
    CHECK(err == want, "%s: got %s, want %s", name, esp_err_to_name(err), esp_err_to_name(want));
    CHECK(g.erase_calls == want_erases, "%s: %d erases, want %d", name, g.erase_calls, want_erases);
}

void case_erase_verify()
{
    const int n = CONFIG_NVS_FLASH_ERASE_ATTEMPTS;
    ev_case("clean", 0, 0, ESP_OK, ESP_OK, ESP_OK, 1);
    for (size_t off : {size_t{0}, size_t{31}, size_t{32}, size_t{2048}, size_t{4064}, size_t{4095}}) {
        char name[48];
        snprintf(name, sizeof(name), "persistent non-FF at %zu", off);
        ev_case(name, 1000, off, ESP_OK, ESP_OK, ESP_ERR_NOT_FINISHED, n);
    }
    ev_case("non-FF at 0 on attempt 1 only", 1, 0, ESP_OK, ESP_OK, ESP_OK, 2);
    ev_case("erase error", 0, 0, ESP_ERR_INVALID_RESPONSE, ESP_OK, ESP_ERR_INVALID_RESPONSE, n);
    ev_case("read error", 0, 0, ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_TIMEOUT, n);
}

struct Case {
    const char* name;
    void (*fn)();
};

const Case kCases[] = {
    {"flash_ok", case_flash_ok},
    {"stock_no_free_pages", case_stock_no_free_pages},
    {"freeing_is_repaired", case_freeing_is_repaired},
    {"torn_state", [] { case_torn(Tear::State, "state word FREEING -> FULL"); }},
    {"torn_bitmap", [] { case_torn(Tear::Bitmap, "state + 64 entry states back to EMPTY"); }},
    {"torn_data", [] { case_torn(Tear::Data, "state + 40 entries partly 1s"); }},
    {"bad_wifi_group", case_bad_wifi_group},
    {"new_version", case_new_version},
    {"bad_header_crc", case_bad_header_crc},
    {"erase_verify", case_erase_verify},
};

}  // namespace

extern "C" void app_main(void)
{
    const char* want = getenv("NVS_CASE");
    if (want == nullptr || strcmp(want, "list") == 0) {
        for (const Case& c : kCases) printf("%s\n", c.name);
        exit(want ? 0 : 2);
    }
    for (const Case& c : kCases) {
        if (strcmp(c.name, want) == 0) {
            printf("case %s\n", c.name);
            c.fn();
            printf("%s %s\n", g_fail ? "FAILED" : "PASSED", c.name);
            fflush(stdout);
            exit(g_fail ? 1 : 0);
        }
    }
    printf("unknown case %s\n", want);
    exit(2);
}
