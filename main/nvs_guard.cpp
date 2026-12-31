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
    uint32_t lost = 0;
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

Check str_check(nvs_handle_t h, const char* key, size_t min_len, size_t max_len,
                bool (*ok_char)(const char* s, size_t n))
{
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, nullptr, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Check::Absent;
    if (err != ESP_OK || len == 0 || len - 1 < min_len || len - 1 > max_len) return Check::Bad;
    char buf[96];
    if (len > sizeof(buf)) return Check::Bad;
    if (nvs_get_str(h, key, buf, &len) != ESP_OK) return Check::Bad;
    if (strnlen(buf, len) != len - 1) return Check::Bad;
    if (ok_char && !ok_char(buf, len - 1)) return Check::Bad;
    return Check::Present;
}

bool printable(const char* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (p[i] < 0x20 || p[i] > 0x7e) return false;
    }
    return true;
}

bool hex(const char* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (!isxdigit(static_cast<unsigned char>(p[i]))) return false;
    }
    return true;
}

bool any_bytes(const char*, size_t) { return true; }

bool wifi_password(const char* p, size_t n)
{
    if (n == 0) return true;                 // open network
    if (n == 64) return hex(p, n);           // raw PSK
    return n >= 8 && n <= 63 && printable(p, n);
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

Check blob_exact(nvs_handle_t h, const char* key, size_t want)
{
    size_t len = 0;
    Check c = blob_size(h, key, &len);
    if (c == Check::Present && len != want) return Check::Bad;
    return c;
}

// auth_manager.cpp: stored_clients_t = 8-byte header + count * 86, version 1,
// at most AUTH_INTEGRATION_MAX_CLIENTS (4).
Check ha_clients(nvs_handle_t h)
{
    size_t len = 0;
    Check c = blob_size(h, "ha_clients", &len);
    if (c != Check::Present) return c;
    if (len < 8 || len > 8 + 4 * 86 || (len - 8) % 86 != 0) return Check::Bad;
    uint8_t hdr[8];
    size_t hl = sizeof(hdr);
    uint8_t full[8 + 4 * 86];
    size_t fl = len;
    if (nvs_get_blob(h, "ha_clients", full, &fl) != ESP_OK || fl != len) return Check::Bad;
    memcpy(hdr, full, hl);
    if (hdr[0] != 1 || hdr[1] > 4 || len != 8 + static_cast<size_t>(hdr[1]) * 86) return Check::Bad;
    return Check::Present;
}

// auth_manager.cpp: stored_sessions_t = version, count, count * 40.
Check sessions(nvs_handle_t h)
{
    size_t len = 0;
    Check c = blob_size(h, "sessions", &len);
    if (c != Check::Present) return c;
    if (len < 2 || len > 2 + 4 * 40) return Check::Bad;
    uint8_t buf[2 + 4 * 40];
    size_t bl = len;
    if (nvs_get_blob(h, "sessions", buf, &bl) != ESP_OK || bl != len) return Check::Bad;
    if (buf[0] != 1 || buf[1] > 4 || len != 2 + static_cast<size_t>(buf[1]) * 40) return Check::Bad;
    return Check::Present;
}

bool auth_group_ok(nvs_handle_t h)
{
    if (str_check(h, "username", 1, 32, printable) == Check::Bad) return false;
    if (blob_exact(h, "pass_hash", 32) == Check::Bad) return false;
    if (str_check(h, "api_key", 32, 32, hex) == Check::Bad) return false;
    if (blob_exact(h, "ha_hash", 32) == Check::Bad) return false;
    if (ha_clients(h) == Check::Bad) return false;
    if (sessions(h) == Check::Bad) return false;
    return true;
}

bool wifi_group_ok(nvs_handle_t h)
{
    if (str_check(h, "ssid", 1, 32, any_bytes) == Check::Bad) return false;
    if (str_check(h, "password", 0, 64, wifi_password) == Check::Bad) return false;
    return true;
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

    uint8_t* buf = psram_alloc(cl + kl);
    if (buf == nullptr) return false;
    bool ok = nvs_get_blob(h, cert_key, buf, &cl) == ESP_OK &&
              nvs_get_blob(h, key_key, buf + cl, &kl) == ESP_OK;
    if (ok) {
        mbedtls_x509_crt crt;
        mbedtls_pk_context pk;
        mbedtls_x509_crt_init(&crt);
        mbedtls_pk_init(&pk);
        ok = mbedtls_x509_crt_parse(&crt, buf, cl) == 0 &&
             mbedtls_pk_parse_key(&pk, buf + cl, kl, nullptr, 0) == 0 &&
             mbedtls_pk_check_pair(&crt.pk, &pk) == 0;
        mbedtls_pk_free(&pk);
        mbedtls_x509_crt_free(&crt);
    }
    memset(buf, 0, cl + kl);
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
// Lost-settings report: CRC-valid keys in the snapshot that the RAM store no
// longer has. The names come from the damaged image, so only names made of
// [A-Za-z0-9_.-] are shown; the rest are counted. A key IDF kept may still be
// an older copy of the value; that is the accepted risk in #461.
// ---------------------------------------------------------------------------

struct LostCtx {
    uint32_t* seen;  // FNV-1a hashes of reported (ns, key), to count each once
    size_t seen_n;
    size_t seen_cap;
};

uint32_t fnv(const char* a, const char* b)
{
    uint32_t h = 2166136261u;
    for (const char* p = a; *p; ++p) { h ^= static_cast<uint8_t>(*p); h *= 16777619u; }
    h ^= '/'; h *= 16777619u;
    for (const char* p = b; *p; ++p) { h ^= static_cast<uint8_t>(*p); h *= 16777619u; }
    return h;
}

bool lost_visit(const nvs_raw::KeyEntry& e, void* vctx)
{
    LostCtx* ctx = static_cast<LostCtx*>(vctx);
    const uint32_t h = fnv(e.ns, e.key);
    for (size_t i = 0; i < ctx->seen_n; ++i) {
        if (ctx->seen[i] == h) return true;
    }
    if (ctx->seen_n < ctx->seen_cap) ctx->seen[ctx->seen_n++] = h;

    bool present = false;
    if (e.ns[0] != '\0') {
        nvs_handle_t nh = 0;
        if (nvs_open_from_partition(kLabel, e.ns, NVS_READONLY, &nh) == ESP_OK) {
            nvs_type_t t;
            present = nvs_find_key(nh, e.key, &t) == ESP_OK;
            nvs_close(nh);
        }
    }
    if (present) return true;
    ++s.lost;
    if (e.printable && s.lost_names < kMaxLostNames) {
        snprintf(s.lost_name[s.lost_names++], kNameLen, "%.15s/%.15s", e.ns, e.key);
    }
    return true;
}

void report_lost()
{
    LostCtx ctx{};
    ctx.seen_cap = 2048;
    ctx.seen = static_cast<uint32_t*>(heap_caps_malloc(ctx.seen_cap * sizeof(uint32_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (ctx.seen == nullptr) ctx.seen_cap = 0;
    nvs_raw::for_each_key(s.snap, s.snap_len, lost_visit, &ctx);
    heap_caps_free(ctx.seen);
}

// ---------------------------------------------------------------------------
// Mounting
// ---------------------------------------------------------------------------

bool g_inject_blank_fail = false;  // testfw "no_store"

void degrade_to_blank()
{
    s.mode = NVS_STORE_DEGRADED;
    if (s.ram != nullptr && arctic_nvs_ram_is_mounted(kLabel)) {
        arctic_nvs_ram_unmount(kLabel);
    }
    const size_t blank_len = kExpectedSize;
    if (s.ram == nullptr) {
        s.ram = psram_alloc(blank_len + kPage);
        s.ram_alloc = s.ram ? blank_len + kPage : 0;
    }
    if (s.ram == nullptr || g_inject_blank_fail) {
        s.has_store = false;
        ESP_LOGE(TAG, "No settings store at all this boot: control and touchscreen only");
        return;
    }
    s.ram_len = blank_len;
    memset(s.ram, 0xff, s.ram_len);
    esp_err_t err = arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len);
    if (err != ESP_OK) {
        s.has_store = false;
        ESP_LOGE(TAG, "Blank settings store failed to mount (%s): control and touchscreen only",
                 esp_err_to_name(err));
        return;
    }
    s.has_store = true;
    ESP_LOGW(TAG, "Running on built-in defaults; nothing is saved this boot");
}

// The flash mount failed with `err`; `img` (snap_len bytes) is what the
// partition held. Never touches flash.
void rescue(esp_err_t err, int64_t t0)
{
    if (err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        s.new_version = true;
        s.reason = NVS_GUARD_REASON_NEW_VERSION;
        degrade_to_blank();
        return;
    }
    if (err != ESP_ERR_NVS_NO_FREE_PAGES) {
        s.reason = NVS_GUARD_REASON_MOUNT_ERROR;
        degrade_to_blank();
        return;
    }

    s.reason = NVS_GUARD_REASON_NO_FREE_PAGES;
    s.ram_len = s.snap_len + kPage;  // one spare page so NVS can garbage-collect
    s.ram = psram_alloc(s.ram_len);
    s.ram_alloc = s.ram ? s.ram_len : 0;
    if (s.ram == nullptr) {
        s.reason = NVS_GUARD_REASON_RAM_MOUNT_FAILED;
        degrade_to_blank();
        return;
    }
    memcpy(s.ram, s.snap, s.snap_len);
    memset(s.ram + s.snap_len, 0xff, kPage);

    const int64_t tm = esp_timer_get_time();
    err = arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len);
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
    (void)t0;
    ESP_LOGW(TAG, "Running from a RAM copy of the settings: changes last until restart "
                  "(%u not loaded, %u groups reset)",
             static_cast<unsigned>(s.lost), static_cast<unsigned>(s.dropped));
}

// ---------------------------------------------------------------------------
// Test firmware fixture: a one-shot rescue boot over an image built in PSRAM
// from a read-only copy of the live partition. RTC memory, never NVS.
// ---------------------------------------------------------------------------

#ifdef CONFIG_TEST_ENDPOINTS
constexpr uint32_t kArmMagic = 0x4e565331;    // "NVS1"
constexpr uint32_t kReportMagic = 0x4e565352;  // "NVSR"

struct Arm {
    uint32_t magic;
    char variant[16];
    uint32_t check;
};

RTC_NOINIT_ATTR Arm s_arm;
RTC_NOINIT_ATTR nvs_guard_test_report_t s_report;
RTC_NOINIT_ATTR uint32_t s_report_magic;

uint32_t arm_check(const Arm& a)
{
    uint32_t h = a.magic ^ 0x9e3779b9u;
    for (char c : a.variant) h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    return h;
}

const char* const kVariants[] = {"ram", "new_version", "no_store", "defaults_ui"};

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
    memset(&s_arm, 0, sizeof(s_arm));  // one shot
    return v;
}

void save_report(bool restarted)
{
    nvs_guard_test_report_t r = {};
    strncpy(r.variant, s.fixture ? s.fixture : "", sizeof(r.variant) - 1);
    strncpy(r.mode, nvs_guard_mode_key(s.mode), sizeof(r.mode) - 1);
    strncpy(r.reason, nvs_guard_reason_key(s.reason), sizeof(r.reason) - 1);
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

// Build the fixture image and run the same rescue path the field would.
// Returns true if it handled the boot.
bool run_fixture(const esp_partition_t* part, int64_t t0)
{
    const char* v = take_arm();
    if (v == nullptr) return false;
    s.fixture = v;
    ESP_LOGW(TAG, "Test fixture boot '%s': the live settings partition is only read", v);

    memset(s_report.nvs_sha256_at_boot, 0, sizeof(s_report.nvs_sha256_at_boot));
    esp_partition_get_sha256(part, s_report.nvs_sha256_at_boot);

    s.snap_len = part->size;
    s.snap = psram_alloc(s.snap_len);
    if (s.snap == nullptr || esp_partition_read_raw(part, 0, s.snap, s.snap_len) != ESP_OK) {
        s.reason = NVS_GUARD_REASON_SNAPSHOT_FAILED;
        degrade_to_blank();
        save_report(false);
        return true;
    }

    if (strcmp(v, "defaults_ui") == 0) {
        // UI-only: Defaults mode on screen and in the API, but the store is a
        // RAM copy of the live settings so Wi-Fi and sign-in keep working for
        // screenshots. Not a test of the degraded runtime.
        s.ram_len = s.snap_len + kPage;
        s.ram = psram_alloc(s.ram_len);
        s.ram_alloc = s.ram ? s.ram_len : 0;
        if (s.ram) {
            memcpy(s.ram, s.snap, s.snap_len);
            memset(s.ram + s.snap_len, 0xff, kPage);
        }
        s.mode = NVS_STORE_DEGRADED;
        s.reason = NVS_GUARD_REASON_RAM_MOUNT_FAILED;
        s.has_store = s.ram && arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len) == ESP_OK;
        save_report(false);
        return true;
    }

    esp_err_t err = ESP_ERR_NVS_NO_FREE_PAGES;
    if (strcmp(v, "ram") == 0) {
        nvs_raw::make_no_free_pages(s.snap, s.snap_len);
    } else if (strcmp(v, "new_version") == 0) {
        nvs_raw::make_newer_version(s.snap, s.snap_len);
    } else {  // no_store
        g_inject_blank_fail = true;
        err = ESP_ERR_NVS_NEW_VERSION_FOUND;
    }
    if (!g_inject_blank_fail) {
        // Stand-in for the flash mount: IDF's loader over the damaged image.
        err = arctic_nvs_ram_mount(kLabel, s.snap, s.snap_len);
        if (err == ESP_OK) {
            arctic_nvs_ram_unmount(kLabel);  // fixture didn't take: run normally from RAM
            s.ram = s.snap;
            s.ram_len = s.snap_len;
            s.mode = NVS_STORE_RAM;
            s.reason = NVS_GUARD_REASON_NONE;
            s.has_store = arctic_nvs_ram_mount(kLabel, s.ram, s.ram_len) == ESP_OK;
            save_report(false);
            return true;
        }
    }
    s.metrics.snapshot_us = us_since(t0);
    rescue(err, t0);
    if (s.mode == NVS_STORE_DEGRADED) {
        xTaskCreate(restart_task, "nvs_fix_rst", 3072, nullptr, 1, nullptr);
    }
    return true;
}
#endif

}  // namespace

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
        return;
    }

#ifdef CONFIG_TEST_ENDPOINTS
    if (run_fixture(part, t0)) goto done;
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
        s.snap_len = part->size;
        s.snap = psram_alloc(s.snap_len);
        const int64_t ts = esp_timer_get_time();
        if (s.snap == nullptr || esp_partition_read_raw(part, 0, s.snap, s.snap_len) != ESP_OK) {
            ESP_LOGE(TAG, "Could not copy the settings partition");
            heap_caps_free(s.snap);
            s.snap = nullptr;
            s.snap_len = 0;
            s.new_version = err == ESP_ERR_NVS_NEW_VERSION_FOUND;
            s.reason = s.new_version ? NVS_GUARD_REASON_NEW_VERSION
                                     : NVS_GUARD_REASON_SNAPSHOT_FAILED;
            degrade_to_blank();
            goto done;
        }
        s.metrics.snapshot_us = us_since(ts);
        rescue(err, t0);
    }

done:
    s.metrics.total_us = us_since(t0);
    s.metrics.psram_retained = static_cast<uint32_t>(
        (s.snap ? s.snap_len : 0) + (s.ram != s.snap ? s.ram_alloc : 0));
    s.metrics.internal_free_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s.metrics.internal_largest_after = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s.metrics.stack_hwm_bytes = uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
    ESP_LOGW(TAG, "Settings store: %s (%s) in %u ms, PSRAM kept %u B, internal free %u -> %u",
             nvs_guard_mode_key(s.mode), nvs_guard_reason_key(s.reason),
             static_cast<unsigned>(s.metrics.total_us / 1000),
             static_cast<unsigned>(s.metrics.psram_retained),
             static_cast<unsigned>(s.metrics.internal_free_before),
             static_cast<unsigned>(s.metrics.internal_free_after));
#ifdef CONFIG_TEST_ENDPOINTS
    if (s.fixture) save_report(false);
#endif
}

extern "C" nvs_store_mode_t nvs_guard_mode(void) { return s.mode; }
extern "C" nvs_guard_reason_t nvs_guard_reason(void) { return s.reason; }
extern "C" bool nvs_guard_persistent(void) { return s.mode == NVS_STORE_FLASH; }
extern "C" bool nvs_guard_has_store(void) { return s.has_store; }
extern "C" bool nvs_guard_new_version(void) { return s.new_version; }
extern "C" uint32_t nvs_guard_lost_count(void) { return s.lost; }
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
extern "C" bool nvs_guard_test_arm(const char* variant)
{
    if (variant == nullptr) return false;
    for (const char* k : kVariants) {
        if (strcmp(variant, k) == 0) {
            Arm a = {};
            a.magic = kArmMagic;
            strncpy(a.variant, k, sizeof(a.variant) - 1);
            a.check = arm_check(a);
            s_arm = a;
            s_report_magic = 0;
            return true;
        }
    }
    return false;
}

extern "C" bool nvs_guard_test_report(nvs_guard_test_report_t* out)
{
    if (out == nullptr || s_report_magic != kReportMagic) return false;
    *out = s_report;
    return true;
}
#endif
