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
#include "arctic_nvs_ram.h"
#include "nvs_partition_manager.hpp"
#include "nvs_storage.hpp"
#include "psa/crypto.h"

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
esp_err_t __real_nvs_flash_init(void);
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
    // Mount boundary (nvs_flash_init returning). Ops before it are IDF's own
    // mount repairs (allowed); the counters restart there, so any op counted
    // afterwards came from the firmware.
    bool at_boundary = false;
    size_t idf_writes = 0, idf_erases = 0;
    std::vector<uint8_t> boundary_image;
    esp_err_t init_err = ESP_OK;  // forced mount result (generic mount error case)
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

extern "C" esp_err_t __wrap_nvs_flash_init(void)
{
    esp_err_t err = __real_nvs_flash_init();
    if (err == ESP_OK && g.init_err != ESP_OK) {
        nvs_flash_deinit();  // a failed mount leaves nothing registered
        err = g.init_err;
    }
    g.at_boundary = true;
    g.idf_writes = g.writes;
    g.idf_erases = g.erases;
    g.writes = g.erases = 0;
    const esp_partition_t* p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
    g.boundary_image.resize(p->size);
    __real_esp_partition_read_raw(p, 0, g.boundary_image.data(), p->size);
    return err;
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

// Test-only EC P-256 pairs (generated for this harness, never used anywhere
// else). Stored without a trailing NUL, as an upload may store them.
const char kKeyA[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIMnBR+JVjo0n09u3TehpfuL3GgEOK6yw4DwWZ5F/THS8oAoGCCqGSM49
AwEHoUQDQgAEcpkHudnHsMRjNcovolo9TMq/BmKOG1/QYYUT0D7l5lA/wqayFmWW
VD/kWHiLq24eaqFiQJ55yaLtVUMsbRCmOg==
-----END EC PRIVATE KEY-----
)";
const char kCertA[] = R"(-----BEGIN CERTIFICATE-----
MIIBizCCATGgAwIBAgIUMX+2xlEHPlU4CSMLbfxWJUT6FXYwCgYIKoZIzj0EAwIw
GjEYMBYGA1UEAwwPbnZzLWhvc3QtdGVzdC1hMCAXDTI2MTIzMTIxNTQyMFoYDzIx
MjYxMjA3MjE1NDIwWjAaMRgwFgYDVQQDDA9udnMtaG9zdC10ZXN0LWEwWTATBgcq
hkjOPQIBBggqhkjOPQMBBwNCAARymQe52cewxGM1yi+iWj1Myr8GYo4bX9BhhRPQ
PuXmUD/CprIWZZZUP+RYeIurbh5qoWJAnnnJou1VQyxtEKY6o1MwUTAdBgNVHQ4E
FgQUOwr5dk7TxoUKUxupb/JWd8WT9yswHwYDVR0jBBgwFoAUOwr5dk7TxoUKUxup
b/JWd8WT9yswDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNIADBFAiEAwAyP
SqHIZJ2jMZQRGRSH43GQuUG6sGxJfxJVU+LiOPsCIBX5UDThn8qGzA7kmkNr+WlF
RRrl0Xm4PmkFUb7HzFKr
-----END CERTIFICATE-----
)";
const char kKeyB[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIGNBnZb9xQREN4LAX1ZnyvEsFXHi9NpQZ8xosE2wI8/PoAoGCCqGSM49
AwEHoUQDQgAEqT+Xj4ZcR/6/aGUiUTLPWbF2p4+jKKUweIK4JGLxGy9BNMRWyaH4
0wJpiXcVgwfOxyt00Iv5qkHFtTbKrFwWfQ==
-----END EC PRIVATE KEY-----
)";

enum class Auth { Good, NoPassHash, BadSessions };
enum class Tls { None, Good, Mismatch };
enum class Wifi { Good, EmptySsid, SsidOnly };

struct Fx {
    Auth auth = Auth::Good;
    Tls tls = Tls::None;
    Wifi wifi = Wifi::Good;
    bool dup_blob = false;  // rewrite the multi-chunk blob once (two complete versions)
};

void set_u8(const char* ns, const char* key, uint8_t v)
{
    nvs_handle_t h;
    CHECK(nvs_open(ns, NVS_READWRITE, &h) == ESP_OK, "open %s", ns);
    CHECK(nvs_set_u8(h, key, v) == ESP_OK && nvs_commit(h) == ESP_OK, "%s/%s", ns, key);
    nvs_close(h);
}

// Writes the settings a real unit has, plus a multi-chunk blob and churn, until
// GC erases its first victim. Leaves the captured image in g.image.
void build_gc_fixture(Oracle& o, const Fx& fx)
{
    CHECK(nvs_flash_init() == ESP_OK, "fresh init");
    // The full auth set auth_manager writes (web_en/api_en are u8 flags).
    set_u8("auth", "web_en", 1);
    set_u8("auth", "api_en", 1);
    CHECK(o.set("auth", "username", 's', "admin") == ESP_OK, "auth");
    if (fx.auth != Auth::NoPassHash) {
        CHECK(o.set("auth", "pass_hash", 'b', blob_pattern(32, 1)) == ESP_OK, "auth");
    }
    CHECK(o.set("auth", "api_key", 's', hexstr(32, 2)) == ESP_OK, "auth");
    if (fx.auth == Auth::BadSessions) {
        CHECK(o.set("auth", "sessions", 'b', blob_pattern(7, 9)) == ESP_OK, "auth");
    }
    CHECK(o.set("wifi_creds", "ssid", 's', fx.wifi == Wifi::EmptySsid ? "" : "bench-ap") == ESP_OK,
          "wifi");
    if (fx.wifi != Wifi::SsidOnly) {
        CHECK(o.set("wifi_creds", "password", 's', "correct horse") == ESP_OK, "wifi");
    }
    if (fx.tls != Tls::None) {
        CHECK(o.set("tls", "cert", 'b', std::string(kCertA, strlen(kCertA))) == ESP_OK, "tls");
        const char* key = fx.tls == Tls::Good ? kKeyA : kKeyB;
        CHECK(o.set("tls", "key", 'b', std::string(key, strlen(key))) == ESP_OK, "tls");
    }
    CHECK(o.set("big", "blob", 'b', blob_pattern(6000, 3)) == ESP_OK, "blob");
    if (fx.dup_blob) {
        CHECK(o.set("big", "blob", 'b', blob_pattern(6000, 4)) == ESP_OK, "blob v2");
    }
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

void build_gc_fixture(Oracle& o, bool bad_wifi)
{
    Fx fx;
    if (bad_wifi) fx.wifi = Wifi::EmptySsid;
    build_gc_fixture(o, fx);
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
                    nvs_guard_reason_t want_reason, bool want_snapshot = true)
{
    write_flash(img);
    g.writes = g.erases = 0;
    g.at_boundary = false;
    nvs_guard_init();
    CHECK(g.at_boundary, "nvs_flash_init was never called");
    const size_t init_writes = g.writes, init_erases = g.erases;
    printf("  mode %s, reason %s; IDF mount: %zu programs, %zu erases; firmware after the "
           "mount returned: %zu programs, %zu erases\n",
           nvs_guard_mode_key(nvs_guard_mode()), nvs_guard_reason_key(nvs_guard_reason()),
           g.idf_writes, g.idf_erases, init_writes, init_erases);
    CHECK(nvs_guard_mode() == want_mode, "mode %s", nvs_guard_mode_key(nvs_guard_mode()));
    CHECK(nvs_guard_reason() == want_reason, "reason %s", nvs_guard_reason_key(nvs_guard_reason()));
    CHECK(!nvs_guard_persistent(), "rescue must not be persistent");
    // Only a RAM rescue scans; Defaults (even with a snapshot) must never
    // claim a completed scan (#461 review: scan_complete without a scan).
    if (want_mode == NVS_STORE_RAM) {
        CHECK(nvs_guard_scan_ran(), "RAM rescue did not scan");
    } else {
        CHECK(!nvs_guard_scan_ran() && !nvs_guard_scan_complete(),
              "no scan ran, yet scan_ran %d scan_complete %d", nvs_guard_scan_ran(),
              nvs_guard_scan_complete());
    }

    // The export source is the flash as the failed mount left it (captured at
    // the boundary), and flash never changes after that.
    const std::vector<uint8_t> after_init = read_flash();
    CHECK(after_init == g.boundary_image, "flash changed after the mount returned");
    size_t snap_len = 0;
    const uint8_t* snap = nvs_guard_snapshot(&snap_len);
    if (want_snapshot) {
        CHECK(snap != nullptr && snap_len == after_init.size() &&
                  memcmp(snap, after_init.data(), snap_len) == 0,
              "snapshot differs from flash");
    } else {
        CHECK(snap == nullptr && snap_len == 0, "unexpected snapshot");
    }
    CHECK(init_erases == 0 && init_writes == 0,
          "the firmware wrote or erased the settings partition after the mount failed");

    const nvs_guard_metrics_t* m = nvs_guard_metrics();
    printf("  metrics: total %" PRIu32 " us, snapshot %" PRIu32 " us, mount %" PRIu32
           " us, longest step %" PRIu32 " us, %" PRIu32 " yields, PSRAM kept %" PRIu32
           " B, lost %" PRIu32 " (absent %" PRIu32 ", possibly replaced %" PRIu32
           ", unidentified %" PRIu32 "), groups reset %" PRIu32 "\n",
           m->total_us, m->snapshot_us, m->mount_us, m->max_step_us, m->yields, m->psram_retained,
           nvs_guard_lost_count(), nvs_guard_absent_count(), nvs_guard_replaced_count(),
           nvs_guard_unidentified_count(), nvs_guard_dropped_group_count());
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
            const std::string val = hexstr(400, i);
            if (nvs_set_str(h, k, val.c_str()) == ESP_OK && nvs_commit(h) == ESP_OK) ++ok;
        }
        nvs_close(h);
        CHECK(ok == 1000, "%d of 1000 RAM writes succeeded", ok);
        arctic_nvs_ram_stats_t st = {};
        CHECK(arctic_nvs_ram_get_stats("nvs", &st) == ESP_OK, "RAM stats");
        printf("  RAM store: %" PRIu32 " programs, %" PRIu32 " erases, %" PRIu32 " refused\n",
               st.writes, st.erases, st.rejected_writes);
        CHECK(st.erases > 0, "the RAM store never garbage-collected");
        CHECK(st.rejected_writes == 0, "IDF asked the RAM store to set a cleared bit");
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
    CHECK(nvs_guard_snapshot(nullptr) != nullptr, "Defaults keeps a boot snapshot");
    CHECK(!nvs_guard_scan_ran() && !nvs_guard_scan_complete() && nvs_guard_lost_count() == 0,
          "Defaults with a snapshot must not report a completed scan");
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
// Critical groups (nvs_guard.cpp check_critical_groups)
// ---------------------------------------------------------------------------

bool key_present(const char* ns, const char* key)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return false;
    nvs_type_t type;
    const bool found = nvs_find_key(h, key, &type) == ESP_OK;
    nvs_close(h);
    return found;
}

bool group_dropped(const char* name)
{
    for (uint32_t i = 0; i < nvs_guard_dropped_group_count(); ++i) {
        if (strcmp(nvs_guard_dropped_group(i), name) == 0) return true;
    }
    return false;
}

// Builds the torn-state fixture with `fx`, rescues it and checks that exactly
// `dropped` (or no group) was reset, and that the rest came through intact.
void group_case(const Fx& fx, const char* dropped)
{
    Oracle o;
    build_gc_fixture(o, fx);
    Verdict v = boot_rescue(tear(g.image, g.victim_off, Tear::State), o, NVS_STORE_RAM,
                            NVS_GUARD_REASON_NO_FREE_PAGES);
    CHECK(v.wrong == 0, "wrong values");
    const uint32_t want = dropped ? 1 : 0;
    CHECK(nvs_guard_dropped_group_count() == want, "%" PRIu32 " groups reset, want %" PRIu32,
          nvs_guard_dropped_group_count(), want);
    if (dropped) CHECK(group_dropped(dropped), "%s not reset", dropped);
    // A reset group's keys are reported as the group, not as lost settings.
    CHECK(nvs_guard_lost_count() == 0, "lost %" PRIu32, nvs_guard_lost_count());

    const bool auth_kept = !group_dropped("sign_in");
    for (const char* k : {"web_en", "api_en", "username", "api_key"}) {
        CHECK(key_present("auth", k) == auth_kept, "auth/%s %s", k, auth_kept ? "missing" : "kept");
    }
    const bool wifi_kept = !group_dropped("wifi");
    CHECK(key_present("wifi_creds", "ssid") == wifi_kept, "wifi ssid");
    if (fx.tls != Tls::None) {
        const bool tls_kept = !group_dropped("https_certificate");
        CHECK(key_present("tls", "cert") == tls_kept && key_present("tls", "key") == tls_kept, "tls pair");
    }
    CHECK(key_present("big", "blob"), "non-critical settings kept");
}

void case_groups_valid()
{
    Fx fx;
    fx.tls = Tls::Good;
    group_case(fx, nullptr);
}

void case_auth_no_pass_hash()
{
    Fx fx;
    fx.auth = Auth::NoPassHash;
    group_case(fx, "sign_in");
}

void case_auth_bad_sessions()
{
    Fx fx;
    fx.auth = Auth::BadSessions;
    group_case(fx, "sign_in");
}

void case_tls_mismatch()
{
    Fx fx;
    fx.tls = Tls::Mismatch;
    group_case(fx, "https_certificate");
}

void case_wifi_ssid_only()
{
    Fx fx;
    fx.wifi = Wifi::SsidOnly;
    group_case(fx, "wifi");
}

// ---------------------------------------------------------------------------
// Lost-settings report truthfulness (nvs_raw_scan + lost_visit)
// ---------------------------------------------------------------------------

size_t find_bytes(const std::vector<uint8_t>& img, const char* s, size_t n)
{
    size_t at = SIZE_MAX, count = 0;
    for (size_t i = 0; i + n <= img.size(); ++i) {
        if (memcmp(img.data() + i, s, n) == 0) {
            at = i;
            ++count;
        }
    }
    CHECK(count == 1, "\"%s\" found %zu times", s, count);
    return at;
}

bool lost_name_listed(const char* name)
{
    for (uint32_t i = 0; i < nvs_guard_lost_name_count(); ++i) {
        if (strcmp(nvs_guard_lost_name(i), name) == 0) return true;
    }
    return false;
}

void case_corrupt_value()
{
    // One byte of a non-critical string's data flipped: IDF's data CRC check
    // rejects it on read, so the setting is absent and must be reported.
    Oracle o;
    build_gc_fixture(o, false);
    std::vector<uint8_t> img = tear(g.image, g.victim_off, Tear::State);
    const size_t at = find_bytes(img, "pref-3", 7);
    if (at != SIZE_MAX) img[at + 1] ^= 0x01;
    boot_rescue(img, o, NVS_STORE_RAM, NVS_GUARD_REASON_NO_FREE_PAGES);
    CHECK(nvs_guard_absent_count() == 1, "absent %" PRIu32, nvs_guard_absent_count());
    CHECK(nvs_guard_replaced_count() == 0, "replaced %" PRIu32, nvs_guard_replaced_count());
    CHECK(nvs_guard_lost_count() == 1, "lost %" PRIu32, nvs_guard_lost_count());
    CHECK(lost_name_listed("prefs/p3"), "prefs/p3 not listed");
    CHECK(!key_present("prefs", "p3"), "corrupt value still served");
    CHECK(key_present("prefs", "p2") && key_present("prefs", "p4"), "neighbours kept");
}

void case_bad_entry_header()
{
    // A string entry whose header CRC is wrong but whose namespace and key
    // bytes still read as a plausible "prefs/p3". The header CRC covers the
    // name, so it can't be trusted: the report counts the damage as
    // unidentified and must not name it (nor call it absent).
    Oracle o;
    build_gc_fixture(o, false);
    std::vector<uint8_t> img = tear(g.image, g.victim_off, Tear::State);
    const size_t at = find_bytes(img, "pref-3", 7);
    if (at == SIZE_MAX) return;
    const size_t page = at - at % 4096;
    const size_t data_entry = page + nvs_raw::kEntryDataOffset +
                              (at - page - nvs_raw::kEntryDataOffset) / nvs_raw::kEntrySize * nvs_raw::kEntrySize;
    uint8_t* hdr = img.data() + data_entry - nvs_raw::kEntrySize;
    CHECK(strncmp(reinterpret_cast<const char*>(hdr + 8), "p3", 16) == 0, "header key \"%.16s\"",
          reinterpret_cast<const char*>(hdr + 8));
    hdr[4] ^= 0x01;  // header CRC only: ns, type and key bytes stay plausible

    // The scan itself, on the image as it is: IDF's normal mount erases such
    // entries on pages it loads (an allowed repair), so the boot snapshot may
    // no longer hold them; a newer-format image or a page IDF didn't load does.
    struct Seen { bool p3 = false; } seen;
    nvs_raw::ScanStats st;
    nvs_raw::scan_keys(img.data(), img.size(), [](const nvs_raw::KeyReport& k, void* c) {
        if (strcmp(k.ns, "prefs") == 0 && strcmp(k.key, "p3") == 0) static_cast<Seen*>(c)->p3 = true;
        return true;
    }, &seen, &st);
    CHECK(!seen.p3, "the scan attributed a bad-header entry to prefs/p3");
    CHECK(st.unidentified == 1, "unidentified %" PRIu32 " (a header and its data entry count once)",
          st.unidentified);
    CHECK(st.damaged_entries == 0, "damaged_entries %" PRIu32, st.damaged_entries);
    CHECK(st.complete, "scan incomplete");

    // And through the rescue: never served, never named.
    boot_rescue(img, o, NVS_STORE_RAM, NVS_GUARD_REASON_NO_FREE_PAGES);
    CHECK(!key_present("prefs", "p3"), "an entry with a bad header was served");
    CHECK(!lost_name_listed("prefs/p3"), "a bad-header entry was named");
    CHECK(nvs_guard_lost_count() == nvs_guard_absent_count() + nvs_guard_replaced_count() +
                                       nvs_guard_unidentified_count(),
          "lost %" PRIu32 " is not the sum of its parts", nvs_guard_lost_count());
    CHECK(nvs_guard_scan_complete(), "scan incomplete");
    CHECK(key_present("prefs", "p2") && key_present("prefs", "p4"), "neighbours kept");
}

// Marks every erased entry with key `key` WRITTEN again: the state a power cut
// leaves when it lands after a rewrite's new copy, before the old one is
// erased. Returns the number of entries revived.
int revive_erased(std::vector<uint8_t>& img, const char* key)
{
    int n = 0;
    for (size_t pg = 0; pg < img.size(); pg += 4096) {
        uint8_t* page = img.data() + pg;
        const uint32_t st = rd32(page);
        if (st != nvs_raw::kPageActive && st != nvs_raw::kPageFull) continue;
        for (int e = 0; e < 126; ++e) {
            uint8_t& bm = page[nvs_raw::kEntryTableOffset + e / 4];
            const int sh = (e % 4) * 2;
            if (((bm >> sh) & 3) != nvs_raw::kEntryErased) continue;
            const uint8_t* en = page + nvs_raw::kEntryDataOffset + e * nvs_raw::kEntrySize;
            if (strncmp(reinterpret_cast<const char*>(en + 8), key, 16) != 0) continue;
            bm = static_cast<uint8_t>((bm & ~(3 << sh)) | (nvs_raw::kEntryWritten << sh));
            ++n;
        }
    }
    return n;
}

void case_duplicated_blob()
{
    // Two complete versions of a multi-chunk blob. Whatever IDF serves, the
    // report must call it replaced exactly when it is not the newest copy.
    Oracle o;
    Fx fx;
    fx.dup_blob = true;
    build_gc_fixture(o, fx);
    std::vector<uint8_t> img = tear(g.image, g.victim_off, Tear::State);
    const int revived = revive_erased(img, "blob");
    printf("  revived %d erased blob entries\n", revived);
    CHECK(revived >= 2, "the old blob version was not in the image");
    boot_rescue(img, o, NVS_STORE_RAM, NVS_GUARD_REASON_NO_FREE_PAGES);

    std::string got;
    nvs_handle_t h;
    size_t len = 0;
    esp_err_t err = nvs_open("big", NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, "blob", nullptr, &len);
        got.resize(len);
        if (err == ESP_OK) err = nvs_get_blob(h, "blob", got.data(), &len);
        nvs_close(h);
    }
    const std::string v1 = blob_pattern(6000, 3), v2 = blob_pattern(6000, 4);
    const char* served = err != ESP_OK ? "nothing" : got == v2 ? "v2 (newest)" : got == v1 ? "v1 (old)" : "OTHER";
    printf("  RAM store serves %s; report: absent %" PRIu32 ", replaced %" PRIu32 "\n", served,
           nvs_guard_absent_count(), nvs_guard_replaced_count());
    CHECK(err != ESP_OK || got == v1 || got == v2, "a mixed blob was served");
    const bool listed = lost_name_listed("big/blob");
    if (err == ESP_OK && got == v2) {
        CHECK(!listed && nvs_guard_lost_count() == 0, "newest copy served but reported");
    } else if (err == ESP_OK) {
        CHECK(listed && nvs_guard_replaced_count() == 1, "old copy served but not reported");
    } else {
        CHECK(listed && nvs_guard_absent_count() == 1, "blob missing but not reported");
    }
}

// ---------------------------------------------------------------------------
// Failure paths (nvs_guard_faults) and a second boot
// ---------------------------------------------------------------------------

struct FaultCase {
    nvs_guard_faults_t faults;
    nvs_store_mode_t mode;
    nvs_guard_reason_t reason;
    bool snapshot;
    bool store;
};

void fault_case(const FaultCase& fc, bool newer)
{
    Oracle o;
    std::vector<uint8_t> img;
    if (newer) {
        CHECK(nvs_flash_init() == ESP_OK, "init");
        o.set("auth", "username", 's', "admin");
        nvs_flash_deinit();
        img = read_flash();
        CHECK(nvs_raw::make_newer_version(img.data(), img.size()), "make newer");
    } else {
        // The clear fault needs a group that fails its check.
        Fx fx;
        if (fc.faults.critical_clear) fx.wifi = Wifi::SsidOnly;
        build_gc_fixture(o, fx);
        img = tear(g.image, g.victim_off, Tear::State);
    }
    nvs_guard_faults = fc.faults;
    boot_rescue(img, o, fc.mode, fc.reason, fc.snapshot);
    CHECK(nvs_guard_has_store() == fc.store, "has_store %d", nvs_guard_has_store());
    CHECK(nvs_guard_new_version() == newer, "new_version flag %d", nvs_guard_new_version());
    if (fc.store && fc.mode == NVS_STORE_DEGRADED) {
        CHECK(!key_present("auth", "username"), "defaults store has the saved username");
    }
    // IDF's own mount may repair before it fails (allowed); nothing after.
    CHECK(read_flash() == g.boundary_image, "flash changed after the mount returned");
}

nvs_guard_faults_t F(bool snap_alloc, bool snap_read, bool ram_alloc, bool ram_mount, bool crit,
                     bool blank_alloc, bool blank_mount)
{
    nvs_guard_faults_t f = {};
    f.snap_alloc = snap_alloc;
    f.snap_read = snap_read;
    f.ram_alloc = ram_alloc;
    f.ram_mount = ram_mount;
    f.critical_clear = crit;
    f.blank_alloc = blank_alloc;
    f.blank_mount = blank_mount;
    return f;
}

constexpr auto kD = NVS_STORE_DEGRADED;

void case_generic_mount_error()
{
    // Any error other than the two approved ones: no snapshot, defaults.
    Oracle o;
    CHECK(nvs_flash_init() == ESP_OK, "init");
    o.set("auth", "username", 's', "admin");
    nvs_flash_deinit();
    const std::vector<uint8_t> img = read_flash();
    g.init_err = ESP_ERR_NVS_CORRUPT_KEY_PART;
    boot_rescue(img, o, kD, NVS_GUARD_REASON_MOUNT_ERROR, false);
    g.init_err = ESP_OK;
    CHECK(nvs_guard_has_store(), "blank store");
    CHECK(!nvs_guard_new_version(), "new_version flag");
    CHECK(read_flash() == img, "flash changed");
}

void case_second_boot()
{
    // The same damaged flash on two boots in a row: same rescue both times,
    // and the flash never changes.
    Oracle o;
    build_gc_fixture(o, false);
    const std::vector<uint8_t> img = tear(g.image, g.victim_off, Tear::State);
    boot_rescue(img, o, NVS_STORE_RAM, NVS_GUARD_REASON_NO_FREE_PAGES);
    const std::vector<uint8_t> first_boundary = g.boundary_image;
    nvs_guard_host_reset();
    printf("  second boot\n");
    g.at_boundary = false;
    g.writes = g.erases = 0;
    nvs_guard_init();
    CHECK(g.at_boundary && g.writes == 0 && g.erases == 0, "second boot touched flash");
    CHECK(nvs_guard_mode() == NVS_STORE_RAM, "second boot mode %s", nvs_guard_mode_key(nvs_guard_mode()));
    const bool same = g.boundary_image == first_boundary;
    printf("  second IDF mount: %zu programs, %zu erases; flash %s the first boot's\n", g.idf_writes,
           g.idf_erases, same ? "same as" : "differs from");
    CHECK(read_flash() == g.boundary_image, "flash changed after the second mount returned");
    CHECK(same, "IDF's mount repaired again on the second boot");
    Verdict v = check_oracle(o, false);
    CHECK(v.wrong == 0 && v.absent == 0 && v.stale == 0, "second boot values");
}

// ---------------------------------------------------------------------------
// RAM store NOR semantics (components/nvs_flash/src/arctic_nvs_ram.cpp)
// ---------------------------------------------------------------------------

#ifndef ESP_ERR_FLASH_OP_FAIL
#define ESP_ERR_FLASH_OP_FAIL (ESP_ERR_FLASH_BASE + 1)
#endif

void case_nor_sequence()
{
    // Normal use (mount, GC, 1,000 writes) never asks for a 0->1 bit (checked
    // in boot_rescue). A write that would is refused whole, bytes unchanged.
    Oracle o;
    build_gc_fixture(o, false);
    boot_rescue(tear(g.image, g.victim_off, Tear::State), o, NVS_STORE_RAM,
                NVS_GUARD_REASON_NO_FREE_PAGES);
    nvs::Storage* st = nvs::NVSPartitionManager::get_instance()->lookup_storage_from_name("nvs");
    CHECK(st != nullptr, "RAM storage");
    if (st == nullptr) return;
    nvs::Partition* part = const_cast<nvs::Partition*>(st->getPart());
    uint8_t before[32], after[32], want[32];
    CHECK(part->read_raw(0, before, sizeof(before)) == ESP_OK, "read");
    arctic_nvs_ram_stats_t s0 = {}, s1 = {};
    arctic_nvs_ram_get_stats("nvs", &s0);

    // Same bytes, except byte 4 gets a 1 where the page has a 0 (sequence no.
    // bytes are never all-FF on a used page) and byte 0 clears a bit.
    memcpy(want, before, sizeof(want));
    want[0] &= 0xfe;
    size_t one = SIZE_MAX;
    for (size_t i = 4; i < sizeof(want) && one == SIZE_MAX; ++i) {
        if (want[i] != 0xff) one = i;
    }
    CHECK(one != SIZE_MAX, "page header is all FF");
    if (one == SIZE_MAX) return;
    want[one] = 0xff;
    const esp_err_t err = part->write_raw(0, want, sizeof(want));
    CHECK(part->read_raw(0, after, sizeof(after)) == ESP_OK, "read back");
    arctic_nvs_ram_get_stats("nvs", &s1);
    printf("  0->1 write: %s; refused %" PRIu32 " -> %" PRIu32 "\n", esp_err_to_name(err),
           s0.rejected_writes, s1.rejected_writes);
    CHECK(err == ESP_ERR_FLASH_OP_FAIL, "0->1 write returned %s", esp_err_to_name(err));
    CHECK(memcmp(before, after, sizeof(before)) == 0, "a refused write changed bytes");
    CHECK(s1.rejected_writes == s0.rejected_writes + 1, "refusal not counted");
    CHECK(s1.writes == s0.writes, "refused write counted as applied");

    // Clearing bits only is a normal program.
    uint8_t clr[4] = {before[28], before[29], before[30], before[31]};
    CHECK(part->write_raw(28, clr, sizeof(clr)) == ESP_OK, "identical rewrite refused");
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
    {"groups_valid", case_groups_valid},
    {"auth_no_pass_hash", case_auth_no_pass_hash},
    {"auth_bad_sessions", case_auth_bad_sessions},
    {"tls_mismatch", case_tls_mismatch},
    {"wifi_ssid_only", case_wifi_ssid_only},
    {"corrupt_value", case_corrupt_value},
    {"bad_entry_header", case_bad_entry_header},
    {"duplicated_blob", case_duplicated_blob},
    {"generic_mount_error", case_generic_mount_error},
    {"second_boot", case_second_boot},
    {"nor_sequence", case_nor_sequence},
    {"fault_snap_alloc",
     [] { fault_case({F(1, 0, 0, 0, 0, 0, 0), kD, NVS_GUARD_REASON_SNAPSHOT_FAILED, false, true}, false); }},
    {"fault_snap_read",
     [] { fault_case({F(0, 1, 0, 0, 0, 0, 0), kD, NVS_GUARD_REASON_SNAPSHOT_FAILED, false, true}, false); }},
    {"fault_ram_alloc",
     [] { fault_case({F(0, 0, 1, 0, 0, 0, 0), kD, NVS_GUARD_REASON_RAM_MOUNT_FAILED, true, true}, false); }},
    {"fault_ram_mount",
     [] { fault_case({F(0, 0, 0, 1, 0, 0, 0), kD, NVS_GUARD_REASON_RAM_MOUNT_FAILED, true, true}, false); }},
    {"fault_critical_clear",
     [] { fault_case({F(0, 0, 0, 0, 1, 0, 0), kD, NVS_GUARD_REASON_CRITICAL_CHECK_FAILED, true, true}, false); }},
    {"fault_no_store_alloc",
     [] { fault_case({F(0, 0, 1, 0, 0, 1, 0), kD, NVS_GUARD_REASON_RAM_MOUNT_FAILED, true, false}, false); }},
    {"fault_no_store_mount",
     [] { fault_case({F(0, 0, 0, 1, 0, 0, 1), kD, NVS_GUARD_REASON_RAM_MOUNT_FAILED, true, false}, false); }},
    {"fault_new_version_no_snapshot",
     [] { fault_case({F(1, 0, 0, 0, 0, 0, 0), kD, NVS_GUARD_REASON_NEW_VERSION, false, true}, true); }},
    {"fault_new_version_no_store",
     [] { fault_case({F(0, 0, 0, 0, 0, 0, 1), kD, NVS_GUARD_REASON_NEW_VERSION, true, false}, true); }},
};

}  // namespace

extern "C" void app_main(void)
{
    const char* want = getenv("NVS_CASE");
    if (want == nullptr || strcmp(want, "list") == 0) {
        for (const Case& c : kCases) printf("%s\n", c.name);
        exit(want ? 0 : 2);
    }
    psa_crypto_init();  // mbedtls_pk_check_pair (TLS group check) needs PSA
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
