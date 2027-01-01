/*
 * Arctic Heat Pump Controller
 * REST API Server with mDNS, Web Interface, and Authentication
 */
#include "sdkconfig.h"
#include <cmath>
#include "api_server.h"
#include "filename_slug.h"
#include "settings/settings_display_screen.h"
#include "app_preferences.h"
#include "http_response.h"
#include "device_name.h"
#include "i18n/i18n.h"
#include "wifi_manager.h"
#include "wifi_drops.h"
#include "wifi_roam.h"
#include "time_manager.h"
#include "location_manager.h"
#include "geocoding.h"
#include "weather.h"
#include "ota_manager.h"
#include "ota_commit.h"
#include "nvs_guard.h"
#include "auth_manager.h"
#include "ha_integration.h"
#include "setup_pairing.h"
#include "ha_websocket.h"
#include "heatpump_controller.h"
#include "run_store.h"
#include "heatpump_types.h"
#include "macon_master_iface.h"
#include "macon_state.h"  // arctic::setpoint_limits / SetpointKind
#include "macon_fields.h"  // arctic::macon_field_find (OEM codes for catalog / diagnostics)
#ifdef CONFIG_TEST_ENDPOINTS
// Register-map headers are pulled in for the debug/test diagnostic export only
// (the register-address column + raw fault-register rows). A production image
// never includes them, so it carries no Macon register map at all.
#include "macon_image.h"   // arctic::MaconField / macon_field_address
#include "macon_faults.h"  // arctic::MACON_FAULT_REGS (fault-register addresses)
#endif
#include "advanced_params.h"  // advanced_param_write() AP guardrail
#include "ext_temp_sensors.h"  // heat output & COP settings, external sensors
#include "heatpump_errors.h"
#include "history_storage.h"
#include "telemetry_sample.h"
#include "esp_partition.h"
#include "fault_capture.h"
#include "fault_capture_format.h"
#include "history_window.h"
#include "system_restart.h"
#include "status_bar.h"        // status_bar_get_notifications() for /api/notifications
#include "event_log.h"
#include "event_json.h"
#include "raw_write_diag.h"
#include "register_catalog.h"
#include "fault_help_links.h"
#include "factory_reset.h"
#include "boot_stats.h"
#include "boot_evidence.h"
#include "fault_notice.h"
#include "ext_sensor_notice.h"
#include "fault_history.h"
#include "home_last_run.h"
#include "home_stats.h"
#include "log_buffer.h"
#include "log_persist.h"
#include "crash_dump.h"
#include "tab_shell.h"
#include "heatpump_screen.h"
#include "test_endpoints.h"
#include "tls_manager.h"
#include "png_uncompressed.h"
#include "jpeg_screenshot.h"
#ifdef CONFIG_TEST_ENDPOINTS
// Top-layer (dialog) compositing is test-firmware only; production
// screenshots stay as in 3.16.0 (#433). The header refuses other builds.
#include "screenshot_top_layer.h"
#endif
#include "slow_request.h"
#include "httpd_watch.h"
#include "bounded_send.h"
#include "fc_transport.h"
#include <esp_http_server.h>
#include <esp_https_server.h>
#include <esp_tls.h>
#include <mbedtls/ssl.h>
#include <mbedtls/platform_util.h>
#include <esp_log.h>
#include <lwip/sockets.h>
#include <mdns.h>
#include <cJSON.h>
#include <atomic>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <lvgl.h>
#include <bsp/m5stack_tab5.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_attr.h>

static const char* TAG = "api_server";

// Base hostname for mDNS. The effective hostname appends the last two bytes
// of the WiFi station MAC (e.g. "arctic-3f2a") so multiple controllers on the
// same network get unique, stable .local names instead of colliding on
// "arctic.local".
static const char* HOSTNAME_BASE = "arctic";
static char hostname[32] = "arctic";  // Actual hostname (may have suffix)

// Which access point we're on: networks with several APs share one SSID.
static void add_wifi_bss(cJSON* obj)
{
    wifi_mgr_bss_t bss;
    if (!wifi_mgr_get_current_bss(&bss)) return;
    char b[18];
    snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", bss.bssid[0], bss.bssid[1],
             bss.bssid[2], bss.bssid[3], bss.bssid[4], bss.bssid[5]);
    cJSON_AddStringToObject(obj, "bssid", b);
    cJSON_AddNumberToObject(obj, "channel", bss.channel);
}

// Web/API server mode, chosen at each start from whether an administrator
// certificate is installed:
//   HTTP mode  (no administrator cert): port 80 serves the full web UI and API;
//              port 443 is not started.
//   HTTPS mode (administrator cert):    port 443 serves the full web UI and
//              API; port 80 only serves /api/health plus a "use HTTPS" 404.
//   If port 443 fails to start in HTTPS mode, the start falls back to HTTP
//   mode (s_https_fallback) rather than leaving no web UI at all.
// The integration server on 8443 always uses the persistent device identity
// (pinned by Home Assistant) and is independent of this choice.
static httpd_handle_t server = NULL;      // HTTP (port 80) — always running
static httpd_handle_t server_ssl = NULL;  // HTTPS (port 443) — administrator cert only
static bool s_https_mode = false;
// Set when an administrator certificate is installed but port 443 failed to
// start, so the servers fell back to HTTP mode (see api_server_start_locked).
static bool s_https_fallback = false;
static bool s_https_fallback_logged = false;  // event recorded once per boot
static httpd_handle_t server_integration = NULL;  // HA HTTPS/WSS (port 8443)
// Set when HTTPS proved unusable for this boot (the certificate/key pair will
// not load, or 443 stopped answering the self-probe): every later start goes
// straight to HTTP mode instead of retrying a server that cannot serve the
// web UI. Cleared only by a reboot (installing or removing a certificate
// reboots anyway).
static std::atomic<bool> s_https_disabled{false};
static api_start_error_t s_https_disabled_cause = API_START_ERR_NONE;
#ifdef CONFIG_TEST_ENDPOINTS
static httpd_handle_t websocket_test_server = NULL;  // WS feasibility (port 81)
// Set from test handlers without the lifecycle lock (an httpd handler must
// not wait on a lock held by a start/stop that is waiting on that handler).
static std::atomic<int> s_test_fail_starts{0};
static std::atomic<int> s_test_fail_https_starts{0};
static std::atomic<int> s_test_fail_http_starts{0};
static std::atomic<int> s_test_fail_integration_starts{0};
static std::atomic<int> s_test_fail_cert_checks{0};
static std::atomic<int> s_test_fail_probes{0};

// Takes one queued injected failure, if any.
static bool take_injected(std::atomic<int>& counter)
{
    int n = counter.load();
    while (n > 0) {
        if (counter.compare_exchange_weak(n, n - 1)) {
            return true;
        }
    }
    return false;
}
#endif

// Server lifecycle. Every start/stop goes through one recursive lock (the
// start path rolls back via api_server_stop()), so the GOT_IP start, the WiFi
// supervisor's recovery and OTA can never interleave. s_started is set only
// after every route is registered, so "running" never means "half started".
static volatile bool s_started = false;
static volatile bool s_shut_down = false;
static volatile api_start_error_t s_last_start_error = API_START_ERR_NONE;
static bool s_mdns_ready = false;
static bool s_mdns_ha_added = false;

static SemaphoreHandle_t lifecycle_mutex(void)
{
    static StaticSemaphore_t buf;
    static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutexStatic(&buf);
    return m;
}

namespace {
struct LifecycleLock {
    LifecycleLock() { xSemaphoreTakeRecursive(lifecycle_mutex(), portMAX_DELAY); }
    ~LifecycleLock() { xSemaphoreGiveRecursive(lifecycle_mutex()); }
};
}  // namespace

static api_start_error_t start_error_from(esp_err_t err)
{
    return err == ESP_ERR_HTTPD_TASK || err == ESP_ERR_NO_MEM
        ? API_START_ERR_NO_MEMORY
        : API_START_ERR_FAILED;
}

// Embedded web files (from EMBED_FILES) - gzip compressed
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[] asm("_binary_index_html_gz_end");

// Session cookie name
// HTTP mode uses its own cookie name. A browser that signed in while the
// device served HTTPS still holds a Secure "arctic_session" cookie, and an
// insecure origin may not overwrite a Secure cookie of the same name, so a
// shared name would bounce every HTTP sign-in back to the login page.
static const char* SESSION_COOKIE_NAME = "arctic_session";
static const char* SESSION_COOKIE_NAME_HTTP = "arctic_session_http";

static const char* session_cookie_name(void)
{
    return tls_mgr_is_https_active() ? SESSION_COOKIE_NAME : SESSION_COOKIE_NAME_HTTP;
}

// Home Assistant commands are serialized and retained only after an
// acknowledged write. This bounds memory and makes a retry with the same
// command ID safe even while another request is in flight.
static constexpr size_t HA_COMMAND_ID_MAX = 64;
static constexpr size_t HA_COMMAND_OPERATION_MAX = 16;
static constexpr size_t HA_COMMAND_PAYLOAD_MAX = 96;
static constexpr size_t HA_COMMAND_CACHE_SIZE = 32;
struct HaCommandRecord {
    bool accepted;
    char command_id[HA_COMMAND_ID_MAX + 1];
    char operation[HA_COMMAND_OPERATION_MAX + 1];
    char payload[HA_COMMAND_PAYLOAD_MAX + 1];
};
EXT_RAM_BSS_ATTR static HaCommandRecord s_ha_command_cache[HA_COMMAND_CACHE_SIZE];
static size_t s_ha_command_next = 0;
static SemaphoreHandle_t s_ha_command_mutex = nullptr;

// ============================================================================
// Forward Declarations
// ============================================================================

// Web handlers
static esp_err_t web_root_handler(httpd_req_t* req);
static esp_err_t http_https_required_handler(httpd_req_t* req,
                                             httpd_err_code_t err);
static esp_err_t https_api_not_found_handler(httpd_req_t* req,
                                             httpd_err_code_t err);
static esp_err_t https_api_method_not_allowed_handler(httpd_req_t* req,
                                                      httpd_err_code_t err);
static esp_err_t http_bad_request_handler(httpd_req_t* req,
                                          httpd_err_code_t err);
static esp_err_t web_login_handler(httpd_req_t* req);
static esp_err_t web_logout_handler(httpd_req_t* req);
static esp_err_t favicon_handler(httpd_req_t* req);
static void send_json_error(httpd_req_t* req, const char* status, const char* message);

// Power control errors (English; HA shows the same text).
static constexpr const char* POWER_UNAVAILABLE_MESSAGE =
    "Power control isn't available on this unit. Use the shut-off switch beside "
    "the heat pump, or its circuit breaker.";
static constexpr const char* POWER_REJECTED_MESSAGE =
    "The heat pump didn't accept the power command.";
// Mode, setpoint and advanced-parameter writes the unit refused (NAK, no
// answer) or the controller couldn't send. Answered with 502.
static constexpr const char* WRITE_REJECTED_MESSAGE =
    "The heat pump didn't accept the change.";
// Passive (LISTEN) mode: the controller only listens, so nothing is sent.
// Answered with 409 before any write.
static constexpr const char* WRITE_UNAVAILABLE_MESSAGE =
    "This controller is set up to monitor only, so it can't change the heat pump's settings. Use the heat pump's own controller instead.";

// API handlers
static esp_err_t health_get_handler(httpd_req_t* req);
static esp_err_t fault_captures_list_handler(httpd_req_t* req);
static esp_err_t fault_capture_get_handler(httpd_req_t* req);
static esp_err_t status_get_handler(httpd_req_t* req);
static esp_err_t time_get_handler(httpd_req_t* req);
static esp_err_t time_config_handler(httpd_req_t* req);
static esp_err_t time_sync_handler(httpd_req_t* req);
static esp_err_t location_handler(httpd_req_t* req);
static esp_err_t location_search_get_handler(httpd_req_t* req);
static esp_err_t weather_get_handler(httpd_req_t* req);
static esp_err_t wifi_get_handler(httpd_req_t* req);
static esp_err_t wifi_scan_post_handler(httpd_req_t* req);
static esp_err_t wifi_networks_get_handler(httpd_req_t* req);
static esp_err_t wifi_connect_post_handler(httpd_req_t* req);
static esp_err_t wifi_disconnect_post_handler(httpd_req_t* req);
static esp_err_t info_get_handler(httpd_req_t* req);
static esp_err_t ha_pair_post_handler(httpd_req_t* req);
static esp_err_t ha_pair_request_post_handler(httpd_req_t* req);
static esp_err_t ha_capabilities_get_handler(httpd_req_t* req);
static esp_err_t ha_state_get_handler(httpd_req_t* req);
static esp_err_t ha_power_put_handler(httpd_req_t* req);
static esp_err_t ha_mode_put_handler(httpd_req_t* req);
static esp_err_t ha_setpoint_put_handler(httpd_req_t* req);
static esp_err_t ha_diagnostics_get_handler(httpd_req_t* req);
static esp_err_t ha_restart_post_handler(httpd_req_t* req);
static esp_err_t ota_status_get_handler(httpd_req_t* req);
static esp_err_t ota_update_post_handler(httpd_req_t* req);
static esp_err_t ota_upload_post_handler(httpd_req_t* req);
static esp_err_t ota_reboot_post_handler(httpd_req_t* req);
static esp_err_t ota_releases_get_handler(httpd_req_t* req);
static esp_err_t ota_github_update_post_handler(httpd_req_t* req);
static esp_err_t auth_config_get_handler(httpd_req_t* req);
static esp_err_t auth_config_post_handler(httpd_req_t* req);
static esp_err_t auth_status_get_handler(httpd_req_t* req);
static esp_err_t auth_credentials_post_handler(httpd_req_t* req);
static esp_err_t auth_apikey_get_handler(httpd_req_t* req);
static esp_err_t auth_apikey_regenerate_handler(httpd_req_t* req);
static esp_err_t heatpump_status_handler(httpd_req_t* req);
static esp_err_t heatpump_catalog_handler(httpd_req_t* req);
// Read-only register diagnostics (raw register cache / observed Tuya windows).
// Shipped in production for field-fault diagnosis; API key or session required.
static esp_err_t heatpump_raw_handler(httpd_req_t* req);
static esp_err_t heatpump_windows_handler(httpd_req_t* req);
// Diagnostic single-register write (allowlisted addresses, MASTER mode only).
static esp_err_t heatpump_raw_write_handler(httpd_req_t* req);
static esp_err_t heatpump_pause_polling_handler(httpd_req_t* req);
static esp_err_t heatpump_advanced_get_handler(httpd_req_t* req);
static esp_err_t heatpump_advanced_single_get_handler(httpd_req_t* req);
static esp_err_t heatpump_advanced_put_handler(httpd_req_t* req);
static esp_err_t perf_config_get_handler(httpd_req_t* req);
static esp_err_t perf_config_put_handler(httpd_req_t* req);
static esp_err_t perf_test_post_handler(httpd_req_t* req);
static esp_err_t perf_bacnet_browse_post_handler(httpd_req_t* req);
static esp_err_t perf_bacnet_discover_post_handler(httpd_req_t* req);
static esp_err_t heatpump_power_put_handler(httpd_req_t* req);
static esp_err_t heatpump_mode_put_handler(httpd_req_t* req);
static esp_err_t heatpump_setpoints_put_handler(httpd_req_t* req);
static esp_err_t heatpump_errors_get_handler(httpd_req_t* req);
static esp_err_t heatpump_errors_clear_handler(httpd_req_t* req);
#if CONFIG_DEMO_MODE
static esp_err_t heatpump_demo_patch_handler(httpd_req_t* req);
#endif
static esp_err_t heatpump_diagnostic_get_handler(httpd_req_t* req);
static esp_err_t heatpump_temperature_history_get_handler(httpd_req_t* req);
static esp_err_t energy_daily_get_handler(httpd_req_t* req);
static esp_err_t energy_totals_get_handler(httpd_req_t* req);
static esp_err_t energy_runs_get_handler(httpd_req_t* req);
static esp_err_t heatpump_home_history_get_handler(httpd_req_t* req);
static esp_err_t notifications_get_handler(httpd_req_t* req);
static esp_err_t events_get_handler(httpd_req_t* req);
static esp_err_t events_clear_handler(httpd_req_t* req);
static esp_err_t brownout_clear_handler(httpd_req_t* req);
static esp_err_t boot_evidence_get_handler(httpd_req_t* req);
static esp_err_t fault_notice_clear_handler(httpd_req_t* req);
static esp_err_t ext_sensor_notice_clear_handler(httpd_req_t* req);
static esp_err_t display_brightness_get_handler(httpd_req_t* req);
static esp_err_t display_brightness_put_handler(httpd_req_t* req);
static esp_err_t preferences_get_handler(httpd_req_t* req);
static esp_err_t preferences_patch_handler(httpd_req_t* req);
static esp_err_t factory_reset_post_handler(httpd_req_t* req);
static esp_err_t logs_get_handler(httpd_req_t* req);
static esp_err_t logs_clear_handler(httpd_req_t* req);
static esp_err_t logs_persisted_get_handler(httpd_req_t* req);
static esp_err_t logs_coredump_get_handler(httpd_req_t* req);
static esp_err_t diagnostics_nvs_image_get_handler(httpd_req_t* req);
static esp_err_t logs_coredump_delete_handler(httpd_req_t* req);
static esp_err_t screenshot_get_handler(httpd_req_t* req);

// TLS management handlers
static esp_err_t tls_status_get_handler(httpd_req_t* req);
static esp_err_t tls_cert_post_handler(httpd_req_t* req);
static esp_err_t tls_cert_delete_handler(httpd_req_t* req);

// Home Assistant management handlers (web UI)
static esp_err_t ha_manage_status_get_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_post_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_cancel_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_deny_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_get_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_downgrade_handler(httpd_req_t* req);
static esp_err_t ha_manage_pair_new_code_handler(httpd_req_t* req);
static esp_err_t ha_manage_revoke_post_handler(httpd_req_t* req);

// ============================================================================
// Authentication Helpers
// ============================================================================

static bool get_session_from_cookie(httpd_req_t* req, char* token_out)
{
    // Cookies are shared across ports on the same host, so other apps on
    // this address can add theirs; parse a truncated header rather than
    // treating it as signed out.
    char cookie_buf[512] = {0};
    size_t cookie_len = sizeof(cookie_buf);
    
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Cookie", cookie_buf, cookie_len);
    if (err != ESP_OK && err != ESP_ERR_HTTPD_RESULT_TRUNC) {
        return false;
    }
    
    // Match the cookie name exactly ("arctic_session" is a prefix of
    // "arctic_session_http"), so walk the "name=value; name=value" pairs.
    const char* name = session_cookie_name();
    size_t name_len = strlen(name);
    const char* p = cookie_buf;
    while (*p != '\0') {
        while (*p == ' ' || *p == ';') p++;
        if (strncmp(p, name, name_len) == 0 && p[name_len] == '=') {
            const char* value = p + name_len + 1;
            int i = 0;
            while (value[i] != '\0' && value[i] != ';' && i < AUTH_SESSION_TOKEN_LEN) {
                token_out[i] = value[i];
                i++;
            }
            token_out[i] = '\0';
            return i > 0;
        }
        p = strchr(p, ';');
        if (p == NULL) break;
    }
    return false;
}

static bool get_api_key_from_header(httpd_req_t* req, char* key_out)
{
    char key_buf[64] = {0};
    size_t key_len = sizeof(key_buf);
    
    if (httpd_req_get_hdr_value_str(req, "X-API-Key", key_buf, key_len) != ESP_OK) {
        return false;
    }
    
    strncpy(key_out, key_buf, AUTH_API_KEY_LEN);
    key_out[AUTH_API_KEY_LEN] = '\0';
    return true;
}

static bool check_web_auth(httpd_req_t* req)
{
    char token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
    if (get_session_from_cookie(req, token)) {
        if (auth_mgr_validate_session(token)) {
            return true;
        }
    }
    
    return false;
}

static bool check_api_auth(httpd_req_t* req)
{
    if (auth_mgr_credentials_change_required()) {
        return false;
    }
    
    // First check for API key in header (programmatic access)
    char key[AUTH_API_KEY_LEN + 1] = {0};
    if (get_api_key_from_header(req, key)) {
        return auth_mgr_validate_api_key(key);
    }
    
    // Also accept valid session cookies (web UI access when logged in)
    char token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
    if (get_session_from_cookie(req, token)) {
        if (auth_mgr_validate_session(token)) {
            return true;
        }
    }
    
    return false;
}

static bool check_integration_auth(
    httpd_req_t* req,
    uint32_t* credential_id_out = nullptr,
    auth_integration_scope_t* scope_out = nullptr)
{
    constexpr const char* BEARER_PREFIX = "Bearer ";
    constexpr size_t BEARER_PREFIX_LEN = 7;
    char authorization[BEARER_PREFIX_LEN + AUTH_INTEGRATION_TOKEN_LEN + 1] = {};
    const size_t header_len =
        httpd_req_get_hdr_value_len(req, "Authorization");
    if (header_len != sizeof(authorization) - 1 ||
        httpd_req_get_hdr_value_str(
            req, "Authorization", authorization,
            sizeof(authorization)) != ESP_OK ||
        strncmp(authorization, BEARER_PREFIX, BEARER_PREFIX_LEN) != 0) {
        return false;
    }

    return auth_mgr_validate_integration_token_ex(
        authorization + BEARER_PREFIX_LEN, credential_id_out, scope_out);
}

// For endpoints that change the heat pump or the controller. Sends the error
// itself: 401 without a valid token, 403 for a read-only one.
static bool require_integration_control(httpd_req_t* req, uint32_t* credential_id_out)
{
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_READ;
    if (!check_integration_auth(req, credential_id_out, &scope)) {
        send_json_error(req, "401 Unauthorized", "Integration token required");
        return false;
    }
    if (scope != AUTH_INTEGRATION_SCOPE_CONTROL) {
        send_json_error(req, "403 Forbidden", "Integration token is read-only");
        return false;
    }
    return true;
}

// Accepts either programmatic API-key/session auth (check_api_auth) or a valid
// integration Bearer token (check_integration_auth). Used by the OTA control
// endpoints so the Home Assistant integration — already trusted to command the
// heat pump over /api/v1 — can also check for and start firmware updates with
// its integration token, not just the X-API-Key/web-session credential.
static bool check_api_or_integration_auth(httpd_req_t* req)
{
    return check_api_auth(req) || check_integration_auth(req);
}

// As above for an endpoint that changes something: a read-only integration
// token gets 403. Sends the error itself.
static bool require_api_or_integration_control(httpd_req_t* req)
{
    if (check_api_auth(req)) {
        return true;
    }
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_READ;
    if (!check_integration_auth(req, nullptr, &scope)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return false;
    }
    if (scope != AUTH_INTEGRATION_SCOPE_CONTROL) {
        send_json_error(req, "403 Forbidden", "Integration token is read-only");
        return false;
    }
    return true;
}

static void set_session_cookie(httpd_req_t* req, const char* token)
{
    char cookie[160];
    if (tls_mgr_is_https_active()) {
        snprintf(cookie, sizeof(cookie),
                 "%s=%s; Path=/; Max-Age=%d; HttpOnly; Secure; SameSite=Strict",
                 SESSION_COOKIE_NAME, token, AUTH_SESSION_LIFETIME_SEC);
    } else {
        snprintf(cookie, sizeof(cookie),
                 "%s=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict",
                 SESSION_COOKIE_NAME_HTTP, token, AUTH_SESSION_LIFETIME_SEC);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
}

static void clear_session_cookie(httpd_req_t* req)
{
    char cookie[160];
    if (tls_mgr_is_https_active()) {
        snprintf(cookie, sizeof(cookie),
                 "%s=; Path=/; Max-Age=0; HttpOnly; Secure; SameSite=Strict",
                 SESSION_COOKIE_NAME);
    } else {
        snprintf(cookie, sizeof(cookie),
                 "%s=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict",
                 SESSION_COOKIE_NAME_HTTP);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
}

// ============================================================================
// mDNS
// ============================================================================

bool api_server_init_mdns(void)
{
    if (s_mdns_ready) {
        return true;
    }
    ESP_LOGI(TAG, "Initializing mDNS...");
    
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS init failed: %s", esp_err_to_name(err));
        return false;
    }
    
    // Build a per-device hostname by appending the last two bytes of the
    // WiFi station MAC as four lowercase hex digits (e.g. "arctic-3f2a").
    // This avoids "arctic.local" collisions when several controllers share a
    // network. We use wifi_mgr_get_mac_addr() so the suffix is derived from
    // the actual C6 station MAC that the device advertises (the same value
    // reported by GET /api/wifi) rather than the P4 host MAC. api_server_init_mdns()
    // runs after the station has an IP, so this MAC is available here. If the
    // read fails for any reason, fall back to the base name.
    uint8_t mac[6] = {0};
    if (wifi_mgr_get_mac_addr(mac)) {
        snprintf(hostname, sizeof(hostname), "%s-%02x%02x",
                 HOSTNAME_BASE, mac[4], mac[5]);
    } else {
        ESP_LOGW(TAG, "wifi_mgr_get_mac_addr failed; using base hostname");
        snprintf(hostname, sizeof(hostname), "%s", HOSTNAME_BASE);
    }
    
    // Set hostname
    err = mdns_hostname_set(hostname);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS hostname set failed: %s", esp_err_to_name(err));
        return false;
    }
    
    // Set instance name
    err = mdns_instance_name_set("Arctic Heat Pump Controller");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS instance name set failed: %s", esp_err_to_name(err));
    }
    
    // Always advertise HTTP on port 80
    err = mdns_service_add(hostname, "_http", "_tcp", 80, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS _http service add failed: %s", esp_err_to_name(err));
    }
    
    // Also advertise HTTPS on port 443 when TLS certs are present
    if (tls_mgr_has_certs()) {
        err = mdns_service_add(hostname, "_https", "_tcp", 443, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "mDNS _https service add failed: %s", esp_err_to_name(err));
        }
    }
    
    // Add service TXT records
    const char* svc_type = "_http";
    mdns_txt_item_t serviceTxtData[] = {
        {"version", "1.0"},
        {"device", "arctic-controller"}
    };
    err = mdns_service_txt_set(svc_type, "_tcp", serviceTxtData, 2);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS service TXT set failed: %s", esp_err_to_name(err));
    }
    
    ESP_LOGI(TAG, "mDNS initialized: %s.local", hostname);
    s_mdns_ready = true;
    return true;
}

const char* api_server_get_hostname(void)
{
    return hostname;
}

// ============================================================================
// HTTP Server
// ============================================================================

static bool api_server_start_locked(void);

bool api_server_start(void)
{
    LifecycleLock lock;
    if (s_shut_down) {
        ESP_LOGW(TAG, "Server start refused: shut down for reboot");
        return false;
    }
    if (s_started) {
        ESP_LOGW(TAG, "Server already running");
        return true;
    }
    if (server != NULL || server_ssl != NULL || server_integration != NULL) {
        ESP_LOGW(TAG, "Tearing down a partially started server before restart");
        api_server_stop();
    }
#ifdef CONFIG_TEST_ENDPOINTS
    if (take_injected(s_test_fail_starts)) {
        s_last_start_error = API_START_ERR_INJECTED;
        ESP_LOGE(TAG, "Server start failed (test injection, %d more queued)",
                 s_test_fail_starts.load());
        return false;
    }
#endif
    s_last_start_error = API_START_ERR_FAILED;
    if (!api_server_start_locked()) {
        if (server != NULL || server_ssl != NULL || server_integration != NULL) {
            api_server_stop();
        }
        return false;
    }
    s_started = true;
    httpd_watch_attach(s_https_mode ? server_ssl : server);
    if (!api_server_is_healthy()) {
        // Degraded: keep the cause the failed secondary start recorded.
        ESP_LOGW(TAG, "Started without %s%s",
                 server_integration == NULL ? "the Home Assistant server (8443) " : "",
                 s_https_mode && server == NULL ? "port 80 " : "");
    } else {
        s_last_start_error = API_START_ERR_NONE;
    }
    return true;
}

// ---- Settings shared by the web UI/API servers (443 and 80) ----
//
// URI-handler table size for the server that carries the web UI and API
// (port 443 in HTTPS mode, port 80 in HTTP mode). This must exceed the
// total number of handlers registered on a single server. The worst case
// is the CONFIG_TEST_ENDPOINTS build, where the production handlers are
// joined by the /api/test/* instrumentation handlers (see
// test_endpoints_register); together they reached 142 when the energy
// routes landed. Each slot costs only a pointer, so keep ample headroom:
// an overflow makes httpd_register_uri_handler return "no slots left" and
// the affected route then answers 404. (Production builds register far
// fewer handlers, so they are unaffected either way.)
static constexpr int API_URI_HANDLERS = 190;
static constexpr int API_STACK_SIZE   = 16384;  // Default task stack
static constexpr int API_MAX_HEADERS  = 16;
static constexpr int API_RECV_TIMEOUT = 10;     // seconds

// The TLS servers do each handshake on their single server thread, waiting in
// a blocking recv bounded by the socket's receive timeout, retried until the
// handshake timeout. A client that connects and then sends nothing (a browser
// preconnect, a half-open socket) therefore froze every other client of the
// server for 10-20 s at the default 10 s/10 s. A real client sends its hello
// at once and answers each flight within a round trip, so accepted sockets
// start with a 2 s receive timeout and a 1.5 s handshake budget, and get the
// normal API_RECV_TIMEOUT back once the session is up (tls_session_opened).
static constexpr int TLS_HANDSHAKE_RECV_TIMEOUT = 2;        // seconds
static constexpr uint32_t TLS_HANDSHAKE_TIMEOUT_MS = 1500;

static esp_err_t tls_session_opened(httpd_handle_t, int sockfd)
{
    struct timeval tv = { .tv_sec = API_RECV_TIMEOUT, .tv_usec = 0 };
    if (setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        ESP_LOGW(TAG, "Could not restore the receive timeout on socket %d (errno %d)",
                 sockfd, errno);
    }
    return ESP_OK;
}

static void bound_tls_handshake(httpd_ssl_config_t& config)
{
    config.httpd.recv_wait_timeout = TLS_HANDSHAKE_RECV_TIMEOUT;
    config.tls_handshake_timeout_ms = TLS_HANDSHAKE_TIMEOUT_MS;
    config.httpd.open_fn = tls_session_opened;
}

static void log_internal_heap(int needed_stack)
{
    // ESP_ERR_HTTPD_TASK means the server task stack allocation failed. That
    // needs a CONTIGUOUS block, so report the largest free block, not just
    // the total.
    ESP_LOGE(TAG,
             "  internal heap: free=%u largest_block=%u (needed %d for stack)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             needed_stack);
}

// Starts port 80: the whole web UI and API in HTTP mode (@p full; routes are
// registered by the caller), or in HTTPS mode just /api/health plus the
// "HTTPS required" 404 notice. In HTTPS mode port 80 is secondary: if it
// fails the web UI stays up on 443 and api_server_ensure_running() retries it.
static esp_err_t start_http_locked(bool full)
{
    ESP_LOGI(TAG, "Starting HTTP server on port 80 (%s)...",
             full ? "web UI and API" : "health only");

    // Health-only, port 80 serves exactly one route (/api/health) plus the
    // "HTTPS required" 404 notice -- in test builds too, since test endpoints
    // are registered on the HTTPS server. It therefore needs neither the full
    // handler table nor more than two sockets.
    //
    // The handler table is trimmed, but the stack deliberately is NOT:
    // esp_http_server gives every server task the name "httpd" (httpd_config_t
    // has no task_name field, still true in 6.1), so
    // tests/api/test_stack_watermark_budget.py collapses all four servers into
    // a single "httpd" key and reports the smallest headroom among them.
    // Right-sizing this one silently retargets the guard at port 80 and stops
    // it protecting the servers that actually run handlers. The RAM saved is
    // not needed now that the real internal-RAM shortfall (LVGL being placed
    // in IRAM) has been fixed.
    //
    // httpd task stacks must live in internal RAM: handlers write NVS, and a
    // PSRAM stack trips esp_task_stack_is_sane_cache_disabled() while the
    // flash cache is disabled.
    //
    // Port 80 carries the whole web UI in HTTP mode, where browsers open up to
    // ~6 parallel connections; it gets the same 7 sockets as port 443 (see the
    // note there). Only one of 80/443 is full-size at a time, so the LWIP
    // socket budget is unchanged.
    httpd_config_t http_config = HTTPD_DEFAULT_CONFIG();
    http_config.lru_purge_enable   = true;
    http_config.uri_match_fn       = httpd_uri_match_wildcard;
    http_config.max_uri_handlers   = full ? API_URI_HANDLERS : 8;
    http_config.stack_size         = API_STACK_SIZE;
    http_config.max_resp_headers   = API_MAX_HEADERS;
    http_config.recv_wait_timeout  = API_RECV_TIMEOUT;
    http_config.max_open_sockets   = full ? 7 : 2;
    // TCP keepalive reaps dead ESTABLISHED sockets left behind when a
    // client vanishes mid-request (e.g. slow TLS clients that abandon a
    // handshake, or the test suite's connection storm). Without this the
    // stuck PCBs are never freed on the single-threaded server, leaking
    // heap + sockets until the whole network stack wedges (associated but
    // unreachable, no watchdog). ~10s idle + 3x5s probes => dead peers are
    // dropped in ~25s. Harmless to live-but-idle clients: their TCP stack
    // auto-ACKs the keepalive probes.
    http_config.keep_alive_enable   = true;
    http_config.keep_alive_idle     = 10;
    http_config.keep_alive_interval = 5;
    http_config.keep_alive_count    = 3;

    esp_err_t ret;
#ifdef CONFIG_TEST_ENDPOINTS
    if (!full && take_injected(s_test_fail_http_starts)) {
        ESP_LOGE(TAG, "HTTP start failed (test injection)");
        server = NULL;
        return ESP_ERR_HTTPD_TASK;
    }
#endif
    ret = httpd_start(&server, &http_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(ret));
        log_internal_heap(API_STACK_SIZE);
        server = NULL;
        return ret;
    }
    if (full) {
        return ESP_OK;
    }

    // Health-only routes. The 404 notice does NOT redirect: once an
    // administrator has installed a certificate, port 80 must stay a dead end
    // so secret-bearing requests are never normalised onto plaintext HTTP (see
    // tests/api/test_ha_security_contract.py). Parser-level 400s answer in
    // JSON on every server; see http_bad_request_handler.
    httpd_uri_t health_uri = {
        .uri = "/api/health",
        .method = HTTP_GET,
        .handler = health_get_handler,
        .user_ctx = NULL
    };
    ret = httpd_register_uri_handler(server, &health_uri);
    if (ret == ESP_OK) {
        ret = httpd_register_err_handler(server, HTTPD_404_NOT_FOUND,
                                         http_https_required_handler);
    }
    if (ret == ESP_OK) {
        ret = httpd_register_err_handler(server, HTTPD_400_BAD_REQUEST,
                                         http_bad_request_handler);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set up port 80 routes: %s", esp_err_to_name(ret));
        httpd_stop(server);
        server = NULL;
    }
    return ret;
}

static void stop_integration_locked(void)
{
    if (server_integration != NULL) {
        ha_websocket_stop();
        ESP_LOGI(TAG, "Stopping integration HTTPS server...");
        httpd_ssl_stop(server_integration);
        server_integration = NULL;
    }
}

// Starts the Home Assistant server (8443) with all of its routes. It is
// secondary to the web UI: any failure here stops only 8443 (recording the
// cause in s_last_start_error) and api_server_ensure_running() retries it
// without touching the web UI/API servers.
static bool start_integration_locked(void)
{
    if (!tls_mgr_has_identity()) {
        ESP_LOGE(TAG, "Home Assistant REST disabled: integration HTTPS "
                 "identity is unavailable");
        return false;
    }
    size_t cert_len = 0;
    size_t key_len = 0;
    const uint8_t* cert = tls_mgr_get_identity_cert(&cert_len);
    const uint8_t* key = tls_mgr_get_identity_key(&key_len);

    httpd_ssl_config_t integration_config = HTTPD_SSL_CONFIG_DEFAULT();
    integration_config.port_secure = 8443;
    integration_config.httpd.ctrl_port = 32771;
    // 9 core HA handlers (pair, pair/request, capabilities, state,
    // events/WSS, power, mode, setpoint + WSS worker) plus the 3 OTA control endpoints the
    // integration drives (status, releases, github) plus headroom.
    integration_config.httpd.max_uri_handlers = 14;
    integration_config.httpd.max_open_sockets = 5;
    integration_config.httpd.stack_size = 12288;
    // Reject surplus connections instead of evicting established WSS
    // clients. Three WSS slots leave capacity for REST reconciliation
    // while another TLS connection is still closing or handshaking.
    integration_config.httpd.lru_purge_enable = false;
    // Short handshake waits; sessions get API_RECV_TIMEOUT once up.
    bound_tls_handshake(integration_config);
    // Match API_RECV_TIMEOUT. A very short send timeout truncates HA REST
    // and WSS responses (empty/partial body) whenever the single-threaded
    // server is briefly busy, and tears down the TLS connection — do not
    // shorten it.
    integration_config.httpd.send_wait_timeout = 10;
    // TCP keepalive: reap dead WSS/REST sockets (see port 80 note). Extra
    // important here since lru_purge is off — dead ESTABLISHED sockets are
    // never evicted, so keepalive is the only thing that frees them.
    integration_config.httpd.keep_alive_enable   = true;
    integration_config.httpd.keep_alive_idle     = 10;
    integration_config.httpd.keep_alive_interval = 5;
    integration_config.httpd.keep_alive_count    = 3;
    integration_config.servercert = cert;
    integration_config.servercert_len = cert_len;
    integration_config.prvtkey_pem = key;
    integration_config.prvtkey_len = key_len;

    esp_err_t ret;
#ifdef CONFIG_TEST_ENDPOINTS
    if (take_injected(s_test_fail_integration_starts)) {
        ESP_LOGE(TAG, "Integration HTTPS start failed (test injection)");
        server_integration = NULL;
        s_last_start_error = API_START_ERR_INJECTED;
        return false;
    }
#endif
    ret = httpd_ssl_start(&server_integration, &integration_config);
    if (ret != ESP_OK) {
        server_integration = NULL;
        ESP_LOGE(TAG,
                 "Failed to start integration HTTPS server: %s "
                 "(the web UI and API are unaffected)",
                 esp_err_to_name(ret));
        log_internal_heap(integration_config.httpd.stack_size);
        s_last_start_error = start_error_from(ret);
        return false;
    }
    ESP_LOGI(TAG, "Integration HTTPS server started on port 8443");

    // The OTA control endpoints are here because the Home Assistant
    // integration connects ONLY to port 8443 with its integration token, so
    // the firmware "update" entity's check/status/install calls land here,
    // not on the main server where the OTA routes also live. These handlers
    // accept the integration token via check_api_or_integration_auth. The raw
    // upload endpoint (/api/ota/update) is intentionally NOT exposed here.
    const httpd_uri_t routes[] = {
        {.uri = "/api/v1/pair", .method = HTTP_POST,
         .handler = ha_pair_post_handler, .user_ctx = NULL},
        {.uri = "/api/v1/pair/request", .method = HTTP_POST,
         .handler = ha_pair_request_post_handler, .user_ctx = NULL},
        {.uri = "/api/v1/capabilities", .method = HTTP_GET,
         .handler = ha_capabilities_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/state", .method = HTTP_GET,
         .handler = ha_state_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/diagnostics", .method = HTTP_GET,
         .handler = ha_diagnostics_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/control/restart", .method = HTTP_POST,
         .handler = ha_restart_post_handler, .user_ctx = NULL},
        {
            .uri = "/api/v1/events",
            .method = HTTP_GET,
            .handler = ha_websocket_handler,
            .user_ctx = NULL,
            .is_websocket = true,
            .handle_ws_control_frames = true,
            .supported_subprotocol = NULL,
            .ws_pre_handshake_cb = ha_websocket_pre_handshake,
            .ws_post_handshake_cb = ha_websocket_post_handshake,
        },
        {.uri = "/api/ota/status", .method = HTTP_GET,
         .handler = ota_status_get_handler, .user_ctx = NULL},
        {.uri = "/api/ota/releases", .method = HTTP_GET,
         .handler = ota_releases_get_handler, .user_ctx = NULL},
        {.uri = "/api/ota/github", .method = HTTP_POST,
         .handler = ota_github_update_post_handler, .user_ctx = NULL},
    };
    for (const httpd_uri_t& route : routes) {
        ret = httpd_register_uri_handler(server_integration, &route);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register HA route %s: %s", route.uri,
                     esp_err_to_name(ret));
            s_last_start_error = API_START_ERR_FAILED;
            stop_integration_locked();
            return false;
        }
    }

    if (!ha_websocket_start(server_integration)) {
        ESP_LOGE(TAG, "Home Assistant WebSocket push unavailable");
        s_last_start_error = API_START_ERR_FAILED;
        stop_integration_locked();
        return false;
    }

    // The control routes report their result over the WebSocket push.
    const httpd_uri_t control_routes[] = {
        {.uri = "/api/v1/control/power", .method = HTTP_PUT,
         .handler = ha_power_put_handler, .user_ctx = NULL},
        {.uri = "/api/v1/control/mode", .method = HTTP_PUT,
         .handler = ha_mode_put_handler, .user_ctx = NULL},
        {.uri = "/api/v1/control/setpoint", .method = HTTP_PUT,
         .handler = ha_setpoint_put_handler, .user_ctx = NULL},
    };
    for (const httpd_uri_t& route : control_routes) {
        ret = httpd_register_uri_handler(server_integration, &route);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register HA route %s: %s", route.uri,
                     esp_err_to_name(ret));
            s_last_start_error = API_START_ERR_FAILED;
            stop_integration_locked();
            return false;
        }
    }

    // See https_api_method_not_allowed_handler (issue #234) and
    // http_bad_request_handler.
    esp_err_t rerr = httpd_register_err_handler(
        server_integration, HTTPD_405_METHOD_NOT_ALLOWED,
        https_api_method_not_allowed_handler);
    if (rerr != ESP_OK) {
        ESP_LOGW(TAG, "Failed to register HA 405 handler: %s",
                 esp_err_to_name(rerr));
    }
    rerr = httpd_register_err_handler(
        server_integration, HTTPD_400_BAD_REQUEST, http_bad_request_handler);
    if (rerr != ESP_OK) {
        ESP_LOGW(TAG, "Failed to register HA 400 handler: %s",
                 esp_err_to_name(rerr));
    }

    ESP_LOGI(TAG, "Home Assistant REST foundation enabled");
    if (s_mdns_ready && !s_mdns_ha_added) {
        mdns_txt_item_t integration_txt[] = {
            {"device", "arctic-controller"},
            {"id", arctic::ha::deviceId()},
            {"version", "1"},
            {"tls", "1"},
            {"push", "1"},
        };
        ret = mdns_service_add(
            "Arctic Home Assistant", "_arctic", "_tcp", 8443,
            integration_txt,
            sizeof(integration_txt) / sizeof(integration_txt[0]));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "HA mDNS service add failed: %s",
                     esp_err_to_name(ret));
        } else {
            s_mdns_ha_added = true;
        }
    }
    return true;
}

static bool api_server_start_locked(void)
{
    // Common httpd config values
    if (!arctic::ha::init()) {
        ESP_LOGE(TAG, "Failed to initialize Home Assistant state foundation");
        return false;
    }

    // Only an administrator-installed certificate turns HTTPS on. The
    // persistent device identity is self-signed, so serving the web UI with it
    // made every browser show a certificate warning; it is now used only by
    // the Home Assistant server on 8443, which pins it.
    s_https_mode = tls_mgr_has_certs();
    s_https_fallback = false;
    api_start_error_t https_fail_cause = API_START_ERR_NONE;
    if (s_https_mode && s_https_disabled.load()) {
        ESP_LOGW(TAG, "HTTPS disabled for this boot -- serving HTTP on port 80");
        s_https_mode = false;
        s_https_fallback = true;
        https_fail_cause = s_https_disabled_cause;
    }

    esp_err_t ret;

    if (s_ha_command_mutex == nullptr) {
        s_ha_command_mutex = xSemaphoreCreateMutex();
        if (s_ha_command_mutex == nullptr) {
            ESP_LOGE(TAG, "Failed to initialize HA command mutex");
            return false;
        }
    }
    
    // ---- HTTPS on port 443, only with an administrator certificate ----
    // Started before port 80 so that, if it fails, port 80 can still be set
    // up for HTTP mode. A certificate that will not load (or a server task
    // that cannot get memory) must not leave the controller unmanageable: the
    // web UI and API fall back to plain HTTP on port 80 and the failure is
    // reported (event log, /api/tls/status, the web UI and the touchscreen),
    // so the administrator can restart to retry or remove the certificate.
    if (s_https_mode) {
        size_t cert_len = 0, key_len = 0;
        const uint8_t* cert = tls_mgr_get_cert(&cert_len);
        const uint8_t* key = tls_mgr_get_key(&key_len);
        
        ESP_LOGI(TAG, "Starting HTTPS server on port 443...");
        
        httpd_ssl_config_t ssl_config = HTTPD_SSL_CONFIG_DEFAULT();
        ssl_config.httpd.lru_purge_enable   = true;
        ssl_config.httpd.uri_match_fn       = httpd_uri_match_wildcard;
        ssl_config.httpd.max_uri_handlers   = API_URI_HANDLERS;
        ssl_config.httpd.stack_size         = API_STACK_SIZE;
        ssl_config.httpd.max_resp_headers   = API_MAX_HEADERS;
        bound_tls_handshake(ssl_config);
        // TCP keepalive: reap dead TLS sockets abandoned mid-handshake/session
        // so they can't accumulate and wedge the stack (see port 80 note).
        ssl_config.httpd.keep_alive_enable   = true;
        ssl_config.httpd.keep_alive_idle     = 10;
        ssl_config.httpd.keep_alive_interval = 5;
        ssl_config.httpd.keep_alive_count    = 3;
        // 7 concurrent TLS sessions (TLS buffers in PSRAM via
        // EXTERNAL_MEM_ALLOC, so PSRAM headroom is not the constraint). Was 4,
        // which was too low for the full HTTPS test suite: the web dashboard
        // (Chromium) opens up to ~6 parallel connections while API polling
        // runs, so lru_purge repeatedly evicted still-live keep-alive sockets.
        // Each eviction is a server-side active close -> a TIME_WAIT PCB that
        // lingers ~2*MSL (see CONFIG_LWIP_TCP_MSL), and forces the client's
        // next request into a fresh, expensive handshake on the single-threaded
        // server. Under sustained churn the resulting handshake storm
        // (mbedtls_ssl_handshake -0x7780, aborted by clients that time out
        // waiting) plus TIME_WAIT accumulation exhausted the shared
        // CONFIG_LWIP_MAX_ACTIVE_TCP pool, taking every server (443/8443/web)
        // unresponsive at once. Raising this to 7 keeps keep-alive sockets
        // alive, cutting new-handshake and TIME_WAIT churn. Companion change:
        // CONFIG_LWIP_MAX_ACTIVE_TCP raised 16->24 so the extra sockets plus
        // TIME_WAIT PCBs cannot starve the shared PCB pool.
        ssl_config.httpd.max_open_sockets   = 7;
        // Leave send_wait_timeout at its default. A very short send timeout
        // truncates responses (empty/partial body, seen as bogus 404s) and
        // tears down the TLS connection whenever the single-threaded server is
        // briefly busy under test/HA load — do not shorten it.
        ssl_config.servercert    = cert;
        ssl_config.servercert_len = cert_len;
        ssl_config.prvtkey_pem   = key;
        ssl_config.prvtkey_len   = key_len;
        
        // esp_https_server only copies the certificate and key here; they
        // are parsed on every TLS handshake. A pair that will not load would
        // therefore leave 443 "running" while every connection fails, with
        // port 80 serving only the "use HTTPS" notice -- no web UI at all.
        // Check the pair first; a bad pair cannot fix itself, so HTTPS stays
        // off for the rest of this boot.
        bool cert_ok = tls_mgr_key_matches_cert(
            (const char*)cert, cert_len, (const char*)key, key_len);
#ifdef CONFIG_TEST_ENDPOINTS
        if (cert_ok && take_injected(s_test_fail_cert_checks)) {
            ESP_LOGE(TAG, "Certificate check failed (test injection)");
            cert_ok = false;
        }
#endif
        if (!cert_ok) {
            ESP_LOGE(TAG, "The administrator certificate and key will not load");
            ret = ESP_ERR_INVALID_ARG;
            https_fail_cause = API_START_ERR_BAD_CERT;
            s_https_disabled_cause = API_START_ERR_BAD_CERT;
            s_https_disabled.store(true);
        } else
#ifdef CONFIG_TEST_ENDPOINTS
        if (take_injected(s_test_fail_https_starts)) {
            ESP_LOGE(TAG, "HTTPS start failed (test injection, %d more queued)",
                     s_test_fail_https_starts.load());
            ret = ESP_ERR_HTTPD_TASK;
            https_fail_cause = API_START_ERR_INJECTED;
        } else
#endif
        {
            ret = httpd_ssl_start(&server_ssl, &ssl_config);
            https_fail_cause = start_error_from(ret);
        }
        if (ret == ESP_OK) {
            tls_mgr_set_https_active(true);
            // A later fallback is a new episode and is logged again.
            s_https_fallback_logged = false;
            ESP_LOGI(TAG,
                     "HTTPS server started on port 443 using the administrator "
                     "certificate");
        } else {
            ESP_LOGE(
                TAG, "Failed to start HTTPS server: %s -- falling back to HTTP",
                esp_err_to_name(ret));
            log_internal_heap(API_STACK_SIZE);
            server_ssl = NULL;
            s_https_mode = false;
            s_https_fallback = true;
        }
    }

    // ---- Port 80 ----
    // Carries the web UI and API in HTTP mode, where it is mandatory. In HTTPS
    // mode it only serves /api/health and the "use HTTPS" notice, so a
    // failure there must not take down a working 443.
    ret = start_http_locked(!s_https_mode);
    if (ret != ESP_OK) {
        s_last_start_error = start_error_from(ret);
        if (!s_https_mode) {
            return false;
        }
        ESP_LOGW(TAG, "Continuing with HTTPS only; port 80 will be retried");
    }

    if (s_https_fallback && !s_https_fallback_logged) {
        s_https_fallback_logged = true;
        event_log_record(EVENT_HTTPS_FALLBACK,
                         api_server_start_error_event_cause(https_fail_cause));
    }

    // The Home Assistant server (8443) is secondary: a failure is logged and
    // repaired later by api_server_ensure_running().
    start_integration_locked();
    
    // Helper macro - abort if URI registration fails (catches max_uri_handlers issues)
    // Registers on HTTPS in HTTPS mode, otherwise on HTTP.
    #define REGISTER_URI(uri_struct) do { \
        httpd_handle_t _target = server_ssl ? server_ssl : server; \
        esp_err_t err = httpd_register_uri_handler(_target, &(uri_struct)); \
        if (err != ESP_OK) { \
            ESP_LOGE(TAG, "FATAL: Failed to register URI '%s': %s", (uri_struct).uri, esp_err_to_name(err)); \
            ESP_LOGE(TAG, "Increase max_uri_handlers in httpd config!"); \
            abort(); \
        } \
    } while(0)
    
    // ========================================================================
    // Web Interface
    // ========================================================================
    
    // GET / or /index.html - Web UI
    httpd_uri_t web_root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = web_root_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(web_root_uri);
    
    httpd_uri_t web_index_uri = {
        .uri = "/index.html",
        .method = HTTP_GET,
        .handler = web_root_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(web_index_uri);
    
    // GET /favicon.ico - Return 204 No Content (no favicon)
    httpd_uri_t favicon_uri = {
        .uri = "/favicon.ico",
        .method = HTTP_GET,
        .handler = favicon_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(favicon_uri);
    
    // POST /login - Web login
    httpd_uri_t login_uri = {
        .uri = "/login",
        .method = HTTP_POST,
        .handler = web_login_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(login_uri);
    
    // POST /logout - Web logout
    httpd_uri_t logout_uri = {
        .uri = "/logout",
        .method = HTTP_POST,
        .handler = web_logout_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logout_uri);
    
    // ========================================================================
    // API Endpoints
    // ========================================================================
    
    // GET /api/health
    httpd_uri_t health_uri = {
        .uri = "/api/health",
        .method = HTTP_GET,
        .handler = health_get_handler,
        .user_ctx = NULL
    };
    // Also on port 80 in HTTPS mode (start_http_locked).
    REGISTER_URI(health_uri);
    
    // GET /api/status
    httpd_uri_t status_uri = {
        .uri = "/api/status",
        .method = HTTP_GET,
        .handler = status_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(status_uri);
    
    // GET /api/time
    httpd_uri_t time_uri = {
        .uri = "/api/time",
        .method = HTTP_GET,
        .handler = time_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(time_uri);
    
    // GET/POST /api/time/config
    httpd_uri_t time_config_get_uri = {
        .uri = "/api/time/config",
        .method = HTTP_GET,
        .handler = time_config_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(time_config_get_uri);
    
    httpd_uri_t time_config_post_uri = {
        .uri = "/api/time/config",
        .method = HTTP_POST,
        .handler = time_config_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(time_config_post_uri);
    
    // POST /api/time/sync
    httpd_uri_t time_sync_uri = {
        .uri = "/api/time/sync",
        .method = HTTP_POST,
        .handler = time_sync_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(time_sync_uri);

    // GET/POST /api/location
    httpd_uri_t location_get_uri = {
        .uri = "/api/location",
        .method = HTTP_GET,
        .handler = location_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(location_get_uri);

    httpd_uri_t location_post_uri = {
        .uri = "/api/location",
        .method = HTTP_POST,
        .handler = location_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(location_post_uri);

    // GET /api/location/search?q=
    httpd_uri_t location_search_uri = {
        .uri = "/api/location/search",
        .method = HTTP_GET,
        .handler = location_search_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(location_search_uri);

    // GET /api/weather
    httpd_uri_t weather_uri = {
        .uri = "/api/weather",
        .method = HTTP_GET,
        .handler = weather_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(weather_uri);
    
    // GET /api/wifi
    httpd_uri_t wifi_uri = {
        .uri = "/api/wifi",
        .method = HTTP_GET,
        .handler = wifi_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(wifi_uri);

    httpd_uri_t wifi_scan_uri = {
        .uri = "/api/wifi/scan",
        .method = HTTP_POST,
        .handler = wifi_scan_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(wifi_scan_uri);

    httpd_uri_t wifi_networks_uri = {
        .uri = "/api/wifi/networks",
        .method = HTTP_GET,
        .handler = wifi_networks_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(wifi_networks_uri);

    httpd_uri_t wifi_connect_uri = {
        .uri = "/api/wifi/connect",
        .method = HTTP_POST,
        .handler = wifi_connect_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(wifi_connect_uri);

    httpd_uri_t wifi_disconnect_uri = {
        .uri = "/api/wifi/disconnect",
        .method = HTTP_POST,
        .handler = wifi_disconnect_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(wifi_disconnect_uri);
    
    // GET /api/info
    httpd_uri_t info_uri = {
        .uri = "/api/info",
        .method = HTTP_GET,
        .handler = info_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(info_uri);
    
    // GET /api/ota/status
    httpd_uri_t ota_status_uri = {
        .uri = "/api/ota/status",
        .method = HTTP_GET,
        .handler = ota_status_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_status_uri);
    
    // POST /api/ota/update
    httpd_uri_t ota_update_uri = {
        .uri = "/api/ota/update",
        .method = HTTP_POST,
        .handler = ota_update_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_update_uri);
    
    // POST /api/ota/upload
    httpd_uri_t ota_upload_uri = {
        .uri = "/api/ota/upload",
        .method = HTTP_POST,
        .handler = ota_upload_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_upload_uri);
    
    // POST /api/ota/reboot
    httpd_uri_t ota_reboot_uri = {
        .uri = "/api/ota/reboot",
        .method = HTTP_POST,
        .handler = ota_reboot_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_reboot_uri);
    
    // GET /api/ota/releases - Check GitHub for updates
    httpd_uri_t ota_releases_uri = {
        .uri = "/api/ota/releases",
        .method = HTTP_GET,
        .handler = ota_releases_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_releases_uri);
    
    // POST /api/ota/github - Start update from GitHub
    httpd_uri_t ota_github_uri = {
        .uri = "/api/ota/github",
        .method = HTTP_POST,
        .handler = ota_github_update_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ota_github_uri);
    
    // GET /api/auth/config
    httpd_uri_t auth_config_get_uri = {
        .uri = "/api/auth/config",
        .method = HTTP_GET,
        .handler = auth_config_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_config_get_uri);
    
    // POST /api/auth/config
    httpd_uri_t auth_config_post_uri = {
        .uri = "/api/auth/config",
        .method = HTTP_POST,
        .handler = auth_config_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_config_post_uri);
    
    // GET /api/auth/status - Quick auth status check for web UI
    httpd_uri_t auth_status_uri = {
        .uri = "/api/auth/status",
        .method = HTTP_GET,
        .handler = auth_status_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_status_uri);
    
    // POST /api/auth/credentials
    httpd_uri_t auth_credentials_uri = {
        .uri = "/api/auth/credentials",
        .method = HTTP_POST,
        .handler = auth_credentials_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_credentials_uri);
    
    // GET /api/auth/apikey
    httpd_uri_t auth_apikey_uri = {
        .uri = "/api/auth/apikey",
        .method = HTTP_GET,
        .handler = auth_apikey_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_apikey_uri);
    
    // POST /api/auth/apikey/regenerate
    httpd_uri_t auth_apikey_regen_uri = {
        .uri = "/api/auth/apikey/regenerate",
        .method = HTTP_POST,
        .handler = auth_apikey_regenerate_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(auth_apikey_regen_uri);
    
    // GET /api/heatpump/status
    httpd_uri_t heatpump_uri = {
        .uri = "/api/heatpump/status",
        .method = HTTP_GET,
        .handler = heatpump_status_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_uri);

    // GET /api/heatpump/catalog - OEM codes / units / ranges for readings
    httpd_uri_t heatpump_catalog_uri = {
        .uri = "/api/heatpump/catalog",
        .method = HTTP_GET,
        .handler = heatpump_catalog_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_catalog_uri);
    
    // GET /api/heatpump/raw - raw register cache snapshot (read-only diagnostic)
    httpd_uri_t heatpump_raw_uri = {
        .uri = "/api/heatpump/raw",
        .method = HTTP_GET,
        .handler = heatpump_raw_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_raw_uri);

    // GET /api/heatpump/windows - observed Tuya window catalog (read-only diagnostic)
    httpd_uri_t heatpump_windows_uri = {
        .uri = "/api/heatpump/windows",
        .method = HTTP_GET,
        .handler = heatpump_windows_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_windows_uri);

    // PUT /api/heatpump/raw-write - diagnostic single-register write
    httpd_uri_t heatpump_raw_write_uri = {
        .uri = "/api/heatpump/raw-write",
        .method = HTTP_PUT,
        .handler = heatpump_raw_write_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_raw_write_uri);

    // PUT /api/heatpump/diag/pause-polling - diagnostic master bus TX pause
    httpd_uri_t heatpump_pause_polling_uri = {
        .uri = "/api/heatpump/diag/pause-polling",
        .method = HTTP_PUT,
        .handler = heatpump_pause_polling_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_pause_polling_uri);

    // GET /api/heatpump/fault-captures - fault capture list (#429)
    httpd_uri_t fault_captures_uri = {
        .uri = "/api/heatpump/fault-captures",
        .method = HTTP_GET,
        .handler = fault_captures_list_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(fault_captures_uri);

    // GET /api/heatpump/fault-captures/{id} - one capture (slow_req worker)
    httpd_uri_t fault_capture_uri = {
        .uri = "/api/heatpump/fault-captures/*",
        .method = HTTP_GET,
        .handler = fault_capture_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(fault_capture_uri);
    
    // GET /api/heatpump/advanced - List all advanced (AP) parameters
    httpd_uri_t heatpump_advanced_uri = {
        .uri = "/api/heatpump/advanced",
        .method = HTTP_GET,
        .handler = heatpump_advanced_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_advanced_uri);
    
    // GET /api/heatpump/advanced/* - Get single AP parameter (wildcard)
    httpd_uri_t heatpump_advanced_get_uri = {
        .uri = "/api/heatpump/advanced/*",
        .method = HTTP_GET,
        .handler = heatpump_advanced_single_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_advanced_get_uri);
    
    // PUT /api/heatpump/advanced/* - Set single AP parameter (wildcard)
    httpd_uri_t heatpump_advanced_put_uri = {
        .uri = "/api/heatpump/advanced/*",
        .method = HTTP_PUT,
        .handler = heatpump_advanced_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_advanced_put_uri);

    httpd_uri_t perf_config_get_uri = {
        .uri = "/api/performance/config",
        .method = HTTP_GET,
        .handler = perf_config_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(perf_config_get_uri);

    httpd_uri_t perf_config_put_uri = {
        .uri = "/api/performance/config",
        .method = HTTP_PUT,
        .handler = perf_config_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(perf_config_put_uri);

    httpd_uri_t perf_test_uri = {
        .uri = "/api/performance/test",
        .method = HTTP_POST,
        .handler = perf_test_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(perf_test_uri);

    httpd_uri_t perf_bacnet_browse_uri = {
        .uri = "/api/performance/bacnet/browse",
        .method = HTTP_POST,
        .handler = perf_bacnet_browse_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(perf_bacnet_browse_uri);

    httpd_uri_t perf_bacnet_discover_uri = {
        .uri = "/api/performance/bacnet/discover",
        .method = HTTP_POST,
        .handler = perf_bacnet_discover_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(perf_bacnet_discover_uri);
    
    // PUT /api/heatpump/power - Set power on/off
    httpd_uri_t heatpump_power_uri = {
        .uri = "/api/heatpump/power",
        .method = HTTP_PUT,
        .handler = heatpump_power_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_power_uri);
    
    // PUT /api/heatpump/mode - Set operating mode
    httpd_uri_t heatpump_mode_uri = {
        .uri = "/api/heatpump/mode",
        .method = HTTP_PUT,
        .handler = heatpump_mode_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_mode_uri);
    
    // PUT /api/heatpump/setpoints - Set temperature setpoints
    httpd_uri_t heatpump_setpoints_uri = {
        .uri = "/api/heatpump/setpoints",
        .method = HTTP_PUT,
        .handler = heatpump_setpoints_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_setpoints_uri);
    
    // GET /api/heatpump/errors - Get active errors and history
    httpd_uri_t heatpump_errors_uri = {
        .uri = "/api/heatpump/errors",
        .method = HTTP_GET,
        .handler = heatpump_errors_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_errors_uri);
    
    // DELETE /api/heatpump/errors/history - Clear error history (keeps active errors)
    httpd_uri_t heatpump_errors_clear_uri = {
        .uri = "/api/heatpump/errors/history",
        .method = HTTP_DELETE,
        .handler = heatpump_errors_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_errors_clear_uri);
    
    // GET /api/heatpump/temperature-history - Telemetry timeline for the web chart
    httpd_uri_t heatpump_temperature_history_uri = {
        .uri = "/api/heatpump/temperature-history",
        .method = HTTP_GET,
        .handler = heatpump_temperature_history_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_temperature_history_uri);

    // GET /api/heatpump/home-history - 4 h summary for the web home chart
    httpd_uri_t heatpump_home_history_uri = {
        .uri = "/api/heatpump/home-history",
        .method = HTTP_GET,
        .handler = heatpump_home_history_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_home_history_uri);

    // GET /api/energy/daily - Per-day energy ledger (electrical, heat, defrost)
    httpd_uri_t energy_daily_uri = {
        .uri = "/api/energy/daily",
        .method = HTTP_GET,
        .handler = energy_daily_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(energy_daily_uri);

    // GET /api/energy/totals - Lifetime energy totals for Home Assistant
    httpd_uri_t energy_totals_uri = {
        .uri = "/api/energy/totals",
        .method = HTTP_GET,
        .handler = energy_totals_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(energy_totals_uri);

    // GET /api/energy/runs - Per-run COP and outdoor temperature
    httpd_uri_t energy_runs_uri = {
        .uri = "/api/energy/runs",
        .method = HTTP_GET,
        .handler = energy_runs_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(energy_runs_uri);

    // GET /api/notifications - Active status-bar notifications (mirrors the device bell)
    httpd_uri_t notifications_uri = {
        .uri = "/api/notifications",
        .method = HTTP_GET,
        .handler = notifications_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(notifications_uri);
    
    // GET /api/heatpump/diagnostic - Download diagnostic CSV dump
    httpd_uri_t heatpump_diagnostic_uri = {
        .uri = "/api/heatpump/diagnostic",
        .method = HTTP_GET,
        .handler = heatpump_diagnostic_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_diagnostic_uri);

    // PATCH /api/heatpump/demo - Write fields in demo mode (for testing)
#if CONFIG_DEMO_MODE
    httpd_uri_t heatpump_demo_uri = {
        .uri = "/api/heatpump/demo",
        .method = HTTP_PATCH,
        .handler = heatpump_demo_patch_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(heatpump_demo_uri);
#endif
    
    // GET /api/events - Get event log
    httpd_uri_t events_get_uri = {
        .uri = "/api/events",
        .method = HTTP_GET,
        .handler = events_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(events_get_uri);
    
    // DELETE /api/events - Clear event log
    httpd_uri_t events_clear_uri = {
        .uri = "/api/events",
        .method = HTTP_DELETE,
        .handler = events_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(events_clear_uri);

    // POST /api/brownout/clear - Reset the persistent brownout counter
    httpd_uri_t brownout_clear_uri = {
        .uri = "/api/brownout/clear",
        .method = HTTP_POST,
        .handler = brownout_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(brownout_clear_uri);

    // GET /api/boot-evidence - Boot evidence ring, pin and platform (#459)
    httpd_uri_t boot_evidence_get_uri = {
        .uri = "/api/boot-evidence",
        .method = HTTP_GET,
        .handler = boot_evidence_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(boot_evidence_get_uri);

    // POST /api/heatpump/fault-notice/clear - Acknowledge heat pump problems
    httpd_uri_t fault_notice_clear_uri = {
        .uri = "/api/heatpump/fault-notice/clear",
        .method = HTTP_POST,
        .handler = fault_notice_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(fault_notice_clear_uri);

    // POST /api/performance/sensor-notice/clear - Acknowledge sensor outages
    httpd_uri_t ext_sensor_notice_clear_uri = {
        .uri = "/api/performance/sensor-notice/clear",
        .method = HTTP_POST,
        .handler = ext_sensor_notice_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ext_sensor_notice_clear_uri);

    // GET /api/display/brightness - Get current display brightness
    httpd_uri_t display_brightness_uri = {
        .uri = "/api/display/brightness",
        .method = HTTP_GET,
        .handler = display_brightness_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(display_brightness_uri);

    httpd_uri_t display_brightness_put_uri = {
        .uri = "/api/display/brightness",
        .method = HTTP_PUT,
        .handler = display_brightness_put_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(display_brightness_put_uri);

    // GET /api/preferences - Get current app preferences
    httpd_uri_t preferences_uri = {
        .uri = "/api/preferences",
        .method = HTTP_GET,
        .handler = preferences_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(preferences_uri);

    httpd_uri_t preferences_patch_uri = {
        .uri = "/api/preferences",
        .method = HTTP_PATCH,
        .handler = preferences_patch_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(preferences_patch_uri);

    httpd_uri_t factory_reset_uri = {
        .uri = "/api/factory-reset",
        .method = HTTP_POST,
        .handler = factory_reset_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(factory_reset_uri);

    // GET /api/logs - Get log buffer entries
    httpd_uri_t logs_get_uri = {
        .uri = "/api/logs",
        .method = HTTP_GET,
        .handler = logs_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logs_get_uri);

    // DELETE /api/logs - Clear log buffer
    httpd_uri_t logs_clear_uri = {
        .uri = "/api/logs",
        .method = HTTP_DELETE,
        .handler = logs_clear_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logs_clear_uri);

    // GET /api/logs/persisted - Previous-boot log tail snapshotted to flash
    httpd_uri_t logs_persisted_uri = {
        .uri = "/api/logs/persisted",
        .method = HTTP_GET,
        .handler = logs_persisted_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logs_persisted_uri);

    // GET/DELETE /api/logs/coredump - Core dump saved by the last crash
    httpd_uri_t logs_coredump_get_uri = {
        .uri = "/api/logs/coredump",
        .method = HTTP_GET,
        .handler = logs_coredump_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logs_coredump_get_uri);

    // GET /api/diagnostics/nvs-image - settings backup (#461; 404 normally)
    httpd_uri_t nvs_image_uri = {
        .uri = "/api/diagnostics/nvs-image",
        .method = HTTP_GET,
        .handler = diagnostics_nvs_image_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(nvs_image_uri);
    httpd_uri_t logs_coredump_delete_uri = {
        .uri = "/api/logs/coredump",
        .method = HTTP_DELETE,
        .handler = logs_coredump_delete_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(logs_coredump_delete_uri);

    // GET /api/screenshot - Capture live screen as uncompressed PNG
    httpd_uri_t screenshot_uri = {
        .uri = "/api/screenshot",
        .method = HTTP_GET,
        .handler = screenshot_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(screenshot_uri);

    // ========================================================================
    // TLS Certificate Management
    // ========================================================================
    
    // GET /api/tls/status
    httpd_uri_t tls_status_uri = {
        .uri = "/api/tls/status",
        .method = HTTP_GET,
        .handler = tls_status_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(tls_status_uri);

    // POST /api/tls/certificate
    httpd_uri_t tls_cert_post_uri = {
        .uri = "/api/tls/certificate",
        .method = HTTP_POST,
        .handler = tls_cert_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(tls_cert_post_uri);

    // DELETE /api/tls/certificate
    httpd_uri_t tls_cert_delete_uri = {
        .uri = "/api/tls/certificate",
        .method = HTTP_DELETE,
        .handler = tls_cert_delete_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(tls_cert_delete_uri);

    // GET /api/ha/status - Home Assistant pairing status for the web UI
    httpd_uri_t ha_manage_status_uri = {
        .uri = "/api/ha/status",
        .method = HTTP_GET,
        .handler = ha_manage_status_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_status_uri);

    // POST /api/ha/pair - Open a pairing window (code shown on device screen)
    httpd_uri_t ha_manage_pair_uri = {
        .uri = "/api/ha/pair",
        .method = HTTP_POST,
        .handler = ha_manage_pair_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_uri);

    // DELETE /api/ha/pair - Cancel the active pairing window
    httpd_uri_t ha_manage_pair_cancel_uri = {
        .uri = "/api/ha/pair",
        .method = HTTP_DELETE,
        .handler = ha_manage_pair_cancel_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_cancel_uri);

    // POST /api/ha/pair/deny - Refuse the pending client request
    httpd_uri_t ha_manage_pair_deny_uri = {
        .uri = "/api/ha/pair/deny",
        .method = HTTP_POST,
        .handler = ha_manage_pair_deny_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_deny_uri);

    // GET /api/ha/pair - The open window's code and grant (admin, no-store)
    httpd_uri_t ha_manage_pair_get_uri = {
        .uri = "/api/ha/pair",
        .method = HTTP_GET,
        .handler = ha_manage_pair_get_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_get_uri);

    // POST /api/ha/pair/downgrade - Grant the pending request read-only access
    httpd_uri_t ha_manage_pair_downgrade_uri = {
        .uri = "/api/ha/pair/downgrade",
        .method = HTTP_POST,
        .handler = ha_manage_pair_downgrade_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_downgrade_uri);

    // POST /api/ha/pair/new-code - Reissue the pending request's code
    httpd_uri_t ha_manage_pair_new_code_uri = {
        .uri = "/api/ha/pair/new-code",
        .method = HTTP_POST,
        .handler = ha_manage_pair_new_code_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_pair_new_code_uri);

    // POST /api/ha/revoke - Revoke one integration client ({"id"}) or all
    httpd_uri_t ha_manage_revoke_uri = {
        .uri = "/api/ha/revoke",
        .method = HTTP_POST,
        .handler = ha_manage_revoke_post_handler,
        .user_ctx = NULL
    };
    REGISTER_URI(ha_manage_revoke_uri);

#ifdef CONFIG_TEST_ENDPOINTS
    // Test endpoints go on the server that carries the web UI and API: port
    // 443 in HTTPS mode, port 80 in HTTP mode. In HTTPS mode they are never
    // added to port 80, which keeps that server's handler table small.
    {
        httpd_handle_t api_server_handle = server_ssl ? server_ssl : server;
        test_endpoints_register(api_server_handle);
        ESP_LOGI(TAG, "Test instrumentation endpoints enabled (%s)",
                 server_ssl ? "HTTPS" : "HTTP");
    }

    httpd_config_t websocket_config = HTTPD_DEFAULT_CONFIG();
    websocket_config.server_port = 81;
    websocket_config.ctrl_port = 32770;
    websocket_config.max_uri_handlers = 1;
    websocket_config.max_open_sockets = 2;
    websocket_config.stack_size = 8192;
    // This server exists only in CONFIG_TEST_ENDPOINTS builds and its single
    // handler (/api/test/ws-feasibility) does only socket and RAM work -- no
    // NVS, no flash -- so a PSRAM stack is safe:
    // esp_task_stack_is_sane_cache_disabled() only inspects the *current*
    // task stack pointer, so a PSRAM stack is a problem only for a task that
    // itself initiates a flash operation. Being preempted while another core
    // disables the cache is fine.
    //
    // Still required under ESP-IDF 6.1 even after the LVGL-IRAM fix: with an
    // internal stack this server is the one that fails
    // (ESP_ERR_HTTPD_TASK), because the three production servers above have
    // already taken the large contiguous internal blocks by this point.
    websocket_config.task_caps = MALLOC_CAP_SPIRAM;
    websocket_config.lru_purge_enable = true;
    websocket_config.recv_wait_timeout = 10;
    websocket_config.send_wait_timeout = 1;
    ret = httpd_start(&websocket_test_server, &websocket_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start isolated WebSocket test server: %s",
                 esp_err_to_name(ret));
        s_last_start_error = start_error_from(ret);
        websocket_test_server = NULL;
        api_server_stop();
        return false;
    }
    test_endpoints_register_websocket(websocket_test_server);
    ESP_LOGI(TAG, "WebSocket feasibility server started on port 81");
#endif

    #undef REGISTER_URI

    // The server carrying the web UI and API (443 in HTTPS mode, 80 in HTTP
    // mode).
    httpd_handle_t api_handle = server_ssl ? server_ssl : server;

    // Without an explicit handler a routing miss falls back to the
    // esp_http_server default 404 whose empty-ish body was indistinguishable
    // from a truncated response. Register an explicit JSON 404 handler so every
    // miss is diagnosable (logs + echoes method/URI).
    if (api_handle != NULL) {
        esp_err_t rerr = httpd_register_err_handler(
            api_handle, HTTPD_404_NOT_FOUND, https_api_not_found_handler);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "Failed to register API 404 handler: %s",
                     esp_err_to_name(rerr));
        }
    }

    // Keep wrong-method requests from tearing down the connection. See
    // https_api_method_not_allowed_handler for why this is load-bearing on TLS
    // (issue #234); on the HTTP API server it keeps the JSON error contract
    // identical in both modes. Port 80 in HTTPS mode is left alone because it
    // is a deliberate dead end.
    if (api_handle != NULL) {
        esp_err_t rerr = httpd_register_err_handler(
            api_handle, HTTPD_405_METHOD_NOT_ALLOWED,
            https_api_method_not_allowed_handler);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "Failed to register API 405 handler: %s",
                     esp_err_to_name(rerr));
        }
    }
    // Parser-level 400s answer in JSON on every server; see
    // http_bad_request_handler. Port 80 in HTTPS mode and 8443 register their
    // own.
    if (api_handle != NULL) {
        esp_err_t rerr = httpd_register_err_handler(
            api_handle, HTTPD_400_BAD_REQUEST, http_bad_request_handler);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "Failed to register 400 handler: %s",
                     esp_err_to_name(rerr));
        }
    }

    if (server_ssl != NULL) {
        ESP_LOGI(TAG, "HTTPS server started on port 443");
        ESP_LOGI(TAG, "Web UI: https://%s.local/", hostname);
    } else {
        ESP_LOGI(TAG, "Web UI: http://%s.local/", hostname);
    }
    
    return true;
}

void api_server_stop(void)
{
    LifecycleLock lock;
    s_started = false;
    httpd_watch_detach();
    // Requests handed to the worker point into the servers' session tables.
    slow_request_drain();
#ifdef CONFIG_TEST_ENDPOINTS
    if (websocket_test_server != NULL) {
        ESP_LOGI(TAG, "Stopping WebSocket feasibility server...");
        httpd_stop(websocket_test_server);
        websocket_test_server = NULL;
    }
#endif
    stop_integration_locked();
    if (server_ssl != NULL) {
        ESP_LOGI(TAG, "Stopping HTTPS server...");
        httpd_ssl_stop(server_ssl);
        server_ssl = NULL;
        tls_mgr_set_https_active(false);
    }
    if (server != NULL) {
        ESP_LOGI(TAG, "Stopping HTTP server...");
        httpd_stop(server);
        server = NULL;
    }
    slow_request_resume();
}

bool api_server_is_running(void)
{
    return s_started && (s_https_mode ? server_ssl != NULL : server != NULL);
}

bool api_server_is_healthy(void)
{
    if (!api_server_is_running()) {
        return false;
    }
    if (s_https_mode && server == NULL) {
        return false;
    }
    return server_integration != NULL || !tls_mgr_has_identity();
}

void api_server_shutdown(void)
{
    LifecycleLock lock;
    s_shut_down = true;
    api_server_stop();
    // The caller frees mDNS next; forget it so nothing reuses stale state.
    s_mdns_ready = false;
    s_mdns_ha_added = false;
}

bool api_server_is_shut_down(void)
{
    return s_shut_down;
}

bool api_server_ensure_running(void)
{
    LifecycleLock lock;
    if (s_shut_down) {
        return false;
    }
    if (api_server_is_healthy()) {
        return true;
    }
    if (!api_server_is_running()) {
        if (s_started) {
            ESP_LOGW(TAG, "Web UI/API server missing - restarting all servers");
            api_server_stop();
        }
        return api_server_start();
    }
    // Only a secondary server is missing: restart just that one, so the web
    // UI is never torn down to repair the Home Assistant server or the port
    // 80 notice.
    bool repaired = true;
    if (s_https_mode && server == NULL) {
        ESP_LOGW(TAG, "Port 80 missing - restarting it");
        const esp_err_t ret = start_http_locked(false);
        if (ret != ESP_OK) {
            s_last_start_error = start_error_from(ret);
            repaired = false;
        }
    }
    if (server_integration == NULL && tls_mgr_has_identity()) {
        ESP_LOGW(TAG, "Home Assistant server (8443) missing - restarting it");
        if (!start_integration_locked()) {
            repaired = false;
        }
    }
    if (repaired) {
        s_last_start_error = API_START_ERR_NONE;
    }
    return true;
}

// Loopback probe of our own server: only liveness matters, not identity.
static esp_err_t probe_skip_verify(void* conf)
{
    mbedtls_ssl_conf_authmode((mbedtls_ssl_config*)conf, MBEDTLS_SSL_VERIFY_NONE);
    return ESP_OK;
}

bool api_server_probe(void)
{
    bool tls;
    {
        LifecycleLock lock;
        if (s_shut_down || !api_server_is_running()) {
            return true;
        }
        tls = server_ssl != NULL;
    }
    const int port = tls ? 443 : 80;
#ifdef CONFIG_TEST_ENDPOINTS
    if (take_injected(s_test_fail_probes)) {
        ESP_LOGW(TAG, "Self-probe of port %d failed (test injection)", port);
        return false;
    }
#endif
    esp_tls_t* conn = esp_tls_init();
    if (conn == NULL) {
        // Exhausted memory starves the servers too, so this counts as a
        // failure; the supervisor still needs several in a row to act.
        ESP_LOGW(TAG, "Self-probe of port %d failed: out of memory", port);
        return false;
    }
    esp_tls_cfg_t cfg = {};
    cfg.timeout_ms = 8000;
    if (tls) {
        cfg.crt_bundle_attach = probe_skip_verify;
        cfg.common_name = "localhost";
    } else {
        cfg.is_plain_tcp = true;
    }
    bool ok = false;
    if (esp_tls_conn_new_sync("127.0.0.1", 9, port, &cfg, conn) == 1) {
        static const char request[] =
            "GET /api/health HTTP/1.1\r\nHost: localhost\r\n"
            "Connection: close\r\n\r\n";
        size_t sent = 0;
        while (sent < sizeof(request) - 1) {
            const ssize_t n = esp_tls_conn_write(conn, request + sent,
                                                 sizeof(request) - 1 - sent);
            if (n <= 0) {
                break;
            }
            sent += (size_t)n;
        }
        if (sent == sizeof(request) - 1) {
            // Read the whole response, not just the status line: closing with
            // unread bytes makes lwIP send a RST, which the server logs as a
            // send/recv error 104 on every probe. /api/health is ~150 bytes.
            static const char expected[] = "HTTP/1.1 200";
            char resp[384];
            size_t got = 0;
            size_t total = 0;
            while (got < sizeof(resp) && (total == 0 || got < total)) {
                const ssize_t n = esp_tls_conn_read(conn, resp + got, sizeof(resp) - got);
                if (n <= 0) {
                    break;
                }
                got += (size_t)n;
                total = http_response_length(resp, got);
            }
            ok = total != 0 && got >= total && got >= sizeof(expected) - 1 &&
                 memcmp(resp, expected, sizeof(expected) - 1) == 0;
        }
    }
    esp_tls_conn_destroy(conn);
    if (!ok) {
        ESP_LOGW(TAG, "Self-probe of port %d failed", port);
    }
    return ok;
}

void api_server_disable_https(api_start_error_t cause)
{
    LifecycleLock lock;
    if (!s_https_disabled.load()) {
        ESP_LOGE(TAG, "Disabling HTTPS for this boot (cause %d)", (int)cause);
        s_https_disabled_cause = cause;
        s_https_disabled.store(true);
    }
    if (server_ssl != NULL) {
        api_server_stop();
    }
}

bool api_server_https_active(void)
{
    return server_ssl != NULL;
}

api_start_error_t api_server_last_start_error(void)
{
    return s_last_start_error;
}

uint32_t api_server_start_error_event_cause(api_start_error_t err)
{
    switch (err) {
        case API_START_ERR_NO_MEMORY:   return EVENT_WEB_SERVER_CAUSE_NO_MEMORY;
        case API_START_ERR_NO_IDENTITY: return EVENT_WEB_SERVER_CAUSE_NO_IDENTITY;
        case API_START_ERR_FAILED:      return EVENT_WEB_SERVER_CAUSE_START_FAILED;
        case API_START_ERR_INJECTED:    return EVENT_WEB_SERVER_CAUSE_TEST;
        case API_START_ERR_BAD_CERT:    return EVENT_WEB_SERVER_CAUSE_BAD_CERT;
        case API_START_ERR_UNRESPONSIVE: return EVENT_WEB_SERVER_CAUSE_UNRESPONSIVE;
        default:                        return EVENT_WEB_SERVER_CAUSE_UNKNOWN;
    }
}

bool api_server_https_failed(void)
{
    return s_https_fallback;
}

#ifdef CONFIG_TEST_ENDPOINTS
#define TEST_FAIL_HOOK(fn, counter)              \
    void fn(int count)                           \
    {                                            \
        counter.store(count < 0 ? 0 : count);    \
    }
#else
#define TEST_FAIL_HOOK(fn, counter) \
    void fn(int count) { (void)count; }
#endif
TEST_FAIL_HOOK(api_server_test_fail_starts, s_test_fail_starts)
TEST_FAIL_HOOK(api_server_test_fail_https_starts, s_test_fail_https_starts)
TEST_FAIL_HOOK(api_server_test_fail_http_starts, s_test_fail_http_starts)
TEST_FAIL_HOOK(api_server_test_fail_integration_starts,
               s_test_fail_integration_starts)
TEST_FAIL_HOOK(api_server_test_fail_cert_checks, s_test_fail_cert_checks)
TEST_FAIL_HOOK(api_server_test_fail_probes, s_test_fail_probes)
#undef TEST_FAIL_HOOK

void api_server_test_reenable_https(void)
{
#ifdef CONFIG_TEST_ENDPOINTS
    s_https_disabled.store(false);
#endif
}

// ============================================================================
// Helper Functions
// ============================================================================

static void set_json_content_type(httpd_req_t* req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
}

static void send_json_error(httpd_req_t* req, const char* status, const char* message)
{
    httpd_resp_set_status(req, status);
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
}

// ============================================================================
// Web Interface Handlers
// ============================================================================

// 404 handler for the plain-HTTP server (port 80) in HTTPS mode, i.e. once an
// administrator certificate is installed. All normal routes are then
// registered on the HTTPS server only, so any non-essential HTTP request lands
// here. Return a clean 404 with a short plain-text notice pointing at the
// device's HTTPS URL instead of the default esp_http_server "Nothing matches
// the given URI" body.
//
// This intentionally does NOT redirect (no Location header / 3xx): in HTTPS
// mode port 80 must stay a dead end so clients are never encouraged to send
// secret-bearing requests (X-API-Key / bearer tokens) over plaintext HTTP. The
// message uses the device's own advertised hostname rather than reflecting the
// client-supplied Host header.
static esp_err_t http_https_required_handler(httpd_req_t* req,
                                             httpd_err_code_t err)
{
    (void)err;

    char body[128];
    snprintf(body, sizeof(body),
             "This controller requires a secure connection.\n"
             "Use https://%s.local/\n", hostname);

    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// 404 handler for the server carrying the web UI and API (port 443 in HTTPS
// mode, port 80 in HTTP mode). Without this it falls back to esp_http_server's
// built-in 404, whose body ("Nothing
// matches the given URI") is unhelpful and — crucially — indistinguishable
// from a truncated/reset response (both surface to the test client as an
// empty-bodied 404). Emitting an explicit JSON body that echoes the requested
// method + URI turns every real routing miss into a diagnosable failure and
// removes that ambiguity when triaging device-test flakes.
static esp_err_t https_api_not_found_handler(httpd_req_t* req,
                                             httpd_err_code_t err)
{
    (void)err;

    // The request URI is still available on the request struct here.
    ESP_LOGW(TAG, "API 404: no handler for %s %s",
             http_method_str((enum http_method)req->method), req->uri);

    char body[256];
    snprintf(body, sizeof(body),
             "{\"error\":\"Not Found\",\"method\":\"%.15s\",\"uri\":\"%.160s\"}",
             http_method_str((enum http_method)req->method), req->uri);

    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// 405 handler for the TLS servers and the HTTP-mode API server. This exists
// for connection lifetime, not for the response body.
//
// With no handler registered for an error code, esp_http_server's default path
// sends the response and then deliberately closes the connection --
// components/esp_http_server/src/httpd_txrx.c: "If no handler is registered for
// this error default behavior is to send the HTTP error response and return
// failure for closure of underlying socket".
//
// On a TLS server that makes every wrong-method request cost a full session
// handshake for the *next* request, and leaves a device-side TIME_WAIT PCB
// behind (the device is the active closer). The API schema fuzz walks every
// endpoint with every method, so this ran at roughly five handshakes per second
// for minutes. Internal (non-PSRAM) RAM is the scarce resource here, and it
// drained until mDNS could not allocate its 176-byte receive buffer. mDNS
// receives on the lwIP tcpip thread, so that starvation stalled the thread
// itself ("PCB walk TIMED OUT"), at which point the device stopped completing
// TCP handshakes and unrelated suites failed with ConnectTimeout. That is
// issue #234.
//
// Returning ESP_OK keeps the connection alive, exactly as the two 404 handlers
// above already do -- 404s never had this problem precisely because they are
// handled. This is not only a test concern: without it any unauthenticated
// client can force unbounded TLS renegotiation using nothing but wrong-method
// requests, which costs the attacker far less than it costs the device.
static esp_err_t https_api_method_not_allowed_handler(httpd_req_t* req,
                                                      httpd_err_code_t err)
{
    (void)err;

    ESP_LOGW(TAG, "API 405: method %d not allowed for %s",
             req->method, req->uri);

    char body[256];
    snprintf(body, sizeof(body),
             "{\"error\":\"Method Not Allowed\",\"uri\":\"%.160s\"}",
             req->uri);

    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// 400 handler for all three servers. esp_http_server raises HTTPD_400 only
// when http_parser rejects the request itself (bad bytes in the request line or
// a header, conflicting Content-Length/Transfer-Encoding, ...), before any URI
// handler runs. The built-in response is a text/html "Bad request syntax" page,
// which breaks the documented contract (components/responses/BadRequest in
// docs/openapi.yaml is JSON) and is what the API schema fuzz tripped over.
// Handlers that reject a payload with 400 use send_json_error and never come
// through here.
//
// Unlike the 404/405 handlers this must return ESP_FAIL: parsing stopped part
// way through the request, so where the next request starts in the byte stream
// is unknown, and keeping the connection alive would let the leftover bytes be
// parsed as a further request. Closing is also what the default path does.
// req->uri is not echoed because it may be empty or only partially parsed.
//
// TCP_NODELAY is load-bearing, and mirrors what the default path does under
// CONFIG_HTTPD_ERR_RESP_NO_DELAY. A parser error often follows a response the
// handler already sent on this connection (e.g. a handler that answered without
// reading a chunked body, whose leftover chunk bytes are then parsed as the
// next request). Part of that earlier response can still be held back by Nagle,
// and closing with unread request bytes makes lwIP send an RST that discards
// it: the client gets headers but no body (IncompleteRead). Flushing first
// keeps both responses intact. The socket is closed straight after, so the
// option is not restored.
static esp_err_t http_bad_request_handler(httpd_req_t* req,
                                          httpd_err_code_t err)
{
    (void)err;

    ESP_LOGW(TAG, "HTTP 400: request rejected by the HTTP parser");

    int nodelay = 1;
    if (setsockopt(httpd_req_to_sockfd(req), IPPROTO_TCP, TCP_NODELAY,
                   &nodelay, sizeof(nodelay)) < 0) {
        ESP_LOGW(TAG, "HTTP 400: TCP_NODELAY failed: errno %d", errno);
    }

    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "{\"error\":\"Bad Request\"}");
    return ESP_FAIL;
}

static esp_err_t web_root_handler(httpd_req_t* req)
{
    // Check auth - if enabled and not authenticated, show login form
    if (auth_mgr_web_auth_enabled() && !check_web_auth(req)) {
        // Serve the page anyway - the JavaScript will handle showing login
        // We just won't allow API calls without auth
    }
    
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    
    size_t html_len = index_html_gz_end - index_html_gz_start;
    httpd_resp_send(req, (const char*)index_html_gz_start, html_len);
    
    return ESP_OK;
}

// Login throttling.
//
// Nothing else in the auth path limits guessing, so without this a short
// password is only as strong as the number of requests the TLS stack will
// serve. A cooldown -- rather than a lockout -- is used deliberately: an
// attacker must never be able to permanently deny the owner access, so the
// delay is capped and always self-heals. Recovery via the setup code is a
// different endpoint with its own attempt limit, so a throttled owner can
// still get back in.
#define LOGIN_FAILURES_BEFORE_COOLDOWN 5
#define LOGIN_COOLDOWN_BASE_SEC 2
#define LOGIN_COOLDOWN_MAX_SEC 30

static uint32_t login_failure_count = 0;
static int64_t login_cooldown_until_us = 0;

// Remaining cooldown in seconds, or 0 when logins are currently allowed.
static uint32_t login_cooldown_remaining(void)
{
    const int64_t now = esp_timer_get_time();
    if (login_cooldown_until_us <= now) {
        return 0;
    }
    return (uint32_t)((login_cooldown_until_us - now + 999999) / 1000000);
}

static void login_note_failure(void)
{
    if (login_failure_count < UINT32_MAX) {
        login_failure_count++;
    }
    if (login_failure_count < LOGIN_FAILURES_BEFORE_COOLDOWN) {
        return;
    }
    const uint32_t steps = login_failure_count - LOGIN_FAILURES_BEFORE_COOLDOWN;
    uint32_t seconds = LOGIN_COOLDOWN_BASE_SEC;
    for (uint32_t i = 0; i < steps && seconds < LOGIN_COOLDOWN_MAX_SEC; i++) {
        seconds *= 2;
    }
    if (seconds > LOGIN_COOLDOWN_MAX_SEC) {
        seconds = LOGIN_COOLDOWN_MAX_SEC;
    }
    login_cooldown_until_us =
        esp_timer_get_time() + (int64_t)seconds * 1000000;
    ESP_LOGW(TAG, "Login throttled for %lu s after %lu failed attempts",
             (unsigned long)seconds, (unsigned long)login_failure_count);
}

static void login_note_success(void)
{
    login_failure_count = 0;
    login_cooldown_until_us = 0;
}

static esp_err_t web_login_handler(httpd_req_t* req)
{
    set_json_content_type(req);

    const uint32_t cooldown = login_cooldown_remaining();
    if (cooldown > 0) {
        char retry[16];
        snprintf(retry, sizeof(retry), "%lu", (unsigned long)cooldown);
        httpd_resp_set_hdr(req, "Retry-After", retry);
        send_json_error(
            req, "429 Too Many Requests",
            "Too many failed sign-in attempts. Try again shortly.");
        return ESP_OK;
    }
    
    // Read body
    char content[256];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "No body");
        return ESP_OK;
    }
    content[ret] = '\0';
    
    // Parse JSON
    cJSON* root = cJSON_Parse(content);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* username_json = cJSON_GetObjectItem(root, "username");
    cJSON* password_json = cJSON_GetObjectItem(root, "password");
    
    if (!username_json || !password_json) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Missing username or password");
        return ESP_OK;
    }
    
    char session_token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
    bool success = auth_mgr_login(
        username_json->valuestring,
        password_json->valuestring,
        session_token
    );
    
    cJSON_Delete(root);
    
    if (!success) {
        login_note_failure();
        send_json_error(req, "401 Unauthorized", "Invalid credentials");
        return ESP_OK;
    }

    login_note_success();
    
    // Set session cookie
    set_session_cookie(req, session_token);
    
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    
    return ESP_OK;
}

static esp_err_t web_logout_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    
    // Get session token from cookie and invalidate it
    char token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
    if (get_session_from_cookie(req, token)) {
        auth_mgr_logout(token);
    }
    
    // Clear the cookie
    clear_session_cookie(req);
    
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    
    return ESP_OK;
}

static esp_err_t favicon_handler(httpd_req_t* req)
{
    // Return 204 No Content - no favicon available
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// ============================================================================
// API Handlers
// ============================================================================

static esp_err_t health_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddNumberToObject(root, "uptime_ms", (double)xTaskGetTickCount() * portTICK_PERIOD_MS);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// Settings memory state (#461, nvs_guard). `full` is for authenticated
// callers: the reason, counts, names of settings that didn't load and the
// rescue measurements. Without it only the mode is reported, which the sign-in
// page needs before anyone can sign in.
static void add_nvs_recovery(cJSON* parent, bool full)
{
    cJSON* o = cJSON_AddObjectToObject(parent, "nvs_recovery");
    if (!o) return;
    cJSON_AddStringToObject(o, "mode", nvs_guard_mode_key(nvs_guard_mode()));
    if (!full) return;
    cJSON_AddStringToObject(o, "reason", nvs_guard_reason_key(nvs_guard_reason()));
    cJSON_AddBoolToObject(o, "new_version", nvs_guard_new_version());
    cJSON_AddBoolToObject(o, "persistent", nvs_guard_persistent());
    cJSON_AddBoolToObject(o, "has_store", nvs_guard_has_store());
    size_t snap_len = 0;
    cJSON_AddBoolToObject(o, "backup_available", nvs_guard_snapshot(&snap_len) != nullptr);
    cJSON_AddNumberToObject(o, "lost", nvs_guard_lost_count());
    cJSON_AddNumberToObject(o, "absent", nvs_guard_absent_count());
    cJSON_AddNumberToObject(o, "possibly_replaced", nvs_guard_replaced_count());
    cJSON_AddNumberToObject(o, "unidentified", nvs_guard_unidentified_count());
    // scan_complete only for a scan that actually ran (RAM mode); Defaults
    // and no-store boots never scan, so they report scan_ran false instead.
    cJSON_AddBoolToObject(o, "scan_ran", nvs_guard_scan_ran());
    if (nvs_guard_scan_ran()) cJSON_AddBoolToObject(o, "scan_complete", nvs_guard_scan_complete());
    cJSON* names = cJSON_AddArrayToObject(o, "lost_names");
    for (uint32_t i = 0; names && i < nvs_guard_lost_name_count(); ++i) {
        cJSON_AddItemToArray(names, cJSON_CreateString(nvs_guard_lost_name(i)));
    }
    cJSON* dropped = cJSON_AddArrayToObject(o, "dropped_groups");
    for (uint32_t i = 0; dropped && i < nvs_guard_dropped_group_count(); ++i) {
        cJSON_AddItemToArray(dropped, cJSON_CreateString(nvs_guard_dropped_group(i)));
    }
    if (nvs_guard_mode() != NVS_STORE_FLASH) {
        const nvs_guard_metrics_t* m = nvs_guard_metrics();
        cJSON* mj = cJSON_AddObjectToObject(o, "metrics");
        if (m && mj) {
            cJSON_AddNumberToObject(mj, "total_us", m->total_us);
            cJSON_AddNumberToObject(mj, "snapshot_us", m->snapshot_us);
            cJSON_AddNumberToObject(mj, "mount_us", m->mount_us);
            cJSON_AddNumberToObject(mj, "psram_retained", m->psram_retained);
            cJSON_AddNumberToObject(mj, "internal_free_before", m->internal_free_before);
            cJSON_AddNumberToObject(mj, "internal_free_after", m->internal_free_after);
            cJSON_AddNumberToObject(mj, "internal_largest_after", m->internal_largest_after);
            cJSON_AddNumberToObject(mj, "stack_hwm_bytes", m->stack_hwm_bytes);
            cJSON_AddNumberToObject(mj, "max_step_us", m->max_step_us);
            cJSON_AddNumberToObject(mj, "yields", m->yields);
            cJSON_AddNumberToObject(mj, "internal_min_free", m->internal_min_free);
            cJSON_AddNumberToObject(mj, "scan_us", m->scan_us);
            cJSON_AddNumberToObject(mj, "scan_max_step_us", m->scan_max_step_us);
            cJSON_AddNumberToObject(mj, "scan_steps", m->scan_steps);
            cJSON_AddNumberToObject(mj, "scan_yields", m->scan_yields);
        }
    }
    const char* fixture = nvs_guard_fixture();
    if (fixture) cJSON_AddStringToObject(o, "fixture", fixture);
}

static esp_err_t status_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    
    // Device info
    cJSON_AddStringToObject(root, "device", "Arctic Heat Pump Controller");
    cJSON_AddStringToObject(root, "hostname", hostname);
    cJSON_AddNumberToObject(root, "uptime_ms", (double)xTaskGetTickCount() * portTICK_PERIOD_MS);
    add_nvs_recovery(root, true);
    // This boot's reset marker observation (#459). RAM only.
    boot_evidence_add_current(root, "boot_evidence");

    // arctic-macon library identity: a peer (e.g. the arctic-simulator) built
    // against a different register layout or fault catalog reports different
    // fingerprints, so test rigs can refuse to compare mismatched builds.
    // Test firmware only, like the other register-map-aware diagnostics.
#ifdef CONFIG_TEST_ENDPOINTS
    {
        static char s_layout_fp[12] = "";
        static char s_catalog_fp[12] = "";
        if (!s_layout_fp[0]) {
            snprintf(s_catalog_fp, sizeof(s_catalog_fp), "%08lx",
                     (unsigned long)arctic::macon_catalog_fingerprint());
            snprintf(s_layout_fp, sizeof(s_layout_fp), "%08lx",
                     (unsigned long)arctic::macon_layout_fingerprint());
        }
        cJSON* macon = cJSON_AddObjectToObject(root, "macon");
        cJSON_AddNumberToObject(macon, "api_version", arctic::MACON_SEMANTIC_API_VERSION);
        cJSON_AddStringToObject(macon, "layout_fingerprint", s_layout_fp);
        cJSON_AddStringToObject(macon, "catalog_fingerprint", s_catalog_fp);
    }
#endif
    
    // WiFi status
    cJSON* wifi = cJSON_AddObjectToObject(root, "wifi");
    wifi_mgr_state_t wifi_state = wifi_mgr_get_state();
    const char* wifi_state_str = "unknown";
    switch (wifi_state) {
        case WIFI_MGR_STATE_NOT_INITIALIZED: wifi_state_str = "not_initialized"; break;
        case WIFI_MGR_STATE_DISCONNECTED: wifi_state_str = "disconnected"; break;
        case WIFI_MGR_STATE_CONNECTING: wifi_state_str = "connecting"; break;
        case WIFI_MGR_STATE_CONNECTED: wifi_state_str = "connected"; break;
        case WIFI_MGR_STATE_ERROR: wifi_state_str = "error"; break;
    }
    cJSON_AddStringToObject(wifi, "state", wifi_state_str);
    if (wifi_state == WIFI_MGR_STATE_CONNECTED) {
        cJSON_AddStringToObject(wifi, "ssid", wifi_mgr_get_connected_ssid());
        char ip[16];
        if (wifi_mgr_get_ip_addr(ip, sizeof(ip))) {
            cJSON_AddStringToObject(wifi, "ip", ip);
        }
        cJSON_AddNumberToObject(wifi, "rssi", wifi_mgr_get_rssi());
        add_wifi_bss(wifi);
    }
    cJSON_AddNumberToObject(wifi, "roams", wifi_roam_count());
    {
        const WifiDropStats ds = wifi_drops_stats();
        cJSON* drops = cJSON_AddObjectToObject(wifi, "drops");
        cJSON_AddNumberToObject(drops, "total", ds.drops);
        cJSON_AddNumberToObject(drops, "short", ds.short_drops);
        cJSON_AddNumberToObject(drops, "long", ds.long_drops);
        cJSON_AddNumberToObject(drops, "last_reason", ds.last_reason);
        cJSON_AddNumberToObject(drops, "down_s", ds.down_s);
    }
    
    // Time status
    cJSON* time_obj = cJSON_AddObjectToObject(root, "time");
    char time_str[32];
    time_mgr_get_time_str(time_str, sizeof(time_str), "%H:%M:%S");
    cJSON_AddStringToObject(time_obj, "local", time_str);
    cJSON_AddBoolToObject(time_obj, "format_24h", time_mgr_get_24h_format());
    cJSON_AddStringToObject(time_obj, "timezone", time_mgr_get_timezone());
    cJSON_AddBoolToObject(time_obj, "synced", time_mgr_is_synced());
    
    time_t now;
    time(&now);
    cJSON_AddNumberToObject(time_obj, "epoch", (double)now);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t time_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    
    time_t now;
    time(&now);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    
    char time_str[32];
    time_mgr_get_time_str(time_str, sizeof(time_str), "%H:%M:%S");
    cJSON_AddStringToObject(root, "time_24h", time_str);
    
    time_mgr_get_time_str(time_str, sizeof(time_str), "%I:%M:%S %p");
    cJSON_AddStringToObject(root, "time_12h", time_str);
    
    char date_str[32];
    strftime(date_str, sizeof(date_str), "%Y-%m-%d", &timeinfo);
    cJSON_AddStringToObject(root, "date", date_str);
    
    char iso_str[32];
    strftime(iso_str, sizeof(iso_str), "%Y-%m-%dT%H:%M:%S", &timeinfo);
    cJSON_AddStringToObject(root, "iso", iso_str);
    
    cJSON_AddStringToObject(root, "timezone", time_mgr_get_timezone());
    cJSON_AddNumberToObject(root, "epoch", (double)now);
    cJSON_AddBoolToObject(root, "ntp_synced", time_mgr_is_synced());
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t time_config_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    if (req->method == HTTP_GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "timezone", time_mgr_get_timezone());
        cJSON_AddBoolToObject(root, "format_24h", time_mgr_get_24h_format());
        cJSON_AddBoolToObject(root, "synced", time_mgr_is_synced());
        
        char* json_str = cJSON_PrintUnformatted(root);
        httpd_resp_sendstr(req, json_str);
        free(json_str);
        cJSON_Delete(root);
    } else {
        // POST - update config
        char content[256];
        int ret = httpd_req_recv(req, content, sizeof(content) - 1);
        if (ret <= 0) {
            send_json_error(req, "400 Bad Request", "No body");
            return ESP_OK;
        }
        content[ret] = '\0';
        
        cJSON* root = cJSON_Parse(content);
        if (!root) {
            send_json_error(req, "400 Bad Request", "Invalid JSON");
            return ESP_OK;
        }
        
        cJSON* tz_json = cJSON_GetObjectItem(root, "timezone");
        if (tz_json && cJSON_IsString(tz_json)) {
            time_mgr_set_timezone(tz_json->valuestring);
        }
        
        cJSON* format_json = cJSON_GetObjectItem(root, "format_24h");
        if (format_json && cJSON_IsBool(format_json)) {
            time_mgr_set_24h_format(cJSON_IsTrue(format_json));
        }
        
        cJSON_Delete(root);
        
        cJSON* response = cJSON_CreateObject();
        cJSON_AddBoolToObject(response, "success", true);
        char* json_str = cJSON_PrintUnformatted(response);
        httpd_resp_sendstr(req, json_str);
        free(json_str);
        cJSON_Delete(response);
    }
    
    return ESP_OK;
}

static esp_err_t time_sync_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    time_mgr_force_sync();
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddStringToObject(root, "message", "NTP sync initiated");
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Location + weather
//
// The touchscreen has had a location picker, automatic timezone and a weather
// readout for a while, but none of it was reachable over HTTP, so the web UI
// could not show or change any of it. These endpoints expose the same
// location_manager/geocoding/weather state the Settings > Time screen drives.
// ---------------------------------------------------------------------------

// Serialize the current location and timezone mode into an existing object.
static void location_add_json(cJSON* root)
{
    const location_t* loc = location_mgr_get();
    cJSON_AddBoolToObject(root, "valid", loc && loc->valid);
    cJSON_AddNumberToObject(root, "latitude", loc ? loc->latitude : 0.0);
    cJSON_AddNumberToObject(root, "longitude", loc ? loc->longitude : 0.0);
    cJSON_AddStringToObject(root, "name", loc ? loc->name : "");
    cJSON_AddStringToObject(root, "iana_tz", loc ? loc->iana_tz : "");
    cJSON_AddBoolToObject(root, "tz_auto", location_mgr_get_tz_auto());
    const char* derived = location_mgr_derived_posix();
    cJSON_AddStringToObject(root, "derived_posix", derived ? derived : "");
}

static esp_err_t location_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    if (req->method == HTTP_GET) {
        cJSON* root = cJSON_CreateObject();
        location_add_json(root);
        char* json_str = cJSON_PrintUnformatted(root);
        httpd_resp_sendstr(req, json_str);
        free(json_str);
        cJSON_Delete(root);
        return ESP_OK;
    }

    // POST - set the location, the timezone mode, or both.
    char content[384];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "No body");
        return ESP_OK;
    }
    content[ret] = '\0';

    cJSON* root = cJSON_Parse(content);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* lat_json = cJSON_GetObjectItem(root, "latitude");
    cJSON* lon_json = cJSON_GetObjectItem(root, "longitude");
    cJSON* name_json = cJSON_GetObjectItem(root, "name");
    cJSON* tz_json = cJSON_GetObjectItem(root, "iana_tz");
    cJSON* auto_json = cJSON_GetObjectItem(root, "tz_auto");

    const bool has_coords = cJSON_IsNumber(lat_json) && cJSON_IsNumber(lon_json);
    const bool has_auto = cJSON_IsBool(auto_json);

    if (!has_coords && !has_auto) {
        cJSON_Delete(root);
        send_json_error(
            req, "400 Bad Request",
            "Provide latitude and longitude, tz_auto, or both");
        return ESP_OK;
    }

    if (has_coords) {
        const double lat = lat_json->valuedouble;
        const double lon = lon_json->valuedouble;
        if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
            cJSON_Delete(root);
            send_json_error(
                req, "400 Bad Request",
                "Latitude must be -90..90 and longitude -180..180");
            return ESP_OK;
        }
        const char* name =
            (cJSON_IsString(name_json) && name_json->valuestring)
                ? name_json->valuestring : "";
        const char* iana =
            (cJSON_IsString(tz_json) && tz_json->valuestring)
                ? tz_json->valuestring : "";
        // Set tz_auto first when it was sent alongside coordinates, so the
        // location change is applied under the mode the caller asked for
        // rather than the previous one.
        if (has_auto) {
            location_mgr_set_tz_auto(cJSON_IsTrue(auto_json));
        }
        location_mgr_set(lat, lon, name, iana);
        // A new location makes the cached weather wrong, not just stale.
        weather_service_refresh();
    } else {
        location_mgr_set_tz_auto(cJSON_IsTrue(auto_json));
    }

    cJSON_Delete(root);

    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    location_add_json(response);
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    return ESP_OK;
}

// Number of geocoding candidates offered. Matches the touchscreen picker so
// both surfaces show the same shortlist.
#define LOCATION_SEARCH_MAX_RESULTS 8

static esp_err_t location_search_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    char query[160];
    char raw[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "q", raw, sizeof(raw)) != ESP_OK ||
        raw[0] == '\0') {
        send_json_error(req, "400 Bad Request", "Query parameter 'q' is required");
        return ESP_OK;
    }

    // httpd hands back the percent-encoded form; geocoding_search re-encodes,
    // so decode the one level of escaping here first.
    char decoded[128];
    size_t out = 0;
    for (size_t i = 0; raw[i] != '\0' && out + 1 < sizeof(decoded); i++) {
        if (raw[i] == '+') {
            decoded[out++] = ' ';
        } else if (raw[i] == '%' && isxdigit((unsigned char)raw[i + 1]) &&
                   isxdigit((unsigned char)raw[i + 2])) {
            const char hex[3] = { raw[i + 1], raw[i + 2], '\0' };
            decoded[out++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            decoded[out++] = raw[i];
        }
    }
    decoded[out] = '\0';

    geo_result_t results[LOCATION_SEARCH_MAX_RESULTS];
    const int found =
        geocoding_search(decoded, results, LOCATION_SEARCH_MAX_RESULTS);
    if (found < 0) {
        send_json_error(
            req, "502 Bad Gateway",
            "Could not reach the geocoding service");
        return ESP_OK;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON* array = cJSON_AddArrayToObject(root, "results");
    for (int i = 0; i < found; i++) {
        char label[160];
        geocoding_format_label(&results[i], label, sizeof(label));
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "label", label);
        cJSON_AddStringToObject(item, "name", results[i].name);
        cJSON_AddStringToObject(item, "admin1", results[i].admin1);
        cJSON_AddStringToObject(item, "country", results[i].country);
        cJSON_AddStringToObject(item, "country_code", results[i].country_code);
        cJSON_AddStringToObject(item, "iana_tz", results[i].timezone);
        cJSON_AddNumberToObject(item, "latitude", results[i].latitude);
        cJSON_AddNumberToObject(item, "longitude", results[i].longitude);
        cJSON_AddItemToArray(array, item);
    }

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t weather_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    weather_data_t data = {};
    const bool have = weather_service_get(&data);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "valid", have);
    if (have) {
        cJSON_AddNumberToObject(root, "temp_c", data.temp_c);
        cJSON_AddNumberToObject(root, "weather_code", data.weather_code);
        cJSON_AddBoolToObject(root, "is_day", data.is_day);
        cJSON_AddStringToObject(root, "description",
                                weather_code_desc(data.weather_code));
    }
    // The device renders its icon from a bundled LVGL font that a browser
    // cannot use, so the WMO code is deliberately what goes over the wire and
    // each client picks its own artwork.

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t wifi_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    
    wifi_mgr_state_t state = wifi_mgr_get_state();
    const char* state_str = "unknown";
    switch (state) {
        case WIFI_MGR_STATE_NOT_INITIALIZED: state_str = "not_initialized"; break;
        case WIFI_MGR_STATE_DISCONNECTED: state_str = "disconnected"; break;
        case WIFI_MGR_STATE_CONNECTING: state_str = "connecting"; break;
        case WIFI_MGR_STATE_CONNECTED: state_str = "connected"; break;
        case WIFI_MGR_STATE_ERROR: state_str = "error"; break;
    }
    cJSON_AddStringToObject(root, "state", state_str);
    cJSON_AddBoolToObject(root, "connected", state == WIFI_MGR_STATE_CONNECTED);
    
    if (state == WIFI_MGR_STATE_CONNECTED) {
        cJSON_AddStringToObject(root, "ssid", wifi_mgr_get_connected_ssid());
        char ip[16];
        if (wifi_mgr_get_ip_addr(ip, sizeof(ip))) {
            cJSON_AddStringToObject(root, "ip", ip);
        }
        cJSON_AddNumberToObject(root, "rssi", wifi_mgr_get_rssi());
        add_wifi_bss(root);
        cJSON_AddStringToObject(root, "hostname", hostname);
        cJSON_AddStringToObject(root, "dhcp_hostname", wifi_mgr_get_hostname());
        
        char url[64];
        snprintf(url, sizeof(url), "%s://%s.local",
                 tls_mgr_is_https_active() ? "https" : "http", hostname);
        cJSON_AddStringToObject(root, "local_url", url);
        
        // Get MAC address
        uint8_t mac[6];
        if (wifi_mgr_get_mac_addr(mac)) {
            char mac_str[18];
            snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            cJSON_AddStringToObject(root, "mac", mac_str);
        }
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static volatile bool s_wifi_scan_in_progress = false;

static void wifi_scan_done_callback(const wifi_mgr_ap_info_t* ap_list, uint16_t count)
{
    (void)ap_list;
    ESP_LOGI(TAG, "WiFi API scan completed with %u network(s)", count);
    s_wifi_scan_in_progress = false;
}

static esp_err_t wifi_scan_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (s_wifi_scan_in_progress) {
        send_json_error(req, "409 Conflict", "WiFi scan already in progress");
        return ESP_OK;
    }

    s_wifi_scan_in_progress = true;
    if (!wifi_mgr_start_scan(wifi_scan_done_callback)) {
        s_wifi_scan_in_progress = false;
        send_json_error(req, "503 Service Unavailable", "Unable to start WiFi scan");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"scanning\":true}");
    return ESP_OK;
}

static esp_err_t wifi_networks_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    wifi_mgr_ap_info_t networks[32];
    uint16_t count = wifi_mgr_get_scan_results(networks, 32);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "scanning", s_wifi_scan_in_progress);
    cJSON* arr = cJSON_AddArrayToObject(root, "networks");
    for (uint16_t i = 0; i < count; i++) {
        cJSON* network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "ssid", networks[i].ssid);
        cJSON_AddNumberToObject(network, "rssi", networks[i].rssi);
        cJSON_AddNumberToObject(network, "authmode", networks[i].authmode);
        cJSON_AddItemToArray(arr, network);
    }

    set_json_content_type(req);
    char* json = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
}

typedef struct {
    char ssid[33];
    char password[65];
} wifi_connect_request_t;

static void wifi_connect_task(void* arg)
{
    wifi_connect_request_t* request = (wifi_connect_request_t*)arg;
    vTaskDelay(pdMS_TO_TICKS(250));
    bool saved = wifi_mgr_save_credentials(request->ssid, request->password);
    bool started = saved && wifi_mgr_connect(request->ssid, request->password, NULL);
    if (!started) {
        ESP_LOGE(TAG, "Deferred WiFi connection to '%s' failed to start", request->ssid);
    }
    free(request);
    vTaskDelete(NULL);
}

static esp_err_t wifi_connect_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    char body[256];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';

    cJSON* root = cJSON_Parse(body);
    cJSON* ssid = root ? cJSON_GetObjectItem(root, "ssid") : NULL;
    cJSON* password = root ? cJSON_GetObjectItem(root, "password") : NULL;
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0' ||
        strlen(ssid->valuestring) > 32 ||
        (password && (!cJSON_IsString(password) || strlen(password->valuestring) > 64))) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Invalid SSID or password");
        return ESP_OK;
    }

    wifi_connect_request_t* request =
        (wifi_connect_request_t*)calloc(1, sizeof(wifi_connect_request_t));
    if (!request) {
        cJSON_Delete(root);
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    strncpy(request->ssid, ssid->valuestring, sizeof(request->ssid) - 1);
    if (password) {
        strncpy(request->password, password->valuestring, sizeof(request->password) - 1);
    }
    cJSON_Delete(root);

    if (xTaskCreate(wifi_connect_task, "wifi_api_connect", 4096, request, 5, NULL) != pdPASS) {
        free(request);
        send_json_error(req, "500 Internal Server Error", "Unable to start WiFi connection");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"state\":\"connecting\"}");
    return ESP_OK;
}

static void wifi_disconnect_task(void* arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(250));
    wifi_mgr_disconnect();
    vTaskDelete(NULL);
}

static esp_err_t wifi_disconnect_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (xTaskCreate(wifi_disconnect_task, "wifi_api_disconnect", 3072, NULL, 5, NULL) != pdPASS) {
        send_json_error(req, "500 Internal Server Error", "Unable to start WiFi disconnect");
        return ESP_OK;
    }
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"state\":\"disconnecting\"}");
    return ESP_OK;
}

static esp_err_t send_integration_document(
    httpd_req_t* req, cJSON* document)
{
    if (document == NULL) {
        send_json_error(
            req, "500 Internal Server Error", "State serialization failed");
        return ESP_OK;
    }

    set_json_content_type(req);
    char* json = cJSON_PrintUnformatted(document);
    cJSON_Delete(document);
    if (json == NULL) {
        send_json_error(
            req, "500 Internal Server Error", "State serialization failed");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return ESP_OK;
}

static bool read_integration_body(
        httpd_req_t* req, char* buffer, size_t capacity)
    {
        if (buffer == nullptr || capacity < 2 ||
            req->content_len <= 0 ||
            static_cast<size_t>(req->content_len) >= capacity) {
            return false;
        }

        size_t received = 0;
        while (received < static_cast<size_t>(req->content_len)) {
            const int count = httpd_req_recv(
                req, buffer + received,
                static_cast<size_t>(req->content_len) - received);
            if (count <= 0) {
                return false;
            }
            received += static_cast<size_t>(count);
        }
        buffer[received] = '\0';
        return true;
    }

    static bool integration_object_has_only_keys(
        const cJSON* object, const char* const* keys, size_t key_count)
    {
        if (object == nullptr || !cJSON_IsObject(object)) {
            return false;
        }
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, object) {
            bool known = false;
            for (size_t i = 0; i < key_count; ++i) {
                if (strcmp(item->string, keys[i]) == 0) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                return false;
            }

        }
        return true;
    }

    static bool integration_command_id(
        const cJSON* root, char* command_id)
    {
        cJSON* value = cJSON_GetObjectItemCaseSensitive(root, "command_id");
        if (value == nullptr || !cJSON_IsString(value) ||
            value->valuestring == nullptr) {
            return false;
        }
        const size_t length = strlen(value->valuestring);
        if (length == 0 || length > HA_COMMAND_ID_MAX) {
            return false;
        }
        for (size_t i = 0; i < length; ++i) {
            const unsigned char c =
                static_cast<unsigned char>(value->valuestring[i]);
            if (c < 0x21 || c > 0x7e) {
                return false;
            }
        }
        memcpy(command_id, value->valuestring, length + 1);
        return true;
    }

    enum class HaCommandLookup {
        New,
        Duplicate,
        Conflict,
    };

    static HaCommandLookup ha_command_begin(
        const char* command_id, const char* operation, const char* payload,
        size_t* slot_out)
    {
        if (s_ha_command_mutex == nullptr ||
            xSemaphoreTake(s_ha_command_mutex, portMAX_DELAY) != pdTRUE) {
            return HaCommandLookup::Conflict;
        }

        for (size_t i = 0; i < HA_COMMAND_CACHE_SIZE; ++i) {
            const HaCommandRecord& record = s_ha_command_cache[i];
            if (!record.accepted || strcmp(record.command_id, command_id) != 0) {
                continue;
            }
            if (strcmp(record.operation, operation) == 0 &&
                strcmp(record.payload, payload) == 0) {
                if (slot_out != nullptr) {
                    *slot_out = i;
                }
                return HaCommandLookup::Duplicate;
            }
            xSemaphoreGive(s_ha_command_mutex);
            return HaCommandLookup::Conflict;
        }

        const size_t slot = s_ha_command_next++ % HA_COMMAND_CACHE_SIZE;
        s_ha_command_cache[slot] = {};
        if (slot_out != nullptr) {
            *slot_out = slot;
        }
        return HaCommandLookup::New;
    }

    static void ha_command_finish(
        size_t slot, bool accepted, const char* command_id,
        const char* operation, const char* payload)
    {
        if (s_ha_command_mutex == nullptr) {
            return;
        }
        if (accepted) {
            HaCommandRecord& record = s_ha_command_cache[slot];
            record.accepted = true;
            snprintf(record.command_id, sizeof(record.command_id), "%s", command_id);
            snprintf(record.operation, sizeof(record.operation), "%s", operation);
            snprintf(record.payload, sizeof(record.payload), "%s", payload);
        }
        xSemaphoreGive(s_ha_command_mutex);
    }

    static esp_err_t send_accepted_command(
        httpd_req_t* req, const char* command_id)
    {
        httpd_resp_set_status(req, "202 Accepted");
        set_json_content_type(req);
        cJSON* response = cJSON_CreateObject();
        cJSON_AddBoolToObject(response, "accepted", true);
        cJSON_AddStringToObject(response, "command_id", command_id);
        cJSON_AddStringToObject(
            response, "status", "accepted_waiting_for_reported_state");
        char* json = cJSON_PrintUnformatted(response);
        cJSON_Delete(response);
        if (json == nullptr) {
            send_json_error(
                req, "500 Internal Server Error", "Command response failed");
            return ESP_OK;
        }
        httpd_resp_sendstr(req, json);
        cJSON_free(json);
        return ESP_OK;
    }

    static bool ha_supports_power()
    {
        const arctic::HeatPumpState state = arctic::getState();
        return state.connected && arctic::unitPowerSupported();
    }

    static bool ha_supports_mode()
    {
        const arctic::HeatPumpState state = arctic::getState();
        return state.connected && arctic::controlWritesAvailable();
    }

    static bool ha_supports_setpoint(const char* kind)
    {
        const arctic::HeatPumpState state = arctic::getState();
        if (!state.connected || !arctic::controlWritesAvailable()) {
            return false;
        }
        if (arctic::isDemoMode()) {
            return strcmp(kind, "cooling") == 0 ||
                   strcmp(kind, "heating") == 0 ||
                   strcmp(kind, "hot_water") == 0;
        }
        if (macon_master::is_active()) {
            return strcmp(kind, "cooling") == 0 ||
                   strcmp(kind, "heating") == 0 ||
                   strcmp(kind, "hot_water") == 0;
        }
        return false;
    }

    static const char* ha_control_unavailable_message(
        const char* operation, const char* kind = nullptr)
    {
        (void)kind;
        const arctic::HeatPumpState state = arctic::getState();
        if (!state.connected) {
            return "Heat pump not connected";
        }
        if (strcmp(operation, "power") == 0) {
            return POWER_UNAVAILABLE_MESSAGE;
        }
        if (strcmp(operation, "mode") == 0) {
            return "Selected-mode control is unsupported by the active runtime";
        }
        return "Setpoint control is unsupported by the active runtime";
    }

// Reads the optional (or, for a request, required) "name" and "scope" of a
// pairing body. Returns an error message, or nullptr. name is left empty when
// absent.
static const char* parse_integration_request(
    const cJSON* root,
    bool required,
    char* name,
    size_t name_size,
    auth_integration_scope_t* scope)
{
    name[0] = '\0';
    const cJSON* name_json = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON* scope_json = cJSON_GetObjectItemCaseSensitive(root, "scope");
    const bool name_absent = name_json == nullptr || cJSON_IsNull(name_json);
    const bool scope_absent = scope_json == nullptr || cJSON_IsNull(scope_json);
    if (required && name_absent) {
        return "name is required";
    }
    if (!name_absent) {
        if (!cJSON_IsString(name_json) ||
            !auth_mgr_integration_name_valid(name_json->valuestring)) {
            return "name must be 1-32 bytes without control characters, "
                   "quotes or backslashes";
        }
        snprintf(name, name_size, "%s", name_json->valuestring);
    }
    if (required && scope_absent) {
        name[0] = '\0';
        return "scope is required";
    }
    if (!scope_absent &&
        (!cJSON_IsString(scope_json) ||
         !auth_mgr_parse_integration_scope(scope_json->valuestring, scope))) {
        name[0] = '\0';
        return "scope must be \"read\" or \"control\"";
    }
    return nullptr;
}

// The requesting client's address, shown to the person approving it.
static void request_peer_ip(httpd_req_t* req, char* out, size_t out_len)
{
    out[0] = '\0';
    struct sockaddr_storage addr = {};
    socklen_t addr_len = sizeof(addr);
    const int fd = httpd_req_to_sockfd(req);
    if (fd < 0 ||
        getpeername(fd, (struct sockaddr*)&addr, &addr_len) != 0) {
        return;
    }
    if (addr.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((struct sockaddr_in*)&addr)->sin_addr, out,
                  out_len);
        return;
    }
#ifdef CONFIG_LWIP_IPV6
    if (addr.ss_family == AF_INET6) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)&addr;
        const uint8_t* bytes = (const uint8_t*)&in6->sin6_addr;
        static const uint8_t V4_MAPPED[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                              0xff, 0xff};
        if (memcmp(bytes, V4_MAPPED, sizeof(V4_MAPPED)) == 0) {
            snprintf(out, out_len, "%u.%u.%u.%u", bytes[12], bytes[13],
                     bytes[14], bytes[15]);
        } else {
            inet_ntop(AF_INET6, &in6->sin6_addr, out, out_len);
        }
    }
#endif
}

// POST /api/v1/pair/request {name, scope}: a client asks the open pairing
// window for access. The device screen then shows who is asking, for what,
// and a fresh code; the client never sees the code.
static esp_err_t ha_pair_request_post_handler(httpd_req_t* req)
{
    constexpr int REQUEST_BODY_MAX = 320;
    if (req->content_len <= 0 || req->content_len >= REQUEST_BODY_MAX) {
        send_json_error(req, "400 Bad Request", "name and scope required");
        return ESP_OK;
    }
    char body[REQUEST_BODY_MAX];
    int received = 0;
    while (received < req->content_len) {
        const int result = httpd_req_recv(
            req, body + received, req->content_len - received);
        if (result <= 0) {
            send_json_error(req, "400 Bad Request", "Could not read body");
            return ESP_OK;
        }
        received += result;
    }
    body[received] = '\0';
    cJSON* root = cJSON_Parse(body);
    if (root == NULL) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    char name[AUTH_INTEGRATION_NAME_MAX + 1] = {};
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    const char* error =
        parse_integration_request(root, true, name, sizeof(name), &scope);
    cJSON_Delete(root);
    if (error != nullptr) {
        send_json_error(req, "400 Bad Request", error);
        return ESP_OK;
    }

    char ip[SETUP_PAIRING_IP_MAX + 1];
    request_peer_ip(req, ip, sizeof(ip));
    switch (setup_pairing_request(name, scope, ip)) {
        case SETUP_PAIRING_REQUEST_OK:
            break;
        case SETUP_PAIRING_REQUEST_NOT_OPEN:
            send_json_error(
                req, "403 Forbidden", "Pairing window is not open");
            return ESP_OK;
        case SETUP_PAIRING_REQUEST_ALREADY_REQUESTED:
            send_json_error(
                req, "409 Conflict",
                "This pairing window already has a request");
            return ESP_OK;
        case SETUP_PAIRING_REQUEST_FULL:
            send_json_error(
                req, "409 Conflict",
                "All integration client slots are in use; revoke one first");
            return ESP_OK;
        default:
            send_json_error(req, "400 Bad Request", "Invalid client name");
            return ESP_OK;
    }

    const setup_pairing_status_t pairing = setup_pairing_get_status();
    char response[192];
    snprintf(response, sizeof(response),
             "{\"status\":\"pending\",\"name\":\"%s\",\"scope\":\"%s\","
             "\"expires_in_seconds\":%lu}",
             name, auth_mgr_integration_scope_name(scope),
             (unsigned long)pairing.remaining_seconds);
    set_json_content_type(req);
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, response);
    return ESP_OK;
}

static esp_err_t ha_pair_post_handler(httpd_req_t* req)
{
    // Room for the code, a 32-byte name with every byte \u-escaped and the
    // scope.
    constexpr int PAIR_BODY_MAX = 320;
    if (req->content_len <= 0 || req->content_len >= PAIR_BODY_MAX) {
        send_json_error(req, "400 Bad Request", "Pairing code required");
        return ESP_OK;
    }

    char body[PAIR_BODY_MAX];
    int received = 0;
    while (received < req->content_len) {
        const int result = httpd_req_recv(
            req, body + received, req->content_len - received);
        if (result <= 0) {
            send_json_error(req, "400 Bad Request", "Could not read body");
            return ESP_OK;
        }
        received += result;
    }
    body[received] = '\0';

    cJSON* root = cJSON_Parse(body);
    memset(body, 0, sizeof(body));
    if (root == NULL) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* code_json = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (!cJSON_IsString(code_json) || code_json->valuestring == NULL) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Pairing code required");
        return ESP_OK;
    }

    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    if (strlen(code_json->valuestring) != SETUP_PAIRING_CODE_LEN) {
        cJSON_Delete(root);
        send_json_error(
            req, "400 Bad Request", "Pairing code must be six digits");
        return ESP_OK;
    }
    memcpy(code, code_json->valuestring, SETUP_PAIRING_CODE_LEN);
    memset(
        code_json->valuestring, 0, strlen(code_json->valuestring));

    // The window decides what the code grants: the client's request, or
    // "Home Assistant" with control when there was none (hass-macon's plain
    // {"code"}). A name or scope here only has to match it.
    char name[AUTH_INTEGRATION_NAME_MAX + 1] = {};
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    const char* request_error =
        parse_integration_request(root, false, name, sizeof(name), &scope);
    const bool has_name = name[0] != '\0';
    const bool has_scope = request_error == nullptr &&
        cJSON_GetObjectItemCaseSensitive(root, "scope") != nullptr &&
        !cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(root, "scope"));
    cJSON_Delete(root);
    if (request_error != nullptr) {
        memset(code, 0, sizeof(code));
        send_json_error(req, "400 Bad Request", request_error);
        return ESP_OK;
    }

    char fingerprint[TLS_SHA256_FINGERPRINT_HEX_LEN + 1] = {};
    if (!tls_mgr_get_identity_fingerprint(fingerprint)) {
        memset(code, 0, sizeof(code));
        send_json_error(
            req, "500 Internal Server Error",
            "Integration TLS identity is unavailable");
        return ESP_OK;
    }

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {};
    uint32_t client_id = 0;
    char granted_name[AUTH_INTEGRATION_NAME_MAX + 1] = {};
    auth_integration_scope_t granted_scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    const setup_pairing_claim_result_t result = setup_pairing_claim(
        code, has_name ? name : nullptr, has_scope ? &scope : nullptr, token,
        &client_id, granted_name, &granted_scope);
    memset(code, 0, sizeof(code));

    if (result != SETUP_PAIRING_CLAIM_OK) {
        memset(token, 0, sizeof(token));
        memset(fingerprint, 0, sizeof(fingerprint));
        switch (result) {
            case SETUP_PAIRING_CLAIM_NOT_OPEN:
                send_json_error(
                    req, "403 Forbidden", "Pairing window is not open");
                break;
            case SETUP_PAIRING_CLAIM_INVALID_CODE:
                send_json_error(
                    req, "401 Unauthorized", "Invalid pairing code");
                break;
            case SETUP_PAIRING_CLAIM_LOCKED:
                send_json_error(
                    req, "429 Too Many Requests",
                    "Pairing window closed after too many attempts");
                break;
            case SETUP_PAIRING_CLAIM_FULL:
                send_json_error(
                    req, "409 Conflict",
                    "All integration client slots are in use; revoke one "
                    "first");
                break;
            case SETUP_PAIRING_CLAIM_INVALID_NAME:
                send_json_error(
                    req, "400 Bad Request", "Invalid client name");
                break;
            case SETUP_PAIRING_CLAIM_MISMATCH:
                send_json_error(
                    req, "403 Forbidden",
                    "The pairing code was issued for a different client or "
                    "scope");
                break;
            default:
                send_json_error(
                    req, "500 Internal Server Error",
                    "Could not persist integration token");
                break;
        }
        return ESP_OK;
    }

    // The name was validated to contain nothing JSON would need escaped.
    char response[448];
    const int response_len = snprintf(
        response,
        sizeof(response),
        "{\"protocol_version\":1,\"device_id\":\"%s\","
        "\"sha256_fingerprint\":\"%s\",\"token\":\"%s\","
        "\"client_id\":%lu,\"name\":\"%s\",\"scope\":\"%s\"}",
        arctic::ha::deviceId(),
        fingerprint,
        token,
        (unsigned long)client_id,
        granted_name,
        auth_mgr_integration_scope_name(granted_scope));
    memset(token, 0, sizeof(token));
    memset(fingerprint, 0, sizeof(fingerprint));
    if (response_len <= 0 || response_len >= (int)sizeof(response)) {
        memset(response, 0, sizeof(response));
        send_json_error(
            req, "500 Internal Server Error",
            "Could not serialize pairing response");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t send_result =
        httpd_resp_send(req, response, response_len);
    memset(response, 0, sizeof(response));
    if (send_result != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Pairing token rotated but response delivery failed; "
            "physical re-pairing is required");
    }
    return send_result;
}

static esp_err_t ha_capabilities_get_handler(httpd_req_t* req)
{
    if (!check_integration_auth(req)) {
        send_json_error(
            req, "401 Unauthorized", "Integration token required");
        return ESP_OK;
    }
    return send_integration_document(
        req, arctic::ha::createCapabilities());
}

static esp_err_t ha_state_get_handler(httpd_req_t* req)
{
    if (!check_integration_auth(req)) {
        send_json_error(
            req, "401 Unauthorized", "Integration token required");
        return ESP_OK;
    }
    return send_integration_document(req, arctic::ha::createStateSnapshot());
}

static esp_err_t ha_power_put_handler(httpd_req_t* req)
{
    uint32_t credential_id = 0;
    if (!require_integration_control(req, &credential_id)) {
        return ESP_OK;
    }

    char body[160];
    if (!read_integration_body(req, body, sizeof(body))) {
        send_json_error(req, "422 Unprocessable Entity", "Invalid request body");
        return ESP_OK;
    }
    cJSON* root = cJSON_ParseWithLength(body, strlen(body));
    const char* keys[] = {"command_id", "on"};
    cJSON* on = root == nullptr
        ? nullptr
        : cJSON_GetObjectItemCaseSensitive(root, "on");
    char command_id[HA_COMMAND_ID_MAX + 1] = {};
    if (root == nullptr ||
        !integration_object_has_only_keys(root, keys, 2) ||
        !integration_command_id(root, command_id) ||
        on == nullptr || !cJSON_IsBool(on)) {
        cJSON_Delete(root);
        send_json_error(
            req, "422 Unprocessable Entity",
            "Body must contain only command_id and boolean on");
        return ESP_OK;
    }

    const bool power_on = cJSON_IsTrue(on);
    char payload[HA_COMMAND_PAYLOAD_MAX + 1];
    snprintf(payload, sizeof(payload), "on=%u", power_on ? 1U : 0U);
    size_t slot = 0;
    const HaCommandLookup lookup =
        ha_command_begin(command_id, "power", payload, &slot);
    if (lookup == HaCommandLookup::Duplicate) {
        xSemaphoreGive(s_ha_command_mutex);
        cJSON_Delete(root);
        return send_accepted_command(req, command_id);
    }
    if (lookup == HaCommandLookup::Conflict) {
        cJSON_Delete(root);
        send_json_error(
            req, "409 Conflict",
            "command_id was already used with a different command");
        return ESP_OK;
    }

    if (!ha_supports_power()) {
        ha_command_finish(slot, false, command_id, "power", payload);
        cJSON_Delete(root);
        send_json_error(
            req, "503 Service Unavailable",
            ha_control_unavailable_message("power"));
        return ESP_OK;
    }
    if (!auth_mgr_begin_control_write(credential_id)) {
        ha_command_finish(slot, false, command_id, "power", payload);
        cJSON_Delete(root);
        send_json_error(req, "401 Unauthorized", "Integration token rotated");
        return ESP_OK;
    }
    const bool written = arctic::setUnitPower(power_on);
    auth_mgr_end_control_write();
    cJSON_Delete(root);
    if (!written) {
        ha_command_finish(slot, false, command_id, "power", payload);
        send_json_error(
            req, "503 Service Unavailable", POWER_REJECTED_MESSAGE);
        return ESP_OK;
    }
    ha_command_finish(slot, true, command_id, "power", payload);
    return send_accepted_command(req, command_id);
}

static esp_err_t ha_mode_put_handler(httpd_req_t* req)
{
    uint32_t credential_id = 0;
    if (!require_integration_control(req, &credential_id)) {
        return ESP_OK;
    }

    char body[192];
    if (!read_integration_body(req, body, sizeof(body))) {
        send_json_error(req, "422 Unprocessable Entity", "Invalid request body");
        return ESP_OK;
    }
    cJSON* root = cJSON_ParseWithLength(body, strlen(body));
    const char* keys[] = {"command_id", "mode"};
    cJSON* mode_value = root == nullptr
        ? nullptr
        : cJSON_GetObjectItemCaseSensitive(root, "mode");
    char command_id[HA_COMMAND_ID_MAX + 1] = {};
    const char* mode = mode_value != nullptr && cJSON_IsString(mode_value)
        ? mode_value->valuestring
        : nullptr;
    arctic::WorkingMode working_mode = arctic::WorkingMode::UNKNOWN;
    const bool valid_mode =
        arctic::parseSelectableWorkingMode(mode, &working_mode);
    if (root == nullptr ||
        !integration_object_has_only_keys(root, keys, 2) ||
        !integration_command_id(root, command_id) ||
        !valid_mode) {
        cJSON_Delete(root);
        send_json_error(
            req, "422 Unprocessable Entity",
            "Body must contain command_id and an allowlisted mode");
        return ESP_OK;
    }

    char payload[HA_COMMAND_PAYLOAD_MAX + 1];
    snprintf(payload, sizeof(payload), "mode=%s", mode);
    size_t slot = 0;
    const HaCommandLookup lookup =
        ha_command_begin(command_id, "mode", payload, &slot);
    if (lookup == HaCommandLookup::Duplicate) {
        xSemaphoreGive(s_ha_command_mutex);
        cJSON_Delete(root);
        return send_accepted_command(req, command_id);
    }
    if (lookup == HaCommandLookup::Conflict) {
        cJSON_Delete(root);
        send_json_error(
            req, "409 Conflict",
            "command_id was already used with a different command");
        return ESP_OK;
    }

    if (!ha_supports_mode()) {
        ha_command_finish(slot, false, command_id, "mode", payload);
        cJSON_Delete(root);
        send_json_error(
            req, "503 Service Unavailable",
            ha_control_unavailable_message("mode"));
        return ESP_OK;
    }
    if (!auth_mgr_begin_control_write(credential_id)) {
        ha_command_finish(slot, false, command_id, "mode", payload);
        cJSON_Delete(root);
        send_json_error(req, "401 Unauthorized", "Integration token rotated");
        return ESP_OK;
    }
    const bool written = arctic::setWorkingMode(working_mode);
    auth_mgr_end_control_write();
    cJSON_Delete(root);
    if (!written) {
        ha_command_finish(slot, false, command_id, "mode", payload);
        send_json_error(
            req, "503 Service Unavailable",
            "Selected-mode command was not accepted");
        return ESP_OK;
    }
    ha_command_finish(slot, true, command_id, "mode", payload);
    return send_accepted_command(req, command_id);
}

static esp_err_t ha_setpoint_put_handler(httpd_req_t* req)
{
    uint32_t credential_id = 0;
    if (!require_integration_control(req, &credential_id)) {
        return ESP_OK;
    }

    char body[192];
    if (!read_integration_body(req, body, sizeof(body))) {
        send_json_error(req, "422 Unprocessable Entity", "Invalid request body");
        return ESP_OK;
    }
    cJSON* root = cJSON_ParseWithLength(body, strlen(body));
    const char* keys[] = {"command_id", "kind", "value"};
    cJSON* kind_value = root == nullptr
        ? nullptr
        : cJSON_GetObjectItemCaseSensitive(root, "kind");
    cJSON* setpoint_value = root == nullptr
        ? nullptr
        : cJSON_GetObjectItemCaseSensitive(root, "value");
    char command_id[HA_COMMAND_ID_MAX + 1] = {};
    const char* kind = kind_value != nullptr && cJSON_IsString(kind_value)
        ? kind_value->valuestring
        : nullptr;
    const bool valid_kind =
        kind != nullptr &&
        (strcmp(kind, "cooling") == 0 ||
         strcmp(kind, "heating") == 0 ||
         strcmp(kind, "hot_water") == 0);
    const bool valid_number =
        setpoint_value != nullptr && cJSON_IsNumber(setpoint_value) &&
        setpoint_value->valuedouble ==
            static_cast<double>(setpoint_value->valueint);
    const int value = valid_number ? setpoint_value->valueint : 0;
    if (root == nullptr ||
        !integration_object_has_only_keys(root, keys, 3) ||
        !integration_command_id(root, command_id) ||
        !valid_kind || !valid_number) {
        cJSON_Delete(root);
        send_json_error(
            req, "422 Unprocessable Entity",
            "Body must contain command_id, kind, and integer value");
        return ESP_OK;
    }

    const arctic::SetpointKind setpoint_kind =
        strcmp(kind, "cooling") == 0
            ? arctic::SetpointKind::Cooling
            : (strcmp(kind, "heating") == 0
                   ? arctic::SetpointKind::Heating
                   : arctic::SetpointKind::HotWater);
    const arctic::SetpointLimits limits =
        arctic::setpoint_limits(setpoint_kind);
    if (value < limits.min_c || value > limits.max_c) {
        cJSON_Delete(root);
        send_json_error(
            req, "422 Unprocessable Entity",
            "Setpoint is outside the advertised inclusive range");
        return ESP_OK;
    }

    char payload[HA_COMMAND_PAYLOAD_MAX + 1];
    snprintf(payload, sizeof(payload), "kind=%s;value=%d", kind, value);
    size_t slot = 0;
    const HaCommandLookup lookup =
        ha_command_begin(command_id, "setpoint", payload, &slot);
    if (lookup == HaCommandLookup::Duplicate) {
        xSemaphoreGive(s_ha_command_mutex);
        cJSON_Delete(root);
        return send_accepted_command(req, command_id);
    }
    if (lookup == HaCommandLookup::Conflict) {
        cJSON_Delete(root);
        send_json_error(
            req, "409 Conflict",
            "command_id was already used with a different command");
        return ESP_OK;
    }

    if (!ha_supports_setpoint(kind)) {
        ha_command_finish(slot, false, command_id, "setpoint", payload);
        cJSON_Delete(root);
        send_json_error(
            req, "503 Service Unavailable",
            ha_control_unavailable_message("setpoint", kind));
        return ESP_OK;
    }
    if (!auth_mgr_begin_control_write(credential_id)) {
        ha_command_finish(slot, false, command_id, "setpoint", payload);
        cJSON_Delete(root);
        send_json_error(req, "401 Unauthorized", "Integration token rotated");
        return ESP_OK;
    }
    bool written = false;
    if (setpoint_kind == arctic::SetpointKind::Cooling) {
        written = arctic::setCoolingSetpoint(static_cast<int16_t>(value));
    } else if (setpoint_kind == arctic::SetpointKind::HotWater) {
        written = arctic::setHotWaterSetpoint(static_cast<int16_t>(value));
    }
    auth_mgr_end_control_write();
    cJSON_Delete(root);
    if (!written) {
        ha_command_finish(slot, false, command_id, "setpoint", payload);
        send_json_error(
            req, "503 Service Unavailable",
            "Setpoint command was not accepted");
        return ESP_OK;
    }
    ha_command_finish(slot, true, command_id, "setpoint", payload);
    return send_accepted_command(req, command_id);
}

static esp_err_t ha_diagnostics_get_handler(httpd_req_t* req)
{
    if (!check_integration_auth(req)) {
        send_json_error(
            req, "401 Unauthorized", "Integration token required");
        return ESP_OK;
    }
    return send_integration_document(req, arctic::ha::createDiagnostics());
}

// Restart the controller. The body must name the boot being restarted, so a
// request retried after the reboot already happened is rejected (409) instead
// of restarting the device a second time.
static esp_err_t ha_restart_post_handler(httpd_req_t* req)
{
    uint32_t credential_id = 0;
    if (!require_integration_control(req, &credential_id)) {
        return ESP_OK;
    }

    char body[160];
    if (!read_integration_body(req, body, sizeof(body))) {
        send_json_error(req, "422 Unprocessable Entity", "Invalid request body");
        return ESP_OK;
    }
    cJSON* root = cJSON_ParseWithLength(body, strlen(body));
    const char* keys[] = {"command_id", "boot_id"};
    cJSON* boot_id = root == nullptr
        ? nullptr
        : cJSON_GetObjectItemCaseSensitive(root, "boot_id");
    char command_id[HA_COMMAND_ID_MAX + 1] = {};
    if (root == nullptr ||
        !integration_object_has_only_keys(root, keys, 2) ||
        !integration_command_id(root, command_id) ||
        !cJSON_IsString(boot_id) || boot_id->valuestring == nullptr) {
        cJSON_Delete(root);
        send_json_error(
            req, "422 Unprocessable Entity",
            "Body must contain only command_id and string boot_id");
        return ESP_OK;
    }
    const bool same_boot =
        strcmp(boot_id->valuestring, arctic::ha::bootId()) == 0;
    cJSON_Delete(root);
    if (!same_boot) {
        send_json_error(
            req, "409 Conflict", "boot_id does not match the current boot");
        return ESP_OK;
    }
    // Rebooting mid-download, or before a freshly flashed image has been
    // marked valid, could interrupt the update or trigger a rollback.
    if (ota_mgr_is_busy() || ota_mgr_is_pending_verify()) {
        send_json_error(
            req, "503 Service Unavailable",
            "Restart unavailable while a firmware update is in progress");
        return ESP_OK;
    }

    if (!auth_mgr_begin_control_write(credential_id)) {
        send_json_error(req, "401 Unauthorized", "Integration token rotated");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Restart requested by Home Assistant (command %s)", command_id);
    macon_master::begin_shutdown();
    auth_mgr_end_control_write();

    httpd_resp_set_status(req, "202 Accepted");
    set_json_content_type(req);
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "accepted", true);
    cJSON_AddStringToObject(response, "command_id", command_id);
    cJSON_AddStringToObject(response, "status", "restarting");
    char* json = cJSON_PrintUnformatted(response);
    cJSON_Delete(response);
    httpd_resp_sendstr(req, json != nullptr ? json : "{\"accepted\":true}");
    cJSON_free(json);

    vTaskDelay(pdMS_TO_TICKS(500));
    system_safe_restart();
    return ESP_OK;
}

static esp_err_t info_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    
    cJSON_AddStringToObject(root, "name", "Arctic Heat Pump Controller");
    cJSON_AddStringToObject(root, "hostname", hostname);
    cJSON_AddStringToObject(root, "platform", "ESP32-P4");
    cJSON_AddStringToObject(root, "wifi_module", "ESP32-C6");

    // ESP32-C6 co-processor ESP-Hosted firmware version (read at init over RPC).
    uint32_t c6_maj = 0, c6_min = 0, c6_pat = 0;
    if (wifi_mgr_get_coprocessor_version(&c6_maj, &c6_min, &c6_pat)) {
        char c6_ver_str[24];
        snprintf(c6_ver_str, sizeof(c6_ver_str), "%u.%u.%u",
                 (unsigned)c6_maj, (unsigned)c6_min, (unsigned)c6_pat);
        cJSON_AddStringToObject(root, "wifi_module_fw_version", c6_ver_str);
    }
    
    // Get version from app description
    const esp_app_desc_t* app_desc = esp_app_get_description();
    cJSON_AddStringToObject(root, "version", app_desc->version);
    
    // Free heap memory
    cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "min_free_heap", (double)esp_get_minimum_free_heap_size());
    
    // Uptime
    cJSON_AddNumberToObject(root, "uptime_ms", (double)xTaskGetTickCount() * portTICK_PERIOD_MS);
    
    // API version
    cJSON_AddStringToObject(root, "api_version", "2.0");

    // Partition table as flashed (#429): labels let CI and support tell the
    // 3.17 layout (history 0x6F0000) from the legacy one.
    cJSON* parts = cJSON_AddArrayToObject(root, "partitions");
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it != NULL; it = esp_partition_next(it)) {
        const esp_partition_t* p = esp_partition_get(it);
        cJSON* po = cJSON_CreateObject();
        cJSON_AddStringToObject(po, "label", p->label);
        cJSON_AddNumberToObject(po, "type", (double)p->type);
        cJSON_AddNumberToObject(po, "subtype", (double)p->subtype);
        cJSON_AddNumberToObject(po, "offset", (double)p->address);
        cJSON_AddNumberToObject(po, "size", (double)p->size);
        cJSON_AddItemToArray(parts, po);
    }
    esp_partition_iterator_release(it);

    cJSON* hist = cJSON_AddObjectToObject(root, "history");
    cJSON_AddStringToObject(hist, "geometry", history_storage_geometry_name(history_storage_geometry()));
    cJSON_AddNumberToObject(hist, "partition_size", (double)history_storage_partition_size());
    cJSON_AddNumberToObject(hist, "telemetry_sectors", (double)history_storage_telemetry_sectors());
    // One decimal (the journal's span is not a whole number of days).
    cJSON_AddNumberToObject(hist, "telemetry_retention_days",
                            (double)((history_storage_telemetry_retention_s() + 4320) / 8640) / 10.0);

    const fault_capture::Status fcs = fault_capture::status();
    cJSON* fco = cJSON_AddObjectToObject(root, "fault_capture");
    cJSON_AddBoolToObject(fco, "available", fcs.available);
    cJSON_AddBoolToObject(fco, "ready", fcs.ready);
    cJSON_AddBoolToObject(fco, "recording", fcs.recording);
    if (fcs.reason) cJSON_AddStringToObject(fco, "reason", fcs.reason);
    else cJSON_AddNullToObject(fco, "reason");
    cJSON_AddStringToObject(fco, "gate", fcs.gate);
    cJSON_AddNumberToObject(fco, "region_size", (double)fcs.usage.region_bytes);

    cJSON* ota = cJSON_AddObjectToObject(root, "ota");
    {
        const esp_partition_t* run = esp_ota_get_running_partition();
        esp_ota_img_states_t st;
        const char* state = "unknown";
        if (run && esp_ota_get_state_partition(run, &st) == ESP_OK) {
            switch (st) {
                case ESP_OTA_IMG_NEW: state = "new"; break;
                case ESP_OTA_IMG_PENDING_VERIFY: state = "pending_verify"; break;
                case ESP_OTA_IMG_VALID: state = "valid"; break;
                case ESP_OTA_IMG_INVALID: state = "invalid"; break;
                case ESP_OTA_IMG_ABORTED: state = "aborted"; break;
                case ESP_OTA_IMG_UNDEFINED: state = "undefined"; break;
                default: break;
            }
        }
        cJSON_AddStringToObject(ota, "running_partition", run ? run->label : "");
        cJSON_AddStringToObject(ota, "image_state", state);
        cJSON_AddBoolToObject(ota, "hold", ota_commit_hold_active());
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// ============================================================================
// OTA Handlers
// ============================================================================

static const char* ota_state_to_string(ota_state_t state)
{
    switch (state) {
        case OTA_STATE_IDLE: return "idle";
        case OTA_STATE_UPLOADING: return "uploading";
        case OTA_STATE_DOWNLOADING: return "downloading";
        case OTA_STATE_VERIFYING: return "verifying";
        case OTA_STATE_READY_TO_REBOOT: return "ready_to_reboot";
        case OTA_STATE_FAILED: return "failed";
        default: return "unknown";
    }
}

static esp_err_t ota_status_get_handler(httpd_req_t* req)
{
    if (!check_api_or_integration_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    ota_status_t status = ota_mgr_get_status();
    
    cJSON* root = cJSON_CreateObject();
    
    cJSON_AddStringToObject(root, "state", ota_state_to_string(status.state));
    cJSON_AddNumberToObject(root, "progress", status.progress_percent);
    cJSON_AddNumberToObject(root, "bytes_downloaded", (double)status.bytes_downloaded);
    cJSON_AddNumberToObject(root, "total_bytes", (double)status.total_bytes);
    cJSON_AddStringToObject(root, "current_version", status.current_version);
    cJSON_AddBoolToObject(root, "pending_verify", ota_mgr_is_pending_verify());
#ifndef ARCTIC_BUILD_SHA
#define ARCTIC_BUILD_SHA "dev"
#endif
    // Per-build fingerprint (baked at compile time). CI asserts this equals the
    // build it just OTA'd, so a silent rollback to the previous image is caught
    // instead of being masked by tests passing against the rolled-back firmware.
    cJSON_AddStringToObject(root, "build_sha", ARCTIC_BUILD_SHA);

    // Which app slot is executing. `build_sha` proves *which build* is running;
    // this proves *how it got there*. A device that booted from `factory` was
    // flashed over USB, so an OTA either never ran or was rolled back — a
    // distinction the OTA tests need and could not previously make, because a
    // USB-recovered device presents exactly the same build_sha as a
    // successfully OTA'd one (see the OTA strictness gate in device-tests.yml).
    {
        char part_label[17] = {0};
        ota_mgr_get_partition_info(part_label, NULL, NULL);
        part_label[16] = '\0';
        cJSON_AddStringToObject(root, "running_partition", part_label);
    }

    // Why an unverified image has not committed itself yet. Lets the CMS (and
    // the rollback-validation job) distinguish "healthy and committed" from
    // "up, but refusing to commit because it cannot reach the network" — the
    // latter will roll back on the next reboot.
    cJSON_AddStringToObject(root, "commit_status", ota_commit_status());
    cJSON_AddBoolToObject(root, "commissioned", ota_commit_is_commissioned());
    
    if (status.new_version[0] != '\0') {
        cJSON_AddStringToObject(root, "new_version", status.new_version);
    }
    
    if (status.error_msg[0] != '\0') {
        cJSON_AddStringToObject(root, "error", status.error_msg);
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t ota_update_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    char content[512];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "No body provided");
        return ESP_OK;
    }
    content[ret] = '\0';
    
    cJSON* root = cJSON_Parse(content);
    if (root == NULL) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* url_json = cJSON_GetObjectItem(root, "url");
    if (url_json == NULL || !cJSON_IsString(url_json)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Missing 'url' field");
        return ESP_OK;
    }
    
    // Check URL is from allowed source
    if (!ota_mgr_is_url_allowed(url_json->valuestring)) {
        cJSON_Delete(root);
        send_json_error(req, "403 Forbidden", "URL not allowed - must be from official GitHub repository");
        return ESP_OK;
    }
    
    ota_start_result_t start = ota_mgr_start_update_ex(url_json->valuestring);
    if (start != OTA_START_OK) {
        cJSON_Delete(root);
        if (start == OTA_START_NO_RESOURCES) {
            // Not a conflict: nothing is running. The device could not allocate
            // the OTA task's stack. Reporting this as 409 told operators to wait
            // for an update that did not exist (#256).
            send_json_error(req, "503 Service Unavailable",
                            "insufficient memory to start OTA - retry shortly");
        } else if (start == OTA_START_INVALID_URL) {
            send_json_error(req, "403 Forbidden",
                            "URL not allowed - must be from official GitHub repository");
        } else {
            send_json_error(req, "409 Conflict", "OTA update already in progress");
        }
        return ESP_OK;
    }
    
    cJSON_Delete(root);
    
    cJSON* response = cJSON_CreateObject();
    cJSON_AddStringToObject(response, "status", "started");
    cJSON_AddStringToObject(response, "message", "OTA update started");
    
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    
    free(json_str);
    cJSON_Delete(response);
    
    return ESP_OK;
}

static esp_err_t ota_upload_receive(httpd_req_t* req);

static esp_err_t ota_upload_post_handler(httpd_req_t* req)
{
    // Receiving and flashing an image holds the server thread on purpose.
    httpd_watch_busy_begin();
    const esp_err_t ret = ota_upload_receive(req);
    httpd_watch_busy_end();
    return ret;
}

static esp_err_t ota_upload_receive(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Try to acquire OTA lock - prevents concurrent updates
    if (!ota_mgr_try_lock_upload()) {
        send_json_error(req, "409 Conflict", "Another OTA update is already in progress");
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "Receiving firmware upload, content length: %d", req->content_len);
    
    // Get the next OTA partition
    const esp_partition_t* update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "No OTA partition available");
        return ESP_OK;
    }
    
    esp_ota_handle_t ota_handle;
    // OTA_WITH_SEQUENTIAL_WRITES: do NOT erase the whole partition up front.
    // esp_ota_begin() returns immediately and each esp_ota_write() erases only the
    // sector(s) it is about to write. This bounds the longest CPU/cache-disabled,
    // interrupts-masked window to a single ~4KB sector erase (~50ms) instead of a
    // multi-second whole-partition erase. On the ESP32-P4 (RISC-V) a flash op masks
    // ALL interrupts (MIE cleared) for its whole duration, so a long monolithic erase
    // starves both the USB-CDC console AND the esp_hosted SDIO-RX servicing -> the C6
    // link wedges and the network dies with no reboot. Writes below are <=4KB, so
    // exactly one sector is erased per write. See ota_manager.cpp for the full story.
    esp_err_t err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "Failed to begin OTA");
        return ESP_OK;
    }
    
    // Receive and write firmware in chunks
    char* buf = (char*)malloc(4096);
    if (buf == NULL) {
        esp_ota_abort(ota_handle);
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "Memory allocation failed");
        return ESP_OK;
    }
    
    size_t total_received = 0;
    int received;
    bool success = true;
    bool header_validated = false;
    
    while ((received = httpd_req_recv(req, buf, 4096)) > 0) {
        // Validate ESP32 firmware magic byte in first chunk
        if (!header_validated && received > 0) {
            if ((uint8_t)buf[0] != 0xE9) {
                ESP_LOGE(TAG, "Invalid firmware header: expected 0xE9, got 0x%02X", (uint8_t)buf[0]);
                esp_ota_abort(ota_handle);
                free(buf);
                ota_mgr_unlock_upload();
                send_json_error(req, "400 Bad Request", "Invalid firmware file (not an ESP32 binary)");
                return ESP_OK;
            }
            header_validated = true;
            ESP_LOGI(TAG, "Firmware header validated");
        }
        
        err = esp_ota_write(ota_handle, buf, received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            success = false;
            break;
        }
        total_received += received;
        
        // Log progress every 100KB
        if (total_received % 102400 == 0) {
            ESP_LOGI(TAG, "Received %lu bytes", (unsigned long)total_received);
        }
    }
    
    free(buf);
    
    if (!success || received < 0) {
        esp_ota_abort(ota_handle);
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "Upload failed");
        return ESP_OK;
    }
    
    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "OTA validation failed");
        return ESP_OK;
    }
    
    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        ota_mgr_unlock_upload();
        send_json_error(req, "500 Internal Server Error", "Failed to set boot partition");
        return ESP_OK;
    }
    
    ESP_LOGI(TAG, "Firmware upload complete: %lu bytes", (unsigned long)total_received);
    // The reboot is now committed; refuse heat-pump writes during the grace
    // period so a last-second command cannot race the reset.
    macon_master::begin_shutdown();
    
    set_json_content_type(req);
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    cJSON_AddNumberToObject(response, "bytes_received", (double)total_received);
    cJSON_AddStringToObject(response, "message", "Firmware uploaded. Rebooting...");
    
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    
    // Schedule reboot after response is sent
    ESP_LOGI(TAG, "Scheduling reboot...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    system_safe_restart();
    
    return ESP_OK;
}

static esp_err_t ota_reboot_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"status\":\"rebooting\",\"message\":\"Device will reboot now\"}");
    
    vTaskDelay(pdMS_TO_TICKS(500));
    system_safe_restart();
    
    return ESP_OK;
}

static esp_err_t ota_releases_get_handler(httpd_req_t* req)
{
    if (!check_api_or_integration_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    
    ota_release_info_t info;
    if (!ota_mgr_check_github_releases(&info)) {
        send_json_error(req, "502 Bad Gateway", "Failed to check GitHub for updates");
        return ESP_OK;
    }
    
    ota_status_t status = ota_mgr_get_status();
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "update_available", info.update_available);
    cJSON_AddStringToObject(root, "current_version", status.current_version);
    cJSON_AddStringToObject(root, "latest_version", info.latest_version);
    cJSON_AddStringToObject(root, "published_at", info.published_at);
    
    if (info.download_url[0] != '\0') {
        cJSON_AddBoolToObject(root, "download_ready", true);
    } else {
        cJSON_AddBoolToObject(root, "download_ready", false);
    }
    
    // Truncate release notes for JSON response
    if (info.release_notes[0] != '\0') {
        cJSON_AddStringToObject(root, "release_notes", info.release_notes);
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t ota_github_update_post_handler(httpd_req_t* req)
{
    if (!require_api_or_integration_control(req)) {
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    const ota_release_info_t* info = ota_mgr_get_release_info();
    if (!info->update_available) {
        send_json_error(req, "400 Bad Request", "No update available - check for updates first");
        return ESP_OK;
    }
    
    if (!ota_mgr_start_github_update()) {
        send_json_error(req, "409 Conflict", "OTA update already in progress or no download URL");
        return ESP_OK;
    }
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "started");
    cJSON_AddStringToObject(root, "message", "GitHub update started");
    cJSON_AddStringToObject(root, "version", info->latest_version);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// ============================================================================
// Auth Handlers
// ============================================================================

static esp_err_t auth_config_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "web_auth_enabled", auth_mgr_web_auth_enabled());
    cJSON_AddBoolToObject(root, "api_auth_enabled", auth_mgr_api_auth_enabled());
    cJSON_AddStringToObject(root, "username", auth_mgr_get_username());
    cJSON_AddBoolToObject(
        root, "credentials_change_required",
        auth_mgr_credentials_change_required());
    
    // Check if current request is authenticated
    cJSON_AddBoolToObject(root, "authenticated", check_web_auth(req));
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t auth_status_get_handler(httpd_req_t* req)
{
    // Quick auth status check for web UI - no authentication required
    set_json_content_type(req);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "web_auth_enabled", auth_mgr_web_auth_enabled());
    cJSON_AddBoolToObject(root, "session_valid", check_web_auth(req));
    cJSON_AddBoolToObject(
        root, "credentials_change_required",
        auth_mgr_credentials_change_required());
    // Settings memory mode only (#461): the sign-in and secure pages show the
    // banner before anyone has signed in. Details are in /api/status.
    add_nvs_recovery(root, false);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t auth_config_post_handler(httpd_req_t* req)
{
    if (!check_web_auth(req)) {
        send_json_error(req, "401 Unauthorized", "Login required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    char content[256];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "No body");
        return ESP_OK;
    }
    content[ret] = '\0';
    
    cJSON* root = cJSON_Parse(content);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* web_auth = cJSON_GetObjectItem(root, "web_auth_enabled");
    if (web_auth && cJSON_IsBool(web_auth)) {
        if (!cJSON_IsTrue(web_auth)) {
            cJSON_Delete(root);
            send_json_error(
                req, "403 Forbidden",
                "Web authentication cannot be disabled");
            return ESP_OK;
        }
        auth_mgr_set_web_auth_enabled(true);
    }
    
    cJSON* api_auth = cJSON_GetObjectItem(root, "api_auth_enabled");
    bool api_key_generated = false;
    char new_api_key[AUTH_API_KEY_LEN + 1] = {0};
    
    if (api_auth && cJSON_IsBool(api_auth)) {
        if (!cJSON_IsTrue(api_auth)) {
            cJSON_Delete(root);
            send_json_error(
                req, "403 Forbidden",
                "API authentication cannot be disabled");
            return ESP_OK;
        }
        char existing_key[AUTH_API_KEY_LEN + 1];
        if (!auth_mgr_get_api_key(existing_key)) {
            auth_mgr_regenerate_api_key(new_api_key);
            api_key_generated = true;
        }
        auth_mgr_set_api_auth_enabled(true);
    }
    
    cJSON_Delete(root);
    
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    
    // If we generated a new key, include it in the response
    if (api_key_generated) {
        cJSON_AddStringToObject(response, "api_key", new_api_key);
        cJSON_AddBoolToObject(response, "api_key_generated", true);
    }
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    
    return ESP_OK;
}

static esp_err_t auth_credentials_post_handler(httpd_req_t* req)
{
    // Authorization here is "a valid session OR proof of physical presence",
    // not both. A locked-out owner has no session by definition, so demanding
    // one would make the controller unrecoverable without a factory reset --
    // the setup code shown on the controller's own screen is what authorises
    // the change for them. The session check is deferred until the body has
    // been parsed so that a malformed request cannot burn a code attempt.
    const bool has_session = check_web_auth(req);

    set_json_content_type(req);
    
    char content[256];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "No body");
        return ESP_OK;
    }
    content[ret] = '\0';
    
    cJSON* root = cJSON_Parse(content);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* username = cJSON_GetObjectItem(root, "username");
    cJSON* password = cJSON_GetObjectItem(root, "password");
    cJSON* pairing_code = cJSON_GetObjectItem(root, "pairing_code");
    
    const char* u = (username && cJSON_IsString(username)) ? username->valuestring : NULL;
    const char* p = (password && cJSON_IsString(password)) ? password->valuestring : NULL;

    if (u == NULL || u[0] == '\0' ||
        strlen(u) > AUTH_MAX_USERNAME_LEN ||
        p == NULL || strlen(p) < AUTH_MIN_PASSWORD_LEN ||
        strlen(p) > AUTH_MAX_PASSWORD_LEN ||
        (strcmp(u, AUTH_FACTORY_USERNAME) == 0 &&
         strcmp(p, AUTH_FACTORY_PASSWORD) == 0)) {
        cJSON_Delete(root);
        send_json_error(
            req, "400 Bad Request",
            "A username and a non-default password of at least "
            AUTH_STRINGIFY(AUTH_MIN_PASSWORD_LEN) " characters are required");
        return ESP_OK;
    }

    if (auth_mgr_credentials_change_required() || !has_session ||
        nvs_guard_mode() == NVS_STORE_DEGRADED) {
        // A code is required when the controller still holds the factory
        // sign-in (first-time setup) and when the caller has no session at
        // all (password recovery). Both are cases where presence at the
        // controller is the only thing that can authorise the change.
        // With the saved settings not loaded (#461) the sign-in was set up
        // this boot from the controller's screen, so every later change
        // needs the code too.
        if (!cJSON_IsString(pairing_code) ||
            pairing_code->valuestring == NULL) {
            cJSON_Delete(root);
            send_json_error(
                req, "403 Forbidden",
                "One-time code required");
            return ESP_OK;
        }
        char code[SETUP_PAIRING_CODE_LEN + 1] = {};
        if (strlen(pairing_code->valuestring) == SETUP_PAIRING_CODE_LEN) {
            memcpy(code, pairing_code->valuestring, SETUP_PAIRING_CODE_LEN);
        }
        const setup_pairing_claim_result_t authorization =
            setup_pairing_authorize(code);
        memset(code, 0, sizeof(code));
        if (authorization != SETUP_PAIRING_CLAIM_OK) {
            cJSON_Delete(root);
            send_json_error(
                req, "403 Forbidden",
                "One-time code was rejected");
            return ESP_OK;
        }
    }
    
    ESP_LOGI(TAG, "Credential update request: username='%s', password=%s", 
             u ? u : "(null)", p ? (p[0] ? "(provided)" : "(empty)") : "(null)");
    
    if (!auth_mgr_set_credentials(u, p)) {
        cJSON_Delete(root);
        send_json_error(
            req, "500 Internal Server Error",
            "The new credentials could not be saved");
        return ESP_OK;
    }

    // Recovering the password clears any throttle an attacker built up, so
    // guessing at /login can never keep the rightful owner out once they have
    // proven presence at the controller.
    login_note_success();
    
    cJSON_Delete(root);
    
    cJSON* response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "success", true);
    char* json_str = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(response);
    
    return ESP_OK;
}

static esp_err_t auth_apikey_get_handler(httpd_req_t* req)
{
    if (auth_mgr_credentials_change_required() || !check_web_auth(req)) {
        send_json_error(req, "401 Unauthorized", "Login required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    char api_key[AUTH_API_KEY_LEN + 1];
    auth_mgr_get_api_key(api_key);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "api_key", api_key);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t auth_apikey_regenerate_handler(httpd_req_t* req)
{
    if (auth_mgr_credentials_change_required() || !check_web_auth(req)) {
        send_json_error(req, "401 Unauthorized", "Login required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    char api_key[AUTH_API_KEY_LEN + 1];
    auth_mgr_regenerate_api_key(api_key);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "api_key", api_key);
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// ============================================================================
// Heat Pump Status
// ============================================================================

static esp_err_t heatpump_status_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    arctic::HeatPumpState hp = arctic::getState();
    bool demo_mode = arctic::isDemoMode();
    
    cJSON* root = cJSON_CreateObject();
    
    // Connection status
    cJSON_AddBoolToObject(root, "connected", hp.connected);
    cJSON_AddBoolToObject(root, "demo_mode", demo_mode);
    cJSON_AddNumberToObject(root, "param_changes", advanced_param_change_count());
    
    // Unified path — demo mode populates hp state at the arctic:: level
    cJSON_AddBoolToObject(root, "unit_on", hp.unit_on);
    // Whether PUT /api/heatpump/power can work right now (same check as HA).
    cJSON_AddBoolToObject(root, "power_control", hp.connected && arctic::unitPowerSupported());
    cJSON_AddStringToObject(root, "mode", arctic::workingModeToString(hp.working_mode));
    cJSON_AddStringToObject(root, "operation", arctic::heatPumpOperationToString(hp.operation));
    cJSON_AddBoolToObject(root, "defrosting", hp.isDefrosting());

    // Freshness and controller-tracked timers for the Status page. All are
    // seconds measured on the controller's monotonic clock.
    {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (hp.connected && hp.last_successful_read_ms != 0) {
            cJSON_AddNumberToObject(root, "data_age_s", (uint32_t)(now_ms - hp.last_successful_read_ms) / 1000);
        } else {
            cJSON_AddNullToObject(root, "data_age_s");
        }
        if (hp.isDefrosting() && hp.defrost_start_ms != 0) {
            cJSON* df = cJSON_AddObjectToObject(root, "defrost");
            cJSON_AddNumberToObject(df, "elapsed_s", (uint32_t)(now_ms - hp.defrost_start_ms) / 1000);
            if (hp.defrost_start_coil_valid) {
                cJSON_AddNumberToObject(df, "start_coil", hp.defrost_start_coil_c);
            } else {
                cJSON_AddNullToObject(df, "start_coil");
            }
        } else {
            cJSON_AddNullToObject(root, "defrost");
        }
        if (hp.isWaterPumpRunning() && hp.pump_on_since_ms != 0) {
            cJSON_AddNumberToObject(root, "pump_on_s", (uint32_t)(now_ms - hp.pump_on_since_ms) / 1000);
        } else {
            cJSON_AddNullToObject(root, "pump_on_s");
        }
    }
    // Components
    cJSON_AddBoolToObject(root, "compressor", hp.isCompressorRunning());
    cJSON_AddBoolToObject(root, "fans", hp.isFanRunning());
    cJSON_AddNumberToObject(root, "fan_speed", hp.getFanSpeedLevel());
    cJSON_AddBoolToObject(root, "pump", hp.isWaterPumpRunning());
    cJSON_AddBoolToObject(root, "aux_heater", hp.isBackupHeaterOn());
    
    // All temperatures
    cJSON* temps = cJSON_AddObjectToObject(root, "temperatures");
    cJSON_AddNumberToObject(temps, "tank", hp.water_tank_temp);
    cJSON_AddNumberToObject(temps, "outlet", hp.outlet_water_temp);
    cJSON_AddNumberToObject(temps, "inlet", hp.inlet_water_temp);
    cJSON_AddNumberToObject(temps, "outdoor", hp.outdoor_ambient_temp);
    cJSON_AddNumberToObject(temps, "discharge", hp.discharge_temp);
    cJSON_AddNumberToObject(temps, "suction", hp.suction_temp);
    cJSON_AddNumberToObject(temps, "outdoor_coil", hp.outdoor_coil_temp);
    cJSON_AddNumberToObject(temps, "indoor_coil", hp.indoor_coil_temp);
    cJSON_AddNumberToObject(temps, "ipm", hp.ipm_temp);

    // Direction of the tank/supply/return readings for the home arrows:
    // "rising" | "falling" | "steady" | "unknown" (warming up or stale).
    {
        const arctic::TelemetrySnapshot snap = arctic::getTelemetrySnapshot();
        cJSON* trends = cJSON_AddObjectToObject(root, "trends");
        cJSON_AddStringToObject(trends, "tank", temp_trend_to_string(snap.tank_trend));
        cJSON_AddStringToObject(trends, "outlet", temp_trend_to_string(snap.outlet_trend));
        cJSON_AddStringToObject(trends, "inlet", temp_trend_to_string(snap.inlet_trend));
    }
    
    // Setpoints
    cJSON* setpoints = cJSON_AddObjectToObject(root, "setpoints");
    cJSON_AddNumberToObject(setpoints, "cooling", hp.cooling_setpoint);
    cJSON_AddNumberToObject(setpoints, "heating", hp.heating_setpoint);
    cJSON_AddNumberToObject(setpoints, "hot_water", hp.hot_water_setpoint);

    // The setpoint the unit is working to now (depends on mode and, for hot
    // water / cooling, the current operation); null when unknown or stale.
    {
        const arctic::TelemetrySnapshot snap = arctic::getTelemetrySnapshot();
        if (snap.setpoint_valid) {
            cJSON_AddNumberToObject(root, "active_setpoint", snap.active_setpoint_c);
        } else {
            cJSON_AddNullToObject(root, "active_setpoint");
        }
    }

    // Setpoint limits (library-owned guardrails; the mainboard enforces none).
    // Consumers clamp/display against these instead of hardcoding their own.
    cJSON* limits = cJSON_AddObjectToObject(root, "setpoint_limits");
    const struct {
        const char* key;
        arctic::SetpointKind kind;
    } kLimitKinds[] = {
        {"cooling", arctic::SetpointKind::Cooling},
        {"heating", arctic::SetpointKind::Heating},
        {"hot_water", arctic::SetpointKind::HotWater},
    };
    for (const auto& lk : kLimitKinds) {
        const arctic::SetpointLimits sl = arctic::setpoint_limits(lk.kind);
        cJSON* o = cJSON_AddObjectToObject(limits, lk.key);
        cJSON_AddNumberToObject(o, "min", sl.min_c);
        cJSON_AddNumberToObject(o, "max", sl.max_c);
    }
    
    // System readings
    cJSON* readings = cJSON_AddObjectToObject(root, "readings");
    cJSON_AddNumberToObject(readings, "compressor_freq", hp.compressor_freq);
    cJSON_AddNumberToObject(readings, "fan_rpm", hp.fan_speed);
    cJSON_AddNumberToObject(readings, "ac_voltage", hp.ac_voltage);
    cJSON_AddNumberToObject(readings, "ac_current", hp.ac_current);
    cJSON_AddNumberToObject(readings, "dc_voltage", hp.getDcVoltageV());
    if (hp.primary_eev_valid) {
        cJSON_AddNumberToObject(readings, "primary_eev", hp.primary_eev_opening);
    } else {
        cJSON_AddNullToObject(readings, "primary_eev");
    }
    if (hp.aux_eev_valid) {
        cJSON_AddNumberToObject(readings, "aux_eev", hp.aux_eev_opening);
    } else {
        cJSON_AddNullToObject(readings, "aux_eev");
    }
    cJSON_AddNumberToObject(readings, "power_consumption", hp.realtime_power_w);
    if (hp.energy_today_valid) {
        cJSON_AddNumberToObject(readings, "energy_today_wh", hp.energy_today_wh);
    } else {
        cJSON_AddNullToObject(readings, "energy_today_wh");
    }
    // Estimated performance (macon lib; water flow is an assumed input).
    if (hp.cop_valid) {
        cJSON_AddNumberToObject(readings, "heat_out", hp.thermal_w);
        cJSON_AddNumberToObject(readings, "cop", hp.cop_x100 / 100.0);
    } else {
        cJSON_AddNullToObject(readings, "heat_out");
        cJSON_AddNullToObject(readings, "cop");
    }
    cJSON_AddNumberToObject(readings, "flow_lpm", hp.flow_lpm_x10 / 10.0);
    cJSON_AddStringToObject(readings, "perf_source", hp.perf_external ? "external" : "heat_pump");
    cJSON_AddBoolToObject(readings, "perf_fallback", hp.perf_fallback);
    cJSON_AddBoolToObject(readings, "perf_pending", hp.perf_pending);
    cJSON_AddBoolToObject(readings, "perf_settling", hp.perf_settling);
    // Loop water as the estimate sees it (same source as heat_out/cop).
    if (hp.supply_return_valid) {
        cJSON_AddNumberToObject(readings, "supply_c", hp.supply_x10 / 10.0);
        cJSON_AddNumberToObject(readings, "return_c", hp.return_x10 / 10.0);
    } else {
        cJSON_AddNullToObject(readings, "supply_c");
        cJSON_AddNullToObject(readings, "return_c");
    }
    if (hp.water_delta_valid) {
        cJSON_AddNumberToObject(readings, "delta_t", (hp.supply_x10 - hp.return_x10) / 10.0);
    } else {
        cJSON_AddNullToObject(readings, "delta_t");
    }
    
    // Errors
    cJSON_AddBoolToObject(root, "has_error", hp.hasAnyError());
    if (hp.hasAnyError()) {
        char error_buf[256];
        arctic::getErrorDescriptions(error_buf, sizeof(error_buf));
        cJSON_AddStringToObject(root, "error", error_buf);
    } else {
        cJSON_AddNullToObject(root, "error");
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// GET /api/heatpump/catalog - static description of the status readings:
// for each /api/heatpump/status key, the OEM display code, unit and range from
// the arctic-macon field catalog. Fetched once by clients (never part of the
// 5 s status poll); clients own the localized labels.
// (Defined after the fault-capture transport, which bounds it.)

// ---- Raw register diagnostics (production, read-only, API key/session) ----
//
// GET /api/heatpump/raw and GET /api/heatpump/windows ship in every build so
// field faults (e.g. P06 trips) can be diagnosed from full register snapshots,
// including registers the codec does not decode yet. Both are read-only and
// need the API key or a web session.
//
// Both stream their JSON in small chunks from a fixed stack buffer instead of
// building a cJSON tree: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL puts cJSON's small
// nodes in internal RAM, and the window catalog alone would need thousands of
// them (#234). The snapshots are copied into fixed PSRAM buffers, so a request
// allocates nothing.

// Streams JSON text through a fixed stack buffer, sending it as HTTP chunks
// whenever the next piece doesn't fit. Once a send fails (client gone) every
// later call is a no-op and ok() reports false.
class DiagJsonStream {
public:
    // Optional transport: sends one chunk (buf, len), or ends the response
    // when buf is null. Returns false once the stream must stop.
    using SendFn = bool (*)(void* ctx, const char* buf, size_t len);

    explicit DiagJsonStream(httpd_req_t* req, SendFn send = nullptr, void* send_ctx = nullptr)
        : req_(req), send_(send), send_ctx_(send_ctx) {}

    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        // Two tries: as-is, then again after flushing. A piece that doesn't fit
        // an empty buffer (cannot happen with the fixed formats below) is dropped
        // and fails the stream rather than looping.
        for (int attempt = 0; ok_ && attempt < 2; ++attempt) {
            va_list ap;
            va_start(ap, fmt);
            const int n = vsnprintf(buf_ + len_, sizeof(buf_) - len_, fmt, ap);
            va_end(ap);
            if (n >= 0 && (size_t)n < sizeof(buf_) - len_) {
                len_ += (size_t)n;
                return;
            }
            buf_[len_] = '\0';
            if (attempt == 0) flush();
            else ok_ = false;
        }
    }

    bool ok() const { return ok_; }

    // Sends what's buffered and terminates the chunked response.
    esp_err_t finish()
    {
        flush();
        if (!ok_) return ESP_FAIL;
        if (send_) return send_(send_ctx_, nullptr, 0) ? ESP_OK : ESP_FAIL;
        return httpd_resp_send_chunk(req_, NULL, 0);
    }

private:
    void flush()
    {
        if (ok_ && len_ > 0) {
            const bool sent = send_ ? send_(send_ctx_, buf_, len_) : httpd_resp_send_chunk(req_, buf_, len_) == ESP_OK;
            if (!sent) ok_ = false;
        }
        len_ = 0;
    }

    httpd_req_t* req_;
    SendFn send_;
    void* send_ctx_;
    char buf_[512];
    size_t len_ = 0;
    bool ok_ = true;
};

// GET /api/heatpump/raw - the raw fed Tuya register cache as a flat JSON array
// (index 0 == wire byte offset `base`).
static esp_err_t heatpump_raw_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // Snapshot under the image lock into a fixed PSRAM buffer, as before only
    // touched by the web server thread (one full-size server runs at a time).
    EXT_RAM_BSS_ATTR static uint16_t regs[arctic::kRawRegisterCapacity];
    uint16_t base = 0;
    const uint16_t n = arctic::getRawRegisters(regs, sizeof(regs) / sizeof(regs[0]), &base);
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    set_json_content_type(req);
    DiagJsonStream out(req);
    out.add("{\"now_ms\":%lu,\"external_feed\":%s,\"base\":%u,\"count\":%u,\"regs\":[",
            (unsigned long)now_ms, arctic::isExternalFeed() ? "true" : "false",
            (unsigned)base, (unsigned)n);
    for (uint16_t i = 0; i < n; ++i) {
        out.add("%s%u", i ? "," : "", (unsigned)regs[i]);
    }
    out.add("]}");
    return out.finish();
}

// GET /api/heatpump/windows - the catalog of Tuya response windows observed on
// the bus, including full payloads (with prefix bytes the register feed strips)
// and any windows the codec does not yet map.
static esp_err_t heatpump_windows_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // Bounded by the library catalog's fixed capacity and payload size.
    EXT_RAM_BSS_ATTR static arctic::MaconObservedWindow wins[arctic::MaconObservedCatalog::kMax];
    const uint16_t n = arctic::getObservedWindows(wins, sizeof(wins) / sizeof(wins[0]));
    // Same clock as each window's last_ms (controller uptime, ms).
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    set_json_content_type(req);
    DiagJsonStream out(req);
    out.add("{\"now_ms\":%lu,\"count\":%u,\"windows\":[", (unsigned long)now_ms, (unsigned)n);
    for (uint16_t i = 0; i < n; ++i) {
        const arctic::MaconObservedWindow& w = wins[i];
        const size_t plen = w.payload_len < sizeof(w.payload) ? w.payload_len : sizeof(w.payload);
        out.add("%s{\"addr\":%u,\"len\":%u,\"known\":%s,\"hits\":%lu,\"last_ms\":%lu,\"payload\":[",
                i ? "," : "", (unsigned)w.field_a, (unsigned)w.field_b,
                w.known ? "true" : "false", (unsigned long)w.hits, (unsigned long)w.last_ms);
        for (size_t j = 0; j < plen; ++j) {
            out.add("%s%u", j ? "," : "", (unsigned)w.payload[j]);
        }
        out.add("]}");
    }
    out.add("]}");
    return out.finish();
}
// ---- Fault captures (#429) ----
//
// GET /api/heatpump/fault-captures       list + module state
// GET /api/heatpump/fault-captures/{id}  one capture, frames in the /raw shape
//
// Both stream through DiagJsonStream (no cJSON, #234). The download is long
// (~1 KB of JSON per frame), so it runs on the slow_req worker. That worker
// has a PSRAM stack and must not touch flash: fault_capture::dl_next() hands
// each chunk read to the telemetry writer task, which owns all capture I/O.
// The list and the download's header come from the RAM snapshot the writer
// publishes, so neither waits on flash work.

static const char* fc_kind_name(uint8_t kind)
{
    return kind == fc::kFileSummary ? "summary" : "full";
}

// One capture's groups: per (code, episode) its role, the trip numbers this
// file holds (`captured`) and the episode ledger when the file carries one.
static void fc_add_groups(DiagJsonStream& out, const fc::FileSummary& f)
{
    for (uint8_t k = 0; k < f.ngroups && k < fc::kMaxGroups; ++k) {
        const fc::GroupSummary& g = f.groups[k];
        out.add("%s{\"code\":\"%s\",\"episode_id\":", k ? "," : "", fault_capture::code_name_for_idx(g.code));
        if (g.flags & (fc::kGrpLegacy | fc::kGrpUntagged)) out.add("null,\"first_unix\":null,");
        else out.add("%lu,\"first_unix\":%lu,", (unsigned long)g.ep_id, (unsigned long)g.ep_first_unix);
        out.add("\"role\":\"%s\",\"legacy\":%s,\"captured\":[", fc::role_name(g.role),
                (g.flags & fc::kGrpLegacy) ? "true" : "false");
        bool first = true;
        for (uint32_t s = 0; s < fc::kMaxTripRecords; ++s) {
            if (f.rec_grp[s] != k || f.rec_ord[s] == fc::kOrdinalUnknown) continue;
            out.add("%s%u", first ? "" : ",", (unsigned)f.rec_ord[s]);
            first = false;
        }
        out.add("],\"ledger\":");
        if (g.flags & fc::kGrpLedger) {
            out.add("{\"trips\":%u,\"last_unix\":%lu,\"not_recorded\":%u}}", (unsigned)g.led_trips,
                    (unsigned long)g.led_unix, (unsigned)g.led_dropped);
        } else {
            out.add("null}");
        }
    }
}

// Per-code counters (codes with any non-zero value) and the codes whose
// current episode has no stored file: their trips are only counted in RAM.
static void fc_add_code_stats(DiagJsonStream& out)
{
    EXT_RAM_BSS_ATTR static fc::CodeStats stats[fc::kCodeBuckets];
    EXT_RAM_BSS_ATTR static fc::Unstored uns[fc::kCodeBuckets];
    const size_t nu = fault_capture::code_stats(stats, uns, fc::kCodeBuckets);
    out.add("\"codes\":[");
    bool first = true;
    for (uint8_t c = 0; c < fc::kCodeBuckets; ++c) {
        const fc::CodeStats& s = stats[c];
        if (!s.suppressed && !s.unstored_no_space && !s.unattributed_drops && !s.queue_drops &&
            !s.episodes_uncaptured && !s.truncated_no_space) {
            continue;
        }
        out.add("%s{\"code\":\"%s\",\"suppressed\":%lu,\"unstored_no_space\":%lu,\"queue_drops\":%lu,",
                first ? "" : ",", fault_capture::code_name_for_idx(c), (unsigned long)s.suppressed,
                (unsigned long)s.unstored_no_space, (unsigned long)s.queue_drops);
        out.add("\"unattributed_drops\":%lu,\"episodes_uncaptured\":%lu,\"truncated_no_space\":%lu}",
                (unsigned long)s.unattributed_drops, (unsigned long)s.episodes_uncaptured,
                (unsigned long)s.truncated_no_space);
        first = false;
    }
    out.add("],\"unstored\":[");
    for (size_t i = 0; i < nu; ++i) {
        out.add("%s{\"code\":\"%s\",\"trips\":%lu,\"first_unix\":%lu,\"last_unix\":%lu,\"unstored_no_space\":%lu}",
                i ? "," : "", fault_capture::code_name_for_idx(uns[i].code), (unsigned long)uns[i].trips,
                (unsigned long)uns[i].first_unix, (unsigned long)uns[i].last_unix,
                (unsigned long)uns[i].unstored_no_space);
    }
    out.add("],");
}

// The trip ledger of each tagged episode this capture holds, over every
// stored capture of that episode: trips counted, the trip numbers kept
// (`captured`), the captures holding them (`kept`) and the trips no capture
// recorded. Download worker only (its own PSRAM copy of the list).
static void fc_add_episodes(DiagJsonStream& out, const fc::FileSummary& s)
{
    EXT_RAM_BSS_ATTR static fc::FileSummary all[fc::kMaxFiles];
    // Exact union of every surviving ordinal (a bitmap: an episode can keep
    // more than kMaxFiles or kMaxTripRecords of them across its files).
    EXT_RAM_BSS_ATTR static fc::OrdinalSet ords;
    const size_t n = fault_capture::list(all, fc::kMaxFiles);
    bool first_ep = true;
    for (uint8_t k = 0; k < s.ngroups && k < fc::kMaxGroups; ++k) {
        const fc::GroupSummary& g = s.groups[k];
        if (g.flags & (fc::kGrpLegacy | fc::kGrpUntagged)) continue;
        out.add("%s{\"code\":\"%s\",\"episode_id\":%lu,\"first_unix\":%lu,\"kept\":[", first_ep ? "" : ",",
                fault_capture::code_name_for_idx(g.code), (unsigned long)g.ep_id, (unsigned long)g.ep_first_unix);
        first_ep = false;
        bool first_id = true;
        for (size_t i = 0; i < n; ++i) {
            const fc::FileSummary& f = all[i];
            for (uint8_t j = 0; j < f.ngroups && j < fc::kMaxGroups; ++j) {
                const fc::GroupSummary& h = f.groups[j];
                if (h.code != g.code || h.ep_id != g.ep_id || (h.flags & (fc::kGrpLegacy | fc::kGrpUntagged))) {
                    continue;
                }
                out.add("%s%lu", first_id ? "" : ",", (unsigned long)f.id);
                first_id = false;
                break;
            }
        }
        const fc::EpisodeTotals t = fc::episode_totals(all, n, g.code, g.ep_id, &ords);
        out.add("],\"trips\":%lu,\"last_unix\":%lu,\"not_recorded\":%lu,\"captured\":[", (unsigned long)t.trips,
                (unsigned long)t.last_unix, (unsigned long)t.dropped);
        bool first_ord = true;
        for (uint32_t o = 1; o < fc::kOrdinalUnknown; ++o) {
            if (!ords.has((uint16_t)o)) continue;
            out.add("%s%u", first_ord ? "" : ",", (unsigned)o);
            first_ord = false;
        }
        out.add("]}");
    }
}

// Best effort (#454): the trip ordinal of this file's trip records, from the
// RAM snapshot (no flash read), each with its own trip time as `t_ms` from the
// trigger (the frames' clock). Only records bound to a tagged group with a
// known ordinal are listed, so the list need not cover every trip marker: the
// report binds an ordinal to a marker only by code and time, and shows no
// "Trip n of N" for a marker without exactly one such entry.
static void fc_add_trips(DiagJsonStream& out, const fc::FileSummary& s)
{
    bool first = true;
    const uint32_t nrec = s.nrecords < fc::kMaxTripRecords ? s.nrecords : fc::kMaxTripRecords;
    for (uint32_t r = 0; r < nrec; ++r) {
        const uint8_t k = s.rec_grp[r];
        if (k >= s.ngroups || k >= fc::kMaxGroups || s.rec_ord[r] == fc::kOrdinalUnknown) continue;
        const fc::GroupSummary& g = s.groups[k];
        if (g.flags & (fc::kGrpLegacy | fc::kGrpUntagged)) continue;
        const int64_t t_rel = (int64_t)(s.base_mono + s.rec_off[r]) - (int64_t)s.trip_mono;
        out.add("%s{\"t_ms\":%lld,\"code\":\"%s\",\"episode_id\":%lu,\"ordinal\":%u}", first ? "" : ",",
                (long long)t_rel, fault_capture::code_name_for_idx(g.code), (unsigned long)g.ep_id,
                (unsigned)s.rec_ord[r]);
        first = false;
    }
}

static void fc_add_marker(DiagJsonStream& out, bool* first, int64_t t_rel, uint8_t kind, uint16_t site)
{
    out.add("%s{\"t_ms\":%lld,\"marker\":{\"kind\":\"%s\",\"code\":\"%s\",\"site\":%u}}",
            *first ? "" : ",", (long long)t_rel, fc::trip_kind_name(kind),
            fault_capture::code_name(site), (unsigned)site);
    *first = false;
}

// Bounded unsigned decimal for the fault-capture routes: [p, end) must be 1-10
// digits whose value lies in [lo, hi] (the range docs/openapi.yaml declares).
// No sign, no whitespace, no overflow: anything else is rejected (a 400).
static bool fc_parse_u32(const char* p, const char* end, uint32_t lo, uint32_t hi, uint32_t* out)
{
    if (p >= end || end - p > 10) return false;
    uint64_t v = 0;
    for (; p < end; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (uint64_t)(*p - '0');
    }
    if (v < lo || v > hi) return false;
    *out = (uint32_t)v;
    return true;
}

// Parses the {id} after the last '/'; 0 on malformed input.
static uint32_t fc_parse_id(httpd_req_t* req)
{
    const char* uri = req->uri;
    const char* q = strchr(uri, '?');
    const size_t ulen = q ? (size_t)(q - uri) : strlen(uri);
    const char* slash = nullptr;
    for (size_t i = 0; i < ulen; ++i) {
        if (uri[i] == '/') slash = uri + i;
    }
    if (!slash) return 0;
    // Any id in the documented range 1..UINT32_MAX parses (an unknown one is
    // then a 404); 0, non-digits and anything larger are a 400.
    uint32_t v = 0;
    return fc_parse_u32(slash + 1, uri + ulen, 1, UINT32_MAX, &v) ? v : 0;
}

static void fc_send_unavailable(httpd_req_t* req, const fault_capture::Status& st)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    set_json_content_type(req);
    char body[96];
    snprintf(body, sizeof(body), "{\"available\":false,\"reason\":\"%s\"}", st.reason ? st.reason : "unknown");
    httpd_resp_sendstr(req, body);
}

static void fc_send_busy(httpd_req_t* req, const char* msg)
{
    httpd_resp_set_hdr(req, "Retry-After", "5");
    send_json_error(req, "503 Service Unavailable", msg);
}

// Transport for both fault-capture endpoints (see fc_transport.h): every byte,
// headers included, goes out in bounded calls. A call first waits (at most
// kWritableWaitUs) for lwIP to report the socket writable, which it does only
// with more than TCP_SNDLOWAT free, then passes at most kCallBytes: over TLS
// that is one record, which the send buffer then takes whole, so the call
// returns without waiting on the peer. The SO_SNDTIMEO backstop (FcSendTimeout)
// must be in place first or the handler refuses to stream.
//
// Per-call bound, HTTP and HTTPS alike: <= kWritableWaitUs in select, then
// CPU time (TLS record encryption) and one lwIP send that finds room. The
// web servers post no esp_event (sdkconfig.defaults; checked below): with
// events on, httpd_ssl_send waited up to 2 s per call for a full default
// event queue, outside both this bound and the socket timeout. The SO_SNDTIMEO
// backstop (kSendTimeoutUs per lwIP send) only applies if lwIP's writable
// report were wrong; mbedtls re-sends a partly sent record, so that case
// adds kSendTimeoutUs per partial send, at most a few for one record.
#if CONFIG_HTTPD_ENABLE_EVENTS || CONFIG_ESP_HTTPS_SERVER_EVENTS
#error "Web server events post with a 2 s wait inside every send: keep CONFIG_HTTPD_ENABLE_EVENTS and CONFIG_ESP_HTTPS_SERVER_EVENTS off (#429)"
#endif
namespace {
static_assert(CONFIG_LWIP_TCP_SND_BUF_DEFAULT / 2 >= (int)fct::kCallBytes + 64,
              "a writable socket (TCP_SNDLOWAT free) must take one whole call");

struct FcIo {
    httpd_req_t* req;
    int fd;
    bool on_worker;
    fct::Budget budget;

    int send(const char* b, size_t n)
    {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(fd, &w);
        struct timeval tv = {0, fct::kWritableWaitUs};
        const int s = select(fd + 1, nullptr, &w, nullptr, &tv);
        if (s == 0) return 0;
        if (s < 0) return -1;
        const int r = httpd_send(req, b, n > fct::kCallBytes ? fct::kCallBytes : n);
        // Plain sockets report the SO_SNDTIMEO expiry as HTTPD_SOCK_ERR_TIMEOUT,
        // TLS as WANT_WRITE (the record stays buffered in mbedtls; the retry
        // passes the same bytes again, as mbedtls requires).
        if (r == HTTPD_SOCK_ERR_TIMEOUT || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) return 0;
        return r < 0 ? -1 : r;
    }
    int64_t now() const { return esp_timer_get_time(); }
    const char* stop() const
    {
        return budget.stop(now(), on_worker && slow_request_waiting(), on_worker && slow_request_aborting());
    }
};
using FcWriter = fct::Writer<FcIo>;

// For fault_capture::dl_begin: abandon a wait on the writer task as soon as the
// worker is owed back.
bool fc_dl_stop(void* ctx)
{
    return static_cast<const FcIo*>(ctx)->stop() != nullptr;
}

// Sets the socket's short send timeout and restores it after (the session
// may serve further requests). ok() false: the timeout could not be set, and
// the caller must not stream (fail closed).
class FcSendTimeout {
public:
    explicit FcSendTimeout(int fd) : fd_(fd)
    {
        socklen_t len = sizeof(old_);
        saved_ = fd_ >= 0 && getsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &old_, &len) == 0;
        if (saved_) {
            struct timeval tv = {0, fct::kSendTimeoutUs};
            set_ = setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
        }
    }
    ~FcSendTimeout()
    {
        if (set_) setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &old_, sizeof(old_));
    }
    bool ok() const { return set_; }

private:
    int fd_;
    bool saved_ = false;
    bool set_ = false;
    struct timeval old_ = {};
};

constexpr const char* kFcCors = "Access-Control-Allow-Origin: *\r\n";
}  // namespace
static esp_err_t fault_captures_list_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    // Paged, so one request on the server thread sends a bounded amount
    // (the region can hold up to fc::kMaxFiles captures). The documented
    // ranges: offset 0..kMaxFiles (== total gives an empty page), limit
    // 1..kMaxLimit. Out of range, non-numeric, too long or an over-long
    // query string is a 400, like the capture id.
    constexpr uint32_t kDefaultLimit = 32;
    constexpr uint32_t kMaxLimit = 64;
    constexpr uint32_t kMaxOffset = (uint32_t)fc::kMaxFiles;
    uint32_t offset = 0;
    uint32_t limit = kDefaultLimit;
    char query[64];
    const esp_err_t qerr = httpd_req_get_url_query_str(req, query, sizeof(query));
    if (qerr == ESP_ERR_HTTPD_RESULT_TRUNC) {
        send_json_error(req, "400 Bad Request", "query too long");
        return ESP_OK;
    }
    if (qerr == ESP_OK) {
        char param[12];
        struct Q { const char* key; uint32_t lo, hi; uint32_t* out; };
        const Q qs[] = {{"offset", 0, kMaxOffset, &offset}, {"limit", 1, kMaxLimit, &limit}};
        for (const Q& q : qs) {
            const esp_err_t e = httpd_query_key_value(query, q.key, param, sizeof(param));
            if (e == ESP_ERR_NOT_FOUND) continue;
            if (e != ESP_OK || !fc_parse_u32(param, param + strlen(param), q.lo, q.hi, q.out)) {
                char msg[48];
                snprintf(msg, sizeof(msg), "invalid %s", q.key);
                send_json_error(req, "400 Bad Request", msg);
                return ESP_OK;
            }
        }
    }
    // Web server thread only (one full-size server at a time), like /raw.
    // A copy of the writer's RAM snapshot: no flash access here.
    EXT_RAM_BSS_ATTR static fc::FileSummary files[fc::kMaxFiles];
    fault_capture::Status st;
    const size_t n = fault_capture::list(files, fc::kMaxFiles, &st);
    const size_t first = offset < n ? offset : n;
    const size_t last = n - first > limit ? first + limit : n;

    // Server thread: the whole response is bounded by kListBudgetUs (headers
    // included), whatever the client does; past it the connection is cut.
    const int64_t t0 = esp_timer_get_time();
    FcIo io = {req, httpd_req_to_sockfd(req), false, {t0, false, t0 + fct::kListBudgetUs}};
    FcSendTimeout send_timeout(io.fd);
    if (!send_timeout.ok()) {
        ESP_LOGW(TAG, "fault capture list refused: no send timeout on fd %d", io.fd);
        return ESP_FAIL;   // closes the connection
    }
    FcWriter wr(io);
    DiagJsonStream out(req, FcWriter::sink, &wr);
    if (!wr.begin("200 OK", "application/json", kFcCors)) return ESP_FAIL;
    if (st.reason) {
        out.add("{\"available\":%s,\"reason\":\"%s\",", st.available ? "true" : "false", st.reason);
    } else {
        out.add("{\"available\":%s,\"reason\":null,", st.available ? "true" : "false");
    }
    out.add("\"ready\":%s,\"recording\":%s,", st.ready ? "true" : "false", st.recording ? "true" : "false");
    out.add("\"gate\":\"%s\",\"region\":{\"size\":%lu,\"used\":%lu,\"free\":%lu},", st.gate,
            (unsigned long)st.usage.region_bytes, (unsigned long)st.usage.used_bytes,
            (unsigned long)st.usage.free_bytes);
    out.add("\"capture_count\":%u,\"early_evictions\":%lu,\"expired\":%lu,\"dropped\":%lu,"
            "\"suppressed\":%lu,\"gate_dropped\":%lu,",
            (unsigned)n, (unsigned long)st.counters.early_evictions, (unsigned long)st.counters.expired,
            (unsigned long)st.counters.dropped, (unsigned long)st.counters.suppressed,
            (unsigned long)st.counters.gate_dropped);
    out.add("\"producer_drops\":%lu,\"ring_overruns\":%lu,\"trip_queue_drops\":%lu,\"op_errors\":%lu,",
            (unsigned long)st.producer_drops, (unsigned long)st.counters.ring_overruns,
            (unsigned long)st.counters.trip_queue_drops, (unsigned long)st.counters.op_errors);
    out.add("\"read_errors\":%lu,\"region_ops\":%lu,\"writer_stack_free\":%lu,",
            (unsigned long)st.counters.read_errors, (unsigned long)st.counters.region_ops,
            (unsigned long)st.writer_stack_free);
    out.add("\"unstored_no_space\":%lu,\"truncated_no_space\":%lu,\"unattributed_drops\":%lu,"
            "\"episodes_uncaptured\":%lu,\"stale_deleted\":%lu,",
            (unsigned long)st.counters.unstored_no_space, (unsigned long)st.counters.truncated_no_space,
            (unsigned long)st.counters.unattributed_drops, (unsigned long)st.counters.episodes_uncaptured,
            (unsigned long)st.counters.stale_deleted);
    out.add("\"verified\":%lu,\"verify_failures\":%lu,\"ledger_appends\":%lu,\"orphan_ledgers\":%lu,",
            (unsigned long)st.counters.verified, (unsigned long)st.counters.verify_failures,
            (unsigned long)st.counters.ledger_appends, (unsigned long)st.counters.orphan_ledgers);
    fc_add_code_stats(out);
    out.add("\"config\":{\"pre_s\":%lu,\"post_s\":%lu,\"frame_ms\":%lu,\"keyframe_s\":%lu},",
            (unsigned long)st.pre_s, (unsigned long)st.post_s, (unsigned long)st.frame_ms,
            (unsigned long)st.keyframe_s);
    out.add("\"total\":%u,\"offset\":%u,\"limit\":%u,\"captures\":[", (unsigned)n, (unsigned)first,
            (unsigned)limit);
    for (size_t i = first; i < last; ++i) {
        const fc::FileSummary& f = files[i];
        out.add("%s{\"id\":%lu,\"code\":\"%s\",\"site\":%u,\"trip_unix\":%lu,\"synced\":%s,", i > first ? "," : "",
                (unsigned long)f.id, fault_capture::code_name(f.site), (unsigned)f.site,
                (unsigned long)f.trip_unix, f.trip_unix ? "true" : "false");
        out.add("\"episode\":%lu,\"newest\":%s,\"kind\":\"%s\",\"frames\":%lu,\"bytes\":%lu,",
                (unsigned long)f.episode, f.newest ? "true" : "false", fc_kind_name(f.kind), (unsigned long)f.frames,
                (unsigned long)f.bytes);
        out.add("\"open\":%s,\"complete\":%s,\"damaged\":%s,\"close_reason\":", f.open ? "true" : "false",
                f.complete ? "true" : "false", f.damaged ? "true" : "false");
        if (f.close_reason == fc::kCloseNone) out.add("null,");
        else out.add("\"%s\",", fc::close_reason_name(f.close_reason));
        out.add("\"pre_s\":%lu,\"post_s\":%lu,\"expiry_unknown\":%s,", (unsigned long)f.pre_s,
                (unsigned long)f.post_s, f.expiry_unknown ? "true" : "false");
        out.add("\"format\":%u,\"role\":\"%s\",\"verified\":%s,\"protected\":%s,\"groups\":[",
                f.fmt == fc::kFmtEpisodes ? 2u : 1u, fc::role_name(f.role), f.verified ? "true" : "false",
                f.hard ? "true" : "false");
        fc_add_groups(out, f);
        out.add("]}");
    }
    out.add("]}");
    if (out.finish() == ESP_OK) return ESP_OK;
    ESP_LOGW(TAG, "fault capture list cut: %s", wr.reason() ? wr.reason() : "send_error");
    return ESP_FAIL;
}

// GET /api/heatpump/catalog body: see register_catalog.h. Streamed through
// the fault-capture transport on the server thread, so the whole response,
// headers included, is bounded by kListBudgetUs whatever the client does
// (#454 review: the register table made it larger than one TCP window).
static esp_err_t heatpump_catalog_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    const int64_t t0 = esp_timer_get_time();
    FcIo io = {req, httpd_req_to_sockfd(req), false, {t0, false, t0 + fct::kListBudgetUs}};
    FcSendTimeout send_timeout(io.fd);
    if (!send_timeout.ok()) {
        ESP_LOGW(TAG, "catalog refused: no send timeout on fd %d", io.fd);
        return ESP_FAIL;   // closes the connection
    }
    FcWriter wr(io);
    DiagJsonStream out(req, FcWriter::sink, &wr);
    if (!wr.begin("200 OK", "application/json", kFcCors)) return ESP_FAIL;
    regcat::write_json(
        [](void* ctx, const char* buf, size_t len) {
            auto* o = static_cast<DiagJsonStream*>(ctx);
            o->add("%.*s", (int)len, buf);
            return o->ok();
        },
        &out);
    if (out.finish() == ESP_OK) return ESP_OK;
    ESP_LOGW(TAG, "catalog cut: %s", wr.reason() ? wr.reason() : "send_error");
    return ESP_FAIL;
}
static esp_err_t fault_capture_download_handler(httpd_req_t* req);

// Server thread: auth, validate, look the file up (its descriptor read needs
// an internal stack), then defer the long stream to the worker.
static esp_err_t fault_capture_get_handler(httpd_req_t* req)
{
    if (slow_request_on_worker()) return fault_capture_download_handler(req);
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    const uint32_t id = fc_parse_id(req);
    if (!id) {
        send_json_error(req, "400 Bad Request", "invalid capture id");
        return ESP_OK;
    }
    const fault_capture::Status st = fault_capture::status();
    if (!st.available) {
        fc_send_unavailable(req, st);
        return ESP_OK;
    }
    if (!st.ready) {
        fc_send_busy(req, "fault captures are still being scanned");
        return ESP_OK;
    }
    // Server thread only: PSRAM scratch, off the httpd stack.
    EXT_RAM_BSS_ATTR static fc::FileSummary sum;
    if (!fault_capture::header(id, &sum)) {
        send_json_error(req, "404 Not Found", "not found");
        return ESP_OK;
    }
    return slow_request_defer(req, fault_capture_get_handler);
}

// Worker: decode every verified chunk into /raw-shaped frames.
static esp_err_t fault_capture_download_handler(httpd_req_t* req)
{
    struct Ctx {
        fc::Decoder dec;
        fc::FileSummary sum;
    };
    // One download at a time (single worker); PSRAM, the stack stays small.
    EXT_RAM_BSS_ATTR static Ctx ctx;
    // The worker's budget starts here, before any wait on the writer task.
    const int64_t t0 = esp_timer_get_time();
    FcIo io = {req, httpd_req_to_sockfd(req), true, {t0, true, INT64_MAX}};
    FcSendTimeout send_timeout(io.fd);
    if (!send_timeout.ok()) {
        // No bounded transport: refuse rather than risk an unbounded send.
        ESP_LOGW(TAG, "fault capture download refused: no send timeout on fd %d", io.fd);
        return ESP_FAIL;   // the worker closes the connection
    }
    FcWriter wr(io);
    const uint32_t id = fc_parse_id(req);
    // The summary is the RAM snapshot; the descriptor (fw) is read by the writer.
    if (!fault_capture::header(id, &ctx.sum)) {
        return wr.reply("404 Not Found", kFcCors, "{\"error\":\"not found\"}") ? ESP_OK : ESP_FAIL;
    }
    fault_capture::BeginResult why = fault_capture::BeginResult::NotFound;
    fault_capture::Download* dl = fault_capture::dl_begin(id, &why, fc_dl_stop, &io);
    if (!dl) {
        bool sent;
        if (why == fault_capture::BeginResult::NotFound) {
            sent = wr.reply("404 Not Found", kFcCors, "{\"error\":\"not found\"}");
        } else {
            // A stopped wait is answered after the stop: the client may retry.
            wr.closing();
            sent = wr.reply("503 Service Unavailable", "Access-Control-Allow-Origin: *\r\nRetry-After: 5\r\n",
                            "{\"error\":\"fault capture downloads are busy\"}");
        }
        return sent ? ESP_OK : ESP_FAIL;
    }
    const fc::FileSummary& s = ctx.sum;
    char fw[sizeof(fc::Descriptor::fw) + 1] = {};
    fault_capture::dl_fw(dl, fw, sizeof(fw));

    DiagJsonStream out(req, FcWriter::sink, &wr);
    if (!wr.begin("200 OK", "application/json", kFcCors)) {
        fault_capture::dl_end(dl);
        ESP_LOGW(TAG, "fault capture %lu download cut: %s", (unsigned long)s.id, wr.reason());
        return ESP_FAIL;
    }
    out.add("{\"id\":%lu,\"header\":{\"code\":\"%s\",\"site\":%u,\"trip_unix\":%lu,\"synced\":%s,\"kind\":\"%s\",",
            (unsigned long)s.id, fault_capture::code_name(s.site), (unsigned)s.site, (unsigned long)s.trip_unix,
            s.trip_unix ? "true" : "false", fc_kind_name(s.kind));
    out.add("\"fw\":\"%s\",\"pre_s\":%lu,\"post_s\":%lu,\"episode\":%lu,\"complete\":%s,\"damaged\":%s,"
            "\"open\":%s,",
            fw, (unsigned long)s.pre_s, (unsigned long)s.post_s, (unsigned long)s.episode,
            s.complete ? "true" : "false", s.damaged ? "true" : "false", s.open ? "true" : "false");
    out.add("\"format\":%u,\"role\":\"%s\",\"verified\":%s,\"groups\":[", s.fmt == fc::kFmtEpisodes ? 2u : 1u,
            fc::role_name(s.role), s.verified ? "true" : "false");
    fc_add_groups(out, s);
    out.add("],\"episodes\":[");
    fc_add_episodes(out, s);
    out.add("],\"trips\":[");
    fc_add_trips(out, s);
    out.add("]},\"frames\":[");
    ctx.dec.reset(s.base_mono);
    const int64_t trip = (int64_t)s.trip_mono;
    // Clean stops between chunks (and inside a wait on the writer), so the
    // response still ends with end.truncated, sent within kCloseGraceUs: 30 s
    // per chunk for the writer's answer, and a queued request preempts the
    // download once it has had 5 s of the worker (io.stop()). Inside a send,
    // the writer applies the same stop and a 30 s per-piece bound, and cuts
    // the connection.
    constexpr int64_t kChunkDeadlineUs = 30LL * 1000 * 1000;
    int64_t last_chunk = t0;
    bool first = true;
    bool trigger_sent = false;
    uint32_t frames = 0;
    const char* reason = nullptr;
    for (;;) {
        if ((reason = io.stop()) != nullptr) break;
        const int64_t now = esp_timer_get_time();
        if (now - last_chunk > kChunkDeadlineUs) { reason = "timeout"; break; }
        last_chunk = now;
        const uint8_t* data = nullptr;
        uint16_t len = 0;
        uint8_t flags = 0;
        const fc::Store::Step step = fault_capture::dl_next(dl, &data, &len, &flags);
        if (step == fc::Store::Step::End) break;
        if (step == fc::Store::Step::Gone) { reason = "evicted"; break; }
        if (step == fc::Store::Step::ReadError) {
            // Abandoned: the wait was stopped (io.stop()) or ran out.
            if (!fault_capture::dl_abandoned(dl)) reason = "read_error";
            else if ((reason = io.stop()) == nullptr) reason = "timeout";
            break;
        }
        if (step != fc::Store::Step::Chunk) { reason = "damaged"; break; }
        // The walk stops at the first unverified chunk, so the decoder's
        // clock chains across every chunk it sees.
        (void)flags;
        size_t off = 0;
        while (off < len && out.ok()) {
            fc::DecodedFrame f;
            const size_t used = ctx.dec.decode(data + off, len - off, &f);
            if (!used) { reason = "damaged"; break; }
            off += used;
            const int64_t t_rel = (int64_t)f.t_ms - trip;
            if (!trigger_sent && t_rel >= 0) {
                fc_add_marker(out, &first, 0, fc::kTripTrigger, s.site);
                trigger_sent = true;
            }
            if (f.kind == fc::kFrameGap) {
                out.add("%s{\"t_ms\":%lld,\"gap_ms\":%lu,\"reason\":\"%s\"}", first ? "" : ",", (long long)t_rel,
                        (unsigned long)f.gap_ms, fc::gap_reason_name(f.gap_reason));
                first = false;
                continue;
            }
            if (f.kind == fc::kFrameTrip) {
                fc_add_marker(out, &first, t_rel, f.trip_kind, f.trip_site);
                continue;
            }
            out.add("%s{\"t_ms\":%lld,", first ? "" : ",", (long long)t_rel);
            first = false;
            if (s.trip_unix) {
                out.add("\"unix\":%lld,", (long long)s.trip_unix + (t_rel >= 0 ? t_rel : t_rel - 999) / 1000);
            } else {
                out.add("\"unix\":null,");
            }
            out.add("\"mask\":%u,\"connected\":%s,\"base\":%u,\"count\":%u,\"regs\":[", (unsigned)f.mask,
                    f.connected ? "true" : "false", (unsigned)f.base, (unsigned)f.count);
            for (uint16_t i = 0; i < f.count; ++i) out.add("%s%u", i ? "," : "", (unsigned)f.regs[i]);
            out.add("]}");
            ++frames;
        }
        if (reason || !out.ok()) break;
    }
    fault_capture::dl_end(dl);
    if (!trigger_sent && !reason) fc_add_marker(out, &first, 0, fc::kTripTrigger, s.site);
    // A clean stop: the trailer may still go out, ignoring the stop, for a
    // short grace.
    if (reason) wr.closing();
    if (reason) {
        out.add("],\"end\":{\"frames\":%lu,\"truncated\":true,\"reason\":\"%s\"}}", (unsigned long)frames, reason);
    } else {
        out.add("],\"end\":{\"frames\":%lu,\"truncated\":false,\"reason\":null}}", (unsigned long)frames);
    }
    const esp_err_t ret = out.finish();
    if (!wr.ok()) {
        // Cut mid-response; the worker closes the connection.
        ESP_LOGW(TAG, "fault capture %lu download cut: %s", (unsigned long)s.id, wr.reason());
    }
    return ret;
}
// ============================================================================
// Heat Pump Parameters API
// ============================================================================

// Emit the locale-independent enum display options for `p` (if any) as an
// "options" array: [{ id, label, msg_id, arg_a, arg_b, en }]. `id` is the
// opaque, stable option identifier (the option's list index) — the only value
// the UI ever PUTs back. The library maps ids to wire codes internally, so no raw RS485
// wire code is ever exposed here. label/msg_id/args/en drive display and the
// UI's own localization.
static void add_ap_enum_options(cJSON* obj, const arctic::AdvancedParam* p) {
    const size_t nopt = arctic::advanced_enum_option_count(p->ap);
    if (nopt == 0) return;
    cJSON* opts = cJSON_AddArrayToObject(obj, "options");
    for (size_t i = 0; i < nopt; i++) {
        const arctic::AdvEnumOption* o = arctic::advanced_enum_option_at(p->ap, i);
        if (!o) continue;
        cJSON* io = cJSON_CreateObject();
        cJSON_AddNumberToObject(io, "id", (double)i);   // opaque stable option id
        cJSON_AddStringToObject(io, "label", o->label ? o->label : "");
        cJSON_AddStringToObject(io, "msg_id", o->msg_id ? o->msg_id : "");
        cJSON_AddNumberToObject(io, "arg_a", o->arg_a);
        cJSON_AddNumberToObject(io, "arg_b", o->arg_b);
        cJSON_AddStringToObject(io, "en", o->en_default ? o->en_default : "");
        cJSON_AddItemToArray(opts, io);
    }
}

static const char* ap_temperature_kind_name(uint8_t ap) {
    switch (arctic::advanced_temperature_kind(ap)) {
        case arctic::AdvancedTemperatureKind::Absolute:
            return "absolute";
        case arctic::AdvancedTemperatureKind::Differential:
            return "differential";
        case arctic::AdvancedTemperatureKind::None:
        default:
            return "none";
    }
}

// For enum ("choice") params the API/UI works in opaque option-id space: the
// value a client sees and PUTs back is the option's stable list index, never a
// raw wire code. Scalar params pass their value through unchanged.
static int16_t ap_value_to_client(uint8_t ap, int16_t read_value) {
    if (arctic::advanced_enum_option_count(ap) > 0) {
        int id = arctic::advanced_enum_option_index_for_wire(ap, read_value);
        return (int16_t)(id < 0 ? 0 : id);
    }
    return read_value;
}

// Vendor-documented default in the same space as "value" (option id for a
// choice); null for momentary triggers, which have no stored value.
static void add_ap_default(cJSON* obj, const arctic::AdvancedParam* p) {
    if (p->is_trigger) {
        cJSON_AddNullToObject(obj, "default");
        return;
    }
    cJSON_AddNumberToObject(obj, "default",
                            ap_value_to_client(p->ap, arctic::advanced_display_value(p->ap, p->default_val)));
}

// Sign-flag params (AP40: negative = glycol loop) get a "sign_flag" object so
// clients can show a toggle plus a magnitude; "value" stays the raw signed
// number. PUT accepts {"flag":bool,"magnitude":n} for these params.
static void add_ap_sign_flag(cJSON* obj, const arctic::AdvancedParam* p, bool read_ok,
                             int16_t value) {
    const arctic::AdvSignFlag* f = arctic::advanced_sign_flag(p->ap);
    if (!f) return;
    cJSON* sf = cJSON_AddObjectToObject(obj, "sign_flag");
    cJSON_AddStringToObject(sf, "name", f->name ? f->name : "");
    cJSON_AddStringToObject(sf, "name_msg_id", f->name_msg_id ? f->name_msg_id : "");
    cJSON_AddStringToObject(sf, "on_label", f->on_label ? f->on_label : "");
    cJSON_AddStringToObject(sf, "on_msg_id", f->on_msg_id ? f->on_msg_id : "");
    cJSON_AddStringToObject(sf, "off_label", f->off_label ? f->off_label : "");
    cJSON_AddStringToObject(sf, "off_msg_id", f->off_msg_id ? f->off_msg_id : "");
    bool flag = false;
    int16_t mag = 0;
    if (read_ok && arctic::advanced_sign_split(p->ap, value, &flag, &mag)) {
        cJSON_AddBoolToObject(sf, "value", flag);
        cJSON_AddNumberToObject(sf, "magnitude", mag);
    } else {
        cJSON_AddNullToObject(sf, "value");
        cJSON_AddNullToObject(sf, "magnitude");
    }
    bool def_flag = false;
    int16_t def_mag = 0;
    arctic::advanced_sign_split(p->ap, arctic::advanced_display_value(p->ap, p->default_val),
                                &def_flag, &def_mag);
    cJSON_AddBoolToObject(sf, "default", def_flag);
    cJSON_AddNumberToObject(sf, "default_magnitude", def_mag);
    cJSON_AddNumberToObject(sf, "magnitude_min", f->magnitude_min);
    cJSON_AddNumberToObject(sf, "magnitude_max", arctic::advanced_sign_magnitude_max(p->ap));
}

// Helper to add a single AP (advanced) parameter to a cJSON object, keyed "AP<n>".
// Sends one response chunk. Returns false once the connection has gone away so
// that callers streaming a long response stop building the remainder of it.
static bool send_chunk(httpd_req_t* req, const char* s, size_t n) {
    return httpd_resp_send_chunk(req, s, n) == ESP_OK;
}

// Builds the JSON object for a single AP parameter and returns it, writing the
// object's key ("AP13") into key_out.
//
// Callers stream one parameter at a time rather than assembling every parameter
// into one tree: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL forces sub-512-byte
// allocations into internal RAM, and a cJSON tree is made almost entirely of
// those, so a whole-document tree exhausts the internal heap (#234).
static cJSON* build_ap_json(const arctic::AdvancedParam* p, bool read_ok, int16_t value,
                            char* key_out, size_t key_len) {
    snprintf(key_out, key_len, "AP%u", (unsigned)p->ap);
    const bool reg_known = arctic::advanced_param_reg_known(p->ap);
    const bool writable  = reg_known && !p->needs_sim_confirm && !p->read_only && !p->is_trigger;
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "ap", p->ap);
    cJSON_AddStringToObject(obj, "name", p->name ? p->name : "");
    cJSON_AddStringToObject(obj, "detail", p->detail ? p->detail : "");
    cJSON_AddStringToObject(obj, "name_msg_id", p->name_msg_id ? p->name_msg_id : "");
    cJSON_AddStringToObject(obj, "detail_msg_id", p->detail_msg_id ? p->detail_msg_id : "");
    if (read_ok) {
        cJSON_AddNumberToObject(obj, "value", ap_value_to_client(p->ap, value));
    } else {
        cJSON_AddNullToObject(obj, "value");
    }
    add_ap_default(obj, p);
    cJSON_AddNumberToObject(obj, "min", arctic::advanced_display_value(p->ap, p->min_val));
    cJSON_AddNumberToObject(obj, "max", arctic::advanced_display_value(p->ap, p->max_val));
    cJSON_AddNumberToObject(obj, "step", arctic::advanced_display_step(p->ap));
    const char* display_unit = arctic::advanced_display_unit(p->ap);
    cJSON_AddStringToObject(obj, "unit", display_unit ? display_unit : "");
    cJSON_AddStringToObject(obj, "temperature_kind", ap_temperature_kind_name(p->ap));
    cJSON_AddStringToObject(obj, "category", p->category ? p->category : "");
    cJSON_AddBoolToObject(obj, "read_only", p->read_only);
    cJSON_AddBoolToObject(obj, "is_trigger", p->is_trigger);
    cJSON_AddBoolToObject(obj, "writable", writable);
    add_ap_enum_options(obj, p);
    add_ap_sign_flag(obj, p, read_ok, value);
    return obj;
}

// GET /api/heatpump/advanced - List all advanced (AP) parameters (verified regs only)
static esp_err_t heatpump_advanced_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    bool connected = arctic::isConnected();
    
    // Streamed one parameter at a time; see build_ap_json() for why the whole
    // document is never held as a single cJSON tree (#234).
    char head[96];
    int hn = snprintf(head, sizeof(head), "{\"connected\":%s,\"demo_mode\":%s,\"params\":{",
                      connected ? "true" : "false",
                      arctic::isDemoMode() ? "true" : "false");
    if (!send_chunk(req, head, hn)) return ESP_OK;
    
    // Iterate by display category (mirrors the Tab5 Control screen ordering),
    // skipping parameters whose register has not been change-and-capture verified.
    const size_t ncat = arctic::advanced_category_count();
    const size_t nparam = arctic::advanced_param_count();
    bool first = true;
    for (size_t c = 0; c < ncat; c++) {
        const char* cat = arctic::advanced_category_at(c);
        for (size_t i = 0; i < nparam; i++) {
            const arctic::AdvancedParam* p = arctic::advanced_param_at(i);
            if (!p || !cat) continue;
            if (strcmp(p->category, cat) != 0) continue;
            if (!arctic::advanced_param_reg_known(p->ap)) continue;  // hide unverified
            int16_t value = 0;
            bool read_ok = advanced_param_read(p->ap, &value);

            char key[8];
            cJSON* obj = build_ap_json(p, read_ok, value, key, sizeof(key));
            if (!obj) continue;
            char* obj_str = cJSON_PrintUnformatted(obj);
            cJSON_Delete(obj);
            if (!obj_str) continue;

            char sep[16];
            int sn = snprintf(sep, sizeof(sep), "%s\"%s\":", first ? "" : ",", key);
            bool ok = send_chunk(req, sep, sn) && send_chunk(req, obj_str, strlen(obj_str));
            free(obj_str);
            if (!ok) return ESP_OK;
            first = false;
        }
    }
    
    send_chunk(req, "}}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    
    return ESP_OK;
}

// GET /api/heatpump/advanced/:ap - Get single AP parameter (accepts "AP13" or "13")
static esp_err_t heatpump_advanced_single_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Extract AP id from URI (after /api/heatpump/advanced/)
    const char* uri = req->uri;
    const char* id = uri + strlen("/api/heatpump/advanced/");
    
    if (!id || strlen(id) == 0) {
        send_json_error(req, "404 Not Found", "AP number required");
        return ESP_OK;
    }
    if (id[0] == 'A' || id[0] == 'a') id++;  // tolerate "AP13" prefix
    if (id[0] == 'P' || id[0] == 'p') id++;
    
    char* endptr;
    long ap_long = strtol(id, &endptr, 10);
    if (endptr == id || ap_long < 0 || ap_long > 255) {
        send_json_error(req, "404 Not Found", "Invalid advanced parameter");
        return ESP_OK;
    }
    
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup((uint8_t)ap_long);
    if (!p || !arctic::advanced_param_reg_known(p->ap)) {
        send_json_error(req, "404 Not Found", "Unknown advanced parameter");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    int16_t value = 0;
    bool read_ok = advanced_param_read(p->ap, &value);
    
    cJSON* root = cJSON_CreateObject();
    char key[8];
    snprintf(key, sizeof(key), "AP%u", (unsigned)p->ap);
    const bool writable = arctic::advanced_param_reg_known(p->ap) && !p->needs_sim_confirm &&
                          !p->read_only && !p->is_trigger;
    cJSON_AddNumberToObject(root, "ap", p->ap);
    cJSON_AddStringToObject(root, "key", key);
    cJSON_AddStringToObject(root, "name", p->name ? p->name : "");
    cJSON_AddStringToObject(root, "detail", p->detail ? p->detail : "");
    cJSON_AddStringToObject(root, "name_msg_id", p->name_msg_id ? p->name_msg_id : "");
    cJSON_AddStringToObject(root, "detail_msg_id", p->detail_msg_id ? p->detail_msg_id : "");
    cJSON_AddStringToObject(root, "category", p->category ? p->category : "");
    add_ap_default(root, p);
    cJSON_AddNumberToObject(root, "min", arctic::advanced_display_value(p->ap, p->min_val));
    cJSON_AddNumberToObject(root, "max", arctic::advanced_display_value(p->ap, p->max_val));
    cJSON_AddNumberToObject(root, "step", arctic::advanced_display_step(p->ap));
    const char* display_unit = arctic::advanced_display_unit(p->ap);
    cJSON_AddStringToObject(root, "unit", display_unit ? display_unit : "");
    cJSON_AddStringToObject(root, "temperature_kind", ap_temperature_kind_name(p->ap));
    cJSON_AddBoolToObject(root, "read_only", p->read_only);
    cJSON_AddBoolToObject(root, "is_trigger", p->is_trigger);
    cJSON_AddBoolToObject(root, "writable", writable);
    add_ap_enum_options(root, p);
    add_ap_sign_flag(root, p, read_ok, value);
    if (read_ok) {
        cJSON_AddNumberToObject(root, "value", ap_value_to_client(p->ap, value));
    } else {
        cJSON_AddNullToObject(root, "value");
    }
    cJSON_AddBoolToObject(root, "connected", arctic::isConnected());
    cJSON_AddBoolToObject(root, "demo_mode", arctic::isDemoMode());
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// PUT /api/heatpump/advanced/:ap - Set single AP parameter (accepts "AP13" or "13")
// Body: just the integer value (e.g., "25" or "-5")
static esp_err_t heatpump_advanced_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Check connection (demo mode reports connected via getState)
    if (!arctic::isConnected()) {
        send_json_error(req, "503 Service Unavailable", "Heat pump not connected");
        return ESP_OK;
    }
    
    // Extract AP id from URI
    const char* uri = req->uri;
    const char* id = uri + strlen("/api/heatpump/advanced/");
    
    if (!id || strlen(id) == 0) {
        send_json_error(req, "400 Bad Request", "AP number required");
        return ESP_OK;
    }
    if (id[0] == 'A' || id[0] == 'a') id++;  // tolerate "AP13" prefix
    if (id[0] == 'P' || id[0] == 'p') id++;
    
    char* ap_endptr;
    long ap_long = strtol(id, &ap_endptr, 10);
    if (ap_endptr == id || ap_long < 0 || ap_long > 255) {
        send_json_error(req, "400 Bad Request", "Invalid AP number");
        return ESP_OK;
    }
    uint8_t ap = (uint8_t)ap_long;
    
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup(ap);
    if (!p || !arctic::advanced_param_reg_known(p->ap)) {
        send_json_error(req, "404 Not Found", "Unknown advanced parameter");
        return ESP_OK;
    }
    
    // Read request body - plain integer, or {"flag":bool,"magnitude":n} for
    // sign-flag params.
    char body[96];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';

    const char* b = body;
    while (*b == ' ' || *b == '\t' || *b == '\n' || *b == '\r') b++;
    long val_long = 0;
    if (*b == '{') {
        if (!arctic::advanced_sign_flag(ap)) {
            send_json_error(req, "400 Bad Request", "Invalid integer value");
            return ESP_OK;
        }
        cJSON* j = cJSON_Parse(b);
        const cJSON* jf = j ? cJSON_GetObjectItem(j, "flag") : nullptr;
        const cJSON* jm = j ? cJSON_GetObjectItem(j, "magnitude") : nullptr;
        if (!cJSON_IsBool(jf) || !cJSON_IsNumber(jm) ||
            jm->valuedouble != (double)(long)jm->valuedouble) {
            cJSON_Delete(j);
            send_json_error(req, "400 Bad Request", "Expected {\"flag\":bool,\"magnitude\":integer}");
            return ESP_OK;
        }
        const bool flag = cJSON_IsTrue(jf);
        const double mag_d = jm->valuedouble;
        cJSON_Delete(j);
        int16_t joined = 0;
        arctic::AdvWriteResult jr = arctic::AdvWriteResult::OUT_OF_RANGE;
        if (mag_d >= -32768 && mag_d <= 32767) {
            jr = arctic::advanced_sign_join(ap, flag, (int16_t)mag_d, &joined);
        }
        if (jr != arctic::AdvWriteResult::OK) {
            send_json_error(req, "400 Bad Request", arctic::adv_write_result_name(jr));
            return ESP_OK;
        }
        val_long = joined;
    } else {
        char* endptr;
        val_long = strtol(b, &endptr, 10);
        while (*endptr == ' ' || *endptr == '\t' || *endptr == '\n' || *endptr == '\r') endptr++;
        if (endptr == b || *endptr != '\0') {
            send_json_error(req, "400 Bad Request", "Invalid integer value");
            return ESP_OK;
        }
    }
    
    int16_t value = (int16_t)val_long;
    
    // Passive (LISTEN) mode sends nothing: refuse up front (#433).
    if (!arctic::controlWritesAvailable()) {
        send_json_error(req, "409 Conflict", WRITE_UNAVAILABLE_MESSAGE);
        return ESP_OK;
    }

    // Write through the arctic-macon guardrail (validates range/enum, confirmed
    // register, and write-lock) so we never blind-write an unverified/locked reg.
    // For enum ("choice") params the body carries an opaque option id, not a
    // wire value; the library maps the id to a wire code behind advanced_param_write_option.
    bool bus_ok = false;
    arctic::AdvWriteResult r;
    if (arctic::advanced_enum_option_count(ap) > 0) {
        if (val_long < 0) {
            send_json_error(req, "400 Bad Request",
                arctic::adv_write_result_name(arctic::AdvWriteResult::NOT_IN_ENUM));
            return ESP_OK;
        }
        r = advanced_param_write_option(ap, (size_t)val_long, &bus_ok);
    } else {
        r = advanced_param_write(ap, value, &bus_ok);
    }
    if (r != arctic::AdvWriteResult::OK) {
        send_json_error(req, "400 Bad Request", arctic::adv_write_result_name(r));
        return ESP_OK;
    }
    
    // A refusal is an error status, never 200 + success:false (#433).
    if (!bus_ok) {
        send_json_error(req, "502 Bad Gateway", WRITE_REJECTED_MESSAGE);
        return ESP_OK;
    }

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", bus_ok);
    cJSON_AddNumberToObject(resp, "ap", ap);
    cJSON_AddNumberToObject(resp, "value", value);
    cJSON_AddBoolToObject(resp, "demo_mode", arctic::isDemoMode());
    
    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);
    
    return ESP_OK;
}

// ---- Heat output & COP settings (/api/performance/...) ----

static const char* const kPerfSlotKeys[perf::kSlotCount] = {"supply", "return"};

static double perf_scale_value(int8_t scale_exp)
{
    double v = 1.0;
    for (int8_t i = 0; i > scale_exp; i--) v /= 10.0;
    return v;
}

static void perf_rom_hex(const uint8_t rom[perf::kRomLen], char out[17])
{
    static const char* kHex = "0123456789ABCDEF";
    for (size_t i = 0; i < perf::kRomLen; i++) {
        out[i * 2] = kHex[rom[i] >> 4];
        out[i * 2 + 1] = kHex[rom[i] & 0x0F];
    }
    out[16] = '\0';
}

static double perf_round2(float c)
{
    return (double)lround((double)c * 100.0) / 100.0;
}

static cJSON* perf_sensor_json(const perf::SensorConfig& s)
{
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source", perf::source_name(s.source));
    cJSON_AddStringToObject(o, "host", s.host);
    cJSON_AddNumberToObject(o, "port", s.port);
    cJSON_AddNumberToObject(o, "unit_id", s.unit_id);
    cJSON_AddNumberToObject(o, "register", s.address);
    cJSON_AddStringToObject(o, "register_type", perf::register_type_name(s.reg_type));
    cJSON_AddStringToObject(o, "object_type", perf::bacnet_object_type_name(s.bacnet_type));
    if (s.bacnet_instance == perf::kBacnetUnsetInstance) {
        cJSON_AddNullToObject(o, "object_instance");
    } else {
        cJSON_AddNumberToObject(o, "object_instance", (double)s.bacnet_instance);
    }
    if (s.bacnet_device_known) {
        cJSON_AddNumberToObject(o, "device_instance", (double)s.bacnet_device_instance);
    } else {
        cJSON_AddNullToObject(o, "device_instance");
    }
    if (s.bacnet_device_name[0]) {
        cJSON_AddStringToObject(o, "device_name", s.bacnet_device_name);
    } else {
        cJSON_AddNullToObject(o, "device_name");
    }
    if (s.bacnet_object_name[0]) {
        cJSON_AddStringToObject(o, "object_name", s.bacnet_object_name);
    } else {
        cJSON_AddNullToObject(o, "object_name");
    }
    cJSON_AddStringToObject(o, "value_type", perf::value_type_name(s.value_type));
    cJSON_AddNumberToObject(o, "scale", perf_scale_value(s.scale_exp));
    cJSON_AddStringToObject(o, "no_reading", perf::no_reading_name(s.no_reading));
    if (s.rom_known) {
        char hex[17];
        perf_rom_hex(s.rom, hex);
        cJSON_AddStringToObject(o, "rom_id", hex);
    } else {
        cJSON_AddNullToObject(o, "rom_id");
    }
    return o;
}

// Merge the fields present in `o` into `s`. Returns the offending field name,
// or nullptr when everything present parsed. Range checks are left to
// perf::validate_sensor().
static const char* perf_sensor_merge(const cJSON* o, perf::SensorConfig* s)
{
    if (!cJSON_IsObject(o)) return "sensor";
    const cJSON* v;
    if ((v = cJSON_GetObjectItem(o, "source"))) {
        perf::SensorSource old = s->source;
        if (!cJSON_IsString(v) || !perf::parse_source(v->valuestring, &s->source)) return "source";
        if (old != s->source) {
            if (s->source == perf::SensorSource::BacnetIp) {
                s->port = perf::kDefaultBacnetPort;
            } else if (s->source == perf::SensorSource::ModbusTcp) {
                s->port = perf::kDefaultPort;
            }
        }
    }
    if ((v = cJSON_GetObjectItem(o, "host"))) {
        if (!cJSON_IsString(v) || strlen(v->valuestring) >= perf::kHostMax) return "host";
        strlcpy(s->host, v->valuestring, sizeof(s->host));
    }
    if ((v = cJSON_GetObjectItem(o, "port"))) {
        if (!cJSON_IsNumber(v) || v->valuedouble < 1 || v->valuedouble > 65535 ||
            v->valuedouble != (double)(long)v->valuedouble) return "port";
        s->port = (uint16_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(o, "unit_id"))) {
        if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 255 ||
            v->valuedouble != (double)(long)v->valuedouble) return "unit_id";
        s->unit_id = (uint8_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(o, "register"))) {
        if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 65535 ||
            v->valuedouble != (double)(long)v->valuedouble) return "register";
        s->address = (uint16_t)v->valuedouble;
    }
    if ((v = cJSON_GetObjectItem(o, "register_type"))) {
        if (!cJSON_IsString(v) || !perf::parse_register_type(v->valuestring, &s->reg_type))
            return "register_type";
    }
    if ((v = cJSON_GetObjectItem(o, "object_type"))) {
        if (!cJSON_IsString(v) || !perf::parse_bacnet_object_type(v->valuestring, &s->bacnet_type))
            return "object_type";
    }
    if ((v = cJSON_GetObjectItem(o, "object_instance"))) {
        if (cJSON_IsNull(v)) {
            s->bacnet_instance = perf::kBacnetUnsetInstance;
        } else if (!cJSON_IsNumber(v) || v->valuedouble < 0 ||
            v->valuedouble > (double)perf::kBacnetInstanceMax ||
            v->valuedouble != (double)(long)v->valuedouble) {
            return "object_instance";
        } else {
            s->bacnet_instance = (uint32_t)v->valuedouble;
        }
    }
    if ((v = cJSON_GetObjectItem(o, "device_instance"))) {
        if (cJSON_IsNull(v)) {
            s->bacnet_device_known = false;
            s->bacnet_device_instance = perf::kBacnetDeviceWildcard;
        } else if (!cJSON_IsNumber(v) || v->valuedouble < 0 ||
                   v->valuedouble > (double)perf::kBacnetInstanceMax ||
                   v->valuedouble != (double)(long)v->valuedouble) {
            return "device_instance";
        } else {
            s->bacnet_device_known = true;
            s->bacnet_device_instance = (uint32_t)v->valuedouble;
        }
    }
    if ((v = cJSON_GetObjectItem(o, "device_name"))) {
        if (cJSON_IsNull(v)) {
            s->bacnet_device_name[0] = '\0';
        } else if (!cJSON_IsString(v) || strlen(v->valuestring) >= perf::kBacnetDeviceNameMax) {
            return "device_name";
        } else {
            strlcpy(s->bacnet_device_name, v->valuestring, sizeof(s->bacnet_device_name));
        }
    }
    if ((v = cJSON_GetObjectItem(o, "object_name"))) {
        if (cJSON_IsNull(v)) {
            s->bacnet_object_name[0] = '\0';
        } else if (!cJSON_IsString(v)) {
            return "object_name";
        } else {
            strlcpy(s->bacnet_object_name, v->valuestring, sizeof(s->bacnet_object_name));
        }
    }
    if ((v = cJSON_GetObjectItem(o, "rom_id"))) {
        if (cJSON_IsNull(v)) {
            s->rom_known = false;
            memset(s->rom, 0, sizeof(s->rom));
        } else if (!cJSON_IsString(v) || strlen(v->valuestring) != 16) {
            return "rom_id";
        } else {
            for (size_t i = 0; i < perf::kRomLen; ++i) {
                char hi = v->valuestring[2 * i];
                char lo = v->valuestring[2 * i + 1];
                auto nib = [](char c, uint8_t* out) -> bool {
                    if (c >= '0' && c <= '9') { *out = (uint8_t)(c - '0'); return true; }
                    if (c >= 'a' && c <= 'f') { *out = (uint8_t)(c - 'a' + 10); return true; }
                    if (c >= 'A' && c <= 'F') { *out = (uint8_t)(c - 'A' + 10); return true; }
                    return false;
                };
                uint8_t h = 0, l = 0;
                if (!nib(hi, &h) || !nib(lo, &l)) return "rom_id";
                s->rom[i] = (uint8_t)((h << 4) | l);
            }
            s->rom_known = true;
        }
    }
    if ((v = cJSON_GetObjectItem(o, "value_type"))) {
        if (!cJSON_IsString(v) || !perf::parse_value_type(v->valuestring, &s->value_type))
            return "value_type";
    }
    if ((v = cJSON_GetObjectItem(o, "scale"))) {
        if (!cJSON_IsNumber(v)) return "scale";
        bool found = false;
        for (int8_t e = 0; e >= -3; e--) {
            double want = perf_scale_value(e);
            if (fabs(v->valuedouble - want) <= want * 1e-6) {
                s->scale_exp = e;
                found = true;
                break;
            }
        }
        if (!found) return "scale";
    }
    if ((v = cJSON_GetObjectItem(o, "no_reading"))) {
        if (!cJSON_IsString(v) || !perf::parse_no_reading(v->valuestring, &s->no_reading))
            return "no_reading";
    }
    return nullptr;
}

static void send_perf_invalid(httpd_req_t* req, const char* field)
{
    httpd_resp_set_status(req, "400 Bad Request");
    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", "Invalid value");
    cJSON_AddStringToObject(root, "field", field);
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
}

// Reads a JSON body of at most `max` bytes. Sends the error itself and
// returns nullptr on failure.
static cJSON* perf_read_json_body(httpd_req_t* req, size_t max)
{
    if (req->content_len == 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return nullptr;
    }
    if (req->content_len > max) {
        send_json_error(req, "413 Payload Too Large", "Request body too large");
        return nullptr;
    }
    char* body = (char*)malloc(req->content_len + 1);
    if (!body) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return nullptr;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            free(body);
            send_json_error(req, "400 Bad Request", "Incomplete request body");
            return nullptr;
        }
        got += (size_t)r;
    }
    body[got] = '\0';
    cJSON* root = cJSON_Parse(body);
    free(body);
    if (!root) send_json_error(req, "400 Bad Request", "Invalid JSON");
    return root;
}

// ---- Diagnostic endpoints: bounded body read ----
//
// perf_read_json_body() retries socket timeouts forever, so a client that
// sends headers and part of a body could hold the server thread. The
// diagnostic handlers bound the whole body read instead: short per-recv
// timeouts and kDiagBodyTotalUs in total. An incomplete body gets 408/400 and
// the handler returns ESP_FAIL so the server closes the session.

static constexpr int64_t kDiagBodyTotalUs = 3000 * 1000;
static constexpr int kDiagBodyRecvMs = 500;

static void diag_set_rcvtimeo(httpd_req_t* req, int ms)
{
    const int fd = httpd_req_to_sockfd(req);
    if (fd < 0) return;
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

// Largest rejected body (401/413) still read and discarded before replying.
static constexpr size_t kDiagDrainMax = 4096;

// Read and discard a request body (at most `max` bytes, same 3 s bound as
// diag_read_json_body). True when the whole body was consumed: the session
// can then stay open, so the client reliably gets the reply. Closing with
// unread bytes makes lwIP send a RST that can destroy the 401/413 in flight.
static bool diag_drain_body(httpd_req_t* req, size_t max)
{
    if (req->content_len == 0) return true;
    if (req->content_len > max) return false;
    char buf[128];
    const int64_t deadline = esp_timer_get_time() + kDiagBodyTotalUs;
    diag_set_rcvtimeo(req, kDiagBodyRecvMs);
    size_t got = 0;
    while (got < req->content_len && esp_timer_get_time() < deadline) {
        const size_t want = req->content_len - got;
        const int r = httpd_req_recv(req, buf, want < sizeof(buf) ? want : sizeof(buf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    diag_set_rcvtimeo(req, API_RECV_TIMEOUT * 1000);
    return raw_write_diag::body_verdict(got, req->content_len, esp_timer_get_time(), deadline) ==
           raw_write_diag::BodyVerdict::Ok;
}

// Returns ESP_OK with *out set (parsed body, or nullptr after a 400/413 the
// caller just returns ESP_OK for), or ESP_FAIL after a 408/400 for a body that
// did not arrive in time (the caller returns ESP_FAIL to close the session).
static esp_err_t diag_read_json_body(httpd_req_t* req, size_t max, cJSON** out)
{
    *out = nullptr;
    if (req->content_len == 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    if (req->content_len > max) {
        // Discard a moderately sized body (bounded) so the 413 is not lost to
        // a TCP reset; a huge or slow one closes the session unread.
        const bool drained = diag_drain_body(req, kDiagDrainMax);
        send_json_error(req, "413 Payload Too Large", "Request body too large");
        return drained ? ESP_OK : ESP_FAIL;
    }
    char body[160];
    const int64_t deadline = esp_timer_get_time() + kDiagBodyTotalUs;
    diag_set_rcvtimeo(req, kDiagBodyRecvMs);
    size_t got = 0;
    while (got < req->content_len) {
        if (esp_timer_get_time() >= deadline) break;
        const int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    diag_set_rcvtimeo(req, API_RECV_TIMEOUT * 1000);
    // Absolute bound, checked again after the last recv (a recv may end past it).
    const raw_write_diag::BodyVerdict verdict =
        raw_write_diag::body_verdict(got, req->content_len, esp_timer_get_time(), deadline);
    if (verdict != raw_write_diag::BodyVerdict::Ok) {
        const bool late = verdict == raw_write_diag::BodyVerdict::Timeout;
        ESP_LOGW(TAG, "%s: body incomplete or late (%u/%u bytes%s), closing", req->uri, (unsigned)got,
                 (unsigned)req->content_len, late ? ", timed out" : "");
        if (late) send_json_error(req, "408 Request Timeout", "Request body not received in time");
        else send_json_error(req, "400 Bad Request", "Incomplete request body");
        return ESP_FAIL;
    }
    body[got] = '\0';
    *out = cJSON_Parse(body);
    if (!*out) send_json_error(req, "400 Bad Request", "Invalid JSON");
    return ESP_OK;
}

// The diag bodies are closed objects (openapi additionalProperties: false):
// a non-object body or any key outside `allowed` gets a 400 before anything
// is checked or written. Returns true after sending that 400.
static bool diag_reject_unknown_keys(httpd_req_t* req, const cJSON* root,
                                     const char* const* allowed, size_t n)
{
    if (!cJSON_IsObject(root)) {
        send_json_error(req, "400 Bad Request", "Request body must be a JSON object");
        return true;
    }
    for (const cJSON* it = root->child; it != nullptr; it = it->next) {
        bool ok = false;
        for (size_t i = 0; i < n && !ok; ++i) ok = it->string && strcmp(it->string, allowed[i]) == 0;
        if (!ok) {
            send_json_error(req, "400 Bad Request", "Unknown field in request body");
            return true;
        }
    }
    return false;
}

// ---- PUT /api/heatpump/raw-write (diagnostic single-register write) ----
//
// Validation, the worker-slot reservation, the bus write and the event run on
// the server thread: the event log writes flash synchronously, which needs an
// internal-RAM stack, and a bus write waits at most one in-flight poll
// transaction (as setpoint writes do). The slot is reserved BEFORE the write,
// so a 503 means nothing was written. The ~2 s wait for a fresh poll of the
// register's window and the re-read run on the slow_req worker, with the
// result in a per-request heap struct. One write at a time.

namespace {
struct RawWritePending {
    uint16_t addr;
    uint8_t value;
    bool before_known;
    uint16_t before;
    arctic::MaconResult result;
    uint32_t window_ok_at_write;
    int64_t written_us;
};
// True from the claim until the request is finished or dropped (no expiry).
std::atomic<bool> s_raw_write_busy{false};
}  // namespace

static uint32_t raw_write_window_ok(uint16_t addr)
{
    return macon_master::get_bus_stats().window_ok[macon_master::window_for_addr(addr)];
}

static void raw_write_release(void* ctx)
{
    free(ctx);
    s_raw_write_busy.store(false);
}

static esp_err_t heatpump_raw_write_finish(httpd_req_t* req)
{
    RawWritePending* pp = static_cast<RawWritePending*>(slow_request_ctx());
    if (pp == nullptr) {  // not reachable: the handler always commits a ctx
        send_json_error(req, "500 Internal Server Error", "Lost request state");
        return ESP_OK;
    }
    const RawWritePending p = *pp;
    // The claim (s_raw_write_busy) stays held until the read-back snapshot
    // below, so an overlapping raw-write gets 409 instead of changing the
    // register under this request's `after`.

    // `after` only from a poll of the register's window that ran after the
    // write: wait >= 2 s for one, at most 3 s.
    bool refreshed = false;
    if (p.result == arctic::MaconResult::Ok) {
        for (;;) {
            const int64_t waited = esp_timer_get_time() - p.written_us;
            const uint32_t now_ok = raw_write_window_ok(p.addr);
            if (slow_request_aborting() ||
                raw_write_diag::readback_done(waited, now_ok, p.window_ok_at_write)) {
                refreshed = raw_write_diag::readback_refreshed(now_ok, p.window_ok_at_write);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    uint16_t after = 0;
    const bool after_known = refreshed && arctic::getRawRegister(p.addr, &after);
    raw_write_release(pp);  // snapshot taken: the next write may start

    char body[128];
    char before_s[8], after_s[8];
    if (p.before_known) snprintf(before_s, sizeof(before_s), "%u", (unsigned)(p.before & 0xFF));
    else snprintf(before_s, sizeof(before_s), "null");
    if (after_known) snprintf(after_s, sizeof(after_s), "%u", (unsigned)(after & 0xFF));
    else snprintf(after_s, sizeof(after_s), "null");
    snprintf(body, sizeof(body),
             "{\"addr\":%u,\"before\":%s,\"written\":%u,\"ack\":%s,\"after\":%s}",
             (unsigned)p.addr, before_s, (unsigned)p.value,
             p.result == arctic::MaconResult::Ok ? "true" : "false", after_s);
    set_json_content_type(req);
    return httpd_resp_sendstr(req, body);
}

static esp_err_t heatpump_raw_write_handler(httpd_req_t* req)
{
    if (slow_request_on_worker()) {
        return heatpump_raw_write_finish(req);
    }
    if (!check_api_auth(req)) {
        // Consume a small body first (bounded), then answer. A large, late or
        // partial body closes the session instead of an unbounded drain.
        const bool drained = diag_drain_body(req, kDiagDrainMax);
        send_json_error(req, "401 Unauthorized", "API key required");
        return raw_write_diag::close_after_reject(req->content_len, drained) ? ESP_FAIL : ESP_OK;
    }
    cJSON* root = nullptr;
    if (diag_read_json_body(req, 128, &root) != ESP_OK) return ESP_FAIL;
    if (!root) return ESP_OK;
    static const char* const kRawWriteKeys[] = {"addr", "value"};
    if (diag_reject_unknown_keys(req, root, kRawWriteKeys, 2)) {
        cJSON_Delete(root);
        return ESP_OK;
    }
    const cJSON* a = cJSON_GetObjectItem(root, "addr");
    const cJSON* v = cJSON_GetObjectItem(root, "value");
    uint16_t addr = 0;
    uint8_t value = 0;
    const char* bad = raw_write_diag::validate(cJSON_IsNumber(a), cJSON_IsNumber(a) ? a->valuedouble : 0,
                                               cJSON_IsNumber(v), cJSON_IsNumber(v) ? v->valuedouble : 0,
                                               &addr, &value);
    cJSON_Delete(root);
    if (bad) {
        send_json_error(req, "400 Bad Request", bad);
        return ESP_OK;
    }
    if (!macon_master::is_active()) {
        send_json_error(req, "409 Conflict", "Register writes need the controller to be the bus master");
        return ESP_OK;
    }
    if (macon_master::tx_paused()) {
        send_json_error(req, "409 Conflict", "Bus TX is paused (pause-polling)");
        return ESP_OK;
    }
    bool idle = false;
    if (!s_raw_write_busy.compare_exchange_strong(idle, true)) {
        send_json_error(req, "409 Conflict", "Another register write is in progress");
        return ESP_OK;
    }
    RawWritePending* p = static_cast<RawWritePending*>(calloc(1, sizeof(RawWritePending)));
    if (p == nullptr) {
        s_raw_write_busy.store(false);
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    // Reserve the worker slot first: on failure it has sent 503 and nothing
    // is written.
    slow_request_ticket_t ticket;
    if (!slow_request_reserve(req, &ticket)) {
        raw_write_release(p);
        return ESP_OK;
    }
    // From here the response is sent by the worker on the async copy.
    p->addr = addr;
    p->value = value;
    p->before_known = macon_master::get_bus_stats().has_last_ok &&
                      arctic::getRawRegister(addr, &p->before);
    p->window_ok_at_write = 0;
    // A pause that started after the check above makes this WriteFailed with
    // nothing sent (the pause is re-checked under the bus mutex).
    p->result = macon_master::write_register(addr, value, &p->window_ok_at_write);
    p->written_us = esp_timer_get_time();
    event_log_record(EVENT_PARAM_CHANGED,
                     raw_write_diag::event_payload(addr, p->before_known, (uint8_t)p->before, value,
                                                   (unsigned)p->result));
    ESP_LOGW(TAG, "raw-write @%u: before=%d written=%u result=%s", (unsigned)addr,
             p->before_known ? (int)(p->before & 0xFF) : -1, (unsigned)value,
             raw_write_diag::result_key((unsigned)p->result));
    slow_request_commit(&ticket, heatpump_raw_write_handler, p, raw_write_release);
    return ESP_OK;
}

// ---- PUT /api/heatpump/diag/pause-polling (diagnostic bus TX pause) ----
//
// Installs a RAM-only deadline under the bus mutex; the master poll task
// checks it under the same mutex before every transaction and resumes (and
// logs the resume) on its own when it passes. A call while paused may shorten
// the pause but never extend it (409), so one pause never exceeds 300 s.
static esp_err_t heatpump_pause_polling_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        // Consume a small body first (bounded), then answer. A large, late or
        // partial body closes the session instead of an unbounded drain.
        const bool drained = diag_drain_body(req, kDiagDrainMax);
        send_json_error(req, "401 Unauthorized", "API key required");
        return raw_write_diag::close_after_reject(req->content_len, drained) ? ESP_FAIL : ESP_OK;
    }
    cJSON* root = nullptr;
    if (diag_read_json_body(req, 64, &root) != ESP_OK) return ESP_FAIL;
    if (!root) return ESP_OK;
    static const char* const kPauseKeys[] = {"seconds"};
    if (diag_reject_unknown_keys(req, root, kPauseKeys, 1)) {
        cJSON_Delete(root);
        return ESP_OK;
    }
    const cJSON* s = cJSON_GetObjectItem(root, "seconds");
    uint32_t seconds = 0;
    const char* bad = raw_write_diag::validate_pause(cJSON_IsNumber(s),
                                                     cJSON_IsNumber(s) ? s->valuedouble : 0,
                                                     &seconds);
    cJSON_Delete(root);
    if (bad) {
        send_json_error(req, "400 Bad Request", bad);
        return ESP_OK;
    }
    if (!macon_master::is_active()) {
        send_json_error(req, "409 Conflict", "Pausing needs the controller to be the bus master");
        return ESP_OK;
    }
    int64_t until_us = 0;
    const macon_master::PauseResult r = macon_master::pause_tx(seconds, &until_us);
    if (r == macon_master::PauseResult::NotActive) {
        send_json_error(req, "409 Conflict", "Pausing needs the controller to be the bus master");
        return ESP_OK;
    }
    if (r == macon_master::PauseResult::NotResumed) {
        send_json_error(req, "409 Conflict", "Previous pause has not resumed polling yet; retry shortly");
        return ESP_OK;
    }
    if (r == macon_master::PauseResult::WouldExtend) {
        send_json_error(req, "409 Conflict", "Would extend an active pause (it can only be shortened)");
        return ESP_OK;
    }
    event_log_record(EVENT_PARAM_CHANGED, raw_write_diag::pause_payload(seconds));
    ESP_LOGW(TAG, "pause-polling: bus TX paused for %u s (%s)", (unsigned)seconds,
             r == macon_master::PauseResult::Shortened ? "shortened" : "new");

    const time_t now_unix = time(nullptr);
    char resume_s[24];
    if (now_unix > 1700000000) {  // clock is set
        snprintf(resume_s, sizeof(resume_s), "%lld", (long long)now_unix + seconds);
    } else {
        snprintf(resume_s, sizeof(resume_s), "null");
    }
    char body[160];
    snprintf(body, sizeof(body),
             "{\"seconds\":%u,\"deadline_uptime_ms\":%lld,\"resume_at\":%s}",
             (unsigned)seconds, (long long)(until_us / 1000), resume_s);
    set_json_content_type(req);
    return httpd_resp_sendstr(req, body);
}

static cJSON* perf_config_json(void)
{
    const perf::Settings s = ext_temp::settings();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "flow_lpm", s.flow_lpm_x10 / 10.0);
    cJSON_AddStringToObject(root, "fluid", perf::fluid_name(s.fluid));
    cJSON_AddNumberToObject(root, "glycol_pct", s.glycol_pct);
    cJSON* sensors = cJSON_AddObjectToObject(root, "sensors");
    for (int i = 0; i < perf::kSlotCount; i++) {
        cJSON_AddItemToObject(sensors, kPerfSlotKeys[i], perf_sensor_json(s.sensors[i]));
    }

    cJSON* limits = cJSON_AddObjectToObject(root, "limits");
    cJSON_AddNumberToObject(limits, "flow_min_lpm", perf::kFlowMinX10 / 10.0);
    cJSON_AddNumberToObject(limits, "flow_max_lpm", perf::kFlowMaxX10 / 10.0);
    cJSON_AddNumberToObject(limits, "glycol_max_pct", arctic::kGlycolPctMax);
    cJSON_AddNumberToObject(limits, "glycol_step_pct", perf::kGlycolStep);

    // Live view: where the estimate's temperatures come from right now, and
    // the latest reading of each external sensor.
    const arctic::HeatPumpState hp = arctic::getState();
    cJSON* st = cJSON_AddObjectToObject(root, "status");
    cJSON_AddStringToObject(st, "source", hp.perf_external ? "external" : "heat_pump");
    cJSON_AddBoolToObject(st, "fallback", hp.perf_fallback);
    cJSON_AddBoolToObject(st, "pending", hp.perf_pending);
    cJSON_AddBoolToObject(st, "settling", hp.perf_settling);
    if (hp.cop_valid) {
        cJSON_AddNumberToObject(st, "heat_out", hp.thermal_w);
        cJSON_AddNumberToObject(st, "cop", hp.cop_x100 / 100.0);
    } else {
        cJSON_AddNullToObject(st, "heat_out");
        cJSON_AddNullToObject(st, "cop");
    }
    ext_temp::SlotStatus slots[perf::kSlotCount];
    ext_temp::slot_status(slots);
    cJSON* ss = cJSON_AddObjectToObject(st, "sensors");
    for (int i = 0; i < perf::kSlotCount; i++) {
        cJSON* o = cJSON_AddObjectToObject(ss, kPerfSlotKeys[i]);
        cJSON_AddBoolToObject(o, "configured", slots[i].configured);
        if (slots[i].has_reading) {
            cJSON_AddNumberToObject(o, "celsius", perf_round2(slots[i].celsius));
            cJSON_AddNumberToObject(o, "age_s", slots[i].age_s);
        } else {
            cJSON_AddNullToObject(o, "celsius");
            cJSON_AddNullToObject(o, "age_s");
        }
        cJSON_AddStringToObject(o, "error", ext_temp::error_name(slots[i].error));
        if (slots[i].object_name[0]) {
            cJSON_AddStringToObject(o, "object_name", slots[i].object_name);
        }
        if (slots[i].rom_hex[0]) {
            cJSON_AddStringToObject(o, "rom_id", slots[i].rom_hex);
        }
        if (slots[i].error == ext_temp::Error::Exception ||
            slots[i].error == ext_temp::Error::Rejected) {
            cJSON_AddNumberToObject(o, "exception", slots[i].exception);
            if (slots[i].error_class) cJSON_AddNumberToObject(o, "error_class", slots[i].error_class);
        }
    }
    return root;
}

static void send_perf_config(httpd_req_t* req)
{
    set_json_content_type(req);
    cJSON* root = perf_config_json();
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
}

// GET /api/performance/config
static esp_err_t perf_config_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    send_perf_config(req);
    return ESP_OK;
}

// PUT /api/performance/config - partial update. Any sensor object present
// counts as edited (its learned Thermux sensor ID is forgotten).
static esp_err_t perf_config_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    cJSON* root = perf_read_json_body(req, 2048);
    if (!root) return ESP_OK;

    perf::Settings s = ext_temp::settings();
    bool edited[perf::kSlotCount] = {false, false};
    const char* bad = nullptr;
    bool any = false;
    const cJSON* v;
    if (!cJSON_IsObject(root)) bad = "body";
    if (!bad && (v = cJSON_GetObjectItem(root, "flow_lpm"))) {
        any = true;
        if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 100000) {
            bad = "flow_lpm";
        } else {
            s.flow_lpm_x10 = (uint16_t)lround(v->valuedouble * 10.0);
        }
    }
    if (!bad && (v = cJSON_GetObjectItem(root, "fluid"))) {
        any = true;
        if (!cJSON_IsString(v) || !perf::parse_fluid(v->valuestring, &s.fluid)) bad = "fluid";
    }
    if (!bad && (v = cJSON_GetObjectItem(root, "glycol_pct"))) {
        any = true;
        if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 100 ||
            v->valuedouble != (double)(long)v->valuedouble) {
            bad = "glycol_pct";
        } else {
            s.glycol_pct = (uint8_t)v->valuedouble;
        }
    }
    const cJSON* sensors = bad ? nullptr : cJSON_GetObjectItem(root, "sensors");
    if (sensors) {
        any = true;
        if (!cJSON_IsObject(sensors)) bad = "sensors";
        for (int i = 0; !bad && i < perf::kSlotCount; i++) {
            const cJSON* so = cJSON_GetObjectItem(sensors, kPerfSlotKeys[i]);
            if (!so) continue;
            edited[i] = true;
            bad = perf_sensor_merge(so, &s.sensors[i]);
        }
    }
    cJSON_Delete(root);
    if (bad) {
        send_perf_invalid(req, bad);
        return ESP_OK;
    }
    if (!any) {
        send_json_error(req, "400 Bad Request", "No supported settings supplied");
        return ESP_OK;
    }

    bool saved = false;
    perf::Invalid inv = ext_temp::apply_settings(s, edited, &saved);
    if (inv != perf::Invalid::None) {
        send_perf_invalid(req, perf::invalid_name(inv));
        return ESP_OK;
    }
    if (!saved) {
        send_json_error(req, "500 Internal Server Error", "Unable to save settings");
        return ESP_OK;
    }
    send_perf_config(req);
    return ESP_OK;
}

static const char* perf_thermux_status_name(uint8_t st)
{
    switch ((perf::thermux::ChannelStatus)st) {
        case perf::thermux::ChannelStatus::Ok: return "ok";
        case perf::thermux::ChannelStatus::Unassigned: return "unassigned";
        case perf::thermux::ChannelStatus::Missing: return "missing";
        case perf::thermux::ChannelStatus::ReadError: return "read_error";
        case perf::thermux::ChannelStatus::Stale: return "stale";
    }
    return "unknown";
}

// POST /api/performance/test - read a sensor configuration once, without
// saving it. Body: {"slot": "supply"?, "sensor": {...}}. Fields not given
// come from the saved sensor for `slot`, or from the defaults.
static esp_err_t perf_test_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    cJSON* root = perf_read_json_body(req, 1024);
    if (!root) return ESP_OK;

    perf::SensorConfig cfg = perf::default_sensor();
    const char* bad = cJSON_IsObject(root) ? nullptr : "body";
    const cJSON* slot = bad ? nullptr : cJSON_GetObjectItem(root, "slot");
    if (slot) {
        int idx = -1;
        if (cJSON_IsString(slot)) {
            for (int i = 0; i < perf::kSlotCount; i++) {
                if (strcmp(slot->valuestring, kPerfSlotKeys[i]) == 0) idx = i;
            }
        }
        if (idx < 0) {
            bad = "slot";
        } else {
            cfg = ext_temp::settings().sensors[idx];
        }
    }
    const cJSON* so = bad ? nullptr : cJSON_GetObjectItem(root, "sensor");
    if (so) bad = perf_sensor_merge(so, &cfg);
    cJSON_Delete(root);
    if (bad) {
        send_perf_invalid(req, bad);
        return ESP_OK;
    }
    if (cfg.source == perf::SensorSource::HeatPump) cfg.source = perf::SensorSource::ModbusTcp;
    perf::Invalid inv = perf::validate_sensor(cfg);
    if (inv != perf::Invalid::None) {
        send_perf_invalid(req, perf::invalid_name(inv));
        return ESP_OK;
    }

    // Blocks this (single) httpd task; the worker bounds each step to ~1.5 s.
    ext_temp::TestResult r = {};
    if (!ext_temp::test_blocking(cfg, &r, 8000)) {
        send_json_error(req, "504 Gateway Timeout", "Sensor test did not finish");
        return ESP_OK;
    }
    if (r.error == ext_temp::Error::Busy) {
        send_json_error(req, "409 Conflict", "Another sensor test is running");
        return ESP_OK;
    }

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    const bool ok = r.error == ext_temp::Error::None;
    cJSON_AddBoolToObject(resp, "ok", ok);
    cJSON_AddStringToObject(resp, "error", ext_temp::error_name(r.error));
    cJSON_AddStringToObject(resp, "register_type", perf::register_type_name(r.reg_type));
    if (r.error == ext_temp::Error::Exception || r.error == ext_temp::Error::Rejected) {
        cJSON_AddNumberToObject(resp, "exception", r.exception);
        if (r.error_class) cJSON_AddNumberToObject(resp, "error_class", r.error_class);
    }
    if (ok) {
        cJSON_AddNumberToObject(resp, "celsius", perf_round2(r.celsius));
    } else {
        cJSON_AddNullToObject(resp, "celsius");
    }
    if (r.thermux) {
        cJSON* t = cJSON_AddObjectToObject(resp, "thermux");
        cJSON_AddNumberToObject(t, "channel", r.channel);
        cJSON_AddStringToObject(t, "status", perf_thermux_status_name(r.thermux_status));
        if (r.thermux_age_s == 65535) {
            cJSON_AddNullToObject(t, "age_s");
        } else {
            cJSON_AddNumberToObject(t, "age_s", r.thermux_age_s);
        }
        if (r.rom_valid) {
            cJSON_AddStringToObject(t, "rom_id", r.rom_hex);
        } else {
            cJSON_AddNullToObject(t, "rom_id");
        }
    } else {
        cJSON_AddNullToObject(resp, "thermux");
    }
    if (r.object_name[0]) cJSON_AddStringToObject(resp, "object_name", r.object_name);
    if (r.bacnet_units) cJSON_AddNumberToObject(resp, "units", r.bacnet_units);
    if (r.bacnet_reliability_known) {
        cJSON_AddNumberToObject(resp, "reliability", r.bacnet_reliability);
    } else {
        cJSON_AddNullToObject(resp, "reliability");
    }
    if (r.bacnet_device_known) {
        cJSON_AddNumberToObject(resp, "device_instance", (double)r.bacnet_device_instance);
    } else {
        cJSON_AddNullToObject(resp, "device_instance");
    }
    if (r.rom_valid && !r.thermux) cJSON_AddStringToObject(resp, "rom_id", r.rom_hex);
    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);
    return ESP_OK;
}

// POST /api/performance/bacnet/browse - discover readable BACnet temperature
// objects by name. Body: {"host":"thermux.local","port":47808?}
static esp_err_t perf_bacnet_browse_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    cJSON* root = perf_read_json_body(req, 512);
    if (!root) return ESP_OK;
    const cJSON* host = cJSON_GetObjectItem(root, "host");
    const cJSON* port = cJSON_GetObjectItem(root, "port");
    char host_buf[perf::kHostMax] = {};
    uint16_t port_u = perf::kDefaultBacnetPort;
    const char* bad = nullptr;
    if (!cJSON_IsObject(root)) {
        bad = "body";
    } else if (!cJSON_IsString(host) || strlen(host->valuestring) >= sizeof(host_buf) ||
               !perf::host_valid(host->valuestring)) {
        bad = "host";
    } else {
        strlcpy(host_buf, host->valuestring, sizeof(host_buf));
    }
    if (!bad && port) {
        if (!cJSON_IsNumber(port) || port->valuedouble < 1 || port->valuedouble > 65535 ||
            port->valuedouble != (double)(long)port->valuedouble) {
            bad = "port";
        } else {
            port_u = (uint16_t)port->valuedouble;
        }
    }
    cJSON_Delete(root);
    if (bad) {
        send_perf_invalid(req, bad);
        return ESP_OK;
    }

    auto* r = (ext_temp::BrowseResult*)heap_caps_calloc(1, sizeof(ext_temp::BrowseResult),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!r) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    if (!ext_temp::browse_blocking(host_buf, port_u, r, 25000)) {
        heap_caps_free(r);
        send_json_error(req, "504 Gateway Timeout", "BACnet browse did not finish");
        return ESP_OK;
    }
    if (r->error == ext_temp::Error::Busy) {
        heap_caps_free(r);
        send_json_error(req, "409 Conflict", "Another BACnet browse is running");
        return ESP_OK;
    }
    set_json_content_type(req);
    auto send_json_string = [&](const char* s) -> bool {
        cJSON* item = cJSON_CreateString(s ? s : "");
        if (!item) return false;
        char* text = cJSON_PrintUnformatted(item);
        cJSON_Delete(item);
        if (!text) return false;
        bool ok = send_chunk(req, text, strlen(text));
        free(text);
        return ok;
    };
    char chunk[256];
    int n = snprintf(chunk, sizeof(chunk),
                     "{\"ok\":%s,\"error\":\"%s\",\"device_name\":",
                     r->error == ext_temp::Error::None ? "true" : "false",
                     ext_temp::error_name(r->error));
    if (n > 0) send_chunk(req, chunk, (size_t)n);
    send_json_string(r->device_name);
    send_chunk(req, ",\"model_name\":", 14);
    send_json_string(r->model_name);
    if (r->device_instance_known) {
        n = snprintf(chunk, sizeof(chunk), ",\"device_instance\":%lu",
                     (unsigned long)r->device_instance);
    } else {
        n = snprintf(chunk, sizeof(chunk), ",\"device_instance\":null");
    }
    if (n > 0) send_chunk(req, chunk, (size_t)n);
    n = snprintf(chunk, sizeof(chunk),
                 ",\"total_objects\":%lu,\"scanned\":%lu,\"truncated\":%s,\"sensors\":[",
                 (unsigned long)r->total_objects, (unsigned long)r->scanned,
                 r->truncated ? "true" : "false");
    if (n > 0) send_chunk(req, chunk, (size_t)n);
    for (size_t i = 0; i < r->count; i++) {
        const auto& s = r->sensors[i];
        if (i) send_chunk(req, ",", 1);
        n = snprintf(chunk, sizeof(chunk), "{\"object_type\":\"%s\",\"object_instance\":%lu,"
                     "\"object_name\":",
                     perf::bacnet_object_type_name(s.object_type),
                     (unsigned long)s.object_instance);
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        send_json_string(s.object_name);
        n = snprintf(chunk, sizeof(chunk), ",\"available\":%s,\"celsius\":",
                     s.available ? "true" : "false");
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        if (s.available) {
            n = snprintf(chunk, sizeof(chunk), "%.2f", perf_round2(s.celsius));
        } else {
            n = snprintf(chunk, sizeof(chunk), "null");
        }
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        n = snprintf(chunk, sizeof(chunk), ",\"units\":%lu,\"reliability\":",
                     (unsigned long)s.units);
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        if (s.reliability_known) {
            n = snprintf(chunk, sizeof(chunk), "%lu", (unsigned long)s.reliability);
        } else {
            n = snprintf(chunk, sizeof(chunk), "null");
        }
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        send_chunk(req, ",\"rom_id\":", 10);
        if (s.rom_valid) {
            send_json_string(s.rom_hex);
        } else {
            send_chunk(req, "null", 4);
        }
        send_chunk(req, "}", 1);
    }
    send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    heap_caps_free(r);
    return ESP_OK;
}

static esp_err_t perf_bacnet_discover_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (req->content_len > 0) {
        cJSON* root = perf_read_json_body(req, 128);
        if (!root) return ESP_OK;
        bool ok = cJSON_IsObject(root);
        cJSON_Delete(root);
        if (!ok) {
            send_perf_invalid(req, "body");
            return ESP_OK;
        }
    }
    auto* r = (ext_temp::DiscoverResult*)heap_caps_calloc(1, sizeof(ext_temp::DiscoverResult),
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!r) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    if (!ext_temp::discover_blocking(r, 12000)) {
        heap_caps_free(r);
        send_json_error(req, "504 Gateway Timeout", "BACnet discovery did not finish");
        return ESP_OK;
    }
    if (r->error == ext_temp::Error::Busy) {
        heap_caps_free(r);
        send_json_error(req, "409 Conflict", "Another BACnet operation is running");
        return ESP_OK;
    }
    set_json_content_type(req);
    auto send_json_string = [&](const char* s) -> bool {
        cJSON* item = cJSON_CreateString(s ? s : "");
        if (!item) return false;
        char* text = cJSON_PrintUnformatted(item);
        cJSON_Delete(item);
        if (!text) return false;
        bool ok = send_chunk(req, text, strlen(text));
        free(text);
        return ok;
    };
    char chunk[256];
    int n = snprintf(chunk, sizeof(chunk), "{\"ok\":%s,\"error\":\"%s\",\"truncated\":%s,\"devices\":[",
                     r->error == ext_temp::Error::None ? "true" : "false",
                     ext_temp::error_name(r->error), r->truncated ? "true" : "false");
    if (n > 0) send_chunk(req, chunk, (size_t)n);
    for (size_t i = 0; i < r->count; ++i) {
        const auto& d = r->devices[i];
        if (i) send_chunk(req, ",", 1);
        n = snprintf(chunk, sizeof(chunk), "{\"host\":\"%s\",\"port\":%u,\"device_instance\":%lu,"
                     "\"vendor_id\":%lu,\"device_name\":",
                     d.host, (unsigned)d.port, (unsigned long)d.device_instance,
                     (unsigned long)d.vendor_id);
        if (n > 0) send_chunk(req, chunk, (size_t)n);
        send_json_string(d.device_name);
        send_chunk(req, ",\"model_name\":", 14);
        send_json_string(d.model_name);
        send_chunk(req, "}", 1);
    }
    send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    heap_caps_free(r);
    return ESP_OK;
}

// PUT /api/heatpump/power - Set power on/off
// Body: { "on": true/false }
static esp_err_t heatpump_power_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Check connection (demo mode reports connected via getState)
    if (!arctic::isConnected()) {
        send_json_error(req, "503 Service Unavailable", "Heat pump not connected");
        return ESP_OK;
    }
    
    // Read request body
    char body[64];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    
    // Parse JSON
    cJSON* root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* on_val = cJSON_GetObjectItem(root, "on");
    if (!on_val || !cJSON_IsBool(on_val)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Missing or invalid 'on' field (boolean required)");
        return ESP_OK;
    }
    
    bool power_on = cJSON_IsTrue(on_val);
    cJSON_Delete(root);

    // Say why up front rather than failing quietly (#433).
    if (!arctic::unitPowerSupported()) {
        send_json_error(req, "409 Conflict", POWER_UNAVAILABLE_MESSAGE);
        return ESP_OK;
    }

    bool success = arctic::setUnitPower(power_on);
    if (!success) {
        send_json_error(req, "502 Bad Gateway", POWER_REJECTED_MESSAGE);
        return ESP_OK;
    }
    
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", success);
    cJSON_AddBoolToObject(resp, "on", power_on);
    cJSON_AddBoolToObject(resp, "demo_mode", arctic::isDemoMode());
    
    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);
    
    return ESP_OK;
}

// PUT /api/heatpump/mode - Set operating mode
// Body: { "mode": "cooling" | "heating" | "hot_water" | "hot_water_cooling" }
// (the old "floor_heating" and "auto" are accepted as aliases)
static esp_err_t heatpump_mode_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Check connection (demo mode reports connected via getState)
    if (!arctic::isConnected()) {
        send_json_error(req, "503 Service Unavailable", "Heat pump not connected");
        return ESP_OK;
    }
    
    // Read request body
    char body[64];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    
    // Parse JSON
    cJSON* root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    cJSON* mode_val = cJSON_GetObjectItem(root, "mode");
    if (!mode_val || !cJSON_IsString(mode_val)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Missing or invalid 'mode' field (string required)");
        return ESP_OK;
    }
    
    const char* mode_str = mode_val->valuestring;
    arctic::WorkingMode mode;
    
    if (!arctic::parseSelectableWorkingMode(mode_str, &mode)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", 
            "Invalid mode. Valid: cooling, heating, hot_water, hot_water_cooling");
        return ESP_OK;
    }
    
    cJSON_Delete(root);

    // Passive (LISTEN) mode sends nothing: refuse up front (#433).
    if (!arctic::controlWritesAvailable()) {
        send_json_error(req, "409 Conflict", WRITE_UNAVAILABLE_MESSAGE);
        return ESP_OK;
    }
    
    bool success = arctic::setWorkingMode(mode);
    // A refusal is an error status, never 200 + success:false (#433).
    if (!success) {
        send_json_error(req, "502 Bad Gateway", WRITE_REJECTED_MESSAGE);
        return ESP_OK;
    }
    
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", success);
    cJSON_AddStringToObject(resp, "mode", arctic::workingModeToString(mode));
    cJSON_AddBoolToObject(resp, "demo_mode", arctic::isDemoMode());
    
    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);
    
    return ESP_OK;
}

// PUT /api/heatpump/setpoints - Set temperature setpoints
// Body: { "cooling": 18, "heating": 45, "hot_water": 50 }
// All fields optional - only provided fields are updated
static esp_err_t heatpump_setpoints_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    // Check connection (demo mode reports connected via getState)
    if (!arctic::isConnected()) {
        send_json_error(req, "503 Service Unavailable", "Heat pump not connected");
        return ESP_OK;
    }
    
    // Read request body
    char body[128];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    
    // Parse JSON
    cJSON* root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    // Passive (LISTEN) mode sends nothing: refuse up front (#433).
    if (!arctic::controlWritesAvailable()) {
        cJSON_Delete(root);
        send_json_error(req, "409 Conflict", WRITE_UNAVAILABLE_MESSAGE);
        return ESP_OK;
    }

    bool any_set = false;
    bool all_success = true;
    
    cJSON* cooling = cJSON_GetObjectItem(root, "cooling");
    cJSON* heating = cJSON_GetObjectItem(root, "heating");
    cJSON* hot_water = cJSON_GetObjectItem(root, "hot_water");
    
    int cooling_val = -999, heating_val = -999, hot_water_val = -999;
    
    if (cooling && cJSON_IsNumber(cooling)) {
        cooling_val = cooling->valueint;
        any_set = true;
        if (!arctic::setCoolingSetpoint((int16_t)cooling_val)) {
            all_success = false;
        }
    }
    
    if (heating && cJSON_IsNumber(heating)) {
        heating_val = heating->valueint;
        any_set = true;
        if (!arctic::setHeatingSetpoint((int16_t)heating_val)) {
            all_success = false;
        }
    }
    
    if (hot_water && cJSON_IsNumber(hot_water)) {
        hot_water_val = hot_water->valueint;
        any_set = true;
        if (!arctic::setHotWaterSetpoint((int16_t)hot_water_val)) {
            all_success = false;
        }
    }
    
    cJSON_Delete(root);
    
    if (!any_set) {
        send_json_error(req, "400 Bad Request", 
            "At least one setpoint required: cooling, heating, or hot_water");
        return ESP_OK;
    }
    
    // A refusal is an error status, never 200 + success:false (#433). The body
    // still lists what was asked for; other fields in it may have applied.
    if (!all_success) httpd_resp_set_status(req, "502 Bad Gateway");
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", all_success);
    if (!all_success) cJSON_AddStringToObject(resp, "error", WRITE_REJECTED_MESSAGE);
    
    cJSON* setpoints = cJSON_AddObjectToObject(resp, "setpoints");
    if (cooling_val != -999) cJSON_AddNumberToObject(setpoints, "cooling", cooling_val);
    if (heating_val != -999) cJSON_AddNumberToObject(setpoints, "heating", heating_val);
    if (hot_water_val != -999) cJSON_AddNumberToObject(setpoints, "hot_water", hot_water_val);
    
    cJSON_AddBoolToObject(resp, "demo_mode", arctic::isDemoMode());
    
    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);
    
    return ESP_OK;
}

// DELETE /api/heatpump/errors/history - Clear error history (keeps active errors)
static esp_err_t heatpump_errors_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    arctic::clearErrorHistory();
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", "Error history cleared");
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// ============================================================================
// GET /api/heatpump/diagnostic - Download complete system diagnostic as CSV
// ============================================================================
static esp_err_t heatpump_diagnostic_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // Get current timestamp for filename
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    char filename[128];
    snprintf(filename, sizeof(filename), "attachment; filename=\"arctic-diagnostic-%04d%02d%02d-%02d%02d%02d.csv\"",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);

    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", filename);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    // Line buffer for CSV rows
    char line[256];

    // Register-address column. Real register addresses are emitted only in
    // debug/test builds; a production image ships an opaque CSV with the
    // address column left blank and references no Macon field enum at all, so
    // the register map is never surfaced (nor even compiled in).
#ifdef CONFIG_TEST_ENDPOINTS
    char addr[12];
    auto addr_col = [&addr](arctic::MaconField f) -> const char* {
        snprintf(addr, sizeof(addr), "%u", (unsigned)arctic::macon_field_address(f));
        return addr;
    };
    #define DIAG_ADDR(field) addr_col(arctic::MaconField::field)
#else
    #define DIAG_ADDR(field) ""
#endif

    // UTF-8 BOM so Excel interprets the file correctly (degree signs, accents, etc.)
    httpd_resp_send_chunk(req, "\xEF\xBB\xBF", 3);  // glyphs: not-ui

    // CSV header. "Code" is the OEM display code (o1..o6, A1..A14 from the
    // macon field catalog, APnn for technician parameters, the fault code for
    // errors); blank for rows the OEM display has no code for.
    httpd_resp_sendstr_chunk(req, "Category,Name,Code,Register Address,Value,Unit\r\n");

    auto code_of = [](const char* field) -> const char* {
        const arctic::MaconFieldDesc* d = arctic::macon_field_find(field);
        return d && d->oem_code ? d->oem_code : "";
    };

    arctic::HeatPumpState hp = arctic::getState();
    bool demo = arctic::isDemoMode();

    // --- System State ---
    snprintf(line, sizeof(line), "System,Connected,,,\"%s\",\r\n", hp.connected ? "Yes" : "No");
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "System,Demo Mode,,,\"%s\",\r\n", demo ? "Yes" : "No");
    httpd_resp_sendstr_chunk(req, line);
    // Unit power and working mode are derived by the macon library from
    // several registers, so there is no single canonical address to report.
    snprintf(line, sizeof(line), "System,Unit Power,,,\"%s\",\r\n", hp.unit_on ? "ON" : "OFF");
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "System,Working Mode,,,\"%s\",\r\n", arctic::workingModeToString(hp.working_mode));
    httpd_resp_sendstr_chunk(req, line);

    // --- Temperatures (whole °C, already decoded by the macon library) ---
    // The address column is populated only in debug/test builds; in production
    // the field name never appears (DIAG_ADDR expands to "").
    // Names match the Status page.
    #define DIAG_TEMP(name_str, field, cat_name, macon_field) \
        snprintf(line, sizeof(line), "Temperature,%s,%s,%s,%d,°C\r\n", name_str, \
                 code_of(cat_name), DIAG_ADDR(macon_field), (int)(field)); \
        httpd_resp_sendstr_chunk(req, line);

    DIAG_TEMP("Tank",          hp.water_tank_temp,      "water_tank_temp",      WaterTankTemp)
    DIAG_TEMP("Inlet",         hp.inlet_water_temp,     "inlet_water_temp",     InletWaterTemp)
    DIAG_TEMP("Outlet",        hp.outlet_water_temp,    "outlet_water_temp",    OutletWaterTemp)
    DIAG_TEMP("Outdoor air",   hp.outdoor_ambient_temp, "outdoor_ambient_temp", OutdoorAmbientTemp)
    DIAG_TEMP("Discharge",     hp.discharge_temp,       "discharge_temp",       DischargeTemp)
    DIAG_TEMP("Outdoor coil",  hp.outdoor_coil_temp,    "outdoor_coil_temp",    OutdoorCoilTemp)
    DIAG_TEMP("Suction",       hp.suction_temp,         "suction_temp",         SuctionTemp)
    DIAG_TEMP("Water HX",      hp.indoor_coil_temp,     "indoor_coil_temp",     IndoorCoilTemp)
    DIAG_TEMP("IPM module",    hp.ipm_temp,             "ipm_temp",             IpmTemp)
    #undef DIAG_TEMP

    // --- Setpoints (whole °C) ---
    snprintf(line, sizeof(line), "Setpoint,Cooling,%s,%s,%d,°C\r\n", code_of("cooling_setpoint"), DIAG_ADDR(CoolingSetpoint), hp.cooling_setpoint);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Setpoint,Heating,%s,%s,%d,°C\r\n", code_of("heating_setpoint"), DIAG_ADDR(HeatingSetpoint), hp.heating_setpoint);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Setpoint,Hot Water,%s,%s,%d,°C\r\n", code_of("hot_water_setpoint"), DIAG_ADDR(HotWaterSetpoint), hp.hot_water_setpoint);
    httpd_resp_sendstr_chunk(req, line);

    // --- System Readings (already decoded to whole units by the macon library) ---
    snprintf(line, sizeof(line), "Reading,Compressor,%s,%s,%u,Hz\r\n", code_of("compressor_freq"), DIAG_ADDR(CompressorFreq), hp.compressor_freq);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,Fan,%s,%s,%u,RPM\r\n", code_of("fan_speed"), DIAG_ADDR(FanLevel), hp.fan_speed);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,AC voltage,%s,%s,%u,V\r\n", code_of("ac_voltage"), DIAG_ADDR(AcVoltage), hp.ac_voltage);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,AC current,%s,%s,%u,A\r\n", code_of("ac_current"), DIAG_ADDR(AcCurrent), hp.ac_current);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,DC bus,%s,%s,%.1f,V\r\n", code_of("dc_voltage"), DIAG_ADDR(DcVoltage), hp.getDcVoltageV());
    httpd_resp_sendstr_chunk(req, line);
    // EEV openings are motor steps (0..the catalog max).
    snprintf(line, sizeof(line), "Reading,Main EEV,%s,%s,%u,steps\r\n", code_of("primary_eev"), DIAG_ADDR(PrimaryEev), hp.primary_eev_opening);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,Aux EEV,%s,%s,%u,steps\r\n", code_of("aux_eev"), DIAG_ADDR(AuxEev), hp.aux_eev_opening);
    httpd_resp_sendstr_chunk(req, line);
    snprintf(line, sizeof(line), "Reading,Input power,%s,%s,%lu,W\r\n", code_of("realtime_power"), DIAG_ADDR(RealtimePower), (unsigned long)hp.realtime_power_w);
    httpd_resp_sendstr_chunk(req, line);
    #undef DIAG_ADDR
    if (hp.cop_valid) {
        snprintf(line, sizeof(line), "Reading,Heat Output (est),,,%ld,W\r\n", (long)hp.thermal_w);
        httpd_resp_sendstr_chunk(req, line);
        snprintf(line, sizeof(line), "Reading,COP (est),,,%u.%02u,\r\n", hp.cop_x100 / 100, hp.cop_x100 % 100);
        httpd_resp_sendstr_chunk(req, line);
    }
    snprintf(line, sizeof(line), "Reading,Assumed Flow,,,%u.%u,L/min\r\n",
             hp.flow_lpm_x10 / 10, hp.flow_lpm_x10 % 10);
    httpd_resp_sendstr_chunk(req, line);
    if (hp.supply_return_valid) {
        snprintf(line, sizeof(line), "Reading,Supply Water,,,%.1f,°C\r\n", hp.supply_x10 / 10.0);
        httpd_resp_sendstr_chunk(req, line);
        snprintf(line, sizeof(line), "Reading,Return Water,,,%.1f,°C\r\n", hp.return_x10 / 10.0);
        httpd_resp_sendstr_chunk(req, line);
    }
    if (hp.water_delta_valid) {
        snprintf(line, sizeof(line), "Reading,Water Delta T,,,%.1f,K\r\n", (hp.supply_x10 - hp.return_x10) / 10.0);
        httpd_resp_sendstr_chunk(req, line);
    }
    snprintf(line, sizeof(line), "Reading,Estimate Temperatures,,,%s%s,\r\n",
             hp.perf_external ? "external" : "heat_pump",
             hp.perf_fallback ? " (fallback)" : hp.perf_pending ? " (pending)" : (hp.perf_settling ? " (settling)" : ""));
    httpd_resp_sendstr_chunk(req, line);

    // --- Component Status (derived by the macon library from live registers) ---
    #define DIAG_BOOL(name_str, val) \
        snprintf(line, sizeof(line), "Status,%s,,,\"%s\",\r\n", name_str, (val) ? "ON" : "OFF"); \
        httpd_resp_sendstr_chunk(req, line);

    DIAG_BOOL("Unit",              hp.unit_on)
    DIAG_BOOL("Compressor",        hp.isCompressorRunning())
    DIAG_BOOL("Fan",               hp.isFanRunning())
    DIAG_BOOL("Water Pump",        hp.isWaterPumpRunning())
    DIAG_BOOL("Reversing Valve (cooling)", hp.reversing_valve_cooling)
    DIAG_BOOL("Backup Heater",     hp.isBackupHeaterOn())
    DIAG_BOOL("Defrosting",        hp.isDefrosting())
    #undef DIAG_BOOL

    // --- Raw fault-register bytes. Addresses come from the library-owned
    // MACON_FAULT_REGS[] list, in that order; the consumer hardcodes no
    // register address. These raw register rows are a protocol-debug aid and
    // are emitted only in debug/test builds so production stays opaque. ---
#ifdef CONFIG_TEST_ENDPOINTS
    {
        const char* fault_names[arctic::MACON_FAULT_REGS_COUNT] = {
            "Fault Run/State (raw)", "Fault Sensor/EE (raw)",
            "Fault Sensor/Comp (raw)", "Fault Electrical (raw)",
            "Fault Refrigerant (raw)" };
        const uint8_t fault_vals[arctic::MACON_FAULT_REGS_COUNT] = {
            hp.fault_run, hp.fault_ee, hp.fault_comp, hp.fault_elec, hp.fault_ref };
        for (size_t i = 0; i < arctic::MACON_FAULT_REGS_COUNT; ++i) {
            snprintf(line, sizeof(line), "Register,%s,,%u,0x%02X,\r\n",
                     fault_names[i], arctic::MACON_FAULT_REGS[i], fault_vals[i]);
            httpd_resp_sendstr_chunk(req, line);
        }
    }
#endif  // CONFIG_TEST_ENDPOINTS

    // --- Active Errors (natively decoded by the macon library) ---
    {
        arctic::ActiveError actives[arctic::MAX_ACTIVE_FAULTS];
        int active_count = arctic::getActiveErrors(actives, arctic::MAX_ACTIVE_FAULTS);
        for (int i = 0; i < active_count; i++) {
            const char* label = actives[i].description && actives[i].description[0]
                                    ? actives[i].description
                                    : (actives[i].name ? actives[i].name : "");
            snprintf(line, sizeof(line), "Error,\"%s\",%s,,ACTIVE,\r\n",
                     label, actives[i].code);
            httpd_resp_sendstr_chunk(req, line);
        }
    }

    // --- Advanced (AP) Parameters (technician settings) ---
    {
        const size_t nparam = arctic::advanced_param_count();
        for (size_t i = 0; i < nparam; i++) {
            const arctic::AdvancedParam* p = arctic::advanced_param_at(i);
            if (!p || !arctic::advanced_param_reg_known(p->ap)) continue;
            int16_t value = 0;
            bool read_ok = advanced_param_read(p->ap, &value);
            const char* unit = arctic::advanced_display_unit(p->ap);
            if (!unit) unit = "";
            // Register-address column: real addresses only in debug/test builds
            // (see the "Register Address" gating above); blank in production so
            // the CSV never surfaces the AP register map.
#ifdef CONFIG_TEST_ENDPOINTS
            char apaddr[12];
            snprintf(apaddr, sizeof(apaddr), "%u",
                     (unsigned)arctic::advanced_register_address(p->ap));
#else
            const char* apaddr = "";
#endif
            if (read_ok) {
                snprintf(line, sizeof(line), "Parameter,\"%s\",AP%u,%s,%d,%s\r\n",
                         p->name, (unsigned)p->ap, apaddr, value, unit);
            } else {
                snprintf(line, sizeof(line), "Parameter,\"%s\",AP%u,%s,READ_ERROR,%s\r\n",
                         p->name, (unsigned)p->ap, apaddr, unit);
            }
            httpd_resp_sendstr_chunk(req, line);
        }
    }

    // Terminate chunked response
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

// Stable, language-independent key for each notification type so the web bell
// can pick an icon / navigation target without parsing the message text.
static const char* notify_type_key(status_bar_notify_type_t type)
{
    switch (type) {
        case STATUS_BAR_NOTIFY_FIRMWARE_UPDATE: return "firmware_update";
        case STATUS_BAR_NOTIFY_WIFI_UNSTABLE:   return "wifi_unstable";
        case STATUS_BAR_NOTIFY_LOW_BATTERY:     return "low_battery";
        case STATUS_BAR_NOTIFY_BROWNOUT:        return "brownout";
        case STATUS_BAR_NOTIFY_HEATPUMP_FAULT:  return "heatpump_fault";
        case STATUS_BAR_NOTIFY_EXT_SENSOR:      return "ext_sensor";
        default:                                return "unknown";
    }
}

// GET /api/notifications - Active status-bar notifications (mirrors the device bell)
static esp_err_t notifications_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    status_bar_notification_snapshot_t items[STATUS_BAR_NOTIFY_MAX];
    bsp_display_lock(0);
    uint8_t count = status_bar_get_notifications(items, STATUS_BAR_NOTIFY_MAX);
    bsp_display_unlock();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "count", count);
    cJSON* arr = cJSON_AddArrayToObject(root, "notifications");
    for (uint8_t i = 0; i < count; i++) {
        cJSON* n = cJSON_CreateObject();
        cJSON_AddNumberToObject(n, "type", (double)items[i].type);
        cJSON_AddStringToObject(n, "key", notify_type_key(items[i].type));
        cJSON_AddStringToObject(n, "message", items[i].message);
        if (items[i].type == STATUS_BAR_NOTIFY_HEATPUMP_FAULT) {
            // Structured copy so clients need not parse the message.
            fault_notice_t fn;
            if (fault_notice_get(&fn)) {
                cJSON* f = cJSON_AddObjectToObject(n, "fault");
                const arctic::MaconFaultBit* bit = arctic::macon_fault_bit_for_site(fn.latest_site);
                cJSON_AddNumberToObject(f, "count", fn.count);
                cJSON_AddStringToObject(f, "latest_code", bit ? bit->code : "");
                cJSON_AddStringToObject(f, "latest_name", bit ? bit->label : "");
                cJSON_AddNumberToObject(f, "first_at", (double)fn.first);
                cJSON_AddNumberToObject(f, "latest_at", (double)fn.latest);
            }
        } else if (items[i].type == STATUS_BAR_NOTIFY_EXT_SENSOR) {
            ext_sensor_notice_t en;
            if (ext_sensor_notice_get(&en)) {
                cJSON* o = cJSON_AddObjectToObject(n, "sensor");
                cJSON_AddBoolToObject(o, "ongoing", en.ongoing);
                cJSON_AddNumberToObject(o, "count", en.count);
                cJSON_AddNumberToObject(o, "last_down_s", en.last_down_s);
            }
        }
        cJSON_AddItemToArray(arr, n);
    }

    char* json = cJSON_PrintUnformatted(root);
    if (json) {
        httpd_resp_sendstr(req, json);
        free(json);
    } else {
        httpd_resp_sendstr(req, "{\"count\":0,\"notifications\":[]}");
    }
    cJSON_Delete(root);
    return ESP_OK;
}

// GET /api/heatpump/errors - Get active errors and error history
static esp_err_t heatpump_errors_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    arctic::HeatPumpState hp = arctic::getState();
    
    cJSON* root = cJSON_CreateObject();
    
    // Summary
    cJSON_AddBoolToObject(root, "demo_mode", arctic::isDemoMode());
    cJSON_AddBoolToObject(root, "connected", hp.connected);
    
    // Unified path — active errors come from s_state in both modes
    int error_count = arctic::getActiveErrorCount();
    cJSON_AddBoolToObject(root, "has_errors", error_count > 0);
    cJSON_AddNumberToObject(root, "error_count", error_count);
    cJSON_AddStringToObject(root, "highest_severity", 
        arctic::severityToString(arctic::getHighestSeverity()));
    
    // Active errors array
    char* active_json = arctic::getErrorsAsJson();
    if (active_json) {
        cJSON* active = cJSON_Parse(active_json);
        if (active) {
            cJSON_AddItemToObject(root, "active", active);
        }
        free(active_json);
    }
    
    // Error history array
    char* history_json = arctic::getErrorHistoryAsJson();
    if (history_json) {
        cJSON* history = cJSON_Parse(history_json);
        if (history) {
            cJSON_AddItemToObject(root, "history", history);
        }
        free(history_json);
    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

// PATCH /api/heatpump/demo - Write read-only fields for testing
// Body: { "field1": value1, "field2": value2, ... }
//   - Numeric telemetry/setpoint fields go to setDemoField() in natural units.
//   - "clear_faults": 1        clears every active demo fault.
//   - "fault:<CODE>": 1|0      sets/clears one fault by its opaque OEM code
//                              string; the arctic-macon library owns the
//                              code -> register/bit mapping.
// Only available when demo mode is enabled
#if CONFIG_DEMO_MODE
static esp_err_t heatpump_demo_patch_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    
    if (!arctic::isDemoMode()) {
        send_json_error(req, "403 Forbidden", "Demo mode is not enabled");
        return ESP_OK;
    }
    
    // Read request body
    char body[512];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    
    // Parse JSON
    cJSON* root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    
    set_json_content_type(req);
    
    cJSON* resp = cJSON_CreateObject();
    cJSON* results = cJSON_AddObjectToObject(resp, "results");
    int success_count = 0;
    int fail_count = 0;
    
    // Iterate all keys in the JSON object
    cJSON* item = NULL;
    cJSON_ArrayForEach(item, root) {
        // Reserved opaque fault controls. Faults are referenced by their
        // canonical OEM code (an opaque runtime string) which the arctic-macon
        // library maps to register/bit sites — no protocol knowledge here.
        //   {"clear_faults": 1}      -> clear every active demo fault
        //   {"fault:<CODE>": 1|0}    -> set/clear a single fault by code
        if (strcmp(item->string, "clear_faults") == 0) {
            arctic::clearDemoFaults();
            cJSON_AddStringToObject(results, item->string, "ok");
            success_count++;
            continue;
        }
        if (strncmp(item->string, "fault:", 6) == 0) {
            if (!cJSON_IsNumber(item)) {
                cJSON_AddStringToObject(results, item->string, "error: value must be a number");
                fail_count++;
                continue;
            }
            const char* code = item->string + 6;
            bool active = ((int32_t)item->valuedouble) != 0;
            if (arctic::injectDemoFault(code, active) > 0) {
                cJSON_AddStringToObject(results, item->string, "ok");
                success_count++;
            } else {
                cJSON_AddStringToObject(results, item->string, "error: unknown fault code");
                fail_count++;
            }
            continue;
        }

        if (!cJSON_IsNumber(item)) {
            cJSON_AddStringToObject(results, item->string, "error: value must be a number");
            fail_count++;
            continue;
        }
        
        int32_t value = (int32_t)item->valuedouble;
        if (arctic::setDemoField(item->string, value)) {
            cJSON_AddStringToObject(results, item->string, "ok");
            success_count++;
        } else {
            cJSON_AddStringToObject(results, item->string, "error: unknown field");
            fail_count++;
        }
    }
    
    cJSON_Delete(root);
    
    cJSON_AddBoolToObject(resp, "success", fail_count == 0 && success_count > 0);
    cJSON_AddNumberToObject(resp, "updated", success_count);
    cJSON_AddNumberToObject(resp, "failed", fail_count);
    
    char* json_str2 = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str2);
    free(json_str2);
    cJSON_Delete(resp);
    
    return ESP_OK;
}
#endif  // CONFIG_DEMO_MODE

// ============================================================================
// Temperature history API
// ============================================================================

// GET /api/heatpump/temperature-history[?end=<unix_seconds>][&window=<seconds>]
// Returns a window of telemetry samples ending at `end` (default: now),
// mirroring the on-device history screen. `window` is one of the screen's
// zoom presets (1, 2, 4 or 8 hours; default 8). Temperatures are raw
// deci-Celsius (or null when the reading is invalid); the client converts to
// the user's preferred unit. The JSON is assembled into a bounded buffer and
// flushed in batches, so we never build a multi-hundred-KB buffer in RAM for
// ~960 samples nor issue one TLS write per sample.
static esp_err_t heatpump_temperature_history_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // What the journal really holds on this partition table (legacy ~14 d,
    // current ~31 d), not a fixed constant.
    uint32_t kRetentionSeconds = history_storage_telemetry_retention_s();
    if (kRetentionSeconds == 0) kRetentionSeconds = (uint32_t)HISTORY_TELEMETRY_RETENTION_DAYS * 24 * 60 * 60;

    char query[64];
    const bool have_query =
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
    uint32_t window_seconds = HISTORY_WINDOW_DEFAULT_SECONDS;
    if (have_query) {
        char param[16];
        if (httpd_query_key_value(query, "window", param, sizeof(param)) == ESP_OK) {
            const long requested = atol(param);
            if (!history_window_is_preset((uint32_t)(requested > 0 ? requested : 0))) {
                send_json_error(req, "400 Bad Request",
                                "window must be 3600, 7200, 14400 or 28800");
                return ESP_OK;
            }
            window_seconds = (uint32_t)requested;
        }
    }

    // Latest sample-aligned timestamp ("now" snapped to the sample grid), so
    // the web window lines up with the on-device chart.
    uint32_t latest_end = 0;
    time_t now = 0;
    time(&now);
    if (time_mgr_is_synced() && now > 0) {
        latest_end = ((uint32_t)now + HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC - 1) /
                     HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC *
                     HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
    } else {
        history_storage_latest_telemetry_timestamp(&latest_end);
        if (latest_end > 0) latest_end += HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
    }
    if (latest_end == 0) latest_end = window_seconds;

    // Resolve the requested window end, clamped to [window_seconds, latest_end].
    uint32_t end = latest_end;
    if (have_query) {
        char param[16];
        if (httpd_query_key_value(query, "end", param, sizeof(param)) == ESP_OK) {
            long requested = atol(param);
            if (requested > 0) end = (uint32_t)requested;
        }
    }
    if (end > latest_end) end = latest_end;
    if (end < window_seconds) end = window_seconds;
    uint32_t start = end - window_seconds;
    uint32_t earliest =
        latest_end > kRetentionSeconds ? latest_end - kRetentionSeconds : 0;

    history_telemetry_sample_t* samples =
        (history_telemetry_sample_t*)heap_caps_malloc(
            sizeof(history_telemetry_sample_t) * HISTORY_TELEMETRY_PAGE_CAPACITY,
            MALLOC_CAP_SPIRAM);
    if (!samples) {
        // No internal-RAM fallback: a page is ~64 KiB (#234).
        httpd_resp_set_hdr(req, "Retry-After", "5");
        send_json_error(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }

    size_t count = 0;
    esp_err_t err = history_storage_query_telemetry(
        start, end, samples, HISTORY_TELEMETRY_PAGE_CAPACITY, &count);
    if (err != ESP_OK) {
        free(samples);
        send_json_error(req, "500 Internal Server Error",
                        "Failed to query telemetry history");
        return ESP_OK;
    }

    set_json_content_type(req);

    // Batch the JSON into a large buffer and flush per-batch instead of issuing
    // one chunked TLS write per sample (~960 writes = ~960 TLS records/TCP
    // segments), which dominated the response time. Profiling on hardware
    // showed this halves median latency (~844 ms -> ~408 ms) for the 8-hour
    // window. Falls back to direct per-item sends if the buffer can't be
    // allocated.
    constexpr size_t kOutCap = 8192;
    char* out = (char*)heap_caps_malloc(kOutCap, MALLOC_CAP_SPIRAM);
    if (!out) out = (char*)malloc(kOutCap);
    size_t out_len = 0;

    auto flush_out = [&](void) {
        if (out && out_len > 0) {
            httpd_resp_send_chunk(req, out, out_len);
            out_len = 0;
        }
    };
    // Append n bytes of s to the buffer, flushing first if it wouldn't fit.
    // When no buffer is available (alloc failed), send directly so the response
    // is still correct, just unbatched.
    auto emit = [&](const char* s, size_t n) {
        if (!out) {
            httpd_resp_send_chunk(req, s, n);
            return;
        }
        if (n >= kOutCap) {
            flush_out();
            httpd_resp_send_chunk(req, s, n);
            return;
        }
        if (out_len + n > kOutCap) flush_out();
        memcpy(out + out_len, s, n);
        out_len += n;
    };

    char line[448];
    int n = snprintf(line, sizeof(line),
             "{\"start\":%u,\"end\":%u,\"latest_end\":%u,\"earliest\":%u,"
             "\"window_seconds\":%u,\"sample_interval_sec\":%u,"
             "\"retention_days\":%u,\"samples\":[",
             (unsigned)start, (unsigned)end, (unsigned)latest_end,
             (unsigned)earliest, (unsigned)window_seconds,
             (unsigned)HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC,
             (unsigned)(kRetentionSeconds / 86400));   // whole days inside `earliest`
    if (n < 0) n = 0;
    if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
    emit(line, (size_t)n);

    for (size_t i = 0; i < count; i++) {
        n = telemetry_sample_json(samples[i], i == 0, line, sizeof(line));
        if (n < 0) n = 0;
        if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
        emit(line, (size_t)n);
    }
    free(samples);

    emit("]", 1);

    // Fault spans overlapping the window, so the chart can mark what went
    // wrong and when. Field names match /api/events' error_appeared details.
    {
        fault_interval_t spans[32];
        constexpr size_t kMaxDefrosts = 32;
        constexpr size_t kMaxFreezes = 32;
        auto* defrosts = static_cast<fault_interval_t*>(heap_caps_malloc(
            sizeof(fault_interval_t) * (kMaxDefrosts + kMaxFreezes),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        fault_interval_t* freezes = defrosts ? defrosts + kMaxDefrosts : nullptr;
        size_t ndefrosts = 0, nfreezes = 0;
        const size_t nspans = chart_spans_query(start, end, spans, 32, nullptr,
                                                defrosts, defrosts ? kMaxDefrosts : 0,
                                                &ndefrosts, freezes,
                                                freezes ? kMaxFreezes : 0, &nfreezes);
        cJSON* faults = cJSON_CreateArray();
        for (size_t i = 0; faults && i < nspans; i++) {
            cJSON* f = cJSON_CreateObject();
            if (!f) break;
            const arctic::MaconFaultBit* fb = arctic::macon_fault_bit_for_site(
                static_cast<arctic::MaconFaultSiteId>(spans[i].site));
            if (fb) {
                cJSON_AddStringToObject(f, "fault_code", fb->code);
                cJSON_AddStringToObject(f, "fault_label", fb->label);
                cJSON_AddStringToObject(f, "help_url", arctic::faultHelpUrl(fb->code));
            } else {
                cJSON_AddNullToObject(f, "fault_code");
                cJSON_AddNullToObject(f, "fault_label");
                cJSON_AddNullToObject(f, "help_url");
            }
            cJSON_AddNumberToObject(f, "start", spans[i].start);
            if (spans[i].end) cJSON_AddNumberToObject(f, "end", spans[i].end);
            else cJSON_AddNullToObject(f, "end");
            cJSON_AddItemToArray(faults, f);
        }
        char* fj = faults ? cJSON_PrintUnformatted(faults) : nullptr;
        emit(",\"faults\":", 10);
        if (fj) emit(fj, strlen(fj));
        else emit("[]", 2);
        if (fj) cJSON_free(fj);
        if (faults) cJSON_Delete(faults);

        // Defrost and freeze-protection spans (end null = still running).
        auto emit_spans = [&](const char* open, size_t open_len,
                              const fault_interval_t* list, size_t count) {
            emit(open, open_len);
            for (size_t i = 0; list && i < count; i++) {
                char d[64];
                int dn;
                if (list[i].end) {
                    dn = snprintf(d, sizeof(d), "%s{\"start\":%u,\"end\":%u}", i ? "," : "",
                                  (unsigned)list[i].start, (unsigned)list[i].end);
                } else {
                    dn = snprintf(d, sizeof(d), "%s{\"start\":%u,\"end\":null}", i ? "," : "",
                                  (unsigned)list[i].start);
                }
                if (dn > 0) emit(d, (size_t)dn);
            }
            emit("]", 1);
        };
        static constexpr char kDefrostsOpen[] = ",\"defrosts\":[";
        emit_spans(kDefrostsOpen, sizeof(kDefrostsOpen) - 1, defrosts, ndefrosts);
        static constexpr char kFreezesOpen[] = ",\"freeze_protection\":[";
        emit_spans(kFreezesOpen, sizeof(kFreezesOpen) - 1, freezes, nfreezes);
        heap_caps_free(defrosts);
    }

    emit("}", 1);
    flush_out();
    if (out) free(out);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Energy ledger (see energy_ledger.h)
// ---------------------------------------------------------------------------

// YYYY-MM-DD or YYYYMMDD -> YYYYMMDD. Rejects anything else.
static bool parse_energy_date(const char* s, uint32_t* out)
{
    char digits[9];
    size_t n = 0;
    for (const char* p = s; *p; p++) {
        if (*p == '-') continue;
        if (*p < '0' || *p > '9' || n >= 8) return false;
        digits[n++] = *p;
    }
    if (n != 8) return false;
    digits[8] = '\0';
    const uint32_t v = (uint32_t)strtoul(digits, nullptr, 10);
    const uint32_t m = v / 100 % 100, d = v % 100;
    if (v / 10000 < 2000 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    *out = v;
    return true;
}

// YYYYMMDD shifted by `days` (may be negative), via the C library calendar.
static uint32_t energy_date_add(uint32_t date, int days)
{
    struct tm t = {};
    t.tm_year = (int)(date / 10000) - 1900;
    t.tm_mon = (int)(date / 100 % 100) - 1;
    t.tm_mday = (int)(date % 100) + days;
    t.tm_hour = 12;
    t.tm_isdst = -1;
    mktime(&t);
    return (uint32_t)(t.tm_year + 1900) * 10000 + (uint32_t)(t.tm_mon + 1) * 100 +
           (uint32_t)t.tm_mday;
}

static uint32_t energy_today_date()
{
    if (!time_mgr_is_synced()) return 0;
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    return (uint32_t)(local.tm_year + 1900) * 10000 + (uint32_t)(local.tm_mon + 1) * 100 +
           (uint32_t)local.tm_mday;
}

static void format_energy_date(uint32_t date, char (&out)[16])
{
    snprintf(out, sizeof(out), "%04u-%02u-%02u", (unsigned)(date / 10000 % 10000),
             (unsigned)(date / 100 % 100), (unsigned)(date % 100));
}

static void add_energy_date(cJSON* o, const char* key, uint32_t date)
{
    if (date == 0) {
        cJSON_AddNullToObject(o, key);
        return;
    }
    char s[16];
    format_energy_date(date, s);
    cJSON_AddStringToObject(o, key, s);
}

static cJSON* energy_modes_json(const uint32_t (&v)[energy::kModes])
{
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "heating", v[energy::BUCKET_HEATING]);
    cJSON_AddNumberToObject(o, "cooling", v[energy::BUCKET_COOLING]);
    cJSON_AddNumberToObject(o, "hot_water", v[energy::BUCKET_HOT_WATER]);
    return o;
}

static cJSON* energy_day_json(const energy::DayRecord& r, bool final)
{
    cJSON* o = cJSON_CreateObject();
    add_energy_date(o, "date", r.date);
    cJSON_AddBoolToObject(o, "final", final);
    cJSON_AddNumberToObject(o, "utc_offset_min", r.utc_offset_min);

    cJSON* e = cJSON_AddObjectToObject(o, "electrical_wh");
    cJSON_AddNumberToObject(e, "heating", r.elec_wh[energy::BUCKET_HEATING]);
    cJSON_AddNumberToObject(e, "cooling", r.elec_wh[energy::BUCKET_COOLING]);
    cJSON_AddNumberToObject(e, "hot_water", r.elec_wh[energy::BUCKET_HOT_WATER]);
    cJSON_AddNumberToObject(e, "standby", r.elec_wh[energy::BUCKET_STANDBY]);
    cJSON_AddNumberToObject(e, "unattributed", r.elec_unattributed_wh);
    cJSON_AddNumberToObject(e, "total", energy::total_elec_wh(r));
    cJSON_AddItemToObject(o, "thermal_wh", energy_modes_json(r.thermal_wh));
    cJSON_AddItemToObject(o, "covered_electrical_wh", energy_modes_json(r.covered_elec_wh));
    cJSON_AddItemToObject(o, "run_seconds", energy_modes_json(r.run_s));
    cJSON_AddNumberToObject(o, "starts", r.starts);

    cJSON* d = cJSON_AddObjectToObject(o, "defrost");
    cJSON_AddNumberToObject(d, "count", r.defrosts);
    cJSON_AddNumberToObject(d, "seconds", r.defrost_s);
    cJSON_AddNumberToObject(d, "thermal_wh", r.defrost_thermal_wh);

    cJSON* c = cJSON_AddObjectToObject(o, "coverage_seconds");
    cJSON_AddNumberToObject(c, "power", r.power_s);
    cJSON_AddNumberToObject(c, "thermal", r.thermal_s);

    cJSON* s = cJSON_AddObjectToObject(o, "source_seconds");
    cJSON_AddNumberToObject(s, "unit", r.source_s[energy::SOURCE_UNIT]);
    cJSON_AddNumberToObject(s, "external", r.source_s[energy::SOURCE_EXTERNAL]);
    cJSON_AddNumberToObject(s, "fallback", r.source_s[energy::SOURCE_FALLBACK]);
    cJSON_AddNumberToObject(s, "settling", r.source_s[energy::SOURCE_SETTLING]);

    if (r.flags & energy::DAY_OUTDOOR_SET) {
        cJSON* t = cJSON_AddObjectToObject(o, "outdoor_c");
        cJSON_AddNumberToObject(t, "min", r.outdoor_min_deci / 10.0);
        cJSON_AddNumberToObject(t, "avg", r.outdoor_avg_deci / 10.0);
        cJSON_AddNumberToObject(t, "max", r.outdoor_max_deci / 10.0);
        if (r.flags & energy::DAY_RUN_OUTDOOR_SET) {
            cJSON_AddNumberToObject(t, "run_avg", r.outdoor_run_avg_deci / 10.0);
        } else {
            cJSON_AddNullToObject(t, "run_avg");
        }
    } else {
        cJSON_AddNullToObject(o, "outdoor_c");
    }
    if (r.flags & energy::DAY_SETTINGS_SET) {
        cJSON* st = cJSON_AddObjectToObject(o, "settings");
        cJSON_AddNumberToObject(st, "flow_lpm", r.flow_lpm_x10 / 10.0);
        cJSON_AddNumberToObject(st, "glycol_pct", r.glycol_pct);
        cJSON_AddBoolToObject(st, "mixed", (r.flags & energy::DAY_MIXED_SETTINGS) != 0);
    } else {
        cJSON_AddNullToObject(o, "settings");
    }
    return o;
}

// GET /api/energy/daily[?from=YYYY-MM-DD&to=YYYY-MM-DD]
// One entry per local day that has data, oldest first: electrical energy per
// mode, estimated heat with the electricity of the same covered intervals,
// defrost, run time and coverage. Defaults to the last 31 days; at most
// kMaxDays per request. Today's open day is included with final=false.
static esp_err_t energy_daily_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    constexpr int kMaxDays = 400;

    energy::DayRecord today = {};
    const bool have_today = arctic::getEnergyToday(&today);
    energy::DayRecord pending = {};
    const bool have_pending = arctic::getEnergyPendingDay(&pending);
    uint32_t today_date = energy_today_date();
    if (today_date == 0 && have_today) today_date = today.date;
    if (today_date == 0) {
        send_json_error(req, "503 Service Unavailable", "Clock not set");
        return ESP_OK;
    }

    uint32_t to = today_date, from = 0;
    char query[96];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char param[16];
        if (httpd_query_key_value(query, "to", param, sizeof(param)) == ESP_OK &&
            !parse_energy_date(param, &to)) {
            send_json_error(req, "400 Bad Request", "to must be YYYY-MM-DD");
            return ESP_OK;
        }
        if (httpd_query_key_value(query, "from", param, sizeof(param)) == ESP_OK &&
            !parse_energy_date(param, &from)) {
            send_json_error(req, "400 Bad Request", "from must be YYYY-MM-DD");
            return ESP_OK;
        }
    }
    if (from == 0) from = energy_date_add(to, -30);
    // Well-formed but awkward ranges are answered rather than rejected: a range
    // over the limit keeps its last kMaxDays days, and one that runs backwards
    // is empty. The reply echoes the range it actually covers.
    if (from <= to && energy_date_add(from, kMaxDays - 1) < to) {
        from = energy_date_add(to, -(kMaxDays - 1));
    }

    auto* days = static_cast<energy::DayRecord*>(heap_caps_malloc(
        sizeof(energy::DayRecord) * kMaxDays, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!days) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    size_t n = energy::store_read_days(from, to, days, kMaxDays);

    set_json_content_type(req);
    char head[160];
    char from_s[16], to_s[16];
    format_energy_date(from, from_s);
    format_energy_date(to, to_s);
    int hn = snprintf(head, sizeof(head), "{\"from\":\"%s\",\"to\":\"%s\",\"days\":[", from_s,
                      to_s);
    httpd_resp_send_chunk(req, head, hn);

    bool first = true;
    auto emit_day = [&](const energy::DayRecord& r, bool final) {
        cJSON* o = energy_day_json(r, final);
        char* js = o ? cJSON_PrintUnformatted(o) : nullptr;
        if (js) {
            if (!first) httpd_resp_send_chunk(req, ",", 1);
            httpd_resp_send_chunk(req, js, strlen(js));
            first = false;
            cJSON_free(js);
        }
        if (o) cJSON_Delete(o);
    };
    for (size_t i = 0; i < n; i++) {
        // A closed day can't also be the open one; skip a stale duplicate.
        if (have_today && days[i].date == today.date) continue;
        emit_day(days[i], true);
    }
    const bool stored_last = n > 0;
    const uint32_t last_stored = stored_last ? days[n - 1].date : 0;
    heap_caps_free(days);
    // A day closed moments ago that isn't in flash yet comes after every
    // stored day.
    if (have_pending && pending.date >= from && pending.date <= to &&
        (!have_today || pending.date != today.date) &&
        (!stored_last || pending.date > last_stored)) {
        emit_day(pending, true);
    }
    // The open day: normally today, but a day the unit couldn't close yet
    // (disconnected over midnight) is reported as it stands, still not final.
    if (have_today && today.date >= from && today.date <= to) emit_day(today, false);

    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/energy/totals
// Running totals since install or factory reset: every closed day plus today
// so far. They only ever grow while reset_id stays the same, so they suit
// Home Assistant's total_increasing energy sensors.
static esp_err_t energy_totals_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    arctic::EnergyTotals t = {};
    arctic::getEnergyTotals(&t);

    cJSON* root = cJSON_CreateObject();
    if (t.have_reset_id) {
        char id[9];
        snprintf(id, sizeof(id), "%08lx", (unsigned long)t.reset_id);
        cJSON_AddStringToObject(root, "reset_id", id);
    } else {
        cJSON_AddNullToObject(root, "reset_id");
    }
    add_energy_date(root, "since", t.since_date);
    add_energy_date(root, "through", t.through_date);
    cJSON_AddBoolToObject(root, "includes_today", t.includes_today);
    cJSON_AddNumberToObject(root, "electrical_wh", t.elec_wh);
    cJSON_AddItemToObject(root, "thermal_wh", energy_modes_json(t.thermal_wh));
    cJSON_AddItemToObject(root, "covered_electrical_wh", energy_modes_json(t.covered_elec_wh));
    set_json_content_type(req);
    char* js = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, js ? js : "{}");
    if (js) cJSON_free(js);
    cJSON_Delete(root);
    return ESP_OK;
}

static uint32_t local_date_of(time_t t)
{
    struct tm local;
    localtime_r(&t, &local);
    return (uint32_t)(local.tm_year + 1900) * 10000 + (uint32_t)(local.tm_mon + 1) * 100 +
           (uint32_t)local.tm_mday;
}

static bool query_epoch(const char* query, const char* key, uint32_t* out)
{
    char param[16];
    if (httpd_query_key_value(query, key, param, sizeof(param)) != ESP_OK) return true;
    if (param[0] < '0' || param[0] > '9') return false;
    char* end = nullptr;
    const unsigned long long v = strtoull(param, &end, 10);
    if (end == param || *end != '\0' || v == 0 || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

// GET /api/energy/runs[?from=<epoch>&to=<epoch>]
// Per-run summaries (estimated COP and outdoor temperature) for compressor
// runs overlapping the range, oldest first, including the run in progress.
// Defaults to the last 24 h; at most kMaxSpan per request. Run lists come
// from the telemetry (temperature-history); a summary is attached to the run
// it overlaps most.
static esp_err_t energy_runs_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    constexpr uint32_t kMaxSpan = 3 * 86400;
    constexpr size_t kCap = 5 * energy::kMaxRunsPerDay + 8;
    if (!time_mgr_is_synced()) {
        send_json_error(req, "503 Service Unavailable", "Clock not set");
        return ESP_OK;
    }
    uint32_t to = (uint32_t)time(nullptr) + 1, from = 0;
    char query[96];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (!query_epoch(query, "to", &to) || !query_epoch(query, "from", &from)) {
            send_json_error(req, "400 Bad Request", "from and to must be unix seconds");
            return ESP_OK;
        }
    }
    if (from == 0) from = to > 86400 ? to - 86400 : 0;
    if (from < to && to - from > kMaxSpan) from = to - kMaxSpan;

    auto* runs = static_cast<energy::RunRecord*>(heap_caps_malloc(
        sizeof(energy::RunRecord) * kCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!runs) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    // A run is stored under the day it started, so start a day early.
    size_t n = 0;
    if (from < to) {
        const uint32_t last = local_date_of((time_t)to);
        for (uint32_t d = energy::date_add_days(local_date_of((time_t)from), -1);
             d <= last && n < kCap; d = energy::date_add_days(d, 1)) {
            n += energy::store_read_runs(d, runs + n, kCap - n);
        }
    }
    energy::RunRecord live[8];
    const size_t live_n = arctic::getEnergyUnstoredRuns(live, 8);

    set_json_content_type(req);
    char buf[320];
    int len = snprintf(buf, sizeof(buf), "{\"from\":%lu,\"to\":%lu,\"runs\":[",
                       (unsigned long)from, (unsigned long)to);
    httpd_resp_send_chunk(req, buf, len);
    static const char* const kModeNames[] = {"heating", "cooling", "hot_water"};
    bool first = true;
    auto emit = [&](const energy::RunRecord& r) {
        if (r.end_s <= from || r.start_s >= to) return;
        char cop[16] = "null", outdoor[16] = "null";
        energy::RunTotals t;
        t.add(r);
        const int32_t x10 = t.cop_x10();
        if (x10 >= 0) snprintf(cop, sizeof(cop), "%ld.%ld", (long)(x10 / 10), (long)(x10 % 10));
        int16_t deci = 0;
        if (t.outdoor(&deci)) snprintf(outdoor, sizeof(outdoor), "%.1f", deci / 10.0);
        len = snprintf(buf, sizeof(buf),
                       "%s{\"start\":%lu,\"end\":%lu,\"open\":%s,\"mode\":\"%s\","
                       "\"electrical_wh\":%lu,\"thermal_wh\":%lu,\"covered_electrical_wh\":%lu,"
                       "\"cop\":%s,\"outdoor_c\":%s,\"outdoor_seconds\":%lu}",
                       first ? "" : ",", (unsigned long)r.start_s, (unsigned long)r.end_s,
                       (r.flags & energy::RUN_OPEN) ? "true" : "false",
                       kModeNames[r.bucket < energy::kModes ? r.bucket : 0],
                       (unsigned long)r.elec_wh, (unsigned long)r.thermal_wh,
                       (unsigned long)r.covered_elec_wh, cop, outdoor,
                       (unsigned long)r.outdoor_s);
        httpd_resp_send_chunk(req, buf, len);
        first = false;
    };
    // Stored runs come in day and start order; one not yet stored (or the
    // open one, saved ahead of a restart) replaces a stored copy.
    for (size_t i = 0; i < n; i++) {
        bool newer = false;
        for (size_t j = 0; j < live_n && !newer; j++) newer = live[j].start_s == runs[i].start_s;
        if (!newer) emit(runs[i]);
    }
    heap_caps_free(runs);
    for (size_t j = 0; j < live_n; j++) emit(live[j]);
    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/heatpump/home-history
// The last 4 hours as the device home screen draws it: the tank trend
// averaged into fixed buckets, compressor runs, fault spans and the run
// summary (last run, starts in the last hour, newest setpoint). The summary
// looks back 24 h so an older last run still shows. Computed with the same
// helpers as the device chart so both always agree.
static esp_err_t heatpump_home_history_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    constexpr uint32_t kWindowSeconds = 4 * 60 * 60;
    constexpr uint32_t kSummarySeconds = 24 * 60 * 60;
    constexpr size_t kSampleCap = 3600;  // 24 h at 30 s is 2880
    constexpr size_t kBuckets = 150;
    constexpr size_t kMaxRuns = 160;
    constexpr size_t kMaxFaults = 16;
    constexpr size_t kMaxDefrosts = 16;
    constexpr size_t kMaxFreezes = 16;

    uint32_t end = 0;
    time_t now = 0;
    time(&now);
    if (time_mgr_is_synced() && now > 0) {
        end = (uint32_t)now + 1;
    } else {
        history_storage_latest_telemetry_timestamp(&end);
        if (end > 0) end += 1;
    }
    if (end < kSummarySeconds) end = kSummarySeconds;
    const uint32_t start = end - kWindowSeconds;
    const uint32_t summary_start = end - kSummarySeconds;

    struct Work {
        history_telemetry_sample_t samples[kSampleCap];
        home_run_t runs[kMaxRuns];
        int16_t tank[kBuckets];
        bool tank_ok[kBuckets];
        fault_interval_t faults[kMaxFaults];
        fault_interval_t defrosts[kMaxDefrosts];
        fault_interval_t freezes[kMaxFreezes];
    };
    auto* w = static_cast<Work*>(heap_caps_calloc(1, sizeof(Work),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!w) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }

    size_t count = 0;
    if (history_storage_query_telemetry(summary_start, end, w->samples, kSampleCap, &count) !=
        ESP_OK) {
        heap_caps_free(w);
        send_json_error(req, "500 Internal Server Error",
                        "Failed to query telemetry history");
        return ESP_OK;
    }
    home_run_summary_t summary = {};
    size_t run_count =
        home_stats_runs(w->samples, count, end, w->runs, kMaxRuns, &summary);
    home_last_run_resolve(&summary, w->samples, count, summary_start, end);
    run_count = home_stats_drop_runs_before(w->runs, run_count, start);
    home_stats_tank_series(w->samples, count, start, end, w->tank, w->tank_ok, kBuckets);
    size_t fault_total = 0;
    size_t defrost_count = 0, freeze_count = 0;
    const size_t fault_count =
        chart_spans_query(start, end, w->faults, kMaxFaults, &fault_total,
                          w->defrosts, kMaxDefrosts, &defrost_count,
                          w->freezes, kMaxFreezes, &freeze_count);

    set_json_content_type(req);

    constexpr size_t kOutCap = 4096;
    char* out = (char*)heap_caps_malloc(kOutCap, MALLOC_CAP_SPIRAM);
    size_t out_len = 0;
    auto flush_out = [&](void) {
        if (out && out_len > 0) {
            httpd_resp_send_chunk(req, out, out_len);
            out_len = 0;
        }
    };
    auto emit = [&](const char* s, size_t n) {
        if (!out || n >= kOutCap) {
            flush_out();
            httpd_resp_send_chunk(req, s, n);
            return;
        }
        if (out_len + n > kOutCap) flush_out();
        memcpy(out + out_len, s, n);
        out_len += n;
    };
    char line[256];
    auto emitf = [&](const char* fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);
        if (n < 0) n = 0;
        if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
        emit(line, (size_t)n);
    };
    auto mode_name = [](uint8_t mode) -> const char* {
        if (mode == HISTORY_TELEMETRY_MODE_COOLING) return "cooling";
        if (mode == HISTORY_TELEMETRY_MODE_HOT_WATER) return "hot_water";
        return "heating";
    };

    emitf("{\"start\":%u,\"end\":%u,\"bucket_seconds\":%u,\"tank\":[",
          (unsigned)start, (unsigned)end, (unsigned)(kWindowSeconds / kBuckets));
    for (size_t i = 0; i < kBuckets; i++) {
        if (w->tank_ok[i]) emitf("%s%d", i ? "," : "", (int)w->tank[i]);
        else emitf("%snull", i ? "," : "");
    }
    emit("],\"runs\":[", 10);
    for (size_t i = 0; i < run_count; i++) {
        const home_run_t& r = w->runs[i];
        if (r.end) {
            emitf("%s{\"start\":%u,\"end\":%u,\"mode\":\"%s\"}", i ? "," : "",
                  (unsigned)r.start, (unsigned)r.end, mode_name(r.mode));
        } else {
            emitf("%s{\"start\":%u,\"end\":null,\"mode\":\"%s\"}", i ? "," : "",
                  (unsigned)r.start, mode_name(r.mode));
        }
    }
    emit("],\"faults\":[", 12);
    for (size_t i = 0; i < fault_count; i++) {
        const fault_interval_t& f = w->faults[i];
        const arctic::MaconFaultBit* fb = arctic::macon_fault_bit_for_site(
            static_cast<arctic::MaconFaultSiteId>(f.site));
        char end_buf[12];
        if (f.end) snprintf(end_buf, sizeof(end_buf), "%u", (unsigned)f.end);
        else strcpy(end_buf, "null");
        if (fb) {
            // Codes, labels and help URLs are fixed ASCII tables: no escaping.
            emitf("%s{\"fault_code\":\"%s\",\"fault_label\":\"%s\",\"help_url\":\"%s\","
                  "\"start\":%u,\"end\":%s}",
                  i ? "," : "", fb->code, fb->label, arctic::faultHelpUrl(fb->code),
                  (unsigned)f.start, end_buf);
        } else {
            emitf("%s{\"fault_code\":null,\"fault_label\":null,\"help_url\":null,"
                  "\"start\":%u,\"end\":%s}",
                  i ? "," : "", (unsigned)f.start, end_buf);
        }
    }
    // Defrost and freeze-protection spans (end null = still running).
    auto emit_spans = [&](const fault_interval_t* list, size_t n) {
        for (size_t i = 0; i < n; i++) {
            const fault_interval_t& d = list[i];
            if (d.end) {
                emitf("%s{\"start\":%u,\"end\":%u}", i ? "," : "", (unsigned)d.start,
                      (unsigned)d.end);
            } else {
                emitf("%s{\"start\":%u,\"end\":null}", i ? "," : "", (unsigned)d.start);
            }
        }
    };
    emitf("],\"fault_total\":%u,\"defrosts\":[", (unsigned)fault_total);
    emit_spans(w->defrosts, defrost_count);
    emitf("],\"freeze_protection\":[");
    emit_spans(w->freezes, freeze_count);
    static constexpr char kSummaryOpen[] = "],\"summary\":{\"current_start\":";
    emit(kSummaryOpen, sizeof(kSummaryOpen) - 1);
    if (summary.current.start) emitf("%u", (unsigned)summary.current.start);
    else emit("null", 4);
    emit(",\"last\":", 8);
    if (summary.last.start) {
        emitf("{\"start\":%u,\"end\":%u,\"mode\":\"%s\"}", (unsigned)summary.last.start,
              (unsigned)summary.last.end, mode_name(summary.last.mode));
    } else {
        emit("null", 4);
    }
    emitf(",\"starts_last_hour\":%u,\"setpoint\":", (unsigned)summary.starts_last_hour);
    if (summary.setpoint_valid) emitf("%d", (int)summary.setpoint_deci_c);
    else emit("null", 4);
    emit("}}", 2);

    heap_caps_free(w);
    flush_out();
    if (out) free(out);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// ============================================================================
// Events API
// ============================================================================

static esp_err_t events_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);
    
    constexpr int kDefaultLimit = 128;
    constexpr int kMaxLimit = 128;
    int offset = 0;
    int limit = kDefaultLimit;
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char param[16];
        if (httpd_query_key_value(query, "offset", param, sizeof(param)) == ESP_OK) {
            offset = atoi(param);
            if (offset < 0) offset = 0;
        }
        if (httpd_query_key_value(query, "limit", param, sizeof(param)) == ESP_OK) {
            limit = atoi(param);
            if (limit < 1) limit = 1;
            if (limit > kMaxLimit) limit = kMaxLimit;
        }
    }

    event_entry_t events[kMaxLimit];
    int count = event_log_get(events, limit, offset);
    
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "total", event_log_count());
    cJSON_AddNumberToObject(root, "offset", offset);
    cJSON_AddNumberToObject(root, "count", count);
    cJSON_AddNumberToObject(root, "current_boot_id", event_log_current_boot_id());
    // Durable brownout tracking (survives the reboot a brownout causes).
    cJSON_AddNumberToObject(root, "brownout_count", boot_stats_brownout_count());
    cJSON_AddStringToObject(root, "last_reset_reason",
                            boot_stats_reset_reason_name(boot_stats_last_reset_reason()));
    cJSON* arr = cJSON_AddArrayToObject(root, "events");
    
    for (int i = 0; i < count; i++) {
        cJSON* evt = event_json_create(events[i]);
        if (evt) cJSON_AddItemToArray(arr, evt);

    }
    
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    
    return ESP_OK;
}

static esp_err_t events_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);
    
    event_log_clear();
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// POST /api/brownout/clear - Reset the persistent brownout counter
static esp_err_t brownout_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);

    // #461: outside flash mode nothing here can be saved. Refuse the whole
    // clear (counters, badge and pin) rather than clearing RAM copies that
    // would come back at the next restart.
    if (!nvs_guard_persistent()) {
        char refused[256];
        boot_evidence_brownout_clear_refused(refused, sizeof(refused));
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, refused);
        return ESP_OK;
    }
    
    // RAM counters clear even if saving them fails; the response says which.
    const esp_err_t counters_err = boot_stats_clear();
    // Also clear the brownout notification badge so acknowledging the counter
    // from the web/API dismisses the bell everywhere.
    bsp_display_lock(0);
    status_bar_clear_notification(STATUS_BAR_NOTIFY_BROWNOUT);
    bsp_display_unlock();
    // The pinned boot-evidence pair (#459) is cleared here only, never by the
    // panel's badge acknowledgement (which calls boot_stats_clear() alone).
    char body[320];
    const int status = boot_evidence_brownout_clear(counters_err, body, sizeof(body));
    if (status != 200) httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

// GET /api/boot-evidence - Boot evidence (#459): marker, platform identity,
// this boot's record, the last 8 saved boot records and the pinned pair.
// Read-only; built from a RAM snapshot (no flash I/O).
static esp_err_t boot_evidence_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    cJSON* root = boot_evidence_create_json();
    if (root == nullptr) {
        send_json_error(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        send_json_error(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }
    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

// POST /api/heatpump/fault-notice/clear - Acknowledge the heat pump problems
// notification (forgets the saved summary as well)
static esp_err_t fault_notice_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);

    fault_notice_clear();
    bsp_display_lock(0);
    status_bar_clear_notification(STATUS_BAR_NOTIFY_HEATPUMP_FAULT);
    bsp_display_unlock();
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// POST /api/performance/sensor-notice/clear - Acknowledge the "temperature
// sensor offline" notification
static esp_err_t ext_sensor_notice_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);

    ext_sensor_notice_clear();
    bsp_display_lock(0);
    status_bar_clear_notification(STATUS_BAR_NOTIFY_EXT_SENSOR);
    bsp_display_unlock();
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// ============================================================================
// Display API
// ============================================================================

static esp_err_t display_brightness_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    int brightness = display_screen_get_brightness();
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"brightness\":%d}", brightness);
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

static esp_err_t display_brightness_put_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    char body[96];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    cJSON* root = cJSON_Parse(body);
    cJSON* brightness = root ? cJSON_GetObjectItem(root, "brightness") : NULL;
    if (!cJSON_IsNumber(brightness) || brightness->valueint < 5 || brightness->valueint > 100) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "brightness must be between 5 and 100");
        return ESP_OK;
    }
    int value = brightness->valueint;
    cJSON_Delete(root);

    if (!display_screen_set_brightness(value)) {
        send_json_error(req, "500 Internal Server Error", "Unable to save brightness");
        return ESP_OK;
    }
    set_json_content_type(req);
    char response[64];
    snprintf(response, sizeof(response), "{\"success\":true,\"brightness\":%d}", value);
    httpd_resp_sendstr(req, response);
    return ESP_OK;
}

static const char* language_code(language_t language)
{
    switch (language) {
        case LANG_FRENCH: return "fr";
        case LANG_SPANISH: return "es";
        case LANG_ENGLISH:
        default: return "en";
    }
}

static cJSON* create_preferences_json(void)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "demo_mode", app_prefs_is_demo_mode());
    cJSON_AddStringToObject(root, "temp_unit",
        app_prefs_get_temp_unit() == TEMP_UNIT_FAHRENHEIT ? "fahrenheit" : "celsius");
    cJSON_AddStringToObject(root, "device_name", app_prefs_get_device_name());
    cJSON_AddNumberToObject(root, "brightness", display_screen_get_brightness());
    cJSON_AddStringToObject(root, "language",
        i18n_get_language_name(i18n_get_language()));
    cJSON_AddStringToObject(root, "language_code", language_code(i18n_get_language()));
    cJSON_AddBoolToObject(root, "format_24h", time_mgr_get_24h_format());
    cJSON_AddStringToObject(root, "timezone", time_mgr_get_timezone());
    return root;
}

static esp_err_t preferences_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    cJSON* root = create_preferences_json();
    char* json = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t preferences_patch_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    char body[512];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    cJSON* root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* demo_mode = cJSON_GetObjectItem(root, "demo_mode");
    cJSON* temp_unit = cJSON_GetObjectItem(root, "temp_unit");
    cJSON* language = cJSON_GetObjectItem(root, "language");
    cJSON* device_name = cJSON_GetObjectItem(root, "device_name");
    bool any = demo_mode || temp_unit || language || device_name;
    if ((demo_mode && !cJSON_IsBool(demo_mode)) ||
        (temp_unit && (!cJSON_IsString(temp_unit) ||
            (strcmp(temp_unit->valuestring, "celsius") != 0 &&
             strcmp(temp_unit->valuestring, "fahrenheit") != 0))) ||
        (language && (!cJSON_IsString(language) ||
            (strcmp(language->valuestring, "en") != 0 &&
             strcmp(language->valuestring, "fr") != 0 &&
             strcmp(language->valuestring, "es") != 0))) ||
        (device_name && !cJSON_IsString(device_name))) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Invalid preference value");
        return ESP_OK;
    }
    if (!any) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "No supported preferences supplied");
        return ESP_OK;
    }

    bool reboot_required = false;
    bool name_changed = false;
    if (demo_mode) {
        bool enabled = cJSON_IsTrue(demo_mode);
        reboot_required = enabled != app_prefs_is_demo_mode();
        app_prefs_set_demo_mode(enabled);
    }
    if (device_name) {
        char normalized[APP_PREFS_DEVICE_NAME_MAX_BYTES];
        char err[96];
        if (!device_name_validate_and_normalize(device_name->valuestring,
                                                normalized, sizeof(normalized),
                                                err, sizeof(err))) {
            cJSON_Delete(root);
            send_json_error(req, "400 Bad Request", err);
            return ESP_OK;
        }
        name_changed = strcmp(normalized, app_prefs_get_device_name()) != 0;
        app_prefs_set_device_name(normalized);
        wifi_mgr_refresh_hostname();
    }
    if (temp_unit) {
        app_prefs_set_temp_unit(
            strcmp(temp_unit->valuestring, "fahrenheit") == 0
                ? TEMP_UNIT_FAHRENHEIT : TEMP_UNIT_CELSIUS);
    }
    if (language) {
        language_t value = LANG_ENGLISH;
        if (strcmp(language->valuestring, "fr") == 0) value = LANG_FRENCH;
        if (strcmp(language->valuestring, "es") == 0) value = LANG_SPANISH;
        if (value != i18n_get_language()) {
            i18n_set_language(value);
            bsp_display_lock(0);
            ui_language_changed();
            bsp_display_unlock();
        }
    }
    if (name_changed) {
        bsp_display_lock(0);
        heatpump_screen_update_device_name();
        bsp_display_unlock();
    }
    cJSON_Delete(root);

    cJSON* response = create_preferences_json();
    cJSON_AddBoolToObject(response, "success", true);
    cJSON_AddBoolToObject(response, "reboot_required", reboot_required);
    set_json_content_type(req);
    char* json = cJSON_PrintUnformatted(response);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(response);
    return ESP_OK;
}

static esp_err_t factory_reset_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    char body[96];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Confirmation required");
        return ESP_OK;
    }
    body[received] = '\0';
    cJSON* root = cJSON_Parse(body);
    cJSON* confirm = root ? cJSON_GetObjectItem(root, "confirm") : NULL;
    bool confirmed = cJSON_IsString(confirm) &&
                     strcmp(confirm->valuestring, "factory-reset") == 0;
    cJSON_Delete(root);
    if (!confirmed) {
        send_json_error(req, "400 Bad Request", "Set confirm to factory-reset");
        return ESP_OK;
    }
    if (!factory_reset_start()) {
        send_json_error(req, "500 Internal Server Error", "Unable to start factory reset");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"restarting\":true}");
    return ESP_OK;
}

// ============================================================================
// Logs API
// ============================================================================

static esp_err_t logs_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);

    // Parse query parameters: ?since=<seq>&level=<E|W|I|D|V>&limit=<n>
    uint32_t since_seq = 0;
    esp_log_level_t min_level = ESP_LOG_VERBOSE;  // Default: all levels
    int limit = LOG_BUFFER_MAX_ENTRIES;

    char query[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char param[32];

        if (httpd_query_key_value(query, "since", param, sizeof(param)) == ESP_OK) {
            since_seq = (uint32_t)atoi(param);
        }
        if (httpd_query_key_value(query, "limit", param, sizeof(param)) == ESP_OK) {
            int l = atoi(param);
            if (l > 0 && l < limit) limit = l;
        }
        if (httpd_query_key_value(query, "level", param, sizeof(param)) == ESP_OK) {
            switch (param[0]) {
                case 'E': case 'e': min_level = ESP_LOG_ERROR;   break;
                case 'W': case 'w': min_level = ESP_LOG_WARN;    break;
                case 'I': case 'i': min_level = ESP_LOG_INFO;    break;
                case 'D': case 'd': min_level = ESP_LOG_DEBUG;   break;
                case 'V': case 'v': min_level = ESP_LOG_VERBOSE; break;
            }
        }
    }

    // Allocate entries on heap (each entry is ~220 bytes, 256 entries = ~56 KB)
    log_entry_t* entries = (log_entry_t*)malloc(limit * sizeof(log_entry_t));
    if (!entries) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }

    int count = log_buffer_get(entries, limit, since_seq, min_level);

    // Streamed one entry at a time. Building the whole document as a cJSON tree
    // put ~1500 nodes -- every one under CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL's
    // 512-byte threshold, so every one in internal RAM -- live simultaneously,
    // which drove the internal heap to zero on every request (#234). Peak usage
    // is now one entry. cJSON still does the per-entry encoding so that string
    // escaping stays correct.
    char head[128];
    int hn = snprintf(head, sizeof(head), "{\"total\":%d,\"latest_seq\":%lu,\"entries\":[",
                      log_buffer_count(), (unsigned long)log_buffer_get_latest_seq());
    if (!send_chunk(req, head, hn)) {
        free(entries);
        return ESP_OK;
    }

    for (int i = 0; i < count; i++) {
        cJSON* entry = cJSON_CreateObject();
        if (!entry) continue;
        cJSON_AddNumberToObject(entry, "seq", entries[i].seq);
        cJSON_AddNumberToObject(entry, "uptime_ms", entries[i].uptime_ms);
        cJSON_AddStringToObject(entry, "level", log_level_char(entries[i].level));
        cJSON_AddStringToObject(entry, "tag", entries[i].tag);
        cJSON_AddStringToObject(entry, "message", entries[i].message);

        char* entry_str = cJSON_PrintUnformatted(entry);
        cJSON_Delete(entry);
        if (!entry_str) continue;

        bool ok = (i == 0 || send_chunk(req, ",", 1)) &&
                  send_chunk(req, entry_str, strlen(entry_str));
        free(entry_str);
        if (!ok) {
            free(entries);
            return ESP_OK;
        }
    }

    free(entries);

    send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);

    return ESP_OK;
}

static esp_err_t logs_clear_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    set_json_content_type(req);

    log_buffer_clear();
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// GET /api/logs/persisted - Return the debug-log tail snapshotted to flash on
// the PREVIOUS boot. This is the run-up to any wedge/crash that was recovered by
// a reboot (the RAM ring in /api/logs only covers the CURRENT boot). Served as
// text/plain for easy reading; a short metadata preamble precedes the log.
static esp_err_t logs_persisted_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");

    log_persist_prev_info_t info;
    log_persist_get_previous_info(&info);

    if (!info.present) {
        httpd_resp_sendstr(req,
            "# no persisted debug-log snapshot from a previous boot\n");
        return ESP_OK;
    }

    const char* reason_str =
        (info.reason == LOG_PERSIST_REASON_SEVERITY)  ? "severity" :
        (info.reason == LOG_PERSIST_REASON_MANUAL)    ? "manual"   : "heartbeat";

    char hdr[192];
    int hn = snprintf(hdr, sizeof(hdr),
        "# persisted debug log (previous boot)\n"
        "# seq=%lu boot_id=%08lx len=%lu reason=%s\n\n",
        (unsigned long)info.seq, (unsigned long)info.boot_id,
        (unsigned long)info.len, reason_str);
    if (hn > 0) httpd_resp_send_chunk(req, hdr, hn);

    char* buf = (char*)malloc(info.len + 1);
    if (!buf) {
        httpd_resp_send_chunk(req, "# (out of memory reading snapshot)\n", 34);
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_OK;
    }
    size_t n = log_persist_get_previous(buf, info.len + 1);
    if (n > 0) httpd_resp_send_chunk(req, buf, n < info.len ? n : info.len);
    free(buf);

    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/logs/coredump - Stream the raw ELF core dump saved by the last
// crash, for decoding with `esp-coredump info_corefile -t raw` against the
// matching firmware ELF. 404 when there is none.
static esp_err_t logs_coredump_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    const size_t size = crash_dump_size();
    if (size == 0) {
        send_json_error(req, "404 Not Found", "No core dump saved");
        return ESP_OK;
    }

    constexpr size_t kChunk = 4096;
    char* buf = (char*)malloc(kChunk);
    if (!buf) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
    for (size_t off = 0; off < size; off += kChunk) {
        const size_t n = (size - off < kChunk) ? size - off : kChunk;
        if (crash_dump_read(off, buf, n) != ESP_OK ||
            httpd_resp_send_chunk(req, buf, n) != ESP_OK) {
            // Headers are already out, so the only way to signal the failure
            // is to cut the transfer short.
            free(buf);
            return ESP_FAIL;
        }
    }
    free(buf);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// GET /api/diagnostics/nvs-image - the settings partition image (#461).
//
// Only exists while the unit runs from a RAM copy or defaults: it serves the
// snapshot nvs_guard took from flash at the failed mount, so it is never a
// mix of old and new data and never reads live flash. 404 "no_snapshot" in
// the normal case. The image holds Wi-Fi passwords, API keys and the TLS key,
// so it needs a completed admin browser session (no API key, no integration
// credential). In HTTP mode (no admin certificate) it crosses the LAN in the
// clear, like every other admin response; see docs/openapi.yaml.
static bool nvs_image_auth_ok(httpd_req_t* req)
{
    return auth_mgr_setup_complete() && check_web_auth(req);
}

static void nvs_image_filename(char* out, size_t n)
{
    // Accents fold to ASCII ("Chalet Été" -> "Chalet-Ete"); MAC if nothing is left.
    char who[40] = "";
    if (filename_slug::make(app_prefs_get_device_name(), who, sizeof(who)) == 0) {
        uint8_t mac[6] = {0};
        if (wifi_mgr_get_mac_addr(mac)) {
            snprintf(who, sizeof(who), "%02x%02x%02x", mac[3], mac[4], mac[5]);
        } else {
            snprintf(who, sizeof(who), "controller");
        }
    }
    time_t now = time(nullptr);
    struct tm tm_now = {};
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 >= 2024) {
        snprintf(out, n, "attachment; filename=\"arctic-settings-backup-%s-%04d-%02d-%02d.bin\"",
                 who, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
    } else {
        snprintf(out, n, "attachment; filename=\"arctic-settings-backup-%s.bin\"", who);
    }
}

// The event goes to the flash journal, which must not be written from the
// slow_req worker (its stack is in PSRAM, and flash writes turn the cache
// off). A short-lived task with an internal stack records it instead. At
// most one is pending; a second download while it runs is logged only.
static std::atomic<bool> s_backup_event_pending{false};

static void backup_event_task(void*)
{
    event_log_record(EVENT_SETTINGS_BACKUP_DOWNLOADED, 0);
    s_backup_event_pending.store(false);
    vTaskDelete(nullptr);
}

static void queue_backup_event(void)
{
    if (s_backup_event_pending.exchange(true)) return;
    if (xTaskCreate(backup_event_task, "nvs_bk_evt", 4096, nullptr, 3, nullptr) != pdPASS) {
        s_backup_event_pending.store(false);
        ESP_LOGW(TAG, "settings backup event not recorded (no memory for its task)");
    }
}

static esp_err_t diagnostics_nvs_image_get_handler(httpd_req_t* req)
{
    size_t len = 0;
    const uint8_t* img = nvs_guard_snapshot(&len);
    if (!slow_request_on_worker()) {
        if (!nvs_image_auth_ok(req)) {
            send_json_error(req, "401 Unauthorized", "Admin sign-in required");
            return ESP_OK;
        }
        if (!img || len == 0) {
            httpd_resp_set_status(req, "404 Not Found");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_sendstr(req, "{\"error\":\"no_snapshot\"}");
            return ESP_OK;
        }
        // 64+ chunks over a slow link: off the server thread.
        return slow_request_defer(req, diagnostics_nvs_image_get_handler);
    }
    // Worker. The snapshot is immutable for the rest of the boot (PSRAM).
    if (!img || len == 0) return ESP_FAIL;
    char disposition[128];
    nvs_image_filename(disposition, sizeof(disposition));
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    constexpr size_t kChunk = 4096;
    for (size_t off = 0; off < len; off += kChunk) {
        if (slow_request_aborting()) return ESP_FAIL;
        const size_t n = (len - off < kChunk) ? len - off : kChunk;
        if (httpd_resp_send_chunk(req, reinterpret_cast<const char*>(img + off), n) != ESP_OK) {
            return ESP_FAIL;   // headers are out; cutting the transfer is the signal
        }
    }
    // Only a transfer that went out in full counts as a download.
    if (httpd_resp_send_chunk(req, NULL, 0) != ESP_OK) return ESP_FAIL;
    queue_backup_event();
    ESP_LOGI(TAG, "settings backup downloaded (%u bytes)", (unsigned)len);
    return ESP_OK;
}

// DELETE /api/logs/coredump - Erase the saved core dump.
static esp_err_t logs_coredump_delete_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (crash_dump_erase() != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "Could not erase the core dump");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// ============================================================================
// Screenshot
// ============================================================================

/**
 * Write callback that forwards PNG data to the HTTP chunked response.
 */
static esp_err_t png_http_write(void *ctx, const void *buf, size_t len)
{
    if (slow_request_aborting()) {
        return ESP_ERR_INVALID_STATE;
    }
    return httpd_resp_send_chunk((httpd_req_t *)ctx, (const char *)buf, len);
}

/**
 * Capture the live screen and send it as a hardware-encoded JPEG.
 *
 * Unlike the PNG path this does not swap channels. LVGL's RGB888 stores B,G,R
 * in memory and the P4 encoder's JPEG_ENCODE_IN_FORMAT_RGB888 is defined as
 * ESP_COLOR_FOURCC_BGR24, so LVGL's output is already in the byte order the
 * peripheral wants. Skipping the swap avoids a per-pixel pass over ~2.7 MB.
 */
static esp_err_t screenshot_send_jpeg(httpd_req_t* req, int32_t w, int32_t h,
                                      uint32_t stride, uint8_t quality)
{
    /*
     * The encoder consumes tightly packed rows. With CONFIG_LV_DRAW_BUF_STRIDE_ALIGN=1
     * LVGL already produces those, so rather than carry a repacking path that
     * never executes and is therefore never tested, refuse loudly if that
     * assumption is ever broken by a config change. A wrong stride would
     * otherwise produce a silently skewed image.
     */
    if (stride != (uint32_t)w * 3) {
        ESP_LOGE(TAG, "stride %lu != packed %lu; JPEG path needs packed rows",
                 (unsigned long)stride, (unsigned long)((uint32_t)w * 3));
        send_json_error(req, "500 Internal Server Error",
                        "Display stride is not packed; JPEG encoding unavailable");
        return ESP_OK;
    }

    jpeg_screenshot_ctx_t ctx;
    esp_err_t err = jpeg_screenshot_begin(&ctx, (uint32_t)w, (uint32_t)h);
    if (err == ESP_ERR_INVALID_SIZE) {
        send_json_error(req, "500 Internal Server Error",
                        "Display dimensions are not a multiple of 8");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }

    lv_draw_buf_t snapshot;
    lv_draw_buf_init(&snapshot, w, h, LV_COLOR_FORMAT_RGB888, stride,
                     ctx.in_buf, ctx.in_capacity);

    if (!slow_request_display_lock()) {
        jpeg_screenshot_end(&ctx);
        return ESP_FAIL;
    }
    lv_obj_t* screen = lv_screen_active();
    lv_result_t snap_res = lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_RGB888, &snapshot);
#ifdef CONFIG_TEST_ENDPOINTS
    uint32_t top_stride = 0;
    uint8_t* top = snap_res == LV_RESULT_OK ? screenshot_take_top_layer(w, h, &top_stride) : nullptr;
    bsp_display_unlock();
    if (top) screenshot_blend_top_layer((uint8_t*)ctx.in_buf, stride, top, top_stride, w, h);
#else
    bsp_display_unlock();
#endif

    if (snap_res != LV_RESULT_OK) {
        ESP_LOGE(TAG, "Snapshot capture failed");
        jpeg_screenshot_end(&ctx);
        send_json_error(req, "500 Internal Server Error", "Snapshot capture failed");
        return ESP_OK;
    }

    uint32_t jpeg_len = 0;
    int64_t t0 = esp_timer_get_time();
    err = jpeg_screenshot_encode(&ctx, (uint32_t)w, (uint32_t)h, quality, &jpeg_len);
    int64_t encode_ms = (esp_timer_get_time() - t0) / 1000;

    if (err != ESP_OK || jpeg_len == 0) {
        jpeg_screenshot_end(&ctx);
        send_json_error(req, "500 Internal Server Error", "JPEG encoding failed");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"screenshot.jpg\"");
    esp_err_t send_err = httpd_resp_send(req, (const char*)ctx.out_buf, jpeg_len);

    jpeg_screenshot_end(&ctx);

    ESP_LOGI(TAG, "Screenshot sent: %ldx%ld, q%u, %lu bytes, encoded in %ld ms (JPEG)",
             (long)w, (long)h, (unsigned)quality,
             (unsigned long)jpeg_len, (long)encode_ms);
    return send_err;
}

/*
 * Case-insensitive compare for short query-parameter values. strcasecmp lives
 * in <strings.h>, which this toolchain does not expose to C++ in this
 * translation unit, so compare directly rather than depend on feature-test
 * macros.
 */
static bool query_value_ieq(const char* a, const char* b)
{
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static esp_err_t screenshot_get_handler(httpd_req_t* req)
{
    // Capturing and streaming takes ~10 s; doing it on the server thread
    // stalled every other client (and the self-probe, which then restarted
    // the servers). Authenticate here, then hand the request to the worker.
    if (!slow_request_on_worker()) {
        if (!check_api_auth(req)) {
            send_json_error(req, "401 Unauthorized", "API key required");
            return ESP_OK;
        }
        return slow_request_defer(req, screenshot_get_handler);
    }

    // ?format=png|jpeg (default png for backward compatibility), ?quality=1-100
    bool want_jpeg = false;
    uint8_t quality = JPEG_SCREENSHOT_DEFAULT_QUALITY;
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char param[16];
        if (httpd_query_key_value(query, "format", param, sizeof(param)) == ESP_OK) {
            if (query_value_ieq(param, "jpeg") || query_value_ieq(param, "jpg")) {
                want_jpeg = true;
            } else if (!query_value_ieq(param, "png")) {
                send_json_error(req, "400 Bad Request",
                                "format must be 'png' or 'jpeg'");
                return ESP_OK;
            }
        }
        if (httpd_query_key_value(query, "quality", param, sizeof(param)) == ESP_OK) {
            long q = atol(param);
            if (q < 1 || q > 100) {
                send_json_error(req, "400 Bad Request",
                                "quality must be between 1 and 100");
                return ESP_OK;
            }
            quality = (uint8_t)q;
        }
    }

    ESP_LOGI(TAG, "Screenshot requested (%s)", want_jpeg ? "jpeg" : "png");

    // Get screen dimensions under LVGL lock
    if (!slow_request_display_lock()) {
        return ESP_FAIL;
    }
    lv_obj_t* screen = lv_screen_active();
    lv_obj_update_layout(screen);
    int32_t w = lv_obj_get_width(screen);
    int32_t h = lv_obj_get_height(screen);
    bsp_display_unlock();

    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB888);

    if (want_jpeg) {
        return screenshot_send_jpeg(req, w, h, stride, quality);
    }

    // Allocate pixel buffer in PSRAM (720x1280x3 ≈ 2.7 MB)
    uint32_t buf_size = stride * h;
    void* pixel_buf = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (!pixel_buf) {
        ESP_LOGE(TAG, "Failed to allocate snapshot buffer (%lu bytes)", (unsigned long)buf_size);
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }

    // Init draw buffer with our PSRAM-backed memory
    lv_draw_buf_t snapshot;
    lv_draw_buf_init(&snapshot, w, h, LV_COLOR_FORMAT_RGB888, stride, pixel_buf, buf_size);

    // Capture screen under LVGL lock
    if (!slow_request_display_lock()) {
        heap_caps_free(pixel_buf);
        return ESP_FAIL;
    }
    screen = lv_screen_active();
    lv_result_t snap_res = lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_RGB888, &snapshot);
#ifdef CONFIG_TEST_ENDPOINTS
    uint32_t top_stride = 0;
    uint8_t* top = snap_res == LV_RESULT_OK ? screenshot_take_top_layer(w, h, &top_stride) : nullptr;
    bsp_display_unlock();
    if (top) screenshot_blend_top_layer((uint8_t*)pixel_buf, stride, top, top_stride, w, h);
#else
    bsp_display_unlock();
#endif

    if (snap_res != LV_RESULT_OK) {
        ESP_LOGE(TAG, "Snapshot capture failed");
        heap_caps_free(pixel_buf);
        send_json_error(req, "500 Internal Server Error", "Snapshot capture failed");
        return ESP_OK;
    }

    // LVGL RGB888 stores B,G,R — swap to R,G,B and pack rows (remove stride padding)
    uint8_t* dst = (uint8_t*)pixel_buf;
    const uint8_t* src_row = (const uint8_t*)pixel_buf;
    for (int32_t y = 0; y < h; y++) {
        const uint8_t* s = src_row;
        for (int32_t x = 0; x < w; x++) {
            uint8_t b = s[0], g = s[1], r = s[2];
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst += 3;
            s += 3;
        }
        src_row += stride;
    }

    // Stream-encode as uncompressed PNG directly to HTTP response
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"screenshot.png\"");

    int64_t t0 = esp_timer_get_time();
    esp_err_t ret = png_encode_uncompressed_rgb888(
        (const uint8_t*)pixel_buf, w, h, png_http_write, req);
    int64_t encode_ms = (esp_timer_get_time() - t0) / 1000;

    heap_caps_free(pixel_buf);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PNG streaming failed: %s", esp_err_to_name(ret));
        // Can't send error JSON — headers already sent as image/png.
        // The incomplete chunked response will cause a client-side error.
        return ret;
    }

    // Finalize chunked transfer
    httpd_resp_send_chunk(req, NULL, 0);

    ESP_LOGI(TAG, "Screenshot streamed: %ldx%ld in %ld ms (uncompressed PNG)",
             (long)w, (long)h, (long)encode_ms);
    return ESP_OK;
}

// ============================================================================
// Home Assistant Management Handlers (web UI)
//
// These endpoints let the authenticated web UI manage Home Assistant pairing
// with full parity to the on-device Settings -> Home Assistant screen. They sit
// behind check_api_auth like every other /api/* settings call, so they inherit
// the fail-closed-when-unsecured behaviour: a factory-fresh controller that has
// not yet had its credentials set will reject them until it is secured (which
// itself requires physical presence).
//
// Showing the pairing code to an authenticated web user is not a privilege
// escalation: that user is already a full administrator (they can change every
// setting, revoke pairing, or drive the controller directly), and the Home
// Assistant integration token is strictly weaker than the access they already
// hold. Taking ownership of the controller ("Secure this controller") remains
// physical-presence-only and is unaffected by these endpoints.
// ============================================================================

// Build the exact name Home Assistant displays for this controller. Must stay
// in sync with the hass-macon integration (custom_components/macon/
// config_flow.py) and the on-device screen (settings_home_assistant_screen.cpp):
// "Macon Heat Pump Controller <LAST4>" where <LAST4> is the upper-cased last 4
// characters of the device_id.
static void ha_manage_build_device_name(char* out, size_t out_len)
{
    const char* device_id = arctic::ha::deviceId();
    const size_t id_len = strlen(device_id);
    char last4[5] = {};
    const char* suffix = id_len >= 4 ? device_id + (id_len - 4) : device_id;
    for (size_t i = 0; i < 4 && suffix[i] != '\0'; ++i) {
        last4[i] = (char)toupper((unsigned char)suffix[i]);
    }
    snprintf(out, out_len, "Macon Heat Pump Controller %s", last4);
}

// Adds "pairing_request" (the grant of the open integration window, or null).
static void ha_manage_add_grant(cJSON* root, const setup_pairing_status_t& pairing)
{
    if (pairing.state == SETUP_PAIRING_STATE_CLOSED) {
        cJSON_AddNullToObject(root, "pairing_request");
        return;
    }
    cJSON* grant = cJSON_AddObjectToObject(root, "pairing_request");
    if (grant == nullptr) {
        return;
    }
    cJSON_AddStringToObject(grant, "name", pairing.name);
    cJSON_AddStringToObject(
        grant, "scope", auth_mgr_integration_scope_name(pairing.scope));
    cJSON_AddStringToObject(
        grant, "requested_scope",
        auth_mgr_integration_scope_name(pairing.requested_scope));
    if (pairing.requester_ip[0] != '\0') {
        cJSON_AddStringToObject(grant, "requester_ip", pairing.requester_ip);
    } else {
        cJSON_AddNullToObject(grant, "requester_ip");
    }
    cJSON_AddBoolToObject(
        grant, "replaces_existing",
        auth_mgr_integration_client_exists(pairing.name));
}

static const char* ha_manage_pairing_state_name(const setup_pairing_status_t& pairing)
{
    static const char* const PAIRING_STATES[] = {"closed", "open", "requested"};
    return pairing.active && pairing.purpose == SETUP_PAIRING_PURPOSE_ADMIN
               ? "setup"
               : PAIRING_STATES[pairing.state];
}

static esp_err_t ha_manage_status_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    const setup_pairing_status_t pairing = setup_pairing_get_status();
    char device_name[64];
    ha_manage_build_device_name(device_name, sizeof(device_name));

    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "paired", auth_mgr_has_integration_token());
    cJSON_AddStringToObject(root, "device_name", device_name);
    cJSON_AddBoolToObject(root, "pairing_active", pairing.active);
    cJSON_AddNumberToObject(
        root, "remaining_seconds", pairing.remaining_seconds);
    // What the open window grants, but never the code: this is polled every
    // second, so the code is fetched (no-store) from GET /api/ha/pair only
    // when pairing_generation says it changed.
    cJSON_AddStringToObject(
        root, "pairing_state", ha_manage_pairing_state_name(pairing));
    cJSON_AddNumberToObject(
        root, "pairing_generation", (double)pairing.generation);
    // The last window timed out, so the pages can say the code expired.
    cJSON_AddBoolToObject(root, "pairing_expired", pairing.expired);
    ha_manage_add_grant(root, pairing);
    cJSON_AddNumberToObject(root, "max_clients", AUTH_INTEGRATION_MAX_CLIENTS);
    auth_integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count =
        auth_mgr_list_integration_clients(clients, AUTH_INTEGRATION_MAX_CLIENTS);
    cJSON* list = cJSON_AddArrayToObject(root, "clients");
    for (int i = 0; list != nullptr && i < count; ++i) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            break;
        }
        cJSON_AddNumberToObject(item, "id", (double)clients[i].id);
        cJSON_AddStringToObject(item, "name", clients[i].name);
        cJSON_AddStringToObject(
            item, "scope", auth_mgr_integration_scope_name(clients[i].scope));
        if (clients[i].created_at > 0) {
            cJSON_AddNumberToObject(item, "created_at", (double)clients[i].created_at);
        } else {
            cJSON_AddNullToObject(item, "created_at");
        }
        if (clients[i].last_used_at > 0) {
            cJSON_AddNumberToObject(
                item, "last_used_at", (double)clients[i].last_used_at);
        } else {
            cJSON_AddNullToObject(item, "last_used_at");
        }
        cJSON_AddItemToArray(list, item);
    }

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t ha_manage_pair_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    if (!setup_pairing_start(code)) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not open pairing window");
        return ESP_OK;
    }

    const setup_pairing_status_t pairing = setup_pairing_get_status();

    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "code", code);
    cJSON_AddNumberToObject(
        root, "expires_in_seconds", pairing.remaining_seconds);
    memset(code, 0, sizeof(code));

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t ha_manage_pair_cancel_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    setup_pairing_cancel();

    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

// POST /api/ha/pair/deny - refuse the pending client request (closes the
// window, as Deny on the device does).
static esp_err_t ha_manage_pair_deny_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (setup_pairing_get_status().state != SETUP_PAIRING_STATE_REQUESTED) {
        send_json_error(req, "404 Not Found", "No pending pairing request");
        return ESP_OK;
    }
    setup_pairing_cancel();
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Sends the open integration window with its code (admin only, no-store), or
// 404. A credential-reset window has no integration code to show.
static esp_err_t ha_manage_send_pairing_code(httpd_req_t* req)
{
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    setup_pairing_status_t pairing = {};
    if (!setup_pairing_copy_integration_code(code, &pairing)) {
        send_json_error(req, "404 Not Found", "No pairing window is open");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "code", code);
    mbedtls_platform_zeroize(code, sizeof(code));
    cJSON_AddNumberToObject(root, "generation", (double)pairing.generation);
    cJSON_AddStringToObject(
        root, "pairing_state", ha_manage_pairing_state_name(pairing));
    cJSON_AddNumberToObject(
        root, "expires_in_seconds", pairing.remaining_seconds);
    ha_manage_add_grant(root, pairing);

    char* json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json_str);
    mbedtls_platform_zeroize(json_str, strlen(json_str));
    free(json_str);
    return ESP_OK;
}

// GET /api/ha/pair - the open integration window's code and grant. Admins get
// what the controller's screen shows, including the code reissued for a
// client's request.
static esp_err_t ha_manage_pair_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    return ha_manage_send_pairing_code(req);
}

// POST /api/ha/pair/downgrade - Grant Read-only Instead, as on the device.
static esp_err_t ha_manage_pair_downgrade_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (!setup_pairing_downgrade()) {
        send_json_error(req, "404 Not Found", "No pending pairing request");
        return ESP_OK;
    }
    return ha_manage_send_pairing_code(req);
}

// POST /api/ha/pair/new-code - New Code, as on the device: the old code stops
// working; the grant and timer stay.
static esp_err_t ha_manage_pair_new_code_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (!setup_pairing_regenerate(nullptr)) {
        send_json_error(req, "404 Not Found", "No pending pairing request");
        return ESP_OK;
    }
    return ha_manage_send_pairing_code(req);
}

static esp_err_t ha_manage_revoke_post_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // {"id": N} revokes one client; no body revokes every client (the
    // behaviour before named clients).
    if (req->content_len > 0) {
        cJSON* body = perf_read_json_body(req, 64);
        if (body == nullptr) {
            return ESP_OK;
        }
        const cJSON* id_json = cJSON_GetObjectItemCaseSensitive(body, "id");
        const bool id_ok = cJSON_IsNumber(id_json) && id_json->valuedouble >= 1 &&
                           id_json->valuedouble <= 4294967295.0 &&
                           id_json->valuedouble == (double)(uint32_t)id_json->valuedouble;
        const uint32_t id = id_ok ? (uint32_t)id_json->valuedouble : 0;
        cJSON_Delete(body);
        if (!id_ok) {
            send_json_error(req, "400 Bad Request", "id must be a client id");
            return ESP_OK;
        }
        switch (auth_mgr_revoke_integration_client(id)) {
            case AUTH_INTEGRATION_REVOKE_OK:
                break;
            case AUTH_INTEGRATION_REVOKE_NOT_FOUND:
                send_json_error(req, "404 Not Found", "No such integration client");
                return ESP_OK;
            default:
                send_json_error(
                    req, "500 Internal Server Error",
                    "Could not revoke integration client");
                return ESP_OK;
        }
    } else {
        const bool revoked = auth_mgr_revoke_integration_token();
        setup_pairing_cancel();
        if (!revoked) {
            send_json_error(
                req, "500 Internal Server Error",
                "Could not revoke Home Assistant credential");
            return ESP_OK;
        }
    }

    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);
    return ESP_OK;
}

// ============================================================================
// TLS Certificate Management Handlers
// ============================================================================

static esp_err_t tls_status_get_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "has_certs", tls_mgr_has_certs());
    cJSON_AddBoolToObject(root, "https_active", tls_mgr_is_https_active());
    cJSON_AddBoolToObject(root, "https_failed", s_https_fallback);
    cJSON_AddBoolToObject(root, "auth_ready",
                          auth_mgr_web_auth_enabled() && auth_mgr_api_auth_enabled());
    cJSON_AddBoolToObject(
        root, "integration_identity", tls_mgr_has_identity());

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(root);

    return ESP_OK;
}

// The web server's mode (HTTP vs HTTPS) is fixed when it starts, so a
// certificate change restarts the controller to take effect. The response
// names the scheme the controller will come back on so the caller (the web UI)
// can move to it. The restart is delayed like /api/ota/reboot so the response
// reaches the client first.
static void send_tls_change_response_and_restart(httpd_req_t* req,
                                                 const char* message,
                                                 const char* scheme)
{
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "restarting", true);
    cJSON_AddStringToObject(resp, "scheme", scheme);
    cJSON_AddStringToObject(resp, "message", message);

    char* json_str = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json_str);
    free(json_str);
    cJSON_Delete(resp);

    vTaskDelay(pdMS_TO_TICKS(500));
    system_safe_restart();
}

static esp_err_t tls_cert_post_handler(httpd_req_t* req)
{
    // Always require authentication for cert provisioning
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    // Require both auth methods enabled before allowing TLS provisioning
    if (!auth_mgr_web_auth_enabled() || !auth_mgr_api_auth_enabled()) {
        send_json_error(req, "403 Forbidden",
                        "Both web authentication and API key authentication must be enabled before uploading TLS certificates");
        return ESP_OK;
    }

    // An upload while a stored administrator certificate has not taken effect
    // (it only does at server start) arrived over plain HTTP; refuse it so a
    // replacement is only ever sent over the HTTPS it is replacing.
    if (tls_mgr_has_certs() && !tls_mgr_is_https_active()) {
        send_json_error(req, "403 Forbidden",
                        "Certs exist but HTTPS is not active. Reboot first.");
        return ESP_OK;
    }

    set_json_content_type(req);

    // Read the full POST body (cert + key as JSON)
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > (TLS_MAX_CERT_LEN + TLS_MAX_KEY_LEN + 256)) {
        send_json_error(req, "400 Bad Request",
                        "Body too large or empty");
        return ESP_OK;
    }

    char* body = (char*)malloc(content_len + 1);
    if (!body) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }

    int received = 0;
    while (received < content_len) {
        int ret = httpd_req_recv(req, body + received, content_len - received);
        if (ret <= 0) {
            free(body);
            send_json_error(req, "400 Bad Request", "Failed to read body");
            return ESP_OK;
        }
        received += ret;
    }
    body[received] = '\0';

    cJSON* root = cJSON_Parse(body);
    free(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* cert_json = cJSON_GetObjectItem(root, "cert");
    cJSON* key_json  = cJSON_GetObjectItem(root, "key");

    if (!cJSON_IsString(cert_json) || !cJSON_IsString(key_json)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request",
                        "Missing 'cert' or 'key' string fields");
        return ESP_OK;
    }

    const char* cert_pem = cert_json->valuestring;
    const char* key_pem  = key_json->valuestring;

    // Basic PEM validation
    if (strstr(cert_pem, "-----BEGIN CERTIFICATE-----") == NULL) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request",
                        "cert does not look like a PEM certificate");
        return ESP_OK;
    }
    if (strstr(key_pem, "-----BEGIN") == NULL ||
        strstr(key_pem, "PRIVATE KEY-----") == NULL) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request",
                        "key does not look like a PEM private key");
        return ESP_OK;
    }

    size_t cert_len = strlen(cert_pem) + 1;  // include null terminator
    size_t key_len  = strlen(key_pem) + 1;

    if (cert_len > TLS_MAX_CERT_LEN) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Certificate too large");
        return ESP_OK;
    }
    if (key_len > TLS_MAX_KEY_LEN) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Private key too large");
        return ESP_OK;
    }

    // The marker check above only proves the text is PEM-shaped. Storing a
    // certificate that cannot be parsed takes HTTPS down on the next boot, so
    // reject it now, while the user is still here to read the error.
    if (!tls_mgr_cert_is_valid(cert_pem, cert_len)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request",
                        "cert is not a valid PEM certificate");
        return ESP_OK;
    }
    // Storing restarts the controller into HTTPS, which cannot start with a
    // key that does not belong to the certificate -- leaving no web server to
    // fix it from. Catch that now too.
    if (!tls_mgr_key_matches_cert(cert_pem, cert_len, key_pem, key_len)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request",
                        "key is not a valid private key for this certificate");
        return ESP_OK;
    }

    bool ok = tls_mgr_store_certs(cert_pem, cert_len, key_pem, key_len);
    cJSON_Delete(root);

    if (!ok) {
        send_json_error(req, "500 Internal Server Error",
                        "Failed to store certificates");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "TLS certificates stored (%d + %d bytes). Restarting to serve HTTPS.",
             (int)cert_len, (int)key_len);

    send_tls_change_response_and_restart(
        req, "Certificate installed. The controller is restarting and will "
             "be available over HTTPS.", "https");
    return ESP_OK;
}

static esp_err_t tls_cert_delete_handler(httpd_req_t* req)
{
    if (!check_api_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }

    set_json_content_type(req);

    if (!tls_mgr_has_certs()) {
        send_json_error(req, "404 Not Found", "No certificates provisioned");
        return ESP_OK;
    }

    bool ok = tls_mgr_clear_certs();
    if (!ok) {
        send_json_error(req, "500 Internal Server Error",
                        "Failed to clear certificates");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "TLS certificates cleared. Restarting to serve HTTP.");

    send_tls_change_response_and_restart(
        req, "Certificate deleted. The controller is restarting and will be "
             "available over HTTP.", "http");
    return ESP_OK;
}
