/*
 * Arctic Heat Pump Controller
 * Settings storage guard (#461 stage 1). See nvs_guard.h.
 *
 * Flash contract: after the flash mount has failed, this file only ever READS
 * the NVS partition (esp_partition_read_raw for the snapshot). All later NVS
 * traffic goes to a RAM store (arctic_nvs_ram_*), so neither an erase nor a
 * program can reach the partition until the next boot. The one explicit
 * exception is factory reset (nvs_flash_erase), which the user asks for.
 */
#include "nvs_guard.h"

#include "arctic_nvs_ram.h"
#include "nvs_raw_scan.h"
#include "auth_blobs.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/x509_crt.h"

#include <ctype.h>
#include <string.h>

#include "sdkconfig.h"

// The RAM rescue path and nvs_raw_scan assume plaintext NVS with the current
// duplicate-key rules. Revisit both before enabling either option.
#if CONFIG_NVS_ENCRYPTION
#error "nvs_guard: NVS encryption is not supported (the PSRAM snapshot and raw scan read plaintext pages)"
#endif
#if CONFIG_NVS_LEGACY_DUP_KEYS_COMPATIBILITY
#error "nvs_guard: nvs_raw_scan resolves duplicate keys like IDF's default; legacy dup-key mode would disagree"
#endif
#if CONFIG_SECURE_FLASH_ENC_ENABLED
#error "nvs_guard: flash encryption not supported; the snapshot and export assume readable raw flash"
#endif

static const char* TAG = "nvs_guard";

// Host-harness fault injection (test/nvs_host); compiled out of firmware.
#ifdef NVS_GUARD_HOST_TEST
#define FAULT(name) (nvs_guard_faults.name)
#else
#define FAULT(name) false
#endif


static_assert(NVS_STORE_RAM == 1 && NVS_STORE_DEGRADED == 2,
              "event_log.h EVENT_SETTINGS_MEMORY_* mode values");
static_assert(NVS_GUARD_REASON_NEW_VERSION == 2,
              "event_log.h EVENT_SETTINGS_MEMORY_REASON_NEW_VERSION");

namespace {

constexpr const char* kLabel = "nvs";
constexpr size_t kExpectedSize = 256 * 1024;
constexpr size_t kPage = 4096;
constexpr size_t kMaxLostNames = 8;
constexpr size_t kNameLen = 32;  // "ns/key" fits: 15 + 1 + 15 + NUL
constexpr size_t kMaxGroups = 4;

struct State {
    nvs_store_mode_t mode = NVS_STORE_FLASH;
    nvs_guard_reason_t reason = NVS_GUARD_REASON_NONE;
    bool has_store = true;
    bool new_version = false;
    uint8_t* snap = nullptr;   // immutable after init
    size_t snap_len = 0;
    uint8_t* ram = nullptr;    // the mounted RAM store, if any
    size_t ram_len = 0;
    size_t ram_alloc = 0;      // bytes allocated for `ram` (may exceed ram_len)
    uint32_t lost = 0;          // absent + replaced + unidentified
    uint32_t absent = 0;        // in the snapshot, not served by the RAM store
    uint32_t replaced = 0;      // served, but possibly an older value
    uint32_t unidentified = 0;  // damaged entries with no trustworthy name
    bool scan_ran = false;        // the lost-settings scan ran (RAM mode)
    bool scan_complete = false;   // ...and finished
    uint32_t lost_names = 0;
    char lost_name[kMaxLostNames][kNameLen] = {};
    uint32_t dropped = 0;
    const char* dropped_group[kMaxGroups] = {};
    nvs_guard_metrics_t metrics = {};
    const char* fixture = nullptr;
};

State s;

uint8_t* psram_alloc(size_t n)
{
    return static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

uint32_t us_since(int64_t t0)
{
    return static_cast<uint32_t>(esp_timer_get_time() - t0);
}

// ---------------------------------------------------------------------------
// Critical groups: cheap sanity checks on the settings whose loss or damage
// would lock the owner out or leak access. Key lists mirror the consumers:
// auth_manager.cpp (namespace "auth"), wifi_manager.cpp ("wifi_creds") and
// tls_manager.cpp ("tls"). A group that fails any check is cleared from the
// RAM copy as a whole, so its consumer falls back to its first-boot path
// (factory sign-in, which needs the on-screen code; no Wi-Fi; a fresh
// identity). If the clear itself fails the rescue fails closed (DEGRADED).
// ---------------------------------------------------------------------------

enum class Check { Present, Absent, Bad };

// Reads a whole string (with its NUL) into buf. Bad on any read error, a
// length outside [min_len, max_len] or an embedded NUL.
Check str_read(nvs_handle_t h, const char* key, char* buf, size_t cap, size_t min_len,
               size_t max_len, size_t* out_len)
{
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, nullptr, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Check::Absent;
    if (err != ESP_OK || len == 0 || len > cap || len - 1 < min_len || len - 1 > max_len) {
        return Check::Bad;
    }
    if (nvs_get_str(h, key, buf, &len) != ESP_OK) return Check::Bad;
    if (strnlen(buf, len) != len - 1) return Check::Bad;
    *out_len = len - 1;
    return Check::Present;
}

// Reads a whole blob of at most `cap` bytes into buf (the full contents, so
// every chunk is read and CRC-checked by IDF, not just the index).
Check blob_read(nvs_handle_t h, const char* key, void* buf, size_t cap, size_t* out_len)
{
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, key, nullptr, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Check::Absent;
    if (err != ESP_OK || len > cap) return Check::Bad;
    size_t got = len;
    if (nvs_get_blob(h, key, buf, &got) != ESP_OK || got != len) return Check::Bad;
    *out_len = len;
    return Check::Present;
}

Check u8_bool(nvs_handle_t h, const char* key)
{
    uint8_t v = 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Check::Absent;
    return err == ESP_OK && v <= 1 ? Check::Present : Check::Bad;
}

bool hex(const char* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (!isxdigit(static_cast<unsigned char>(p[i]))) return false;
    }
    return true;
}

// The "auth" namespace as auth_mgr_init() leaves it: web_en, api_en,
// username, pass_hash and api_key are written together on every first boot
// and never erased, so either all five are present and well-formed or the
// group is unusable. The optional blobs (ha_hash, ha_clients, sessions) must
// pass the loader's own checks (auth_blobs.h) when present.
bool auth_group_ok(nvs_handle_t h)
{
    char str[AUTH_MAX_USERNAME_LEN + 1];
    size_t n = 0;
    uint8_t hash[auth_blobs::kPassHashLen];
    const Check web = u8_bool(h, "web_en");
    const Check api = u8_bool(h, "api_en");
    const Check user = str_read(h, "username", str, sizeof(str), 1, AUTH_MAX_USERNAME_LEN, &n);
    bool ok = user != Check::Present || auth_blobs::username_valid(str, n);
    const Check pass = blob_read(h, "pass_hash", hash, sizeof(hash), &n);
    ok = ok && (pass != Check::Present || n == sizeof(hash));
    char key[AUTH_API_KEY_LEN + 1];
    const Check akey = str_read(h, "api_key", key, sizeof(key), 0, AUTH_API_KEY_LEN, &n);
    ok = ok && (akey != Check::Present || auth_blobs::api_key_valid(key, n));
    mbedtls_platform_zeroize(hash, sizeof(hash));
    mbedtls_platform_zeroize(key, sizeof(key));
    if (!ok) return false;

    const Check required[] = {web, api, user, pass, akey};
    int present = 0;
    for (Check c : required) {
        if (c == Check::Bad) return false;
        if (c == Check::Present) ++present;
    }
    // Optional members only make sense next to a complete required set.
    uint8_t ha[auth_blobs::kPassHashLen];
    const Check ha_hash = blob_read(h, "ha_hash", ha, sizeof(ha), &n);
    mbedtls_platform_zeroize(ha, sizeof(ha));
    if (ha_hash == Check::Bad || (ha_hash == Check::Present && n != sizeof(ha))) return false;

    auth_blobs::stored_clients_t clients;
    memset(&clients, 0, sizeof(clients));
    const Check cl = blob_read(h, "ha_clients", &clients, sizeof(clients), &n);
    const bool clients_ok = cl == Check::Absent || (cl == Check::Present && auth_blobs::clients_valid(&clients, n));
    mbedtls_platform_zeroize(&clients, sizeof(clients));
    if (!clients_ok) return false;

    auth_blobs::stored_sessions_t sess;
    memset(&sess, 0, sizeof(sess));
    const Check se = blob_read(h, "sessions", &sess, sizeof(sess), &n);
    const bool sessions_ok = se == Check::Absent || (se == Check::Present && auth_blobs::sessions_valid(&sess, n));
    mbedtls_platform_zeroize(&sess, sizeof(sess));
    if (!sessions_ok) return false;

    const bool any_optional = ha_hash == Check::Present || cl == Check::Present || se == Check::Present;
    if (present == 0) return !any_optional;  // namespace with nothing usable in it
    return present == 5;
}

// wifi_mgr_save_credentials() writes ssid and password together (an explicit
// "" for open networks), and the forget path erases both. One without the
// other is a torn group: never let a lone SSID come up as an open network.
// Password: open (""), an 8..63-byte passphrase, or 64 hex digits (raw PSK).
bool wifi_group_ok(nvs_handle_t h)
{
    char ssid[33];
    char pass[65];
    size_t sn = 0, pn = 0;
    const Check sc = str_read(h, "ssid", ssid, sizeof(ssid), 1, 32, &sn);
    const Check pc = str_read(h, "password", pass, sizeof(pass), 0, 64, &pn);
    bool ok = sc != Check::Bad && pc != Check::Bad && sc == pc;
    if (ok && pc == Check::Present) {
        ok = pn == 0 || (pn >= 8 && pn <= 63) || (pn == 64 && hex(pass, pn));
        for (size_t i = 0; ok && i < pn && pn < 64; ++i) {
            ok = static_cast<unsigned char>(pass[i]) >= 0x20 && pass[i] != 0x7f;
        }
    }
    mbedtls_platform_zeroize(pass, sizeof(pass));
    return ok;
}

Check blob_size(nvs_handle_t h, const char* key, size_t* out_len)
{
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, key, nullptr, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Check::Absent;
    if (err != ESP_OK) return Check::Bad;
    *out_len = len;
    return Check::Present;
}
// Both or neither; when present the certificate must parse and match the key.
bool tls_pair_ok(nvs_handle_t h, const char* cert_key, const char* key_key)
{
    size_t cl = 0, kl = 0;
    const Check cc = blob_size(h, cert_key, &cl);
    const Check kc = blob_size(h, key_key, &kl);
    if (cc == Check::Absent && kc == Check::Absent) return true;
    if (cc != Check::Present || kc != Check::Present) return false;
    if (cl == 0 || cl > 4000 || kl == 0 || kl > 2000) return false;  // TLS_MAX_*_LEN

    // Each PEM gets its own NUL: uploads store the text with or without one
    // (tls_manager.cpp pem_dup normalises the same way before parsing).
    const size_t total = cl + 1 + kl + 1;
    uint8_t* buf = psram_alloc(total);
    if (buf == nullptr) return false;
    memset(buf, 0, total);
    uint8_t* kbuf = buf + cl + 1;
    size_t cg = cl, kg = kl;
    bool ok = nvs_get_blob(h, cert_key, buf, &cg) == ESP_OK && cg == cl &&
              nvs_get_blob(h, key_key, kbuf, &kg) == ESP_OK && kg == kl;
    while (cl > 0 && buf[cl - 1] == '\0') --cl;
    while (kl > 0 && kbuf[kl - 1] == '\0') --kl;
    if (ok && cl > 0 && kl > 0) {
        mbedtls_x509_crt crt;
        mbedtls_pk_context pk;
        mbedtls_x509_crt_init(&crt);
        mbedtls_pk_init(&pk);
        ok = mbedtls_x509_crt_parse(&crt, buf, cl + 1) == 0 &&
             mbedtls_pk_parse_key(&pk, kbuf, kl + 1, nullptr, 0) == 0 &&
             mbedtls_pk_check_pair(&crt.pk, &pk) == 0;
        mbedtls_pk_free(&pk);
        mbedtls_x509_crt_free(&crt);
    } else {
        ok = false;
    }
    mbedtls_platform_zeroize(buf, total);
    heap_caps_free(buf);
    return ok;
}

bool tls_admin_ok(nvs_handle_t h) { return tls_pair_ok(h, "cert", "key"); }
bool tls_identity_ok(nvs_handle_t h) { return tls_pair_ok(h, "id_cert", "id_key"); }

struct Group {
    const char* name;
    const char* ns;
    bool (*ok)(nvs_handle_t);
    const char* const* keys;  // NULL-terminated: what a failed check clears
};

const char* const kAuthKeys[] = {"web_en", "api_en", "username", "pass_hash", "api_key",
                                 "ha_hash", "ha_clients", "sessions", nullptr};
const char* const kWifiKeys[] = {"ssid", "password", nullptr};
const char* const kTlsAdminKeys[] = {"cert", "key", nullptr};
const char* const kTlsIdKeys[] = {"id_cert", "id_key", nullptr};

const Group kGroups[] = {
    {"sign_in", "auth", auth_group_ok, kAuthKeys},
    {"wifi", "wifi_creds", wifi_group_ok, kWifiKeys},
    {"https_certificate", "tls", tls_admin_ok, kTlsAdminKeys},
    {"integration_identity", "tls", tls_identity_ok, kTlsIdKeys},
};
static_assert(sizeof(kGroups) / sizeof(kGroups[0]) <= kMaxGroups, "dropped_group[] too small");

// Returns false if a failing group could not be cleared (fail closed).
bool check_critical_groups()
{
    for (const Group& g : kGroups) {
        nvs_handle_t h = 0;
        esp_err_t err = nvs_open_from_partition(kLabel, g.ns, NVS_READONLY, &h);
        if (err == ESP_ERR_NVS_NOT_FOUND) continue;  // namespace absent: nothing to check
        if (err != ESP_OK) return false;
        const bool ok = g.ok(h);
        nvs_close(h);
        if (ok) continue;

        ESP_LOGW(TAG, "Saved %s settings failed a sanity check; using defaults for them", g.name);
        if (FAULT(critical_clear)) return false;
        err = nvs_open_from_partition(kLabel, g.ns, NVS_READWRITE, &h);
        if (err != ESP_OK) return false;
        for (const char* const* k = g.keys; *k; ++k) {
            esp_err_t e = nvs_erase_key(h, *k);
            if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) err = e;
        }
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
        if (err != ESP_OK) return false;
        if (s.dropped < kMaxGroups) s.dropped_group[s.dropped++] = g.name;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Lost-settings report. nvs_raw::scan_keys() resolves every setting in the
// snapshot (newest intact copy, and whether a damaged or incomplete copy is
// newer). Each is compared with what the RAM store serves:
//   - not served:                              absent
//   - served, but a newer copy is damaged:     possibly replaced (old value)
//   - served, value differs from newest intact: possibly replaced
// Damaged entries whose namespace or name can't be trusted are only counted.
// Names come from the damaged image, so only [A-Za-z0-9_.-] names are shown.
// Keys of a critical group that was reset are reported as that group instead.
// ---------------------------------------------------------------------------

bool in_dropped_group(const char* ns, const char* key)
{
    for (uint32_t i = 0; i < s.dropped; ++i) {
        for (const Group& g : kGroups) {
            if (strcmp(g.name, s.dropped_group[i]) != 0 || strcmp(g.ns, ns) != 0) continue;
            for (const char* const* k = g.keys; *k; ++k) {
                if (strcmp(*k, key) == 0) return true;
            }
        }
    }
    return false;
}

enum class Served { Absent, Same, Different };

// Reads the RAM store's value of k (a real read, so IDF's data-CRC check
// runs) and compares it with the snapshot's newest intact copy.
Served served_value(nvs_handle_t h, const nvs_raw::KeyReport& k)
{
    auto verdict = [&](esp_err_t err, const void* v, size_t n) {
        if (err == ESP_ERR_NVS_NOT_FOUND) return Served::Absent;
        if (err != ESP_OK || !k.has_intact) return Served::Different;
        return n == k.value_size && nvs_raw::value_crc(v, n) == k.value_crc ? Served::Same
                                                                            : Served::Different;
    };
    if (k.type == nvs_raw::kTypeStr || k.type == nvs_raw::kTypeBlob ||
        k.type == nvs_raw::kTypeBlobIdx) {
        const bool str = k.type == nvs_raw::kTypeStr;
        size_t len = 0;
        esp_err_t err = str ? nvs_get_str(h, k.key, nullptr, &len)
                            : nvs_get_blob(h, k.key, nullptr, &len);
        if (err != ESP_OK) return verdict(err, nullptr, 0);
        uint8_t* buf = psram_alloc(len ? len : 1);
        if (buf == nullptr) return Served::Different;  // can't confirm it
        err = str ? nvs_get_str(h, k.key, reinterpret_cast<char*>(buf), &len)
                  : nvs_get_blob(h, k.key, buf, &len);
        const Served r = verdict(err, buf, len);
        heap_caps_free(buf);
        return r;
    }
    uint8_t v[8] = {};
    esp_err_t err = ESP_ERR_NVS_TYPE_MISMATCH;
    switch (k.type) {
        case 0x01: err = nvs_get_u8(h, k.key, v); break;
        case 0x11: err = nvs_get_i8(h, k.key, reinterpret_cast<int8_t*>(v)); break;
        case 0x02: err = nvs_get_u16(h, k.key, reinterpret_cast<uint16_t*>(v)); break;
        case 0x12: err = nvs_get_i16(h, k.key, reinterpret_cast<int16_t*>(v)); break;
        case 0x04: err = nvs_get_u32(h, k.key, reinterpret_cast<uint32_t*>(v)); break;
        case 0x14: err = nvs_get_i32(h, k.key, reinterpret_cast<int32_t*>(v)); break;
        case 0x08: err = nvs_get_u64(h, k.key, reinterpret_cast<uint64_t*>(v)); break;
        case 0x18: err = nvs_get_i64(h, k.key, reinterpret_cast<int64_t*>(v)); break;
        default: break;
    }
    return verdict(err, v, k.type & 0x0f);
}

void note_lost(const nvs_raw::KeyReport& k)
{
    if (k.printable && s.lost_names < kMaxLostNames) {
        snprintf(s.lost_name[s.lost_names++], kNameLen, "%.15s/%.15s", k.ns, k.key);
    }
}

bool lost_visit(const nvs_raw::KeyReport& k, void*)
{
    if (in_dropped_group(k.ns, k.key)) return true;
    nvs_handle_t h = 0;
    Served sv = Served::Absent;
    if (nvs_open_from_partition(kLabel, k.ns, NVS_READONLY, &h) == ESP_OK) {
        sv = served_value(h, k);
        nvs_close(h);
    }
    if (sv == Served::Same && !k.newer_damaged) return true;  // newest intact copy loaded
    if (sv == Served::Absent) {
        ++s.absent;
    } else {
        ++s.replaced;
    }
    note_lost(k);
    return true;
}

// Called between the scan's bounded steps: records the longest one and gives
// way to other tasks (and the idle task's watchdog) every 4 steps.
int64_t g_scan_last = 0;
void scan_step(void*)
{
    const uint32_t d = us_since(g_scan_last);
    if (d > s.metrics.scan_max_step_us) s.metrics.scan_max_step_us = d;
    if (++s.metrics.scan_steps % 4 == 0) {
        vTaskDelay(1);
        ++s.metrics.scan_yields;
    }
    g_scan_last = esp_timer_get_time();
}

void report_lost()
{
    nvs_raw::ScanStats st;
    const int64_t t0 = esp_timer_get_time();
    g_scan_last = t0;
    nvs_raw::scan_keys(s.snap, s.snap_len, lost_visit, nullptr, &st, scan_step);
    scan_step(nullptr);  // the tail after the last step
    s.metrics.scan_us = us_since(t0);
    s.unidentified = st.unidentified;
    s.scan_ran = true;
    s.scan_complete = st.complete;
    // An incomplete scan is reported as such (scan_complete), never as an
    // invented lost setting.
    s.lost = s.absent + s.replaced + s.unidentified;
}
// ---------------------------------------------------------------------------
// Mounting
// ---------------------------------------------------------------------------

bool g_inject_blank_fail = false;  // testfw "no_store"

// Bounded steps: the snapshot read and the PSRAM copies run in 4 KiB pieces
// and give way to other tasks every kYieldEvery pieces, so no single step
// holds the CPU (or, for flash reads, the cache) for more than one page.
constexpr size_t kYieldEvery = 8;

void note_step(int64_t t)
{
    const uint32_t d = us_since(t);
    if (d > s.metrics.max_step_us) s.metrics.max_step_us = d;
}

void maybe_yield(size_t page)
{
    if ((page + 1) % kYieldEvery == 0) {
        vTaskDelay(1);
        ++s.metrics.yields;
    }
}

bool read_partition(const esp_partition_t* part, uint8_t* dst, size_t len)
{
    for (size_t off = 0, i = 0; off < len; off += kPage, ++i) {
        const int64_t t = esp_timer_get_time();
        const esp_err_t err = esp_partition_read_raw(part, off, dst + off, kPage);
        note_step(t);
        if (err != ESP_OK) return false;
        maybe_yield(i);
    }
    return true;
}

void copy_yielding(uint8_t* dst, const uint8_t* src, size_t len)
{
    for (size_t off = 0, i = 0; off < len; off += kPage, ++i) {
        const int64_t t = esp_timer_get_time();
        memcpy(dst + off, src + off, len - off < kPage ? len - off : kPage);
        note_step(t);
        maybe_yield(i);
    }
}

void free_snapshot()
{
    heap_caps_free(s.snap);
    s.snap = nullptr;
    s.snap_len = 0;
}

// Copies the partition into PSRAM after an approved mount error. Read only.
bool take_snapshot(const esp_partition_t* part)
{
    const int64_t ts = esp_timer_get_time();
    s.snap_len = part->size;
    s.snap = FAULT(snap_alloc) ? nullptr : psram_alloc(s.snap_len);
    const bool ok = s.snap != nullptr && !FAULT(snap_read) &&
                    read_partition(part, s.snap, s.snap_len);
    s.metrics.snapshot_us = us_since(ts);
    if (!ok) {
        ESP_LOGE(TAG, "Could not copy the settings partition");
        free_snapshot();
    }
    return ok;
}

void degrade_to_blank()
{
    s.mode = NVS_STORE_DEGRADED;
    if (arctic_nvs_ram_is_mounted(kLabel) && arctic_nvs_ram_unmount(kLabel) != ESP_OK) {
        // The old RAM store is still registered over s.ram: leave its buffer
        // alone and run with no usable store (network stays off).
        s.has_store = false;
        ESP_LOGE(TAG, "Could not unmount the RAM settings store: control and touchscreen only");
        return;
    }
    const size_t blank_len = kExpectedSize;
    if (s.ram == nullptr) {
        s.ram = FAULT(blank_alloc) ? nullptr : psram_alloc(blank_len + kPage);
        s.ram_alloc = s.ram ? blank_len + kPage : 0;
    }
    if (s.ram == nullptr || g_inject_blank_fail) {
        s.has_store = false;
        ESP_LOGE(TAG, "No settings store at all this boot: control and touchscreen only");
        return;
    }
    s.ram_len = blank_len;
    memset(s.ram, 0xff, s.ram_len);
    esp_err_t err = FAULT(blank_mount) ? ESP_FAIL : arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len);
    if (err != ESP_OK) {
        s.has_store = false;
        ESP_LOGE(TAG, "Blank settings store failed to mount (%s): control and touchscreen only",
                 esp_err_to_name(err));
        return;
    }
    s.has_store = true;
    ESP_LOGW(TAG, "Running on built-in defaults; nothing is saved this boot");
}

// NO_FREE_PAGES with a snapshot in hand: mount a separate RAM copy of it
// (never the snapshot itself, which stays immutable for the export).
void mount_ram_copy()
{
    s.ram_len = s.snap_len + kPage;  // one spare page so NVS can garbage-collect
    s.ram = FAULT(ram_alloc) ? nullptr : psram_alloc(s.ram_len);
    s.ram_alloc = s.ram ? s.ram_len : 0;
    if (s.ram == nullptr) {
        s.reason = NVS_GUARD_REASON_RAM_MOUNT_FAILED;
        degrade_to_blank();
        return;
    }
    copy_yielding(s.ram, s.snap, s.snap_len);
    memset(s.ram + s.snap_len, 0xff, kPage);

    const int64_t tm = esp_timer_get_time();
    esp_err_t err = FAULT(ram_mount) ? ESP_FAIL : arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len);
    s.metrics.mount_us = us_since(tm);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RAM copy of the settings failed to mount: %s", esp_err_to_name(err));
        s.reason = NVS_GUARD_REASON_RAM_MOUNT_FAILED;
        degrade_to_blank();
        return;
    }
    if (!check_critical_groups()) {
        ESP_LOGE(TAG, "Could not clear a damaged critical setting; using defaults");
        s.reason = NVS_GUARD_REASON_CRITICAL_CHECK_FAILED;
        degrade_to_blank();
        return;
    }
    s.mode = NVS_STORE_RAM;
    report_lost();
    ESP_LOGW(TAG, "Running from a RAM copy of the settings: changes last until restart "
                  "(%u not loaded, %u groups reset)",
             static_cast<unsigned>(s.lost), static_cast<unsigned>(s.dropped));
}

// The flash mount failed with `err`. Never writes or erases flash. Only the
// two approved errors take a snapshot (unless the fixture supplied one); any
// other error goes straight to built-in defaults.
void handle_mount_failure(const esp_partition_t* part, esp_err_t err, bool have_snapshot)
{
    if (err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // The OTA hold depends on this flag alone, not on the snapshot or
        // the blank store working.
        s.new_version = true;
        s.reason = NVS_GUARD_REASON_NEW_VERSION;
        if (!have_snapshot) take_snapshot(part);  // for the backup download only
        degrade_to_blank();
        return;
    }
    if (err != ESP_ERR_NVS_NO_FREE_PAGES) {
        s.reason = NVS_GUARD_REASON_MOUNT_ERROR;
        degrade_to_blank();
        return;
    }
    s.reason = NVS_GUARD_REASON_NO_FREE_PAGES;
    if (!have_snapshot && !take_snapshot(part)) {
        s.reason = NVS_GUARD_REASON_SNAPSHOT_FAILED;
        degrade_to_blank();
        return;
    }
    mount_ram_copy();
}

// ---------------------------------------------------------------------------
// Test firmware fixture: a one-shot rescue boot over an image built in PSRAM
// from a read-only copy of the live partition. RTC memory, never NVS.
// ---------------------------------------------------------------------------

#ifdef CONFIG_TEST_ENDPOINTS
constexpr uint32_t kArmMagic = 0x4e565332;    // "NVS2" (layout 2: auth_setup)
constexpr uint32_t kReportMagic = 0x4e565353;  // "NVSS" (layout 2: scan metrics)

struct Arm {
    uint32_t magic;
    char variant[16];
    uint32_t fault;       // NVS_GUARD_TEST_FAULT_*
    uint32_t auth_setup;  // NVS_GUARD_TEST_AUTH_*
    uint32_t check;
};

uint32_t s_fault = 0;       // this boot's injected fixture fault
uint32_t s_auth_setup = 0;  // this boot's faked sign-in setup state

RTC_NOINIT_ATTR Arm s_arm;
RTC_NOINIT_ATTR nvs_guard_test_report_t s_report;
RTC_NOINIT_ATTR uint32_t s_report_magic;

uint32_t arm_check(const Arm& a)
{
    uint32_t h = a.magic ^ 0x9e3779b9u;
    for (char c : a.variant) h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    h = (h ^ a.fault) * 16777619u;
    h = (h ^ a.auth_setup) * 16777619u;
    return h;
}

const char* const kVariants[] = {"ram", "new_version", "no_store", "defaults_ui", "no_store_ui",
                                 "ram_lost", "new_version_ui", "no_store_nonet"};

const char* take_arm()
{
    if (s_arm.magic != kArmMagic || s_arm.check != arm_check(s_arm)) {
        memset(&s_arm, 0, sizeof(s_arm));
        return nullptr;
    }
    const char* v = nullptr;
    for (const char* k : kVariants) {
        if (strncmp(s_arm.variant, k, sizeof(s_arm.variant)) == 0) v = k;
    }
    s_fault = v ? s_arm.fault : 0;
    s_auth_setup = v ? s_arm.auth_setup : 0;
    memset(&s_arm, 0, sizeof(s_arm));  // one shot
    return v;
}

void save_report(bool restarted)
{
    nvs_guard_test_report_t r = {};
    strncpy(r.variant, s.fixture ? s.fixture : "", sizeof(r.variant) - 1);
    strncpy(r.mode, nvs_guard_mode_key(s.mode), sizeof(r.mode) - 1);
    strncpy(r.reason, nvs_guard_reason_key(s.reason), sizeof(r.reason) - 1);
    strncpy(r.rejected, s_report.rejected, sizeof(r.rejected) - 1);
    r.metrics = s.metrics;
    r.lost = s.lost;
    memcpy(r.nvs_sha256_at_boot, s_report.nvs_sha256_at_boot, sizeof(r.nvs_sha256_at_boot));
    r.auto_restarted = restarted;
    r.uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
    s_report = r;
    s_report_magic = kReportMagic;
}

void restart_task(void*)
{
    // DEGRADED variants have no Wi-Fi; come back on their own.
    vTaskDelay(pdMS_TO_TICKS(90 * 1000));
    s.metrics.internal_free_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    save_report(true);
    ESP_LOGW(TAG, "Fixture boot over: restarting into the normal settings");
    esp_restart();
}

// The fixture could not be set up: free what it took and boot normally.
bool reject_fixture(const char* why, uint8_t* img, uint8_t* tmp)
{
    ESP_LOGE(TAG, "Fixture boot '%s' rejected: %s; booting normally", s.fixture, why);
    memset(s_report.rejected, 0, sizeof(s_report.rejected));
    strncpy(s_report.rejected, why, sizeof(s_report.rejected) - 1);
    if (arctic_nvs_ram_is_mounted(kLabel) &&
        (s_fault == NVS_GUARD_TEST_FAULT_UNMOUNT || arctic_nvs_ram_unmount(kLabel) != ESP_OK)) {
        // A RAM store is still registered over one of these buffers, so they
        // can't be freed and flash can't be mounted under the same label. The
        // arm is already consumed: restart into a normal boot.
        ESP_LOGE(TAG, "Fixture RAM store would not unmount; restarting into a normal boot");
        strncpy(s_report.rejected, "unmount", sizeof(s_report.rejected) - 1);
        save_report(false);
        esp_restart();
    }
    heap_caps_free(tmp);
    heap_caps_free(img);
    if (s.ram != img && s.ram != tmp) heap_caps_free(s.ram);
    s.snap = nullptr;
    s.snap_len = 0;
    s.ram = nullptr;
    s.ram_len = s.ram_alloc = 0;
    s.mode = NVS_STORE_FLASH;
    s.reason = NVS_GUARD_REASON_NONE;
    s.has_store = true;
    save_report(false);
    return false;
}

// Build the fixture image and run the same rescue path the field would.
// Returns true if it handled the boot; false means "boot normally".
bool run_fixture(const esp_partition_t* part)
{
    const char* v = take_arm();
    if (v == nullptr) return false;
    s.fixture = v;
    memset(s_report.rejected, 0, sizeof(s_report.rejected));
    ESP_LOGW(TAG, "Test fixture boot '%s': the live settings partition is only read", v);

    memset(s_report.nvs_sha256_at_boot, 0, sizeof(s_report.nvs_sha256_at_boot));
    esp_partition_get_sha256(part, s_report.nvs_sha256_at_boot);

    const size_t len = part->size;
    uint8_t* img = psram_alloc(len);
    const int64_t ts = esp_timer_get_time();
    if (img == nullptr || !read_partition(part, img, len)) {
        return reject_fixture("read", img, nullptr);
    }
    s.metrics.snapshot_us = us_since(ts);

    if (strcmp(v, "defaults_ui") == 0 || strcmp(v, "no_store_ui") == 0 ||
        strcmp(v, "new_version_ui") == 0) {
        // UI-only: Defaults mode on screen and in the API, but the store is a
        // RAM copy of the live settings so Wi-Fi and sign-in keep working for
        // screenshots. Not a test of the degraded runtime.
        s.ram_len = len + kPage;
        s.ram = psram_alloc(s.ram_len);
        if (s.ram == nullptr) return reject_fixture("alloc", img, nullptr);
        s.ram_alloc = s.ram_len;
        copy_yielding(s.ram, img, len);
        memset(s.ram + len, 0xff, kPage);
        if (arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len) != ESP_OK) {
            return reject_fixture("mount", img, nullptr);
        }
        if (s_fault != 0) return reject_fixture("injected", img, nullptr);
        s.snap = img;
        s.snap_len = len;
        s.mode = NVS_STORE_DEGRADED;
        s.new_version = strcmp(v, "new_version_ui") == 0;
        s.reason = s.new_version ? NVS_GUARD_REASON_NEW_VERSION : NVS_GUARD_REASON_RAM_MOUNT_FAILED;
        s.has_store = true;
        save_report(false);
        return true;
    }

    esp_err_t err = ESP_ERR_NVS_NEW_VERSION_FOUND;
    if (strcmp(v, "no_store") == 0 || strcmp(v, "no_store_nonet") == 0) {
        g_inject_blank_fail = true;
    } else {
        if (strcmp(v, "ram") == 0 || strcmp(v, "ram_lost") == 0) {
            nvs_raw::make_no_free_pages(img, len);
            if (strcmp(v, "ram_lost") == 0) {
                // One non-critical string damaged, so the report has a loss.
                static const char* const keep[] = {"auth", "wifi_creds", "tls", "nvs.net80211",
                                                   "phy", "boot_ev", "ota_commit"};
                char what[40] = "";
                if (!nvs_raw::corrupt_one_string(img, len, keep, sizeof(keep) / sizeof(keep[0]),
                                                 what, sizeof(what))) {
                    return reject_fixture("no string", img, nullptr);
                }
                ESP_LOGW(TAG, "Fixture: damaged the value of %s", what);
            }
        } else {
            nvs_raw::make_newer_version(img, len);
        }
        // Stand-in for the flash mount: IDF's loader over a throwaway copy
        // of the damaged image (the loader may write to what it mounts).
        uint8_t* tmp = psram_alloc(len);
        if (tmp == nullptr) return reject_fixture("alloc", img, nullptr);
        copy_yielding(tmp, img, len);
        err = arctic_nvs_ram_mount(kLabel, tmp, len);
        if (err == ESP_OK) return reject_fixture("image mounted", img, tmp);
        heap_caps_free(tmp);
    }
    // The damaged image is what "flash" held: it becomes the snapshot.
    s.snap = img;
    s.snap_len = len;
    handle_mount_failure(part, err, true);
    if (s.mode == NVS_STORE_DEGRADED) {
        save_report(false);
        if (xTaskCreate(restart_task, "nvs_fix_rst", 3072, nullptr, 1, nullptr) != pdPASS) {
            ESP_LOGE(TAG, "Fixture restart task failed; restarting now");
            esp_restart();
        }
    }
    return true;
}
#endif

}  // namespace

#ifdef NVS_GUARD_HOST_TEST
nvs_guard_faults_t nvs_guard_faults = {};

extern "C" void nvs_guard_host_reset(void)
{
    if (arctic_nvs_ram_is_mounted(kLabel)) arctic_nvs_ram_unmount(kLabel);
    if (s.ram != s.snap) heap_caps_free(s.ram);
    heap_caps_free(s.snap);
    s = State{};
    g_inject_blank_fail = false;
    nvs_guard_faults = {};
}
#endif

extern "C" void nvs_guard_init(void)
{
    const int64_t t0 = esp_timer_get_time();
    s.metrics.internal_free_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, kLabel);
    if (part == nullptr || part->size != kExpectedSize || part->size % kPage != 0 ||
        part->encrypted) {
        ESP_LOGE(TAG, "Settings partition missing or unexpected; not mounting it");
        s.reason = NVS_GUARD_REASON_UNSUPPORTED_GEOMETRY;
        degrade_to_blank();
        goto done;
    }

#ifdef CONFIG_TEST_ENDPOINTS
    if (run_fixture(part)) goto done;
#endif
    {
        esp_err_t err = nvs_flash_init();
        if (err == ESP_OK) {
            return;  // FLASH mode: no snapshot, no extra memory
        }
        ESP_LOGE(TAG, "Settings partition failed to mount (%s). It will not be erased or "
                      "written this boot.", esp_err_to_name(err));
        // Nothing is registered after a failed nvs_flash_init (IDF deletes the
        // storage and the partition object), so "nvs" is free for a RAM store.
        handle_mount_failure(part, err, false);
    }

done:
    s.metrics.total_us = us_since(t0);
    s.metrics.psram_retained = static_cast<uint32_t>(
        (s.snap ? s.snap_len : 0) + (s.ram != s.snap ? s.ram_alloc : 0));
    s.metrics.internal_free_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s.metrics.internal_largest_after = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s.metrics.internal_min_free = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    s.metrics.stack_hwm_bytes = uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
    ESP_LOGW(TAG, "Settings store: %s (%s) in %u ms (longest step %u us), PSRAM kept %u B, "
                  "internal free %u -> %u",
             nvs_guard_mode_key(s.mode), nvs_guard_reason_key(s.reason),
             static_cast<unsigned>(s.metrics.total_us / 1000),
             static_cast<unsigned>(s.metrics.max_step_us),
             static_cast<unsigned>(s.metrics.psram_retained),
             static_cast<unsigned>(s.metrics.internal_free_before),
             static_cast<unsigned>(s.metrics.internal_free_after));
#ifdef CONFIG_TEST_ENDPOINTS
    if (s.fixture && s_report.rejected[0] == '\0') save_report(false);
#endif
}
extern "C" nvs_store_mode_t nvs_guard_mode(void) { return s.mode; }
extern "C" nvs_guard_reason_t nvs_guard_reason(void) { return s.reason; }
extern "C" bool nvs_guard_persistent(void) { return s.mode == NVS_STORE_FLASH; }
extern "C" bool nvs_guard_has_store(void) { return s.has_store; }
extern "C" bool nvs_guard_show_no_store(void)
{
    if (!s.has_store) return true;
    return s.fixture != nullptr && strcmp(s.fixture, "no_store_ui") == 0;
}
extern "C" bool nvs_guard_new_version(void) { return s.new_version; }
extern "C" uint32_t nvs_guard_lost_count(void) { return s.lost; }
extern "C" uint32_t nvs_guard_absent_count(void) { return s.absent; }
extern "C" uint32_t nvs_guard_replaced_count(void) { return s.replaced; }
extern "C" uint32_t nvs_guard_unidentified_count(void) { return s.unidentified; }
extern "C" bool nvs_guard_scan_ran(void) { return s.scan_ran; }
extern "C" bool nvs_guard_scan_complete(void) { return s.scan_ran && s.scan_complete; }
extern "C" uint32_t nvs_guard_lost_name_count(void) { return s.lost_names; }
extern "C" const char* nvs_guard_lost_name(uint32_t i)
{
    return i < s.lost_names ? s.lost_name[i] : nullptr;
}
extern "C" uint32_t nvs_guard_dropped_group_count(void) { return s.dropped; }
extern "C" const char* nvs_guard_dropped_group(uint32_t i)
{
    return i < s.dropped ? s.dropped_group[i] : nullptr;
}
extern "C" const uint8_t* nvs_guard_snapshot(size_t* len)
{
    if (len) *len = s.snap ? s.snap_len : 0;
    return s.snap;
}
extern "C" const nvs_guard_metrics_t* nvs_guard_metrics(void) { return &s.metrics; }
extern "C" const char* nvs_guard_fixture(void) { return s.fixture; }

extern "C" const char* nvs_guard_mode_key(nvs_store_mode_t mode)
{
    switch (mode) {
        case NVS_STORE_FLASH: return "flash";
        case NVS_STORE_RAM: return "ram";
        case NVS_STORE_DEGRADED: return "degraded";
    }
    return "flash";
}

extern "C" const char* nvs_guard_reason_key(nvs_guard_reason_t r)
{
    switch (r) {
        case NVS_GUARD_REASON_NONE: return "none";
        case NVS_GUARD_REASON_NO_FREE_PAGES: return "no_free_pages";
        case NVS_GUARD_REASON_NEW_VERSION: return "new_version";
        case NVS_GUARD_REASON_UNSUPPORTED_GEOMETRY: return "unsupported_geometry";
        case NVS_GUARD_REASON_MOUNT_ERROR: return "mount_error";
        case NVS_GUARD_REASON_SNAPSHOT_FAILED: return "snapshot_failed";
        case NVS_GUARD_REASON_RAM_MOUNT_FAILED: return "ram_mount_failed";
        case NVS_GUARD_REASON_CRITICAL_CHECK_FAILED: return "critical_check_failed";
    }
    return "none";
}

#ifdef CONFIG_TEST_ENDPOINTS
extern "C" bool nvs_guard_test_arm(const char* variant, uint32_t fault, uint32_t auth_setup)
{
    if (fault > NVS_GUARD_TEST_FAULT_UNMOUNT) return false;
    if (auth_setup > NVS_GUARD_TEST_AUTH_INCOMPLETE) return false;
    if (variant == nullptr) return false;
    for (const char* k : kVariants) {
        if (strcmp(variant, k) == 0) {
            Arm a = {};
            a.magic = kArmMagic;
            strncpy(a.variant, k, sizeof(a.variant) - 1);
            a.fault = fault;
            a.auth_setup = auth_setup;
            a.check = arm_check(a);
            s_arm = a;
            s_report_magic = 0;
            return true;
        }
    }
    return false;
}

extern "C" uint32_t nvs_guard_test_auth_setup(void) { return s_auth_setup; }

extern "C" void nvs_guard_test_disarm(void)
{
    memset(&s_arm, 0, sizeof(s_arm));
}

extern "C" bool nvs_guard_test_report(nvs_guard_test_report_t* out)
{
    if (out == nullptr || s_report_magic != kReportMagic) return false;
    *out = s_report;
    return true;
}
#endif
