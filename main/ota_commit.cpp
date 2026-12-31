#include "ota_commit.h"
#include "sdkconfig.h"

#include "ota_manager.h"
#include "ota_commit_policy.h"
#include "nvs_guard.h"
#include "wifi_manager.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <string.h>

#include <atomic>

static const char* TAG = "ota_commit";

#define NVS_NAMESPACE       "ota_commit"
#define NVS_KEY_COMMISSIONED "commissioned"

// How long an as-yet-uncommissioned device waits for a network before it
// commits on UI alone. A device that has never had an IP is being set up from
// the touchscreen (there is no SoftAP provisioning path on this hardware), so
// it may legitimately never connect. The grace only exists so that a device
// which *is* about to connect records itself commissioned first, rather than
// taking the weaker UI-only path by racing DHCP.
static const int64_t UNCOMMISSIONED_GRACE_US = 120LL * 1000000LL;

// Nag cadence for an image that is stuck uncommitted, so the reason is visible
// in the serial log without flooding it.
static const int64_t NAG_INTERVAL_US = 60LL * 1000000LL;

static bool s_ui_ready = false;
static bool s_network_seen = false;
static bool s_commissioned = false;
static bool s_committed = false;
static bool s_logged_pending = false;
static int64_t s_first_eval_us = 0;
static int64_t s_next_nag_us = 0;
static const char* s_status = "not_pending";
// testfw: keep a pending image uncommitted. One boot only and time-bounded:
// a test that dies before clearing it can't leave a unit stuck uncommitted.
static std::atomic<bool> s_hold{false};
static std::atomic<int64_t> s_hold_until_us{0};
static const int64_t HOLD_MAX_US = 20LL * 60LL * 1000000LL;

#ifdef CONFIG_TEST_ENDPOINTS
#define NVS_TEST_NAMESPACE "testfw"
#define NVS_KEY_OTA_HOLD   "ota_hold"

// The NVS flag carries the hold across exactly one reboot (into the image
// under test): it is consumed here, and the hold then lapses after
// HOLD_MAX_US even if nobody clears it.
static void load_hold(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_TEST_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    uint8_t v = 0;
    const bool armed = nvs_get_u8(nvs, NVS_KEY_OTA_HOLD, &v) == ESP_OK && v != 0;
    if (armed) {
        esp_err_t err = nvs_erase_key(nvs, NVS_KEY_OTA_HOLD);
        if (err == ESP_OK) err = nvs_commit(nvs);
        if (err != ESP_OK) {
            // Can't consume it: don't hold, or it would apply to every boot.
            ESP_LOGE(TAG, "Test commit hold not applied: clearing NVS failed (%s)", esp_err_to_name(err));
        } else {
            s_hold_until_us.store(esp_timer_get_time() + HOLD_MAX_US);
            s_hold.store(true);
            ESP_LOGW(TAG, "Test commit hold active for this boot (max %lld s)", (long long)(HOLD_MAX_US / 1000000));
        }
    }
    nvs_close(nvs);
}

bool ota_commit_test_set_hold(bool hold)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_TEST_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return false;
    err = hold ? nvs_set_u8(nvs, NVS_KEY_OTA_HOLD, 1) : nvs_erase_key(nvs, NVS_KEY_OTA_HOLD);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Test commit hold: NVS write failed (%s)", esp_err_to_name(err));
        return false;
    }
    s_hold_until_us.store(esp_timer_get_time() + HOLD_MAX_US);
    s_hold.store(hold);
    ESP_LOGW(TAG, "Test commit hold %s", hold ? "set: pending images stay uncommitted" : "cleared");
    return true;
}
#endif

bool ota_commit_hold_active(void)
{
    if (!s_hold.load()) return false;
    if (esp_timer_get_time() < s_hold_until_us.load()) return true;
    s_hold.store(false);
    ESP_LOGW(TAG, "Test commit hold expired");
    return false;
}

static void persist_commissioned(void)
{
    if (s_commissioned) {
        return;
    }
    s_commissioned = true;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        // Non-fatal: the latch is an optimisation for the *next* boot. Losing
        // it only means a future uncommissioned-looking boot takes the weaker
        // UI-only path, which is what the old firmware did unconditionally.
        ESP_LOGW(TAG, "Could not open NVS to record commissioning: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_u8(nvs, NVS_KEY_COMMISSIONED, 1);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not persist commissioning latch: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Device commissioned — future OTAs must prove reachability to commit");
    }
    nvs_close(nvs);
}

void ota_commit_init(void)
{
    using namespace ota_commit_policy;
    nvs_handle_t nvs;
    Read read = Read::Error;
    uint8_t v = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_u8(nvs, NVS_KEY_COMMISSIONED, &v);
        nvs_close(nvs);
    }
    if (err == ESP_OK) {
        read = Read::Ok;
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        read = Read::NotFound;
    }
    const Flag flag = classify(nvs_guard_persistent(), read, v);
    s_commissioned = commissioned(flag);
#ifdef CONFIG_TEST_ENDPOINTS
    load_hold();
#endif
    ESP_LOGI(TAG, "Commit criteria armed (commissioned=%s%s)", s_commissioned ? "yes" : "no",
             flag == Flag::Unknown ? ", assumed: latch unreadable or settings not loaded" : "");
}
void ota_commit_note_ui_ready(void)
{
    s_ui_ready = true;
}

bool ota_commit_is_commissioned(void)
{
    return s_commissioned;
}

const char* ota_commit_status(void)
{
    return s_status;
}

// Reachability means an association plus an address we could actually be
// contacted on. Deliberately local: no server round-trip, so a device whose
// AP is up but whose internet is down still commits.
static bool network_is_up(void)
{
    if (wifi_mgr_get_state() != WIFI_MGR_STATE_CONNECTED) {
        return false;
    }
    char ip[16] = {0};
    if (!wifi_mgr_get_ip_addr(ip, sizeof(ip))) {
        return false;
    }
    return ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0;
}

static void commit(const char* why)
{
    if (nvs_guard_new_version()) {
        s_status = "held_nvs_new_version";  // never reached; belt and braces (#461)
        return;
    }
    ESP_LOGI(TAG, "Commit criteria met (%s) — marking firmware valid", why);
    ota_mgr_mark_valid();
    s_committed = true;
    s_status = "committed";
}

void ota_commit_eval(void)
{
    if (s_committed) {
        return;
    }

    // Latch reachability regardless of pending state, so the commissioned flag
    // is recorded on ordinary boots too and is already present the first time
    // an OTA lands.
    if (!s_network_seen && network_is_up()) {
        s_network_seen = true;
        persist_commissioned();
    }

    const bool pending = ota_mgr_is_pending_verify();
    const int64_t now = esp_timer_get_time();
    if (pending && s_first_eval_us == 0) {
        s_first_eval_us = now;
        s_next_nag_us = now + NAG_INTERVAL_US;
    }
    if (pending && !s_logged_pending) {
        s_logged_pending = true;
        ESP_LOGW(TAG, "OTA_PENDING_VERIFY firmware is unverified; commit requires %s",
                 s_commissioned ? "UI + network reachability" : "UI (device not yet commissioned)");
    }

    ota_commit_policy::Inputs in{};
    in.pending = pending;
    in.ui_ready = s_ui_ready;
    in.test_hold = pending && s_ui_ready && ota_commit_hold_active();
    in.nvs_new_version = nvs_guard_new_version();
    in.network_seen = s_network_seen;
    in.commissioned = s_commissioned;
    in.grace_over = pending && now - s_first_eval_us >= UNCOMMISSIONED_GRACE_US;
    const ota_commit_policy::Decision d = ota_commit_policy::decide(in);

    if (d.commit) {
        commit(s_network_seen ? "ui+network" : "ui-only:never-commissioned");
        return;
    }
    s_status = d.status;
    if (now < s_next_nag_us) return;
    if (strcmp(d.status, "held_nvs_new_version") == 0) {
        s_next_nag_us = now + NAG_INTERVAL_US;
        ESP_LOGW(TAG, "OTA_COMMIT_HELD settings are from a newer firmware; this image stays "
                      "unverified and a restart rolls back");
    } else if (strcmp(d.status, "waiting_for_network") == 0) {
        // Commissioned (or unknown) but not reachable on this boot. Stay
        // pending, deliberately forever: no forced reboot. If the network
        // returns we commit then; if the device reboots first the bootloader
        // rolls this image back.
        s_next_nag_us = now + NAG_INTERVAL_US;
        ESP_LOGW(TAG,
                 "OTA_COMMIT_BLOCKED no network since boot (%lld s); firmware stays unverified "
                 "and will roll back if the device reboots",
                 (long long)((now - s_first_eval_us) / 1000000LL));
    }
}
