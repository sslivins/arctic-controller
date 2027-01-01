/*
 * Test Instrumentation Endpoints
 * 
 * GET  /api/test/ui-state  — Walk the LVGL widget tree and return visible widgets
 * POST /api/test/click     — Find a widget by label text and click it
 *
 * All LVGL access is protected by bsp_display_lock/unlock.
 */

#include "sdkconfig.h"

#ifdef CONFIG_TEST_ENDPOINTS

#include "test_endpoints.h"
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <lvgl.h>
#include <lwip/sockets.h>
#include <mbedtls/platform_util.h>
#include <bsp/m5stack_tab5.h>
#include "settings/settings_menu.h"
#include "settings/settings_display_screen.h"
#include "settings/settings_home_assistant_screen.h"
#include "settings/settings_security_screen.h"
#include "settings/settings_web_screen.h"
#include "settings/settings_perf_screen.h"
#include "settings/settings_wifi_screen.h"
#include "settings/settings_firmware_screen.h"
#include "settings/settings_time_screen.h"
#include "settings/settings_language_screen.h"
#include "settings/settings_types.h"
#include "i18n/i18n.h"
#include "fonts/fonts.h"
#include "heatpump_controller.h"
#include "auth_manager.h"
#include "nvs_guard.h"
#include "psa/crypto.h"
#include "ota_manager.h"
#include "system_restart.h"
#include <esp_partition.h>
#include "setup_pairing.h"
#include "tls_manager.h"
#include "app_preferences.h"
#include "heatpump_errors.h"
#include "heatpump_temps_screen.h"
#include "heatpump_control_screen.h"
#include "fault_notice.h"
#include "ext_sensor_notice.h"
#include "ext_temp_sensors.h"
#include "event_log.h"
#include "event_log_screen.h"
#include "history_storage.h"
#include "run_store.h"
#include "energy_store.h"
#include <cstddef>
#include "tab_shell.h"
#include "history_tab.h"
#include "heatpump_history_screen.h"
#include "status_bar.h"
#include "display_idle.h"
#include <esp_timer.h>
#include <hal/wdt_hal.h>
#include <soc/timer_group_struct.h>
#include "boot_evidence.h"
#include "png_encoder.h"
#include "screenshot_top_layer.h"
#include "slow_request.h"
#include "geocoding.h"
#include "weather.h"
#include "api_server.h"
#include "wifi_manager.h"
#include "wifi_drops.h"
#include "wifi_roam.h"
#include <esp_wifi.h>
#include <time.h>
#include <esp_attr.h>
#include "fault_capture.h"
#include "ota_commit.h"

static const char* TAG = "test_api";

static constexpr size_t WS_FEASIBILITY_MAX_PAYLOAD = 8192;
EXT_RAM_BSS_ATTR static uint8_t s_ws_feasibility_payload[WS_FEASIBILITY_MAX_PAYLOAD];

static void set_json_content_type(httpd_req_t* req);
static void send_json_error(
    httpd_req_t* req, const char* status, const char* message);

static esp_err_t integration_identity_get_handler(httpd_req_t* req)
{
    char fingerprint[65];
    if (!tls_mgr_get_identity_fingerprint(fingerprint)) {
        send_json_error(
            req, "500 Internal Server Error",
            "Integration TLS identity is unavailable");
        return ESP_OK;
    }

    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "sha256_fingerprint", fingerprint);
    cJSON_AddNumberToObject(root, "port", 8443);
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    memset(fingerprint, 0, sizeof(fingerprint));
    if (json == NULL) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not serialize integration identity");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return ESP_OK;
}

static esp_err_t integration_token_delete_handler(httpd_req_t* req)
{
    // Revoke any integration token so the device is left unpaired. Used by
    // pairing test teardown to avoid leaving the controller in a "Paired"
    // state (and its revoke button visible) after the suite runs.
    if (!auth_mgr_revoke_integration_token()) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not revoke integration token");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"revoked\":true}");
    return ESP_OK;
}

// ?action=save keeps a copy of the paired clients (tokens included);
// ?action=restore puts that copy back. Lets tests on a shared controller
// start from an empty table without losing clients they did not create.
static esp_err_t integration_clients_post_handler(httpd_req_t* req)
{
    char query[32] = {};
    char action[16] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "action", action, sizeof(action)) != ESP_OK) {
        send_json_error(req, "400 Bad Request", "action must be save or restore");
        return ESP_OK;
    }
    if (strcmp(action, "save") == 0) {
        if (!auth_mgr_save_integration_clients_for_test()) {
            send_json_error(req, "500 Internal Server Error", "Could not save the clients");
            return ESP_OK;
        }
    } else if (strcmp(action, "restore") == 0) {
        if (!auth_mgr_restore_integration_clients_for_test()) {
            send_json_error(req, "409 Conflict", "No saved clients to restore");
            return ESP_OK;
        }
    } else {
        send_json_error(req, "400 Bad Request", "action must be save or restore");
        return ESP_OK;
    }
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// Decodes %XX and '+' in place.
static void url_decode_in_place(char* text)
{
    char* out = text;
    for (const char* in = text; *in != '\0'; ++in) {
        if (*in == '+') {
            *out++ = ' ';
        } else if (in[0] == '%' && isxdigit((unsigned char)in[1]) &&
                   isxdigit((unsigned char)in[2])) {
            const char hex[3] = {in[1], in[2], '\0'};
            *out++ = (char)strtol(hex, nullptr, 16);
            in += 2;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

// Issues a token without a pairing window. ?name= and ?scope= choose the
// client (default: the "Home Assistant" control client, replacing its token).
static esp_err_t integration_token_post_handler(httpd_req_t* req)
{
    char query[160] = {};
    // Encoded, a 32-byte name can take three times as many characters.
    char name[AUTH_INTEGRATION_NAME_MAX * 3 + 1] = AUTH_INTEGRATION_DEFAULT_NAME;
    char scope_text[16] = "control";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char value[sizeof(name)] = {};
        if (httpd_query_key_value(query, "name", value, sizeof(value)) == ESP_OK) {
            url_decode_in_place(value);
            snprintf(name, sizeof(name), "%s", value);
        }
        if (httpd_query_key_value(query, "scope", scope_text, sizeof(scope_text)) !=
            ESP_OK) {
            snprintf(scope_text, sizeof(scope_text), "control");
        }
    }
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    if (!auth_mgr_parse_integration_scope(scope_text, &scope)) {
        send_json_error(req, "400 Bad Request", "scope must be read or control");
        return ESP_OK;
    }

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1];
    uint32_t id = 0;
    switch (auth_mgr_issue_integration_token(name, scope, token, &id)) {
        case AUTH_INTEGRATION_ISSUE_OK:
            break;
        case AUTH_INTEGRATION_ISSUE_INVALID_NAME:
            send_json_error(req, "400 Bad Request", "Invalid client name");
            return ESP_OK;
        case AUTH_INTEGRATION_ISSUE_FULL:
            send_json_error(
                req, "409 Conflict", "All integration client slots are in use");
            return ESP_OK;
        default:
            send_json_error(
                req, "500 Internal Server Error",
                "Could not persist integration token");
            return ESP_OK;
    }

    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token);
    cJSON_AddNumberToObject(root, "client_id", (double)id);
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddStringToObject(root, "scope", auth_mgr_integration_scope_name(scope));
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    memset(token, 0, sizeof(token));
    if (json == NULL) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not serialize integration token");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return ESP_OK;
}

static esp_err_t integration_pairing_post_handler(httpd_req_t* req)
{
    // ?purpose=setup opens a credential-reset window (as the Security screen
    // does) instead of an integration one. ?expire=1 instead ends the open
    // window as if its time ran out.
    char query[48] = {};
    char purpose[16] = {};
    char expire[4] = {};
    const bool have_query =
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
    if (have_query &&
        httpd_query_key_value(query, "expire", expire, sizeof(expire)) == ESP_OK &&
        strcmp(expire, "1") == 0) {
        setup_pairing_expire_for_test();
        const setup_pairing_status_t status = setup_pairing_get_status();
        set_json_content_type(req);
        httpd_resp_sendstr(req, status.expired ? "{\"expired\":true}"
                                               : "{\"expired\":false}");
        return ESP_OK;
    }
    const bool setup =
        have_query &&
        httpd_query_key_value(query, "purpose", purpose, sizeof(purpose)) == ESP_OK &&
        strcmp(purpose, "setup") == 0;
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    if (!(setup ? setup_pairing_start_admin(code) : setup_pairing_start(code))) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not open integration pairing window");
        return ESP_OK;
    }

    set_json_content_type(req);
    char response[96];
    const int response_len = snprintf(
        response,
        sizeof(response),
        "{\"code\":\"%s\",\"expires_in_seconds\":%u}",
        code,
        SETUP_PAIRING_WINDOW_SECONDS);
    memset(code, 0, sizeof(code));
    if (response_len <= 0 || response_len >= (int)sizeof(response)) {
        memset(response, 0, sizeof(response));
        setup_pairing_cancel();
        send_json_error(
            req, "500 Internal Server Error",
            "Could not serialize pairing window");
        return ESP_OK;
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t send_result =
        httpd_resp_send(req, response, response_len);
    memset(response, 0, sizeof(response));
    return send_result;
}

// The code the open window holds right now. A client request reissues it and
// only the screen shows the new one; tests read it here instead.
static esp_err_t integration_pairing_get_handler(httpd_req_t* req)
{
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    const bool active = setup_pairing_copy_code(code, nullptr);
    static const char* const STATES[] = {"closed", "open", "requested"};
    const setup_pairing_status_t status = setup_pairing_get_status();
    char response[96];
    snprintf(response, sizeof(response),
             "{\"active\":%s,\"state\":\"%s\",\"code\":%s%s%s}",
             active ? "true" : "false", STATES[status.state],
             active ? "\"" : "", active ? code : "null", active ? "\"" : "");
    mbedtls_platform_zeroize(code, sizeof(code));
    set_json_content_type(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, response);
    mbedtls_platform_zeroize(response, sizeof(response));
    return ESP_OK;
}

// Files a client request as POST /api/v1/pair/request would, opening a window
// first if none is open (no physical tap). ?name= &scope= (required) and ?ip=
// (shown as the requester). Returns the reissued code.
static esp_err_t integration_pairing_request_post_handler(httpd_req_t* req)
{
    char query[256] = {};
    char name[AUTH_INTEGRATION_NAME_MAX * 3 + 1] = {};
    char scope_text[16] = {};
    char ip[SETUP_PAIRING_IP_MAX + 1] = "192.0.2.10";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "name", name, sizeof(name)) == ESP_OK) {
            url_decode_in_place(name);
        }
        httpd_query_key_value(query, "scope", scope_text, sizeof(scope_text));
        httpd_query_key_value(query, "ip", ip, sizeof(ip));
    }
    auth_integration_scope_t scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    if (!auth_mgr_parse_integration_scope(scope_text, &scope)) {
        send_json_error(req, "400 Bad Request", "scope must be read or control");
        return ESP_OK;
    }
    if (setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED) {
        char opened[SETUP_PAIRING_CODE_LEN + 1];
        setup_pairing_start(opened);
        mbedtls_platform_zeroize(opened, sizeof(opened));
    }
    switch (setup_pairing_request(name, scope, ip)) {
        case SETUP_PAIRING_REQUEST_OK:
            break;
        case SETUP_PAIRING_REQUEST_ALREADY_REQUESTED:
            send_json_error(req, "409 Conflict", "Already requested");
            return ESP_OK;
        case SETUP_PAIRING_REQUEST_FULL:
            send_json_error(req, "409 Conflict", "All slots are in use");
            return ESP_OK;
        case SETUP_PAIRING_REQUEST_INVALID_NAME:
            send_json_error(req, "400 Bad Request", "Invalid client name");
            return ESP_OK;
        default:
            send_json_error(req, "403 Forbidden", "Pairing window is not open");
            return ESP_OK;
    }
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    setup_pairing_copy_code(code, nullptr);
    char response[64];
    snprintf(response, sizeof(response), "{\"code\":\"%s\"}", code);
    mbedtls_platform_zeroize(code, sizeof(code));
    set_json_content_type(req);
    httpd_resp_sendstr(req, response);
    mbedtls_platform_zeroize(response, sizeof(response));
    return ESP_OK;
}

static esp_err_t test_credentials_post_handler(httpd_req_t* req)
{
    if (req->content_len <= 0 || req->content_len >= 256) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char body[256] = {};
    const int received = httpd_req_recv(req, body, req->content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    body[received] = '\0';

    cJSON* root = cJSON_Parse(body);
    memset(body, 0, sizeof(body));
    cJSON* username = root ? cJSON_GetObjectItem(root, "username") : NULL;
    cJSON* password = root ? cJSON_GetObjectItem(root, "password") : NULL;
    const bool valid =
        cJSON_IsString(username) && username->valuestring != NULL &&
        username->valuestring[0] != '\0' &&
        strlen(username->valuestring) <= AUTH_MAX_USERNAME_LEN &&
        cJSON_IsString(password) && password->valuestring != NULL &&
        strlen(password->valuestring) >= AUTH_MIN_PASSWORD_LEN;
    if (!valid) {
        cJSON_Delete(root);
        send_json_error(
            req, "400 Bad Request",
            "A username and password of at least "
            AUTH_STRINGIFY(AUTH_MIN_PASSWORD_LEN) " characters are required");
        return ESP_OK;
    }

    const bool saved =
        auth_mgr_set_credentials(username->valuestring, password->valuestring);
    cJSON_Delete(root);
    if (!saved) {
        send_json_error(
            req, "500 Internal Server Error",
            "Could not persist test credentials");
        return ESP_OK;
    }

    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

static esp_err_t websocket_feasibility_handler(httpd_req_t* req)
{
    if (req->method == HTTP_GET) {
        const int fd = httpd_req_to_sockfd(req);
        const timeval send_timeout = {
            .tv_sec = 0,
            .tv_usec = 100000,
        };
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
                       sizeof(send_timeout)) != 0) {
            ESP_LOGE(TAG, "Failed to set WebSocket send timeout (fd=%d)", fd);
            return ESP_FAIL;
        }

        memset(s_ws_feasibility_payload, 'x', sizeof(s_ws_feasibility_payload));
        ESP_LOGI(TAG, "WebSocket feasibility client connected (fd=%d)",
                 fd);
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK) return err;
    if (frame.len > 64) return ESP_ERR_INVALID_SIZE;

    uint8_t request[65] = {};
    frame.payload = request;
    err = httpd_ws_recv_frame(req, &frame, frame.len);
    if (err != ESP_OK) return err;

    if (frame.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;

    unsigned int requested_len = 1024;
    if (sscanf(reinterpret_cast<const char*>(request),
               "payload:%u", &requested_len) != 1) {
        requested_len = 1024;
    }
    size_t response_len = requested_len;
    if (response_len < 1) response_len = 1;
    if (response_len > WS_FEASIBILITY_MAX_PAYLOAD) {
        response_len = WS_FEASIBILITY_MAX_PAYLOAD;
    }

    httpd_ws_frame_t response = {};
    response.type = HTTPD_WS_TYPE_BINARY;
    response.payload = s_ws_feasibility_payload;
    response.len = response_len;
    return httpd_ws_send_frame(req, &response);
}

// ============================================================================
// Session Lock State — prevents concurrent test sessions on the device
// ============================================================================

static char s_lock_session_id[64] = {0};       // Current lock holder (empty = unlocked)
static int64_t s_lock_acquired_us = 0;          // Timestamp when lock was acquired
static int64_t s_lock_ttl_us = 15 * 60 * 1000000LL;  // Default TTL: 15 minutes

// ============================================================================
// Helpers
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
    char* json = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(root);
}

// ============================================================================
// Session Lock Helpers
// ============================================================================

static bool is_lock_held(void)
{
    if (s_lock_session_id[0] == '\0') return false;
    int64_t elapsed = esp_timer_get_time() - s_lock_acquired_us;
    if (elapsed > s_lock_ttl_us) {
        ESP_LOGW(TAG, "Session lock expired (held by '%s' for %lds)", s_lock_session_id, (long)(elapsed / 1000000LL));
        s_lock_session_id[0] = '\0';
        return false;
    }
    return true;
}

static bool check_session_lock(httpd_req_t* req)
{
    if (!is_lock_held()) return true;
    char session_id[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Session-Id", session_id, sizeof(session_id)) == ESP_OK) {
        if (strcmp(session_id, s_lock_session_id) == 0) return true;
    }
    return false;
}

static void reject_locked(httpd_req_t* req)
{
    httpd_resp_set_status(req, "423 Locked");
    set_json_content_type(req);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", "Device is locked by another test session");
    cJSON_AddStringToObject(root, "locked_by", s_lock_session_id);
    int64_t remaining_s = (s_lock_ttl_us - (esp_timer_get_time() - s_lock_acquired_us)) / 1000000LL;
    cJSON_AddNumberToObject(root, "remaining_seconds", remaining_s > 0 ? remaining_s : 0);
    char* json = cJSON_PrintUnformatted(root);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(root);
}

// Macro: reject request if device is locked by a different session
#define CHECK_SESSION_LOCK(req) do { \
    if (!check_session_lock(req)) { reject_locked(req); return ESP_OK; } \
} while(0)

// Get a human-readable type name for an LVGL object
static const char* get_widget_type(lv_obj_t* obj)
{
    if (lv_obj_check_type(obj, &lv_label_class))       return "label";
    if (lv_obj_check_type(obj, &lv_button_class))      return "button";
    if (lv_obj_check_type(obj, &lv_switch_class))      return "switch";
    if (lv_obj_check_type(obj, &lv_checkbox_class))     return "checkbox";
    if (lv_obj_check_type(obj, &lv_slider_class))       return "slider";
    if (lv_obj_check_type(obj, &lv_dropdown_class))     return "dropdown";
    if (lv_obj_check_type(obj, &lv_roller_class))        return "roller";
    if (lv_obj_check_type(obj, &lv_textarea_class))     return "textarea";
    if (lv_obj_check_type(obj, &lv_image_class))        return "image";
    if (lv_obj_check_type(obj, &lv_bar_class))          return "bar";
    if (lv_obj_check_type(obj, &lv_spinner_class))      return "spinner";
    if (lv_obj_check_type(obj, &lv_obj_class))          return "container";
    return "unknown";
}

// Get the text content of a widget (if it has any)
static const char* get_widget_text(lv_obj_t* obj)
{
    if (lv_obj_check_type(obj, &lv_label_class)) {
        return lv_label_get_text(obj);
    }
    if (lv_obj_check_type(obj, &lv_checkbox_class)) {
        return lv_checkbox_get_text(obj);
    }
    if (lv_obj_check_type(obj, &lv_textarea_class)) {
        return lv_textarea_get_text(obj);
    }
    return NULL;
}

// Check if user_data looks like a valid tag string (printable ASCII, reasonable length).
// LVGL user_data is void* — it could be a tag string or anything else (struct ptr, number).
// Only treat it as a string if it points to valid memory and the first N bytes are printable ASCII.
static bool is_valid_tag(const void* ud)
{
    if (!ud) return false;
    // Reject small integers masquerading as pointers (e.g. user_data = (void*)1)
    // Valid pointers on ESP32-P4 are in IRAM (0x4ff...), flash (0x480...) or PSRAM (0x485...)
    uintptr_t addr = (uintptr_t)ud;
    if (addr < 0x40000000) return false;  // clearly not a valid pointer
    const unsigned char* p = (const unsigned char*)ud;
    // Check first 4 bytes: must be printable ASCII (0x20-0x7E) or underscore-style identifiers
    for (int i = 0; i < 4 && p[i] != '\0'; i++) {
        unsigned char c = p[i];
        if (c < 0x20 || c > 0x7E) return false;  // non-printable or high byte → not a tag
    }
    // Must have at least 1 character
    return p[0] >= 0x20 && p[0] <= 0x7E;
}

// Helper: JSON-escape a string into buf (handles \, ", control chars)
static int json_escape_into(char* buf, int max, const char* s)
{
    int p = 0;
    for (; *s && p < max - 2; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"') { if (p + 2 > max - 1) break; buf[p++] = '\\'; buf[p++] = '"'; }
        else if (c == '\\') { if (p + 2 > max - 1) break; buf[p++] = '\\'; buf[p++] = '\\'; }
        else if (c == '\n') { if (p + 2 > max - 1) break; buf[p++] = '\\'; buf[p++] = 'n'; }
        else if (c == '\r') { if (p + 2 > max - 1) break; buf[p++] = '\\'; buf[p++] = 'r'; }
        else if (c < 0x20) { continue; }  // skip other control chars
        else { buf[p++] = c; }
    }
    buf[p] = '\0';
    return p;
}

// Count the characters in `text` that `font` (including its fallback chain)
// cannot draw, i.e. the ones that would show up as empty boxes on screen.
// Lets the device tests catch widgets drawn with an ASCII-only font.
static int count_missing_glyphs(const lv_font_t* font, const char* text)
{
    if (!font || !text) return 0;
    int missing = 0;
    const unsigned char* s = (const unsigned char*)text;
    while (*s) {
        uint32_t cp;
        int len;
        if (s[0] < 0x80)               { cp = s[0]; len = 1; }
        else if ((s[0] & 0xE0) == 0xC0) { cp = s[0] & 0x1F; len = 2; }
        else if ((s[0] & 0xF0) == 0xE0) { cp = s[0] & 0x0F; len = 3; }
        else if ((s[0] & 0xF8) == 0xF0) { cp = s[0] & 0x07; len = 4; }
        else { s++; continue; }
        int i = 1;
        for (; i < len && (s[i] & 0xC0) == 0x80; i++) cp = (cp << 6) | (s[i] & 0x3F);
        s += i;
        if (i != len || cp < 0x20) continue;  // malformed sequence or control char
        lv_font_glyph_dsc_t dsc;
        if (!lv_font_get_glyph_dsc(font, &dsc, cp, 0) || dsc.is_placeholder) missing++;
    }
    return missing;
}

// Nominal pixel size of one of our UI fonts, or 0 for any other font.
// Lets the device tests check that text never shrinks below a readable size.
static int ui_font_px(const lv_font_t* font)
{
    static const struct { const lv_font_t* font; int px; } kFonts[] = {
        {&montserrat_16_latin, 16}, {&montserrat_20_latin, 20},
        {&montserrat_24_latin, 24}, {&montserrat_32_latin, 32},
        {&montserrat_40_latin, 40},
    };
    for (const auto& f : kFonts) {
        if (f.font == font) return f.px;
    }
    return 0;
}
// Returns true if the widget was added, false if buffer full or not interesting.
static bool serialize_widget(lv_obj_t* obj, char* buf, int* pos, int buf_size, int* widget_count)
{
    if (*pos >= buf_size - 1024 || *widget_count >= 300) return false;

    bool hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    if (hidden) return false;

    const char* type = get_widget_type(obj);
    const char* text = get_widget_text(obj);
    bool has_tag = is_valid_tag(lv_obj_get_user_data(obj));

    bool is_interesting = has_tag || (text != NULL) ||
                          strcmp(type, "button") == 0 || strcmp(type, "switch") == 0 ||
                          strcmp(type, "checkbox") == 0 || strcmp(type, "slider") == 0 ||
                          strcmp(type, "dropdown") == 0 || strcmp(type, "roller") == 0 ||
                          strcmp(type, "textarea") == 0;
    if (!is_interesting) return false;

    // Temporary buffer on stack for building this widget's JSON
    char tmp[512];
    int tp = 0;
    int rem = sizeof(tmp);

    #define TPRINTF(...) do { int n = snprintf(tmp + tp, rem, __VA_ARGS__); if (n > 0 && n < rem) { tp += n; rem -= n; } } while(0)

    TPRINTF("{\"type\":\"%s\"", type);

    if (text) {
        char escaped[256];
        json_escape_into(escaped, sizeof(escaped), text);
        TPRINTF(",\"text\":\"%s\"", escaped);
        const char* en = i18n_get_english(text);
        if (en && strcmp(en, text) != 0) {
            json_escape_into(escaped, sizeof(escaped), en);
            TPRINTF(",\"text_en\":\"%s\"", escaped);
        }
    }

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    TPRINTF(",\"x\":%ld,\"y\":%ld,\"w\":%ld,\"h\":%ld",
            (long)coords.x1, (long)coords.y1,
            (long)lv_area_get_width(&coords), (long)lv_area_get_height(&coords));

    if (lv_obj_check_type(obj, &lv_switch_class) || lv_obj_check_type(obj, &lv_checkbox_class)) {
        TPRINTF(",\"checked\":%s", lv_obj_has_state(obj, LV_STATE_CHECKED) ? "true" : "false");
    }
    if (lv_obj_check_type(obj, &lv_slider_class)) {
        TPRINTF(",\"value\":%ld,\"min\":%ld,\"max\":%ld",
                (long)lv_slider_get_value(obj),
                (long)lv_slider_get_min_value(obj),
                (long)lv_slider_get_max_value(obj));
    }
    if (lv_obj_check_type(obj, &lv_textarea_class)) {
        TPRINTF(",\"password_mode\":%s", lv_textarea_get_password_mode(obj) ? "true" : "false");
        const char* ph = lv_textarea_get_placeholder_text(obj);
        if (ph && ph[0]) {
            char escaped[128];
            json_escape_into(escaped, sizeof(escaped), ph);
            TPRINTF(",\"placeholder\":\"%s\"", escaped);
            int ph_missing = count_missing_glyphs(
                lv_obj_get_style_text_font(obj, LV_PART_TEXTAREA_PLACEHOLDER), ph);
            if (ph_missing > 0) TPRINTF(",\"placeholder_missing_glyphs\":%d", ph_missing);
        }
    }
    if (text) {
        const lv_font_t* font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        int px = ui_font_px(font);
        if (px > 0) TPRINTF(",\"font_px\":%d", px);
        int missing = count_missing_glyphs(font, text);
        if (missing > 0) TPRINTF(",\"missing_glyphs\":%d", missing);
    }
    if (lv_obj_check_type(obj, &lv_roller_class)) {
        char sel_text[64] = {0};
        lv_roller_get_selected_str(obj, sel_text, sizeof(sel_text));
        char escaped[128];
        json_escape_into(escaped, sizeof(escaped), sel_text);
        TPRINTF(",\"value\":%lu,\"option_count\":%lu,\"selected_text\":\"%s\"",
                (unsigned long)lv_roller_get_selected(obj),
                (unsigned long)lv_roller_get_option_count(obj), escaped);
    }
    if (lv_obj_has_state(obj, LV_STATE_DISABLED)) {
        TPRINTF(",\"disabled\":true");
    }

    void* ud = lv_obj_get_user_data(obj);
    if (is_valid_tag(ud)) {
        char escaped[128];
        json_escape_into(escaped, sizeof(escaped), (const char*)ud);
        TPRINTF(",\"tag\":\"%s\"", escaped);
        lv_color_t bg = lv_obj_get_style_bg_color(obj, LV_PART_MAIN);
        TPRINTF(",\"bg_color\":\"#%02x%02x%02x\"", bg.red, bg.green, bg.blue);
    }

    TPRINTF("}");
    #undef TPRINTF

    // Append to output buffer
    if (*pos + tp + 2 < buf_size - 512) {
        if (*widget_count > 0) buf[(*pos)++] = ',';
        memcpy(buf + *pos, tmp, tp);
        *pos += tp;
        (*widget_count)++;
        return true;
    }
    return false;
}

// Iteratively walk LVGL object tree using an explicit stack (avoids thread stack overflow).
// The stack is allocated from PSRAM to avoid using precious internal RAM.
static void walk_tree_iterative(lv_obj_t* root, char* buf, int* pos, int buf_size, int* widget_count)
{
    if (!root) return;

    // Explicit traversal stack in PSRAM — supports up to 512 pending nodes
    static const int MAX_STACK = 512;
    lv_obj_t** stack = (lv_obj_t**)heap_caps_malloc(MAX_STACK * sizeof(lv_obj_t*), MALLOC_CAP_SPIRAM);
    if (!stack) return;

    int top = 0;
    int node_num = 0;
    stack[top++] = root;

    while (top > 0 && *widget_count < 300 && *pos < buf_size - 1024) {
        lv_obj_t* obj = stack[--top];
        if (!obj) continue;

        // Skip hidden subtrees entirely
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) continue;

        node_num++;

        // Try to serialize this widget (only emits "interesting" ones)
        serialize_widget(obj, buf, pos, buf_size, widget_count);

        // Push children in reverse order so first child is processed first
        uint32_t count = lv_obj_get_child_count(obj);
        for (int i = (int)count - 1; i >= 0 && top < MAX_STACK; i--) {
            stack[top++] = lv_obj_get_child(obj, (uint32_t)i);
        }
    }

    heap_caps_free(stack);
}

// Find a label widget whose text matches (exact or contains)
// Returns the label itself, not its parent
static lv_obj_t* find_label_by_text(lv_obj_t* root, const char* exact, const char* contains, int depth)
{
    if (!root || depth > 10) return NULL;

    if (!lv_obj_has_flag(root, LV_OBJ_FLAG_HIDDEN)) {
        const char* text = get_widget_text(root);
        if (text) {
            if (exact && strcmp(text, exact) == 0) return root;
            if (contains && strstr(text, contains) != NULL) return root;
        }

        uint32_t count = lv_obj_get_child_count(root);
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* found = find_label_by_text(lv_obj_get_child(root, i), exact, contains, depth + 1);
            if (found) return found;
        }
    }
    return NULL;
}

// Find a widget by its user_data tag string
static lv_obj_t* find_by_tag(lv_obj_t* root, const char* tag, int depth)
{
    if (!root || depth > 10) return NULL;

    if (!lv_obj_has_flag(root, LV_OBJ_FLAG_HIDDEN)) {
        void* ud = lv_obj_get_user_data(root);
        if (is_valid_tag(ud) && strcmp((const char*)ud, tag) == 0) {
            return root;
        }
        uint32_t count = lv_obj_get_child_count(root);
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* found = find_by_tag(lv_obj_get_child(root, i), tag, depth + 1);
            if (found) return found;
        }
    }
    return NULL;
}

// Resolve a widget by tag against the active screen, tolerating an in-flight
// screen-load animation, mirroring the implicit-wait resolver used by the click
// handler. wait_for_screen (get_screen_name) reports the new screen as soon as
// it is *scheduled* — each screen module sets its visible flag right after
// calling lv_screen_load_anim — but lv_scr_act() only switches once that 300ms
// animation ticks on the UI task. Any endpoint that resolves a widget in that
// window against the still-active previous screen would spuriously 404 (a
// chronic source of device-test flakiness). Retry briefly, releasing the
// display lock between attempts so the UI task can advance the animation.
//
// The search covers the active screen AND lv_layer_top(): modal dialogs
// (ui_dialog_create) are parented to the top layer so they float above the tab
// shell, and a resolver that only walked lv_scr_act() could not see — and so
// could never click — any dialog action button.
//
// On success returns the widget WITH the display lock HELD (caller must
// bsp_display_unlock() once done). On failure returns NULL with the lock
// RELEASED; *lock_timed_out is set true if a lock acquisition (not the widget
// search) timed out, so the caller can distinguish 503 from 404.
static lv_obj_t* resolve_tag_locked(const char* tag, bool* lock_timed_out)
{
    if (lock_timed_out) *lock_timed_out = false;
    const int RESOLVE_MAX_ATTEMPTS = 40;   // ~2s ceiling (40 * 50ms)
    for (int attempt = 0; attempt < RESOLVE_MAX_ATTEMPTS; attempt++) {
        if (!bsp_display_lock(1000)) {
            ESP_LOGW(TAG, "resolve_tag_locked: display lock busy >1s (UI stalled)");
            if (lock_timed_out) *lock_timed_out = true;
            return NULL;
        }

        lv_obj_t* found = find_by_tag(lv_scr_act(), tag, 0);
        if (!found) {
            // Modal dialogs live on the top layer, not the active screen.
            found = find_by_tag(lv_layer_top(), tag, 0);
        }
        if (found) return found;  // keep the lock held for the caller

        // Not found yet — release the lock so the UI task can tick any pending
        // screen-load animation, then retry.
        bsp_display_unlock();
        if (attempt < RESOLVE_MAX_ATTEMPTS - 1) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    return NULL;  // lock already released at the tail of the final attempt
}

// Find the nearest clickable ancestor of a widget
static lv_obj_t* find_clickable_parent(lv_obj_t* obj)
{
    while (obj) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) {
            return obj;
        }
        obj = lv_obj_get_parent(obj);
    }
    return NULL;
}

// Determine what screen is currently showing
static const char* get_screen_name(void)
{
    // Settings sub-screens are overlays drawn on top of the persistent tab
    // shell, so they take precedence when visible.
    if (display_screen_is_visible()) return "display";
    if (home_assistant_screen_is_visible()) return "home_assistant";
    if (security_screen_is_visible()) return "security";
    if (web_screen_is_visible()) return "web";
    if (perf_screen_is_visible()) return "performance";
    if (wifi_screen_is_visible()) return "wifi";
    if (firmware_screen_is_visible()) return "firmware";
    if (time_screen_is_visible()) return "time";
    if (language_screen_is_visible()) return "language";
    if (settings_menu_is_visible()) return "settings";

    // Otherwise the tab shell is showing. All four tab panels are persistent
    // (their individual _is_shown() flags are permanently true), so the visible
    // screen is determined by the active tab, not by which panels exist.
    switch (tab_shell_current()) {
        case NAV_TAB_HOME:    return "main";
        case NAV_TAB_STATUS:  return "status";
        case NAV_TAB_CONTROL: return "control";
        case NAV_TAB_HISTORY:
            switch (history_tab_segment()) {
                case HISTORY_SEG_EVENTS: return "event_log";
                case HISTORY_SEG_ENERGY: return "energy";
                case HISTORY_SEG_FAULTS: return "faults";
                default:                 return "history";
            }
        default:              return "main";
    }
}

// True when no screen-load transition is in flight, i.e. the active screen
// (lv_scr_act()), its widget tree, and the per-module visibility flags all
// agree. Each screen module sets its visible flag immediately after calling
// lv_screen_load_anim(), so get_screen_name() reports the *scheduled* screen
// while lv_scr_act() still walks the previous one for the duration of the
// ~300ms load animation (the chronic scheduled-vs-settled race). LVGL sets
// disp->scr_to_load synchronously inside lv_screen_load_anim() (before the flag
// flips) and clears it only when the load completes (or immediately for a
// zero-duration/instant transition), so "scr_to_load == NULL" precisely marks a
// settled, self-consistent UI. Tests gate wait_for_screen on this to avoid
// acting on a screen that is merely scheduled.
static bool screen_is_settled(void)
{
    return lv_display_get_screen_loading(lv_display_get_default()) == NULL;
}

// ============================================================================
// GET /api/test/ui-state
// Uses a pre-allocated PSRAM buffer to avoid heap fragmentation on complex screens
// ============================================================================

static esp_err_t ui_state_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);

    // Allocate response buffer from PSRAM (64KB) to avoid internal RAM fragmentation
    static const int BUF_SIZE = 65536;
    char* buf = (char*)heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGW(TAG, "ui-state: PSRAM alloc failed, trying malloc");
        buf = (char*)malloc(BUF_SIZE);
    }
    if (!buf) {
        ESP_LOGE(TAG, "ui-state: all allocation failed!");
        send_json_error(req, "500 Internal Server Error", "Out of memory for ui-state buffer");
        return ESP_OK;
    }

    if (!bsp_display_lock(1000)) {
        heap_caps_free(buf);
        ESP_LOGW(TAG, "ui-state: display lock timeout!");
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }

    const char* screen_name = get_screen_name();
    bool settled = screen_is_settled();

    int pos = 0;
    pos += snprintf(buf + pos, BUF_SIZE - pos,
                    "{\"screen\":\"%s\",\"settled\":%s,\"widgets\":[",
                    screen_name, settled ? "true" : "false");

    int widget_count = 0;
    lv_obj_t* scr = lv_scr_act();
    walk_tree_iterative(scr, buf, &pos, BUF_SIZE, &widget_count);
    // Modal dialogs are parented to the top layer, so they would otherwise be
    // invisible to find_widget/has_widget/wait_for_widget. Normally empty.
    walk_tree_iterative(lv_layer_top(), buf, &pos, BUF_SIZE, &widget_count);

    bsp_display_unlock();

    pos += snprintf(buf + pos, BUF_SIZE - pos, "],\"count\":%d}", widget_count);
    buf[pos] = '\0';

    httpd_resp_sendstr(req, buf);
    ESP_LOGI(TAG, "ui-state: screen=%s, %d widgets, %d bytes", screen_name, widget_count, pos);
    heap_caps_free(buf);
    return ESP_OK;
}

// ============================================================================
// GET /api/test/screen
// Lightweight endpoint returning only the screen name (no widget tree walk)
// ============================================================================

static esp_err_t screen_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);

    if (!bsp_display_lock(1000)) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }

    const char* screen_name = get_screen_name();
    bool settled = screen_is_settled();

    bsp_display_unlock();

    char buf[128];
    snprintf(buf, sizeof(buf), "{\"screen\":\"%s\",\"settled\":%s}",
             screen_name, settled ? "true" : "false");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/click
//
// Body: {"label": "exact text"}        — match by exact label text (auto-translated via i18n)
//       {"label_contains": "partial"}  — match by substring (auto-translated via i18n)
//       {"symbol": "SETTINGS"}         — match by LVGL symbol name
// ============================================================================

// Map symbol name strings to LVGL symbol UTF-8 sequences
static const char* resolve_symbol(const char* name)
{
    struct { const char* name; const char* sym; } symbols[] = {
        {"AUDIO",        LV_SYMBOL_AUDIO},
        {"VIDEO",        LV_SYMBOL_VIDEO},
        {"LIST",         LV_SYMBOL_LIST},
        {"OK",           LV_SYMBOL_OK},
        {"CLOSE",        LV_SYMBOL_CLOSE},
        {"POWER",        LV_SYMBOL_POWER},
        {"SETTINGS",     LV_SYMBOL_SETTINGS},
        {"HOME",         LV_SYMBOL_HOME},
        {"DOWNLOAD",     LV_SYMBOL_DOWNLOAD},
        {"REFRESH",      LV_SYMBOL_REFRESH},
        {"EDIT",         LV_SYMBOL_EDIT},
        {"PREV",         LV_SYMBOL_PREV},
        {"NEXT",         LV_SYMBOL_NEXT},
        {"PLAY",         LV_SYMBOL_PLAY},
        {"PAUSE",        LV_SYMBOL_PAUSE},
        {"STOP",         LV_SYMBOL_STOP},
        {"IMAGE",        LV_SYMBOL_IMAGE},
        {"TINT",         LV_SYMBOL_TINT},
        {"PLUS",         LV_SYMBOL_PLUS},
        {"MINUS",        LV_SYMBOL_MINUS},
        {"WARNING",      LV_SYMBOL_WARNING},
        {"SHUFFLE",      LV_SYMBOL_SHUFFLE},
        {"UP",           LV_SYMBOL_UP},
        {"DOWN",         LV_SYMBOL_DOWN},
        {"LEFT",         LV_SYMBOL_LEFT},
        {"RIGHT",        LV_SYMBOL_RIGHT},
        {"TRASH",        LV_SYMBOL_TRASH},
        {"BACKSPACE",    LV_SYMBOL_BACKSPACE},
        {"CHARGE",       LV_SYMBOL_CHARGE},
        {"EYE_OPEN",     LV_SYMBOL_EYE_OPEN},
        {"EYE_CLOSE",    LV_SYMBOL_EYE_CLOSE},
        {"WIFI",         LV_SYMBOL_WIFI},
        {"LOOP",         LV_SYMBOL_LOOP},
    };
    for (const auto& s : symbols) {
        if (strcmp(s.name, name) == 0) return s.sym;
    }
    return NULL;
}

static esp_err_t click_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    // Read request body
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 1024) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char buf[1024];
    int received = httpd_req_recv(req, buf, content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    buf[received] = '\0';

    // Parse JSON
    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    // Extract search criteria — copy strings so they survive cJSON_Delete
    char search_exact[256] = {0};
    char search_contains[256] = {0};
    char search_tag[64] = {0};
    bool has_exact = false;
    bool has_contains = false;
    bool has_tag = false;

    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    cJSON* j_symbol = cJSON_GetObjectItem(body, "symbol");
    cJSON* j_label = cJSON_GetObjectItem(body, "label");
    cJSON* j_contains = cJSON_GetObjectItem(body, "label_contains");

    if (j_tag && cJSON_IsString(j_tag)) {
        strncpy(search_tag, j_tag->valuestring, sizeof(search_tag) - 1);
        has_tag = true;
        ESP_LOGI(TAG, "click: tag='%s'", search_tag);
    } else if (j_symbol && cJSON_IsString(j_symbol)) {
        // Resolve symbol name to UTF-8 glyph
        const char* sym = resolve_symbol(j_symbol->valuestring);
        if (!sym) {
            cJSON_Delete(body);
            send_json_error(req, "400 Bad Request", "Unknown symbol name");
            return ESP_OK;
        }
        strncpy(search_exact, sym, sizeof(search_exact) - 1);
        has_exact = true;
        ESP_LOGI(TAG, "click: symbol=%s", j_symbol->valuestring);
    } else if (j_label && cJSON_IsString(j_label)) {
        // Translate English label to current UI language
        const char* translated = i18n_translate(j_label->valuestring);
        strncpy(search_exact, translated, sizeof(search_exact) - 1);
        has_exact = true;
        ESP_LOGI(TAG, "click: label='%s' (translated='%s')", j_label->valuestring, translated);
    } else if (j_contains && cJSON_IsString(j_contains)) {
        const char* translated = i18n_translate(j_contains->valuestring);
        strncpy(search_contains, translated, sizeof(search_contains) - 1);
        has_contains = true;
        ESP_LOGI(TAG, "click: label_contains='%s' (translated='%s')", j_contains->valuestring, translated);
    } else {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Provide 'tag', 'label', 'label_contains', or 'symbol'");
        return ESP_OK;
    }

    // Also keep original English text for fallback search
    char original_exact[256] = {0};
    char original_contains[256] = {0};
    if (j_label && cJSON_IsString(j_label)) {
        strncpy(original_exact, j_label->valuestring, sizeof(original_exact) - 1);
    }
    if (j_contains && cJSON_IsString(j_contains)) {
        strncpy(original_contains, j_contains->valuestring, sizeof(original_contains) - 1);
    }

    cJSON_Delete(body);  // Safe to delete now — we've copied all strings

    // Resolve the target widget, tolerating an in-flight screen-load animation.
    // wait_for_screen (get_screen_name) reports the new screen as soon as it is
    // *scheduled* — each screen module sets its visible flag right after calling
    // lv_screen_load_anim — but lv_scr_act() only switches once that animation
    // ticks on the UI task. A click that lands in that window would search the
    // still-active previous screen and spuriously 404 (a chronic source of
    // device-test flakiness on the wifi/firmware/time screens, which do work on
    // open and around reboots). Retry briefly, releasing the display lock
    // between attempts so the UI task can advance the animation. Selenium-style
    // implicit wait; a genuinely missing widget still 404s after the ceiling.
    const int RESOLVE_MAX_ATTEMPTS = 40;   // ~2s ceiling (40 * 50ms)
    lv_obj_t* found = NULL;
    for (int attempt = 0; attempt < RESOLVE_MAX_ATTEMPTS; attempt++) {
        if (!bsp_display_lock(1000)) {
            ESP_LOGW(TAG, "click: display lock busy >1s (UI stalled) — returning 503");
            send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
            return ESP_OK;
        }

        lv_obj_t* scr = lv_scr_act();
        lv_obj_t* top = lv_layer_top();

        // Search by tag first (most specific)
        if (has_tag) {
            found = find_by_tag(scr, search_tag, 0);
            if (!found) found = find_by_tag(top, search_tag, 0);
        }

        // Search with translated/resolved text
        if (!found) {
            found = find_label_by_text(scr,
                has_exact ? search_exact : NULL,
                has_contains ? search_contains : NULL, 0);
        }
        if (!found) {
            found = find_label_by_text(top,
                has_exact ? search_exact : NULL,
                has_contains ? search_contains : NULL, 0);
        }

        // Fallback: try original English text (for non-i18n labels)
        if (!found && original_exact[0]) {
            found = find_label_by_text(scr, original_exact, NULL, 0);
            if (!found) found = find_label_by_text(top, original_exact, NULL, 0);
        }
        if (!found && original_contains[0]) {
            found = find_label_by_text(scr, NULL, original_contains, 0);
            if (!found) found = find_label_by_text(top, NULL, original_contains, 0);
        }

        if (found) break;  // keep the lock held for the click below

        // Not found yet — release the lock so the UI task can tick any pending
        // screen-load animation, then retry.
        bsp_display_unlock();
        if (attempt < RESOLVE_MAX_ATTEMPTS - 1) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    if (!found) {
        // Lock already released at the tail of the final attempt.
        send_json_error(req, "404 Not Found",
                        has_exact ? search_exact : search_contains);
        return ESP_OK;
    }

    // Find the clickable parent (the button, not the label inside it)
    lv_obj_t* target = find_clickable_parent(found);
    if (!target) {
        target = found;
    }

    // Test clicks emulate physical touch activity, including wake-only behavior.
    const bool consumed = display_idle_handle_activity();
    if (consumed) {
        bsp_display_unlock();
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "success", true);
        cJSON_AddBoolToObject(resp, "consumed", true);
        char* json = cJSON_PrintUnformatted(resp);
        httpd_resp_sendstr(req, json);
        free(json);
        cJSON_Delete(resp);
        return ESP_OK;
    }

    // Fire the click event (measure render time for performance profiling)
    int64_t t0 = esp_timer_get_time();
    lv_obj_send_event(target, LV_EVENT_CLICKED, NULL);
    int64_t render_us = esp_timer_get_time() - t0;

    // Get info about what was clicked for the response
    const char* clicked_text = get_widget_text(found);
    const char* clicked_type = get_widget_type(target);

    bsp_display_unlock();

    // Send success response
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "consumed", false);
    cJSON_AddStringToObject(resp, "clicked_type", clicked_type);
    if (clicked_text) {
        cJSON_AddStringToObject(resp, "clicked_text", clicked_text);
    }
    cJSON_AddNumberToObject(resp, "render_time_us", (double)render_us);

    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);

    return ESP_OK;
}

// ============================================================================
// POST /api/test/set-slider
// Body: {"tag": "brightness_slider", "value": 50}
// Sets a slider widget's value and fires LV_EVENT_VALUE_CHANGED + LV_EVENT_RELEASED
// ============================================================================

static esp_err_t set_slider_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 1024) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char buf[1024];
    int received = httpd_req_recv(req, buf, content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    buf[received] = '\0';

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    cJSON* j_value = cJSON_GetObjectItem(body, "value");

    if (!j_tag || !cJSON_IsString(j_tag) || !j_value || !cJSON_IsNumber(j_value)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Provide 'tag' (string) and 'value' (number)");
        return ESP_OK;
    }

    char search_tag[64] = {0};
    strncpy(search_tag, j_tag->valuestring, sizeof(search_tag) - 1);
    int value = (int)j_value->valuedouble;
    cJSON_Delete(body);

    ESP_LOGI(TAG, "set-slider: tag='%s', value=%d", search_tag, value);

    bool lock_timed_out = false;
    lv_obj_t* found = resolve_tag_locked(search_tag, &lock_timed_out);
    if (lock_timed_out) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    if (!found) {
        send_json_error(req, "404 Not Found", search_tag);
        return ESP_OK;
    }

    if (!lv_obj_check_type(found, &lv_slider_class)) {
        bsp_display_unlock();
        send_json_error(req, "400 Bad Request", "Widget is not a slider");
        return ESP_OK;
    }

    // Set the slider value and fire events (mimics user dragging + releasing)
    lv_slider_set_value(found, value, LV_ANIM_OFF);
    lv_obj_send_event(found, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_send_event(found, LV_EVENT_RELEASED, NULL);

    int actual = lv_slider_get_value(found);
    bsp_display_unlock();

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "value", actual);

    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);

    return ESP_OK;
}

// ============================================================================
// POST /api/test/display-idle
// Body: {"action": "dim" | "off" | "wake" | "status"}
// ============================================================================

static esp_err_t display_idle_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    if (req->content_len <= 0 || req->content_len >= 128) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char buf[128];
    int received = httpd_req_recv(req, buf, req->content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    buf[received] = '\0';

    cJSON* body = cJSON_Parse(buf);
    cJSON* action = body ? cJSON_GetObjectItem(body, "action") : nullptr;
    if (!cJSON_IsString(action)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Action must be dim, off, wake, or status");
        return ESP_OK;
    }

    const bool should_dim = strcmp(action->valuestring, "dim") == 0;
    const bool should_off = strcmp(action->valuestring, "off") == 0;
    const bool should_wake = strcmp(action->valuestring, "wake") == 0;
    const bool should_report = strcmp(action->valuestring, "status") == 0;
    if (!should_dim && !should_off && !should_wake && !should_report) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Action must be dim, off, wake, or status");
        return ESP_OK;
    }
    cJSON_Delete(body);

    if (!bsp_display_lock(1000)) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    bool consumed = false;
    if (should_dim) {
        display_idle_force_dim();
    } else if (should_off) {
        display_idle_force_off();
    } else if (should_wake) {
        consumed = display_idle_handle_activity();
    }
    const bool dimmed = display_idle_is_dimmed();
    const bool off = display_idle_is_off();
    const int saved_brightness = display_screen_get_brightness();
    bsp_display_unlock();

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "dimmed", dimmed);
    cJSON_AddBoolToObject(resp, "off", off);
    cJSON_AddBoolToObject(resp, "consumed", consumed);
    cJSON_AddNumberToObject(resp, "saved_brightness", saved_brightness);
    cJSON_AddNumberToObject(resp, "dim_minutes", display_idle_get_dim_minutes());
    cJSON_AddNumberToObject(resp, "off_minutes", display_idle_get_off_minutes());
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/scroll
// Body: {"tag": "event_log_content", "y": 300}
// Scrolls a tagged container to an absolute vertical position.
// ============================================================================

static esp_err_t scroll_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    char buf[256];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }
    buf[received] = '\0';

    cJSON* body = cJSON_Parse(buf);
    cJSON* j_tag = body ? cJSON_GetObjectItem(body, "tag") : NULL;
    cJSON* j_y = body ? cJSON_GetObjectItem(body, "y") : NULL;
    if (!j_tag || !cJSON_IsString(j_tag) || !j_y || !cJSON_IsNumber(j_y)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Provide 'tag' and 'y'");
        return ESP_OK;
    }

    char search_tag[64] = {0};
    strncpy(search_tag, j_tag->valuestring, sizeof(search_tag) - 1);
    int y = (int)j_y->valuedouble;
    cJSON_Delete(body);

    bool lock_timed_out = false;
    lv_obj_t* found = resolve_tag_locked(search_tag, &lock_timed_out);
    if (lock_timed_out) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    if (!found) {
        send_json_error(req, "404 Not Found", search_tag);
        return ESP_OK;
    }

    lv_obj_scroll_to_y(found, y, LV_ANIM_OFF);
    lv_obj_send_event(found, LV_EVENT_SCROLL, NULL);
    int actual = lv_obj_get_scroll_y(found);
    bsp_display_unlock();

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "y", actual);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/set-roller
// Body: {"tag": "timezone_roller", "index": 3}
// Sets a roller widget's selected index and fires LV_EVENT_VALUE_CHANGED
// ============================================================================

static esp_err_t set_roller_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 1024) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char buf[1024];
    int received = httpd_req_recv(req, buf, content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    buf[received] = '\0';

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    cJSON* j_index = cJSON_GetObjectItem(body, "index");

    if (!j_tag || !cJSON_IsString(j_tag) || !j_index || !cJSON_IsNumber(j_index)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Provide 'tag' (string) and 'index' (number)");
        return ESP_OK;
    }

    char search_tag[64] = {0};
    strncpy(search_tag, j_tag->valuestring, sizeof(search_tag) - 1);
    int index = (int)j_index->valuedouble;
    cJSON_Delete(body);

    ESP_LOGI(TAG, "set-roller: tag='%s', index=%d", search_tag, index);

    bool lock_timed_out = false;
    lv_obj_t* found = resolve_tag_locked(search_tag, &lock_timed_out);
    if (lock_timed_out) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    if (!found) {
        send_json_error(req, "404 Not Found", search_tag);
        return ESP_OK;
    }

    if (!lv_obj_check_type(found, &lv_roller_class)) {
        bsp_display_unlock();
        send_json_error(req, "400 Bad Request", "Widget is not a roller");
        return ESP_OK;
    }

    uint32_t option_count = lv_roller_get_option_count(found);
    if (index < 0 || (uint32_t)index >= option_count) {
        bsp_display_unlock();
        char err[64];
        snprintf(err, sizeof(err), "Index %d out of range (0-%lu)", index, (unsigned long)(option_count - 1));
        send_json_error(req, "400 Bad Request", err);
        return ESP_OK;
    }

    lv_roller_set_selected(found, index, LV_ANIM_ON);
    lv_obj_send_event(found, LV_EVENT_VALUE_CHANGED, NULL);

    uint32_t actual = lv_roller_get_selected(found);
    char sel_text[64] = {0};
    lv_roller_get_selected_str(found, sel_text, sizeof(sel_text));
    bsp_display_unlock();

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "value", (int)actual);
    cJSON_AddStringToObject(resp, "selected_text", sel_text);

    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);

    return ESP_OK;
}

// ============================================================================
// POST /api/test/toggle
// Body: {"tag": "demo_mode_switch"}
// Toggles a switch widget and fires LV_EVENT_VALUE_CHANGED
// ============================================================================

static esp_err_t toggle_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 1024) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }

    char buf[1024];
    int received = httpd_req_recv(req, buf, content_len);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Failed to read body");
        return ESP_OK;
    }
    buf[received] = '\0';

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    if (!j_tag || !cJSON_IsString(j_tag)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Provide 'tag' (string)");
        return ESP_OK;
    }

    char search_tag[64] = {0};
    strncpy(search_tag, j_tag->valuestring, sizeof(search_tag) - 1);
    cJSON_Delete(body);

    ESP_LOGI(TAG, "toggle: tag='%s'", search_tag);

    bool lock_timed_out = false;
    lv_obj_t* found = resolve_tag_locked(search_tag, &lock_timed_out);
    if (lock_timed_out) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    if (!found) {
        send_json_error(req, "404 Not Found", search_tag);
        return ESP_OK;
    }

    if (!lv_obj_check_type(found, &lv_switch_class)) {
        bsp_display_unlock();
        send_json_error(req, "400 Bad Request", "Widget is not a switch");
        return ESP_OK;
    }

    // Toggle the switch state
    if (lv_obj_has_state(found, LV_STATE_CHECKED)) {
        lv_obj_remove_state(found, LV_STATE_CHECKED);
    } else {
        lv_obj_add_state(found, LV_STATE_CHECKED);
    }
    lv_obj_send_event(found, LV_EVENT_VALUE_CHANGED, NULL);

    bool checked = lv_obj_has_state(found, LV_STATE_CHECKED);
    bsp_display_unlock();

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "checked", checked);

    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);

    return ESP_OK;
}

// ============================================================================
// CORS preflight handler for POST endpoints
// ============================================================================

static esp_err_t test_options_handler(httpd_req_t* req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, X-API-Key");
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/wifi-mock — inject fake WiFi networks and pause scanning
// Body: {"networks": [{"ssid": "Name", "rssi": -45, "authmode": 3}, ...]}
// ============================================================================

static esp_err_t wifi_mock_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[1024] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "Empty body");
        return ESP_OK;
    }

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* networks_arr = cJSON_GetObjectItem(body, "networks");
    if (!networks_arr || !cJSON_IsArray(networks_arr)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Missing 'networks' array");
        return ESP_OK;
    }

    int count = cJSON_GetArraySize(networks_arr);
    if (count > 20) count = 20;

    settings_wifi_network_t nets[20] = {};
    for (int i = 0; i < count; i++) {
        cJSON* item = cJSON_GetArrayItem(networks_arr, i);
        cJSON* j_ssid = cJSON_GetObjectItem(item, "ssid");
        cJSON* j_rssi = cJSON_GetObjectItem(item, "rssi");
        cJSON* j_auth = cJSON_GetObjectItem(item, "authmode");

        if (j_ssid && cJSON_IsString(j_ssid)) {
            strncpy(nets[i].ssid, j_ssid->valuestring, sizeof(nets[i].ssid) - 1);
        }
        nets[i].rssi = (j_rssi && cJSON_IsNumber(j_rssi)) ? (int8_t)j_rssi->valueint : -50;
        nets[i].authmode = (j_auth && cJSON_IsNumber(j_auth)) ? (uint8_t)j_auth->valueint : 0;
    }
    cJSON_Delete(body);

    // Enable mock mode (pauses scan timer, blocks real connects)
    bsp_display_lock(0);
    wifi_screen_set_mock_mode(true);
    wifi_screen_update_networks(nets, (uint8_t)count);
    wifi_screen_set_scanning(false);
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "injected", count);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/wifi-mock-reset — exit mock mode, resume real scanning
// ============================================================================

static esp_err_t wifi_mock_reset_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    bsp_display_lock(0);
    wifi_screen_set_mock_mode(false);
    wifi_screen_trigger_scan();
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/type-text — type text into a textarea widget
// Body: {"tag": "wifi_password_input", "text": "mypassword"}
// ============================================================================

static esp_err_t type_text_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[512] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "Empty body");
        return ESP_OK;
    }

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    cJSON* j_text = cJSON_GetObjectItem(body, "text");
    if (!j_tag || !cJSON_IsString(j_tag) || !j_text || !cJSON_IsString(j_text)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Need 'tag' and 'text' strings");
        return ESP_OK;
    }

    bool lock_timed_out = false;
    lv_obj_t* obj = resolve_tag_locked(j_tag->valuestring, &lock_timed_out);
    if (lock_timed_out) {
        cJSON_Delete(body);
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    if (!obj) {
        cJSON_Delete(body);
        send_json_error(req, "404 Not Found", "Widget not found");
        return ESP_OK;
    }

    if (!lv_obj_check_type(obj, &lv_textarea_class)) {
        bsp_display_unlock();
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Widget is not a textarea");
        return ESP_OK;
    }

    lv_textarea_set_text(obj, j_text->valuestring);

    // Check password mode state for the response
    bool is_password_mode = lv_textarea_get_password_mode(obj);
    const char* displayed_text = lv_textarea_get_text(obj);

    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddStringToObject(resp, "text", displayed_text);
    cJSON_AddBoolToObject(resp, "password_mode", is_password_mode);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    cJSON_Delete(body);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/firmware-mock — inject fake firmware check result
// Body: {"version": "99.0.0", "update_available": true}
// ============================================================================

static esp_err_t firmware_mock_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[256] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "Empty body");
        return ESP_OK;
    }

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_version = cJSON_GetObjectItem(body, "version");
    cJSON* j_update = cJSON_GetObjectItem(body, "update_available");

    if (!j_version || !cJSON_IsString(j_version)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Missing 'version' string");
        return ESP_OK;
    }

    bool update_available = (j_update && cJSON_IsBool(j_update)) ? cJSON_IsTrue(j_update) : false;

    bsp_display_lock(0);
    firmware_screen_set_mock_result(j_version->valuestring, update_available);
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddStringToObject(resp, "version", j_version->valuestring);
    cJSON_AddBoolToObject(resp, "update_available", update_available);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    cJSON_Delete(body);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/firmware-mock-reset — clear mock state
// ============================================================================

static esp_err_t firmware_mock_reset_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    bsp_display_lock(0);
    firmware_screen_clear_mock();
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/geocoding-mock — install a canned Open-Meteo geocoding body so
// the location-search UI resolves deterministically without hitting the network.
// Body: the raw Open-Meteo response, e.g.
//   {"results":[{"name":"Kamloops","admin1":"British Columbia",
//                "country_code":"CA","timezone":"America/Vancouver",
//                "latitude":50.6745,"longitude":-120.3273}]}
// A body containing "__error__" makes the next search report a failure.
// ============================================================================

static esp_err_t geocoding_mock_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);

    int total = req->content_len;
    if (total <= 0 || total > 8192) {
        send_json_error(req, "400 Bad Request", "Missing or oversized body");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total + 1);
    if (!buf) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            free(buf);
            send_json_error(req, "400 Bad Request", "Failed to read body");
            return ESP_OK;
        }
        received += r;
    }
    buf[received] = '\0';

    // Validate it parses as JSON before installing it.
    cJSON* check = cJSON_Parse(buf);
    if (!check) {
        free(buf);
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    cJSON_Delete(check);

    geocoding_set_mock_json(buf);
    free(buf);

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/geocoding-mock-reset — clear the canned geocoding response.
// ============================================================================

static esp_err_t geocoding_mock_reset_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    geocoding_clear_mock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/weather-mock — install a canned Open-Meteo forecast body so
// the status-bar weather resolves deterministically without hitting the
// network, then trigger a refresh so the status bar updates.
// Body: the raw Open-Meteo forecast response, e.g.
//   {"current":{"temperature_2m":-5.0,"weather_code":71}}
// A body containing "__error__" makes the fetch report a failure.
// ============================================================================

static esp_err_t weather_mock_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);

    int total = req->content_len;
    if (total <= 0 || total > 4096) {
        send_json_error(req, "400 Bad Request", "Missing or oversized body");
        return ESP_OK;
    }
    char* buf = (char*)malloc(total + 1);
    if (!buf) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            free(buf);
            send_json_error(req, "400 Bad Request", "Failed to read body");
            return ESP_OK;
        }
        received += r;
    }
    buf[received] = '\0';

    // Validate it parses as JSON before installing it.
    cJSON* check = cJSON_Parse(buf);
    if (!check) {
        free(buf);
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    cJSON_Delete(check);

    weather_set_mock_json(buf);
    free(buf);

    // Kick a refresh so the mocked value lands in the status bar promptly.
    weather_service_refresh();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/weather-mock-reset — clear the canned weather response.
// ============================================================================

static esp_err_t weather_mock_reset_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    weather_clear_mock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/notification-mock — add a notification to the status bar
// Body: {"type": 0, "message": "Firmware update available"}
// type: 0=firmware update, 1=wifi unstable, 2=low battery
// ============================================================================

static esp_err_t notification_mock_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[256] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "Empty body");
        return ESP_OK;
    }

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_type = cJSON_GetObjectItem(body, "type");
    cJSON* j_message = cJSON_GetObjectItem(body, "message");

    if (!j_type || !cJSON_IsNumber(j_type)) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Missing or invalid 'type' number");
        return ESP_OK;
    }

    int type_val = j_type->valueint;
    if (type_val < 0 || type_val >= STATUS_BAR_NOTIFY_MAX) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Invalid notification type");
        return ESP_OK;
    }

    const char* message = (j_message && cJSON_IsString(j_message)) ? j_message->valuestring : NULL;

    bsp_display_lock(0);
    status_bar_add_notification((status_bar_notify_type_t)type_val, message);
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "type", type_val);
    if (message) {
        cJSON_AddStringToObject(resp, "message", message);
    }
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    cJSON_Delete(body);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/notification-mock-reset — clear all notifications
// ============================================================================

static esp_err_t notification_mock_reset_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    // Also forget any heat pump problem notice, or the bell would re-raise it
    // from fault_notice on its next sync.
    fault_notice_clear();
    ext_sensor_notice_clear();
    bsp_display_lock(0);
    status_bar_clear_all_notifications();
    bsp_display_unlock();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/ext-sensor-outage-timing — shorten the sensor outage timing
// Body: {"lost_ms": 20000, "restore_ms": 30000}; {} restores the defaults.
// Also forgets any outage in progress, so a test starts clean.
// ============================================================================

static esp_err_t ext_sensor_outage_timing_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[128] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    cJSON* body = cJSON_Parse(ret > 0 ? buf : "{}");
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    cJSON* j_lost = cJSON_GetObjectItem(body, "lost_ms");
    cJSON* j_restore = cJSON_GetObjectItem(body, "restore_ms");
    uint32_t lost_ms = cJSON_IsNumber(j_lost) ? (uint32_t)j_lost->valuedouble : perf::kOutageLostMs;
    uint32_t restore_ms =
        cJSON_IsNumber(j_restore) ? (uint32_t)j_restore->valuedouble : perf::kOutageRestoreMs;
    cJSON_Delete(body);
    ext_temp::set_outage_timing(lost_ms, restore_ms);

    set_json_content_type(req);
    char out[96];
    snprintf(out, sizeof(out), "{\"success\":true,\"lost_ms\":%lu,\"restore_ms\":%lu}",
             (unsigned long)lost_ms, (unsigned long)restore_ms);
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/update-check-suppress — suppress automatic firmware checks
// Body: {"suppress": true}  (defaults to true if omitted)
// Stops the boot + periodic GitHub update checks from racing test-mocked
// firmware notifications and clearing them (issue #164, F-07).
// ============================================================================

static esp_err_t update_check_suppress_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char buf[128] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);

    bool suppress = true;  // default: suppress
    if (ret > 0) {
        cJSON* body = cJSON_Parse(buf);
        if (body) {
            cJSON* j_suppress = cJSON_GetObjectItem(body, "suppress");
            if (j_suppress && cJSON_IsBool(j_suppress)) {
                suppress = cJSON_IsTrue(j_suppress);
            }
            cJSON_Delete(body);
        }
    }

    firmware_screen_set_auto_check_suppressed(suppress);

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "suppressed", firmware_screen_auto_check_suppressed());
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/set-preference — set app preferences directly (no UI)
// ============================================================================
// Body: {"demo_mode": true}
// Sets the specified preference(s) without triggering any UI interaction.
// Returns the updated preferences snapshot.

static esp_err_t set_preference_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);

    char body[256];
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

    // Apply supported preferences
    cJSON* demo = cJSON_GetObjectItem(root, "demo_mode");
    if (demo && cJSON_IsBool(demo)) {
        bool enable = cJSON_IsTrue(demo);
        app_prefs_set_demo_mode(enable);
        // Also set the runtime flag so isDemoMode() reflects the change immediately
#if CONFIG_DEMO_MODE
        if (enable && !arctic::isDemoMode()) {
            arctic::initDemoState();
        }
#endif
        ESP_LOGI(TAG, "set-preference: demo_mode=%s", enable ? "true" : "false");
    }

    cJSON_Delete(root);

    // Return updated preferences
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "demo_mode", app_prefs_is_demo_mode());
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/set-demo-field — set demo state fields (no auth)
// ============================================================================

static esp_err_t set_demo_field_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    if (!arctic::isDemoMode()) {
        send_json_error(req, "403 Forbidden", "Demo mode is not enabled");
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

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON* results = cJSON_AddObjectToObject(resp, "results");
    int success_count = 0;
    int fail_count = 0;

    cJSON* item = NULL;
    cJSON_ArrayForEach(item, root) {
        if (!cJSON_IsNumber(item)) {
            cJSON_AddStringToObject(results, item->string, "error: value must be a number");
            fail_count++;
            continue;
        }
        int32_t value = (int32_t)item->valuedouble;
        // Control hooks (#433): force "power control not available", or make
        // every control write fail as a NAK would, without a real bus.
        if (strcmp(item->string, "power_unsupported") == 0 ||
            strcmp(item->string, "writes_fail") == 0 ||
            strcmp(item->string, "force_passive") == 0) {
            const int v = value ? 1 : 0;
            const bool unsupported = strcmp(item->string, "power_unsupported") == 0;
            const bool fail = strcmp(item->string, "writes_fail") == 0;
            const bool passive = strcmp(item->string, "force_passive") == 0;
            arctic::setControlTestOverrides(unsupported ? v : -1, fail ? v : -1,
                                            passive ? v : -1);
            cJSON_AddStringToObject(results, item->string, "ok");
            success_count++;
            continue;
        }
#if CONFIG_DEMO_MODE
        if (arctic::setDemoField(item->string, value)) {
            cJSON_AddStringToObject(results, item->string, "ok");
            success_count++;
        } else
#endif
        {
            cJSON_AddStringToObject(results, item->string, "error: unknown field");
            fail_count++;
        }
    }
    cJSON_Delete(root);

    cJSON_AddBoolToObject(resp, "success", fail_count == 0 && success_count > 0);
    cJSON_AddNumberToObject(resp, "updated", success_count);
    cJSON_AddNumberToObject(resp, "failed", fail_count);

    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/set-demo-register {addr, value} — raw demo-image register
// write (#449: drives the provisional lockout/freeze pseudo-code triggers).
// ============================================================================

static esp_err_t set_demo_register_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    if (!arctic::isDemoMode()) {
        send_json_error(req, "403 Forbidden", "Demo mode is not enabled");
        return ESP_OK;
    }
    char body[128];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';
    cJSON* root = cJSON_Parse(body);
    const cJSON* a = root ? cJSON_GetObjectItem(root, "addr") : NULL;
    const cJSON* v = root ? cJSON_GetObjectItem(root, "value") : NULL;
    if (!cJSON_IsNumber(a) || !cJSON_IsNumber(v) || a->valuedouble < 0 || a->valuedouble > 65535 ||
        v->valuedouble < 0 || v->valuedouble > 65535) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "addr and value must be numbers 0-65535");
        return ESP_OK;
    }
    const uint16_t addr = (uint16_t)a->valuedouble;
    const uint16_t value = (uint16_t)v->valuedouble;
    cJSON_Delete(root);
#if CONFIG_DEMO_MODE
    const bool ok = arctic::setDemoRegister(addr, value);
#else
    const bool ok = false;
#endif
    if (!ok) {
        send_json_error(req, "400 Bad Request", "Register outside the image window");
        return ESP_OK;
    }
    set_json_content_type(req);
    char out[64];
    snprintf(out, sizeof(out), "{\"success\":true,\"addr\":%u,\"value\":%u}", (unsigned)addr, (unsigned)value);
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

static esp_err_t record_reset_reason_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);

    char body[128];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[received] = '\0';

    cJSON* root = cJSON_Parse(body);
    cJSON* reason = root ? cJSON_GetObjectItem(root, "reason") : NULL;
    cJSON* raw = root ? cJSON_GetObjectItem(root, "raw_reason") : NULL;
    if (!reason || !cJSON_IsNumber(reason)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Provide numeric 'reason'");
        return ESP_OK;
    }

    event_log_record_reset_reason((esp_reset_reason_t)reason->valueint,
                                  cJSON_IsNumber(raw) ? (uint32_t)raw->valueint : 0);
    cJSON_Delete(root);
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// ============================================================================
// POST /api/test/clear-error-history — clear the error history ring buffer
// ============================================================================

static esp_err_t clear_error_history_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    arctic::clearErrorHistory();

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/inject-fault — inject or clear a fault by its Macon code
// Body: {"code":"<code>","active":true}. The code->site mapping is owned by
// the arctic-macon library, so tests never hardcode bit positions.
// ============================================================================

static esp_err_t inject_fault_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    if (!arctic::isDemoMode()) {
        send_json_error(req, "403 Forbidden", "Demo mode is not enabled");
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
    cJSON* code = root ? cJSON_GetObjectItem(root, "code") : NULL;
    if (!code || !cJSON_IsString(code) || code->valuestring[0] == '\0') {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Provide non-empty string 'code'");
        return ESP_OK;
    }
    // 'active' is optional and defaults to true.
    cJSON* active_item = cJSON_GetObjectItem(root, "active");
    bool active = active_item ? cJSON_IsTrue(active_item) : true;

#if CONFIG_DEMO_MODE
    int sites = arctic::injectDemoFault(code->valuestring, active);
#else
    int sites = 0;
#endif
    if (sites <= 0) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "Unknown fault code");
        return ESP_OK;
    }

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddStringToObject(resp, "code", code->valuestring);
    cJSON_AddBoolToObject(resp, "active", active);
    cJSON_AddNumberToObject(resp, "sites_written", sites);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    cJSON_Delete(root);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/clear-faults — clear all active faults in the demo cache
// ============================================================================

static esp_err_t clear_faults_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    if (!arctic::isDemoMode()) {
        send_json_error(req, "403 Forbidden", "Demo mode is not enabled");
        return ESP_OK;
    }
#if CONFIG_DEMO_MODE
    arctic::clearDemoFaults();
#endif

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// GET /api/test/history-cursor?x=N — time a chart cursor move (profiling)
// ============================================================================

static esp_err_t history_cursor_get_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char query[32] = {}, val[12] = {};
    int32_t x = 360;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "x", val, sizeof(val)) == ESP_OK) {
        x = atoi(val);
    }
    if (!bsp_display_lock(1000)) {
        send_json_error(req, "503 Service Unavailable", "display busy");
        return ESP_OK;
    }
    history_cursor_profile_t p = {};
    const bool ok = heatpump_history_profile_cursor(x, &p);
    bsp_display_unlock();
    if (!ok) {
        send_json_error(req, "409 Conflict", "cycle chart not shown");
        return ESP_OK;
    }
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddNumberToObject(resp, "cursor", p.cursor);
    cJSON_AddNumberToObject(resp, "samples", p.samples);
    cJSON_AddBoolToObject(resp, "power_view", p.power_view);
    cJSON_AddBoolToObject(resp, "cached", p.cached);
    cJSON_AddNumberToObject(resp, "press_us", (double)p.press_us);
    cJSON_AddNumberToObject(resp, "build_us", (double)p.build_us);
    cJSON_AddNumberToObject(resp, "refr_us", (double)p.refr_us);
    cJSON_AddNumberToObject(resp, "draw_calls", p.draw_calls);
    cJSON_AddNumberToObject(resp, "draw_us", (double)p.draw_us);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/drag
// Body: {"x1":200,"y1":600,"x2":500,"y2":600,"hold_ms":0,"duration_ms":300,
//        "tag":"temperature_history_chart"}
// Drives a virtual touch pointer through LVGL's normal input pipeline: press
// at (x1,y1), hold for hold_ms, move to (x2,y2) over duration_ms, release.
// With "tag", coordinates are relative to that widget's top-left corner.
// Returns once the pointer has been released.
// ============================================================================

static struct {
    lv_indev_t* indev = nullptr;
    bool active = false;
    bool started = false;
    volatile bool done = true;
    uint32_t t0 = 0;
    int32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    uint32_t hold_ms = 0, duration_ms = 0;
    lv_point_t last = {};
} s_test_drag;

static void test_drag_read_cb(lv_indev_t*, lv_indev_data_t* data)
{
    auto& d = s_test_drag;
    data->point = d.last;
    data->state = LV_INDEV_STATE_RELEASED;
    if (!d.active) return;
    // Time the gesture from LVGL's first read, not from the request: if LVGL
    // is busy redrawing when the drag is posted, the press must still land at
    // (x1,y1) rather than partway along the path.
    if (!d.started) {
        d.started = true;
        d.t0 = lv_tick_get();
    }
    const uint32_t el = lv_tick_elaps(d.t0);
    lv_point_t p = {d.x2, d.y2};
    if (el < d.hold_ms) {
        p = {d.x1, d.y1};
    } else if (el < d.hold_ms + d.duration_ms) {
        const int64_t k = el - d.hold_ms;
        p.x = d.x1 + (int32_t)((d.x2 - d.x1) * k / (int64_t)d.duration_ms);
        p.y = d.y1 + (int32_t)((d.y2 - d.y1) * k / (int64_t)d.duration_ms);
    } else if (el >= d.hold_ms + d.duration_ms + 60) {
        // Rest at the end point for a couple of reads, then let go.
        d.active = false;
        d.done = true;
        return;
    }
    d.last = p;
    data->point = p;
    data->state = LV_INDEV_STATE_PRESSED;
}

static esp_err_t drag_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    set_json_content_type(req);

    char buf[256];
    int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (received <= 0) {
        send_json_error(req, "400 Bad Request", "Invalid body");
        return ESP_OK;
    }
    buf[received] = '\0';
    cJSON* body = cJSON_Parse(buf);
    const char* keys[4] = {"x1", "y1", "x2", "y2"};
    int32_t xy[4] = {};
    for (int i = 0; i < 4; i++) {
        cJSON* v = body ? cJSON_GetObjectItem(body, keys[i]) : NULL;
        if (!v || !cJSON_IsNumber(v)) {
            cJSON_Delete(body);
            send_json_error(req, "400 Bad Request", "Provide x1, y1, x2, y2");
            return ESP_OK;
        }
        xy[i] = (int32_t)v->valuedouble;
    }
    cJSON* j_hold = cJSON_GetObjectItem(body, "hold_ms");
    cJSON* j_dur = cJSON_GetObjectItem(body, "duration_ms");
    cJSON* j_tag = cJSON_GetObjectItem(body, "tag");
    const uint32_t hold_ms = cJSON_IsNumber(j_hold) ? (uint32_t)j_hold->valuedouble : 0;
    const uint32_t duration_ms = cJSON_IsNumber(j_dur) ? (uint32_t)j_dur->valuedouble : 300;
    char tag[64] = {0};
    if (cJSON_IsString(j_tag)) strncpy(tag, j_tag->valuestring, sizeof(tag) - 1);
    cJSON_Delete(body);
    if (hold_ms > 10000 || duration_ms == 0 || duration_ms > 10000) {
        send_json_error(req, "400 Bad Request", "hold_ms 0-10000, duration_ms 1-10000");
        return ESP_OK;
    }
    if (!s_test_drag.done) {
        send_json_error(req, "409 Conflict", "drag in progress");
        return ESP_OK;
    }

    if (tag[0]) {
        bool lock_timed_out = false;
        lv_obj_t* found = resolve_tag_locked(tag, &lock_timed_out);
        if (lock_timed_out) {
            send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
            return ESP_OK;
        }
        if (!found) {
            send_json_error(req, "404 Not Found", tag);
            return ESP_OK;
        }
        lv_area_t a;
        lv_obj_get_coords(found, &a);
        xy[0] += a.x1; xy[2] += a.x1;
        xy[1] += a.y1; xy[3] += a.y1;
    } else if (!bsp_display_lock(1000)) {
        send_json_error(req, "503 Service Unavailable", "Could not acquire display lock");
        return ESP_OK;
    }
    auto& d = s_test_drag;
    if (d.indev == nullptr) {
        d.indev = lv_indev_create();
        lv_indev_set_type(d.indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(d.indev, test_drag_read_cb);
    }
    d.x1 = xy[0]; d.y1 = xy[1]; d.x2 = xy[2]; d.y2 = xy[3];
    d.hold_ms = hold_ms;
    d.duration_ms = duration_ms;
    d.last = {d.x1, d.y1};
    d.started = false;
    d.done = false;
    d.active = true;
    bsp_display_unlock();

    const int64_t deadline = esp_timer_get_time() +
        (int64_t)(hold_ms + duration_ms + 2000) * 1000;
    while (!d.done && esp_timer_get_time() < deadline) vTaskDelay(pdMS_TO_TICKS(10));
    if (!d.done) {
        if (bsp_display_lock(1000)) {
            d.active = false;
            d.done = true;
            bsp_display_unlock();
        }
        send_json_error(req, "504 Gateway Timeout", "drag did not finish");
        return ESP_OK;
    }

    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddNumberToObject(resp, "x1", xy[0]);
    cJSON_AddNumberToObject(resp, "y1", xy[1]);
    cJSON_AddNumberToObject(resp, "x2", xy[2]);
    cJSON_AddNumberToObject(resp, "y2", xy[3]);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/populate-temperature-history
// ============================================================================

static esp_err_t populate_temperature_history_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    constexpr size_t SAMPLE_COUNT =
        8 * 60 * 60 / HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
    auto* samples = static_cast<history_telemetry_sample_t*>(
        heap_caps_calloc(SAMPLE_COUNT, sizeof(history_telemetry_sample_t),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (samples == nullptr) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    time_t now;
    time(&now);
    uint32_t end =
        ((uint32_t)now / HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC) *
        HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
    uint32_t start = end - (8 * 60 * 60);

    for (size_t i = 0; i < SAMPLE_COUNT; i++) {
        auto& sample = samples[i];
        sample.timestamp =
            start + (uint32_t)i * HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
        sample.flags = HISTORY_TELEMETRY_CONNECTED |
                       HISTORY_TELEMETRY_COMPRESSOR_VALID |
                       HISTORY_TELEMETRY_INLET_VALID |
                       HISTORY_TELEMETRY_OUTLET_VALID |
                       HISTORY_TELEMETRY_SETPOINT_VALID |
                       HISTORY_TELEMETRY_TANK_VALID |
                       HISTORY_TELEMETRY_POWER_VALID;
        sample.average_power_w = 15;
        // Outdoor air drifts a few degrees around -5 C; the coil sits a
        // few K under it while idle.
        int32_t air_wave = (int32_t)(i % 480);
        if (air_wave > 240) air_wave = 480 - air_wave;
        sample.outdoor_air_deci_c = (int16_t)(-80 + air_wave / 4);
        sample.outdoor_coil_deci_c = (int16_t)(sample.outdoor_air_deci_c - 10);
        sample.flags2 = HISTORY_TELEMETRY_OUTDOOR_AIR_VALID |
                        HISTORY_TELEMETRY_OUTDOOR_COIL_VALID;
        if ((i % 240) < 160) {
            sample.flags |= HISTORY_TELEMETRY_COMPRESSOR_RUNNING;
            sample.average_power_w = (uint16_t)(1200 + (i % 160) * 5);
            // Frost builds for 40 min (coil falls, COP with it), then a
            // defrost clears it and both recover.
            const int32_t frost = (int32_t)((i % 160) % 80);
            sample.outdoor_coil_deci_c =
                (int16_t)(sample.outdoor_air_deci_c - 50 - frost * 2);
            const uint32_t cop_x100 = (uint32_t)(340 - frost * 3 / 2);
            sample.average_cop_x100 = (uint16_t)cop_x100;
            sample.average_heat_w =
                (uint16_t)(sample.average_power_w * cop_x100 / 100);
            sample.flags2 |= HISTORY_TELEMETRY_HEAT_VALID |
                             HISTORY_TELEMETRY_COP_VALID;
        }

        int16_t wave = (int16_t)(i % 160);
        if (wave > 80) wave = (int16_t)(160 - wave);
        if (i < SAMPLE_COUNT / 3) {
            sample.mode = HISTORY_TELEMETRY_MODE_HEATING;
            sample.inlet_deci_c = (int16_t)(330 + wave / 2);
            sample.outlet_deci_c = (int16_t)(390 + wave * 3 / 4);
            sample.setpoint_deci_c = 450;
            sample.tank_deci_c = (int16_t)(400 + wave / 2);
        } else if (i < 2 * SAMPLE_COUNT / 3) {
            sample.mode = HISTORY_TELEMETRY_MODE_COOLING;
            sample.inlet_deci_c = (int16_t)(240 - wave / 3);
            sample.outlet_deci_c = (int16_t)(180 - wave / 2);
            sample.setpoint_deci_c = 180;
            sample.tank_deci_c = (int16_t)(200 - wave / 4);
        } else {
            sample.mode = HISTORY_TELEMETRY_MODE_HOT_WATER;
            sample.inlet_deci_c = (int16_t)(360 + wave / 2);
            sample.outlet_deci_c = (int16_t)(430 + wave * 3 / 4);
            sample.setpoint_deci_c = 500;
            sample.tank_deci_c = (int16_t)(450 + wave / 3);
        }
    }

    esp_err_t err =
        history_storage_seed_telemetry_for_test(samples, SAMPLE_COUNT);
    heap_caps_free(samples);
    if (err != ESP_OK) {
        send_json_error(req, "500 Internal Server Error",
                        esp_err_to_name(err));
        return ESP_OK;
    }
    // Run summaries (COP, outdoor) for three of the four runs; the second is
    // left bare, like a run from before summaries were kept.
    energy::store_clear_runs();
    static const struct { size_t run; uint8_t bucket; uint32_t thermal_wh; int16_t outdoor_deci; } kRuns[] = {
        {0, energy::BUCKET_HEATING, 9300, -35},
        {2, energy::BUCKET_COOLING, 7800, 241},
        {3, energy::BUCKET_HOT_WATER, 6900, 52},
    };
    for (const auto& k : kRuns) {
        energy::RunRecord r = {};
        r.start_s = start + (uint32_t)(k.run * 240) * HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC -
                    HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
        r.end_s = r.start_s + 160 * HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
        struct tm local;
        const time_t t = r.start_s;
        localtime_r(&t, &local);
        r.date = (uint32_t)(local.tm_year + 1900) * 10000 + (uint32_t)(local.tm_mon + 1) * 100 +
                 (uint32_t)local.tm_mday;
        r.elec_wh = 3100;
        r.covered_elec_wh = 3000;
        r.thermal_wh = k.thermal_wh;
        r.outdoor_s = 4500;
        r.outdoor_avg_deci = k.outdoor_deci;
        r.bucket = k.bucket;
        energy::store_append_run(r);
    }
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"samples\":960,\"runs\":3}");
    return ESP_OK;
}

// ============================================================================
// POST /api/test/seed-history?kind=telemetry|events|days|today|runs[&format=3]
// Replace one kind of stored history with the records in the body, so a dev
// unit can show real data copied from another controller
// (tools/copy_history.py). The body is the raw little-endian records, oldest
// first:
//   telemetry  format 2 (default): the 3.16 sample, 32 bytes, fields up to
//              flags2; format 3: history_telemetry_sample_t (52 bytes, adds
//              flags3 and the nine compressor-side fields). Sequence ignored.
//   events     {u32 timestamp, u32 boot_id, u32 type, u32 payload}
//   days       energy::DayRecord (112 bytes), closed days only
//   today      one energy::DayRecord: the open day's totals (date kept)
//   runs       energy::RunRecord (32 bytes; date recomputed from start_s)
// Lifetime energy totals in memory refresh on the next restart.
// ============================================================================

struct SeedEventRecord {
    uint32_t timestamp;
    uint32_t boot_id;
    uint32_t type;
    uint32_t payload;
};
static_assert(sizeof(SeedEventRecord) == 16, "seed-history events wire format");
// Format 2 is the prefix of the format 3 record up to flags2.
static constexpr size_t kSeedTelemetryV2Size = 32;
static_assert(offsetof(history_telemetry_sample_t, flags2) == 28,
              "seed-history telemetry format 2 wire layout");
static_assert(sizeof(history_telemetry_sample_t) == 52 &&
                  offsetof(history_telemetry_sample_t, flags3) == 30 &&
                  offsetof(history_telemetry_sample_t, suction_deci_c) == 32 &&
                  offsetof(history_telemetry_sample_t, dc_bus_deci_v) == 48,
              "seed-history telemetry format 3 wire layout");

static uint32_t seed_local_date(uint32_t epoch)
{
    struct tm local;
    const time_t t = epoch;
    localtime_r(&t, &local);
    return (uint32_t)(local.tm_year + 1900) * 10000 + (uint32_t)(local.tm_mon + 1) * 100 +
           (uint32_t)local.tm_mday;
}

static esp_err_t seed_history_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char query[64], kind[16] = "", format[4] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "kind", kind, sizeof(kind));
        httpd_query_key_value(query, "format", format, sizeof(format));
    }
    const bool format3 = strcmp(format, "3") == 0;
    if (format[0] != '\0' && !format3 && strcmp(format, "2") != 0) {
        send_json_error(req, "400 Bad Request", "format must be 2 or 3");
        return ESP_OK;
    }
    size_t rec = 0, max_n = 0;
    if (strcmp(kind, "telemetry") == 0) {
        rec = format3 ? sizeof(history_telemetry_sample_t) : kSeedTelemetryV2Size;
        // Bounded by the telemetry ring, so a seed can never reach the
        // capture region.
        max_n = history_storage_telemetry_retention_s() / HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
        if (max_n == 0) {
            max_n = HISTORY_TELEMETRY_RETENTION_DAYS * 86400 / HISTORY_TELEMETRY_SAMPLE_INTERVAL_SEC;
        }
    } else if (strcmp(kind, "events") == 0) {
        rec = sizeof(SeedEventRecord);
        max_n = EVENT_LOG_MAX_ENTRIES;
    } else if (strcmp(kind, "days") == 0) {
        rec = sizeof(energy::DayRecord);
        max_n = 400;
    } else if (strcmp(kind, "today") == 0) {
        rec = sizeof(energy::DayRecord);
        max_n = 1;
    } else if (strcmp(kind, "runs") == 0) {
        rec = sizeof(energy::RunRecord);
        max_n = 400 * energy::kMaxRunsPerDay;
    } else {
        send_json_error(req, "400 Bad Request", "kind must be telemetry, events, days, today or runs");
        return ESP_OK;
    }
    const size_t len = req->content_len;
    if (len == 0 || len % rec != 0 || len / rec > max_n) {
        send_json_error(req, "400 Bad Request", "Body must be 1..max whole records");
        return ESP_OK;
    }
    auto* body = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (body == nullptr) {
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    size_t got = 0;
    while (got < len) {
        const int r = httpd_req_recv(req, reinterpret_cast<char*>(body + got), len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (got != len) {
        heap_caps_free(body);
        send_json_error(req, "400 Bad Request", "Short body");
        return ESP_OK;
    }
    const size_t n = len / rec;
    const char* error = nullptr;

    if (strcmp(kind, "telemetry") == 0) {
        history_telemetry_sample_t* s = nullptr;
        if (format3) {
            s = reinterpret_cast<history_telemetry_sample_t*>(body);
        } else {
            s = static_cast<history_telemetry_sample_t*>(heap_caps_calloc(
                n, sizeof(history_telemetry_sample_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (s == nullptr) error = "Out of memory";
            for (size_t i = 0; s && i < n; i++) {
                memcpy(&s[i], body + i * kSeedTelemetryV2Size,
                       offsetof(history_telemetry_sample_t, flags2) + 1);
                s[i].flags3 = 0;
            }
        }
        for (size_t i = 1; s && i < n && !error; i++) {
            if (s[i].timestamp <= s[i - 1].timestamp) error = "Samples must be in time order";
        }
        if (!error && history_storage_seed_telemetry_for_test(s, n) != ESP_OK) {
            error = "Telemetry write failed";
        }
        if (!format3) heap_caps_free(s);
    } else if (strcmp(kind, "events") == 0) {
        auto* entries = static_cast<event_entry_t*>(
            heap_caps_calloc(n, sizeof(event_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        const auto* in = reinterpret_cast<const SeedEventRecord*>(body);
        for (size_t i = 0; entries && i < n && !error; i++) {
            if (in[i].type >= EVENT_TYPE_COUNT) error = "Unknown event type";
            entries[i].timestamp = in[i].timestamp;
            entries[i].boot_id = in[i].boot_id;
            entries[i].type = (event_type_t)in[i].type;
            entries[i].payload = in[i].payload;
        }
        if (!entries) error = "Out of memory";
        if (!error) event_log_seed_for_test(entries, (int)n);
        heap_caps_free(entries);
    } else if (strcmp(kind, "days") == 0) {
        const auto* d = reinterpret_cast<const energy::DayRecord*>(body);
        for (size_t i = 1; i < n && !error; i++) {
            if (d[i].date <= d[i - 1].date) error = "Days must be in date order";
        }
        if (!error) {
            energy::store_clear_days_for_test(d[n - 1].date);
            for (size_t i = 0; i < n && !error; i++) {
                if (!energy::store_commit_day(d[i], nullptr)) error = "Day write failed";
            }
        }
    } else if (strcmp(kind, "today") == 0) {
        if (!arctic::seedEnergyTodayForTest(*reinterpret_cast<const energy::DayRecord*>(body))) {
            error = "No open day yet";
        }
    } else {
        auto* runs = reinterpret_cast<energy::RunRecord*>(body);
        energy::store_clear_runs();
        for (size_t i = 0; i < n && !error; i++) {
            runs[i].date = seed_local_date(runs[i].start_s);
            runs[i].flags = 0;
            if (!energy::store_append_run(runs[i])) error = "Run write failed";
        }
    }
    heap_caps_free(body);
    if (error) {
        send_json_error(req, "400 Bad Request", error);
        return ESP_OK;
    }
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"success\":true,\"kind\":\"%s\",\"count\":%u}", kind,
             (unsigned)n);
    set_json_content_type(req);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/ota-hold-commit  {"hold": true|false}
// While held, the OTA commit check reports "held" and leaves a fresh image
// pending verify, so the fault-capture gate stays closed (#429 device tests).
// Persisted in NVS for exactly one reboot (into the new image), and lapses
// after 20 min. 500 when NVS can't record it.
// ============================================================================

static bool read_small_json(httpd_req_t* req, cJSON** out)
{
    *out = nullptr;
    char buf[384] = {0};
    if (req->content_len == 0) return true;
    if (req->content_len >= sizeof(buf)) return false;
    size_t got = 0;
    while (got < req->content_len) {
        const int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    *out = cJSON_Parse(buf);
    return *out != nullptr;
}

static esp_err_t ota_hold_commit_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    cJSON* body = nullptr;
    if (!read_small_json(req, &body) || !body ||
        !cJSON_IsBool(cJSON_GetObjectItem(body, "hold"))) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Body must be {\"hold\": true|false}");
        return ESP_OK;
    }
    const bool hold = cJSON_IsTrue(cJSON_GetObjectItem(body, "hold"));
    cJSON_Delete(body);
    if (!ota_commit_test_set_hold(hold)) {
        send_json_error(req, "500 Internal Server Error", "Could not record the hold");
        return ESP_OK;
    }
    set_json_content_type(req);
    httpd_resp_sendstr(req, hold ? "{\"success\":true,\"hold\":true}"
                                 : "{\"success\":true,\"hold\":false}");
    return ESP_OK;
}

// ============================================================================
// POST /api/test/fault-capture-config
// Body (all optional): {"pre_s","post_s","keyframe_s","min_frame_ms",
// "extend_cap_s","quiet_s","expiry_s","gap_ms","close_grace_ms","onset_n",
// "valve_trips_per_h","valve_gap_s","valve_window_s","ledger_gap_s"} or
// {"reset":true}. Shrinks the windows so device tests fit the sleep budget.
// The 3.17.0 keys rate_window_s, max_full_starts, summary_pre_s and
// summary_post_s are refused (400).
// {"settle":true} (with or without knobs) also ends the current episode
// after the config is applied: the writer handles every trip queued before
// the request, cuts an open capture's post window to now (it closes through
// the normal path), ends every code's episode and resets its valve, and
// publishes the snapshot once the read-back and the stale sweep are done.
// The answer waits for that acknowledgement on the slow-request
// worker (bounded; 504 if it does not come), so a capture left open by an
// earlier test can't absorb the next test's trip.
// Not persisted: a reboot restores the Kconfig defaults. Answers the config
// in effect.
// ============================================================================

namespace {
constexpr uint32_t kSettleWaitMs = 25000;
struct SettlePending {
    uint32_t gen;
    char* json;
};
}  // namespace

static void settle_release(void* ctx)
{
    SettlePending* p = static_cast<SettlePending*>(ctx);
    if (!p) return;
    free(p->json);
    free(p);
}

// Slow-request worker: wait for the writer's settle acknowledgement.
static esp_err_t fault_capture_settle_finish(httpd_req_t* req)
{
    SettlePending* p = static_cast<SettlePending*>(slow_request_ctx());
    if (!p) {
        send_json_error(req, "500 Internal Server Error", "Lost request state");
        return ESP_OK;
    }
    const int64_t start = esp_timer_get_time();
    bool acked = false;
    while (!slow_request_aborting() && esp_timer_get_time() - start < (int64_t)kSettleWaitMs * 1000) {
        if (fault_capture::test_settle_acked(p->gen)) {
            acked = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    esp_err_t r = ESP_OK;
    if (acked) {
        set_json_content_type(req);
        r = httpd_resp_sendstr(req, p->json ? p->json : "{}");
    } else {
        send_json_error(req, "504 Gateway Timeout", "Fault capture settle was not acknowledged");
    }
    settle_release(p);
    return r;
}

static esp_err_t fault_capture_config_post_handler(httpd_req_t* req)
{
    if (slow_request_on_worker()) return fault_capture_settle_finish(req);
    CHECK_SESSION_LOCK(req);
    cJSON* body = nullptr;
    if (!read_small_json(req, &body)) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }
    fc::Config cfg = fault_capture::test_get_config();
    if (body && cJSON_IsTrue(cJSON_GetObjectItem(body, "reset"))) {
        cfg = fault_capture::test_default_config();
    }
    const bool settle = body && cJSON_IsTrue(cJSON_GetObjectItem(body, "settle"));
    struct { const char* key; uint32_t* field; uint32_t lo; uint32_t hi; } knobs[] = {
        {"pre_s", &cfg.pre_s, 1, 600},
        {"post_s", &cfg.post_s, 1, 1800},
        {"keyframe_s", &cfg.keyframe_s, 1, 600},
        {"min_frame_ms", &cfg.min_frame_ms, 0, 10000},
        {"extend_cap_s", &cfg.extend_cap_s, 1, 1800},
        {"quiet_s", &cfg.quiet_s, 1, 86400},
        {"expiry_s", &cfg.expiry_s, 1, 30 * 86400},
        {"gap_ms", &cfg.gap_ms, 1000, 60000},
        {"close_grace_ms", &cfg.close_grace_ms, 0, 60000},
        {"onset_n", &cfg.onset_n, 1, 10},
        {"valve_trips_per_h", &cfg.valve_trips_per_h, 1, 10000},
        {"valve_gap_s", &cfg.valve_gap_s, 1, 86400},
        {"valve_window_s", &cfg.valve_window_s, 1, 86400},
        {"ledger_gap_s", &cfg.ledger_gap_s, 1, 3600},
    };
    // 3.17.0 knobs the retention policy replaced (#449): refused, not ignored.
    static const char* const kRemoved[] = {"rate_window_s", "max_full_starts", "summary_pre_s", "summary_post_s"};
    const char* error = nullptr;
    for (const char* r : kRemoved) {
        if (body && cJSON_GetObjectItem(body, r)) {
            cJSON_Delete(body);
            char msg[64];
            snprintf(msg, sizeof(msg), "%.40s is no longer supported", r);
            send_json_error(req, "400 Bad Request", msg);
            return ESP_OK;
        }
    }
    for (auto& k : knobs) {
        const cJSON* v = body ? cJSON_GetObjectItem(body, k.key) : nullptr;
        if (!v) continue;
        if (!cJSON_IsNumber(v) || v->valuedouble < k.lo || v->valuedouble > k.hi) {
            error = k.key;
            break;
        }
        *k.field = (uint32_t)v->valuedouble;
    }
    cJSON_Delete(body);
    if (error) {
        char msg[64];
        snprintf(msg, sizeof(msg), "%.40s out of range", error);
        send_json_error(req, "400 Bad Request", msg);
        return ESP_OK;
    }
    if (!fault_capture::test_set_config(cfg)) {
        send_json_error(req, "503 Service Unavailable", "Fault capture unavailable");
        return ESP_OK;
    }
    cfg = fault_capture::test_get_config();
    cJSON* resp = cJSON_CreateObject();
    for (auto& k : knobs) cJSON_AddNumberToObject(resp, k.key, *k.field);
    char* json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!settle) {
        set_json_content_type(req);
        httpd_resp_sendstr(req, json ? json : "{}");
        free(json);
        return ESP_OK;
    }
    SettlePending* p = static_cast<SettlePending*>(calloc(1, sizeof(SettlePending)));
    if (!p || !json) {
        free(p);
        free(json);
        send_json_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    p->json = json;
    // Reserve the worker slot before the request: on failure it has sent 503.
    slow_request_ticket_t ticket;
    if (!slow_request_reserve(req, &ticket)) {
        settle_release(p);
        return ESP_OK;
    }
    // After the new config, so a cut post window closes with the new grace.
    p->gen = fault_capture::test_settle_request();
    slow_request_commit(&ticket, fault_capture_config_post_handler, p, settle_release);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/lock — acquire session lock
// Body: {"session_id": "uuid-here", "ttl_seconds": 900}
// ============================================================================

static esp_err_t lock_post_handler(httpd_req_t* req)
{
    char buf[256] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        send_json_error(req, "400 Bad Request", "Empty body");
        return ESP_OK;
    }

    cJSON* body = cJSON_Parse(buf);
    if (!body) {
        send_json_error(req, "400 Bad Request", "Invalid JSON");
        return ESP_OK;
    }

    cJSON* j_session = cJSON_GetObjectItem(body, "session_id");
    if (!j_session || !cJSON_IsString(j_session) || strlen(j_session->valuestring) == 0) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Missing 'session_id' string");
        return ESP_OK;
    }

    // Check if already locked by someone else
    if (is_lock_held() && strcmp(s_lock_session_id, j_session->valuestring) != 0) {
        cJSON_Delete(body);
        reject_locked(req);
        return ESP_OK;
    }

    // Acquire or renew lock
    strncpy(s_lock_session_id, j_session->valuestring, sizeof(s_lock_session_id) - 1);
    s_lock_session_id[sizeof(s_lock_session_id) - 1] = '\0';
    s_lock_acquired_us = esp_timer_get_time();

    cJSON* j_ttl = cJSON_GetObjectItem(body, "ttl_seconds");
    if (j_ttl && cJSON_IsNumber(j_ttl) && j_ttl->valueint > 0) {
        s_lock_ttl_us = (int64_t)j_ttl->valueint * 1000000LL;
    } else {
        s_lock_ttl_us = 15 * 60 * 1000000LL;  // Default 15 min
    }

    ESP_LOGI(TAG, "Session lock acquired: '%s' (TTL %lds)", s_lock_session_id, (long)(s_lock_ttl_us / 1000000LL));

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "acquired", true);
    cJSON_AddStringToObject(resp, "session_id", s_lock_session_id);
    cJSON_AddNumberToObject(resp, "ttl_seconds", (double)(s_lock_ttl_us / 1000000LL));
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    cJSON_Delete(body);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/unlock — release session lock
// Body: {"session_id": "uuid-here"}  (must match holder, or force with "force": true)
// ============================================================================

static esp_err_t unlock_post_handler(httpd_req_t* req)
{
    char buf[256] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);

    // Allow empty body to force-unlock (useful for cleanup/debugging)
    bool force = false;
    char session_id[64] = {0};

    if (ret > 0) {
        cJSON* body = cJSON_Parse(buf);
        if (body) {
            cJSON* j_session = cJSON_GetObjectItem(body, "session_id");
            if (j_session && cJSON_IsString(j_session)) {
                strncpy(session_id, j_session->valuestring, sizeof(session_id) - 1);
            }
            cJSON* j_force = cJSON_GetObjectItem(body, "force");
            force = (j_force && cJSON_IsTrue(j_force));
            cJSON_Delete(body);
        }
    }

    if (!force && is_lock_held() && strlen(session_id) > 0
        && strcmp(session_id, s_lock_session_id) != 0) {
        reject_locked(req);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Session lock released (was '%s')", s_lock_session_id);
    s_lock_session_id[0] = '\0';

    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "released", true);
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// GET /api/test/lock — check lock status
// ============================================================================

static esp_err_t lock_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);
    cJSON* resp = cJSON_CreateObject();
    bool locked = is_lock_held();
    cJSON_AddBoolToObject(resp, "locked", locked);
    if (locked) {
        cJSON_AddStringToObject(resp, "session_id", s_lock_session_id);
        int64_t remaining_s = (s_lock_ttl_us - (esp_timer_get_time() - s_lock_acquired_us)) / 1000000LL;
        cJSON_AddNumberToObject(resp, "remaining_seconds", remaining_s > 0 ? remaining_s : 0);
    }
    char* json = cJSON_PrintUnformatted(resp);
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// Screenshot — capture display as PNG
// ============================================================================

static esp_err_t screenshot_get_handler(httpd_req_t* req)
{
    // Rendering and encoding take seconds: run on the slow-request worker so
    // the server thread keeps answering (see slow_request.h).
    if (!slow_request_on_worker()) {
        return slow_request_defer(req, screenshot_get_handler);
    }
    // Screenshot is read-only, no session lock needed
    ESP_LOGI(TAG, "Screenshot requested");

    // Get screen dimensions under LVGL lock
    if (!slow_request_display_lock()) {
        return ESP_FAIL;
    }
    lv_obj_t* screen = lv_screen_active();
    lv_obj_update_layout(screen);
    int32_t w = lv_obj_get_width(screen);
    int32_t h = lv_obj_get_height(screen);
    bsp_display_unlock();

    ESP_LOGI(TAG, "Screen size: %ldx%ld", w, h);

    // Allocate pixel buffer in PSRAM (720x1280x3 ≈ 2.7MB — too large for internal RAM)
    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB888);
    uint32_t buf_size = stride * h;
    void* pixel_buf = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (!pixel_buf) {
        ESP_LOGE(TAG, "Failed to allocate snapshot buffer (%lu bytes in PSRAM)", (unsigned long)buf_size);
        httpd_resp_set_status(req, "500 Internal Server Error");
        set_json_content_type(req);
        httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
        return ESP_OK;
    }

    // Init draw buffer with our PSRAM-backed memory
    lv_draw_buf_t snapshot;
    lv_draw_buf_init(&snapshot, w, h, LV_COLOR_FORMAT_RGB888, stride, pixel_buf, buf_size);

    // Take snapshot under LVGL lock
    if (!slow_request_display_lock()) {
        heap_caps_free(pixel_buf);
        return ESP_FAIL;
    }
    screen = lv_screen_active();
    const int64_t render_t0 = esp_timer_get_time();
    lv_result_t snap_res = lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_RGB888, &snapshot);
    uint32_t top_stride = 0;
    uint8_t* top = snap_res == LV_RESULT_OK ? screenshot_take_top_layer(w, h, &top_stride) : nullptr;
    const int64_t render_us = esp_timer_get_time() - render_t0;
    bsp_display_unlock();
    if (top) screenshot_blend_top_layer((uint8_t*)pixel_buf, stride, top, top_stride, w, h);

    if (snap_res != LV_RESULT_OK) {
        ESP_LOGE(TAG, "Failed to take snapshot");
        heap_caps_free(pixel_buf);
        httpd_resp_set_status(req, "500 Internal Server Error");
        set_json_content_type(req);
        httpd_resp_sendstr(req, "{\"error\":\"Failed to capture screenshot\"}");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Snapshot captured: %ldx%ld, stride=%lu", w, h, (unsigned long)stride);

    // LVGL's RGB888 stores pixels as B,G,R in memory but PNG expects R,G,B.
    // Swap R↔B in-place and pack rows (remove stride padding) in one pass.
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

    // Encode to PNG
    uint8_t* png_data = NULL;
    size_t png_size = 0;
    int64_t encode_start = esp_timer_get_time();
    png_encode_result_t error = png_encode_rgb888((const uint8_t*)pixel_buf, w, h, &png_data, &png_size);
    int64_t encode_ms = (esp_timer_get_time() - encode_start) / 1000;

    heap_caps_free(pixel_buf);

    if (error != PNG_ENCODE_OK) {
        ESP_LOGE(TAG, "PNG encoding failed (code %d)", error);
        if (png_data) heap_caps_free(png_data);
        httpd_resp_set_status(req, "500 Internal Server Error");
        set_json_content_type(req);
        char err_json[128];
        snprintf(err_json, sizeof(err_json),
                 "{\"error\":\"PNG encoding failed\",\"code\":%d}", error);
        httpd_resp_sendstr(req, err_json);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "PNG encoded: %u bytes in %ld ms", (unsigned)png_size, (long)encode_ms);

    // Send PNG response
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"screenshot.png\"");
    // Software render time of the whole screen, for performance comparisons.
    char render_hdr[24];
    snprintf(render_hdr, sizeof(render_hdr), "%lld", (long long)render_us);
    httpd_resp_set_hdr(req, "X-Render-Time-Us", render_hdr);

    // Send in chunks to avoid stack issues with large buffers
    const size_t chunk_size = 8192;
    size_t sent = 0;
    esp_err_t ret = ESP_OK;
    while (sent < png_size) {
        size_t to_send = png_size - sent;
        if (to_send > chunk_size) to_send = chunk_size;
        if (slow_request_aborting()) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        ret = httpd_resp_send_chunk(req, (const char*)(png_data + sent), to_send);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send PNG chunk at offset %u", (unsigned)sent);
            break;
        }
        sent += to_send;
    }
    // Finalize chunked response
    if (ret == ESP_OK) {
        httpd_resp_send_chunk(req, NULL, 0);
    }

    heap_caps_free(png_data);
    // A partial chunked response cannot be recovered; drop the connection.
    return ret;
}

// ============================================================================
// GET /api/test/stack-watermarks — per-task minimum free stack (bytes)
// ============================================================================
//
// Returns {"tasks": {"<task name>": <free_stack_bytes>, ...}} for every live
// FreeRTOS task, where the value is uxTaskGetStackHighWaterMark — the SMALLEST
// amount of stack that task has EVER had free since it was created (a
// worst-case, monotonically-tightening watermark). On ESP-IDF for RISC-V,
// StackType_t is uint8_t, so the value is already in BYTES (no word scaling).
//
// The test suite queries this at session end (after every screen/API path has
// run, so each long-lived task has hit its deepest stack) and a hostside gate
// (tests/api/test_stack_watermark_budget.py) fails CI if any task's headroom
// drops below an absolute floor or a committed per-task baseline. This turns a
// silent stack-overflow crash (see the arctic_demo_sync overflow) into a
// visible "task X's headroom shrank" regression BEFORE it overflows.
static esp_err_t stack_watermarks_get_handler(httpd_req_t* req)
{
    set_json_content_type(req);

    // Snapshot all tasks. Allocate the status array on the heap (not the stack)
    // so this endpoint itself can't provoke the very overflow it measures.
    UBaseType_t num_tasks = uxTaskGetNumberOfTasks();
    // +4 slack in case a task is created between the count and the snapshot.
    UBaseType_t capacity = num_tasks + 4;
    TaskStatus_t* status = (TaskStatus_t*)heap_caps_calloc(
        capacity, sizeof(TaskStatus_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!status) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
        return ESP_OK;
    }

    UBaseType_t got = uxTaskGetSystemState(status, capacity, nullptr);

    cJSON* resp = cJSON_CreateObject();
    cJSON* tasks = resp ? cJSON_AddObjectToObject(resp, "tasks") : nullptr;
    if (!tasks) {
        heap_caps_free(status);
        cJSON_Delete(resp);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
        return ESP_OK;
    }

    bool truncated = false;
    for (UBaseType_t i = 0; i < got; i++) {
        const char* name = status[i].pcTaskName ? status[i].pcTaskName : "?";
        // usStackHighWaterMark is free bytes on ESP-IDF (StackType_t == uint8_t).
        double free_bytes = (double)status[i].usStackHighWaterMark;
        // Task names are not guaranteed unique (e.g. IDLE0/IDLE1, per-core
        // workers). If a name repeats, keep the SMALLEST free value so the gate
        // sees the true worst case rather than whichever happened to be last.
        cJSON* existing = cJSON_GetObjectItem(tasks, name);
        if (existing) {
            if (free_bytes < existing->valuedouble) {
                cJSON_SetNumberValue(existing, free_bytes);
            }
        } else if (!cJSON_AddNumberToObject(tasks, name, free_bytes)) {
            // Out of internal heap mid-build. Every entry after this point is
            // missing, and the response would still be a valid 200 with a
            // plausible-looking object -- so the essential-task check reads it
            // as "task X is not running" and blames the wrong thing. That is
            // precisely the situation this endpoint exists to diagnose (see
            // #234), so it has to fail loudly instead.
            truncated = true;
            break;
        }
    }
    heap_caps_free(status);

    if (truncated) {
        cJSON_Delete(resp);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req,
                           "{\"error\":\"Out of memory building task list\"}");
        return ESP_OK;
    }

    char* json = cJSON_PrintUnformatted(resp);
    if (!json) {
        cJSON_Delete(resp);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(resp);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/wifi-bounce — drop and re-join WiFi (servers must survive)
// POST /api/test/api-server-kill — stop the web/API servers behind the
//   supervisor's back. Body (optional): {"fail_starts": N} makes the next N
//   start attempts fail, to exercise the in-place restart and the reboot path;
//   {"fail_https_starts": N} makes the next N port-443 starts fail, so the
//   restart falls back to HTTP mode while a certificate is installed.
//   Also: "fail_probes" (the supervisor's next N self-probes fail),
//   "fail_cert_checks" (the next N cert/key checks fail -> HTTPS disabled as
//   bad_certificate), "fail_integration_starts" (8443), "fail_http_starts"
//   (port 80), "reenable_https" (undo a per-boot HTTPS disable) and
//   "stop": false (arm the injections without stopping the servers).
// Both reply first and act from a short-lived task: the connection being
// served would otherwise be torn down mid-response (and httpd_stop() cannot
// run on the server's own task).
// ============================================================================

struct WifiBounceArgs {
    bool unplanned;
    bool supervisor;  // unplanned only: drop once and leave the reconnect to the supervisor
    uint16_t reason;
    uint32_t down_ms;
};

static void wifi_bounce_task(void* arg)
{
    WifiBounceArgs a = {false, false, 0, 1500};
    if (arg) {
        a = *(WifiBounceArgs*)arg;
        free(arg);
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGW(TAG, "test: bouncing WiFi (%s, %lu ms)", a.unplanned ? "unplanned" : "planned",
             (unsigned long)a.down_ms);
    char ssid[33] = {0};
    char password[65] = {0};
    const bool have = wifi_mgr_load_credentials(ssid, sizeof(ssid),
                                                password, sizeof(password));
    if (a.unplanned && a.supervisor) {
        // Same as an AP kick: one unplanned drop, nothing else.
        wifi_drops_test_unplanned_next(a.reason);
        esp_wifi_disconnect();
        memset(password, 0, sizeof(password));
        vTaskDelete(NULL);
        return;
    }
    if (a.unplanned) {
        // Counts as a real drop: skip wifi_mgr_disconnect()'s local marker.
        wifi_drops_test_unplanned_next(a.reason);
        esp_wifi_disconnect();
        // Act like an unreachable AP: abort the supervisor's reconnects until
        // the outage has lasted down_ms.
        const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(a.down_ms);
        while ((int32_t)(until - xTaskGetTickCount()) > 0) {
            if (wifi_mgr_get_state() != WIFI_MGR_STATE_DISCONNECTED) {
                esp_wifi_disconnect();
            }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    } else {
        wifi_mgr_disconnect();
        vTaskDelay(pdMS_TO_TICKS(a.down_ms));
    }
    if (have && wifi_mgr_get_state() != WIFI_MGR_STATE_CONNECTED) {
        wifi_mgr_connect(ssid, password, nullptr);
    }
    memset(password, 0, sizeof(password));
    vTaskDelete(NULL);
}

static void api_kill_task(void* arg)
{
    vTaskDelay(pdMS_TO_TICKS(300));
    const int fail_starts = (int)(intptr_t)arg;
    ESP_LOGW(TAG, "test: stopping web/API servers (fail next %d starts)", fail_starts);
    api_server_test_fail_starts(fail_starts);
    api_server_stop();
    vTaskDelete(NULL);
}

static esp_err_t send_accepted(httpd_req_t* req)
{
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

// POST /api/test/httpd-stall?ms=N - hold the web server thread for N ms
// (default 5000, max 15000) so tests can check the stall detector
// (httpd_watch.cpp) reports it.
static esp_err_t httpd_stall_post_handler(httpd_req_t* req)
{
    int ms = 5000;
    char query[24] = {0};
    char val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "ms", val, sizeof(val)) == ESP_OK) {
        ms = atoi(val);
    }
    if (ms < 0) ms = 0;
    if (ms > 15000) ms = 15000;
    ESP_LOGW(TAG, "test: holding the web server thread for %d ms", ms);
    vTaskDelay(pdMS_TO_TICKS(ms));
    httpd_resp_set_type(req, "application/json");
    char body[32];
    snprintf(body, sizeof(body), "{\"held_ms\":%d}", ms);
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

// POST /api/test/heap-window?action=start|stop - the lowest free heap over a
// window, for load tests (#466). start begins IDF's local-minimum monitor (a
// second start restarts the window); stop reports the window's minimum,
// current free and largest block of internal RAM, then ends the monitor.
// stop without start answers 409. The 30 s net_diag snapshots can miss a
// short dip; this can't.
static esp_err_t heap_window_post_handler(httpd_req_t* req)
{
    CHECK_SESSION_LOCK(req);
    char query[24] = {0};
    char action[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "action", action, sizeof(action)) != ESP_OK ||
        (strcmp(action, "start") != 0 && strcmp(action, "stop") != 0)) {
        send_json_error(req, "400 Bad Request", "action must be start or stop");
        return ESP_OK;
    }
    const bool start = strcmp(action, "start") == 0;
    size_t window_min = 0;
    if (start) {
        heap_caps_monitor_local_minimum_free_size_start();
    } else {
        // While the monitor runs, the minimum is the window's own.
        window_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        if (heap_caps_monitor_local_minimum_free_size_stop() != ESP_OK) {
            send_json_error(req, "409 Conflict", "no heap window is running");
            return ESP_OK;
        }
    }
    char body[128];
    if (start) {
        snprintf(body, sizeof(body), "{\"window\":\"started\",\"internal_free\":%u}",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    } else {
        snprintf(body, sizeof(body),
                 "{\"window\":\"stopped\",\"internal_min\":%u,\"internal_free\":%u,"
                 "\"internal_largest\":%u}",
                 (unsigned)window_min, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    set_json_content_type(req);
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

static void ui_stall_task(void* arg)
{
    const int ms = (int)(intptr_t)arg;
    bsp_display_lock(0);
    vTaskDelay(pdMS_TO_TICKS(ms));
    bsp_display_unlock();
    ESP_LOGW(TAG, "test: released the display lock after %d ms", ms);
    vTaskDelete(NULL);
}

// POST /api/test/ui-stall?ms=N - hold the display (LVGL) lock for N ms
// (default 5000, max 15000) from a short-lived task named "ui_stall", so tests
// can check the UI thread stall detector (ui_watch.cpp) reports it and names
// the lock holder. Answers 202 at once.
static esp_err_t ui_stall_post_handler(httpd_req_t* req)
{
    int ms = 5000;
    char query[24] = {0};
    char val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "ms", val, sizeof(val)) == ESP_OK) {
        ms = atoi(val);
    }
    if (ms < 0) ms = 0;
    if (ms > 15000) ms = 15000;
    ESP_LOGW(TAG, "test: holding the display lock for %d ms", ms);
    httpd_resp_set_type(req, "application/json");
    if (xTaskCreate(ui_stall_task, "ui_stall", 3072, (void*)(intptr_t)ms, 4, NULL) != pdPASS) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "{\"error\":\"cannot start the stall task\"}");
        return ESP_OK;
    }
    httpd_resp_set_status(req, "202 Accepted");
    char body[32];
    snprintf(body, sizeof(body), "{\"hold_ms\":%d}", ms);
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

// ============================================================================
// POST /api/test/hw-reset {"kind":"mwdt"|"rwdt_system"|"rwdt_rtc"|"restart",
//                          "marker":"keep"|"clear"|"0x<hex>"}
// Forces a specific hardware reset so the boot evidence (#459) can be checked
// against exact raw reset codes:
//   mwdt        - TIMG1 (interrupt watchdog) stage 0 set to RESET_SYSTEM -> 0x07
//   rwdt_system - RTC watchdog stage 0 RESET_SYSTEM                     -> 0x09
//   rwdt_rtc    - RTC watchdog stage 0 RESET_RTC (resets the LP domain) -> 0x10
//   restart     - esp_restart()                                         -> 0x03/0x0C
// `marker` first sets the LP STORE15 marker (default keep). The reset runs from
// a task pinned to core 0, the core whose tick hook feeds and reconfigures the
// interrupt watchdog, inside a critical section, so nothing can feed it or put
// stage 0 back to an interrupt before it fires. Answers 202 first.
// ============================================================================

enum class HwResetKind : uint8_t { Mwdt, RwdtSystem, RwdtRtc, RwdtRtcNoSpin, Restart };

struct HwResetArgs {
    HwResetKind kind;
    bool set_marker;
    uint32_t marker;
};

// One reset in flight: set when a request is accepted, never cleared on
// success (the device resets). Each task gets its own copy of the arguments,
// so a later request can't change what an accepted one does.
static portMUX_TYPE s_hw_reset_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_hw_reset_in_flight = false;

static void hw_reset_task(void* arg)
{
    const HwResetArgs a = *static_cast<const HwResetArgs*>(arg);
    free(arg);
    // Let the 202 reach the client.
    vTaskDelay(pdMS_TO_TICKS(400));
    if (a.set_marker) boot_evidence_write_marker(a.marker);
    ESP_LOGW(TAG, "test: hw-reset kind=%d marker=0x%08lx", (int)a.kind,
             (unsigned long)boot_evidence_read_marker());
    if (a.kind == HwResetKind::Restart) {
        esp_restart();
    }
    if (a.kind == HwResetKind::RwdtRtcNoSpin) {
        // Arm the RTC watchdog's RESET_RTC and carry on: shows whether that
        // action resets the HP system at all or only the LP domain (#459 V7).
        wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
        wdt_hal_write_protect_disable(&ctx);
        wdt_hal_config_stage(&ctx, WDT_STAGE0, 50000, WDT_STAGE_ACTION_RESET_RTC);
        wdt_hal_enable(&ctx);
        wdt_hal_feed(&ctx);
        wdt_hal_write_protect_enable(&ctx);
        vTaskDelete(nullptr);
        return;
    }
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&mux);
    if (a.kind == HwResetKind::Mwdt) {
        wdt_hal_context_t ctx = {};
        ctx.inst = WDT_MWDT1;
        ctx.mwdt_dev = &TIMERG1;
        wdt_hal_write_protect_disable(&ctx);
        // IWDT ticks are microseconds (int_wdt.c programs its timeouts in us).
        wdt_hal_config_stage(&ctx, WDT_STAGE0, 100000, WDT_STAGE_ACTION_RESET_SYSTEM);
        wdt_hal_config_stage(&ctx, WDT_STAGE1, 100000, WDT_STAGE_ACTION_RESET_SYSTEM);
        wdt_hal_feed(&ctx);
        wdt_hal_write_protect_enable(&ctx);
    } else {
        wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
        const wdt_stage_action_t act = (a.kind == HwResetKind::RwdtRtc)
                                           ? WDT_STAGE_ACTION_RESET_RTC
                                           : WDT_STAGE_ACTION_RESET_SYSTEM;
        wdt_hal_write_protect_disable(&ctx);
        // RTC slow clock ticks (~136 kHz on the P4): ~0.4 s.
        wdt_hal_config_stage(&ctx, WDT_STAGE0, 50000, act);
        wdt_hal_enable(&ctx);
        wdt_hal_feed(&ctx);
        wdt_hal_write_protect_enable(&ctx);
    }
    for (;;) {
        // Spin with interrupts off on this core until the watchdog fires.
    }
}

// Destructive: unlike most test endpoints this one needs the API key.
static bool hw_reset_authorized(httpd_req_t* req)
{
    if (auth_mgr_credentials_change_required()) return false;
    char key[AUTH_API_KEY_LEN + 1] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-API-Key", key, sizeof(key)) != ESP_OK) return false;
    return auth_mgr_validate_api_key(key);
}

static esp_err_t hw_reset_post_handler(httpd_req_t* req)
{
    if (!hw_reset_authorized(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    CHECK_SESSION_LOCK(req);
    cJSON* body = nullptr;
    if (!read_small_json(req, &body) || !body) {
        cJSON_Delete(body);
        send_json_error(req, "400 Bad Request", "Body must be {\"kind\":...,\"marker\":...}");
        return ESP_OK;
    }
    const cJSON* kind = cJSON_GetObjectItem(body, "kind");
    const cJSON* marker = cJSON_GetObjectItem(body, "marker");
    HwResetArgs a = {HwResetKind::Restart, false, 0};
    bool ok = cJSON_IsString(kind);
    if (ok) {
        if (strcmp(kind->valuestring, "mwdt") == 0) a.kind = HwResetKind::Mwdt;
        else if (strcmp(kind->valuestring, "rwdt_system") == 0) a.kind = HwResetKind::RwdtSystem;
        else if (strcmp(kind->valuestring, "rwdt_rtc") == 0) a.kind = HwResetKind::RwdtRtc;
        else if (strcmp(kind->valuestring, "rwdt_rtc_nospin") == 0) a.kind = HwResetKind::RwdtRtcNoSpin;
        else if (strcmp(kind->valuestring, "restart") == 0) a.kind = HwResetKind::Restart;
        else ok = false;
    }
    if (ok && marker != nullptr) {
        if (!cJSON_IsString(marker)) {
            ok = false;
        } else if (strcmp(marker->valuestring, "keep") == 0) {
            a.set_marker = false;
        } else if (strcmp(marker->valuestring, "clear") == 0) {
            a.set_marker = true;
            a.marker = 0;
        } else {
            char* end = nullptr;
            const unsigned long v = strtoul(marker->valuestring, &end, 16);
            ok = end != marker->valuestring && *end == '\0';
            a.set_marker = true;
            a.marker = (uint32_t)v;
        }
    }
    cJSON_Delete(body);
    if (!ok) {
        send_json_error(req, "400 Bad Request",
                        "kind must be mwdt, rwdt_system, rwdt_rtc or restart; "
                        "marker keep, clear or hex");
        return ESP_OK;
    }
    bool busy;
    portENTER_CRITICAL(&s_hw_reset_mux);
    busy = s_hw_reset_in_flight;
    s_hw_reset_in_flight = true;
    portEXIT_CRITICAL(&s_hw_reset_mux);
    if (busy) {
        send_json_error(req, "409 Conflict", "A reset is already scheduled");
        return ESP_OK;
    }
    HwResetArgs* args = static_cast<HwResetArgs*>(malloc(sizeof(HwResetArgs)));
    if (args != nullptr) *args = a;
    if (args == nullptr ||
        xTaskCreatePinnedToCore(hw_reset_task, "hw_reset", 3072, args, 20, NULL, 0) != pdPASS) {
        free(args);
        portENTER_CRITICAL(&s_hw_reset_mux);
        s_hw_reset_in_flight = false;
        portEXIT_CRITICAL(&s_hw_reset_mux);
        send_json_error(req, "503 Service Unavailable", "Cannot start the reset task");
        return ESP_OK;
    }
    set_json_content_type(req);
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_sendstr(req, "{\"success\":true}");
    return ESP_OK;
}

static esp_err_t wifi_bounce_post_handler(httpd_req_t* req)
{
    if (!wifi_mgr_has_saved_credentials()) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"error\":\"no saved WiFi credentials\"}");
        return ESP_OK;
    }
    WifiBounceArgs* args = nullptr;
    if (req->content_len > 0) {
        char buf[96] = {0};
        if (req->content_len >= sizeof(buf)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large");
            return ESP_FAIL;
        }
        if (httpd_req_recv(req, buf, req->content_len) <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        cJSON* body = cJSON_Parse(buf);
        if (!body) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
            return ESP_FAIL;
        }
        args = (WifiBounceArgs*)malloc(sizeof(WifiBounceArgs));
        if (args) {
            args->unplanned = cJSON_IsTrue(cJSON_GetObjectItem(body, "unplanned"));
            args->supervisor = cJSON_IsTrue(cJSON_GetObjectItem(body, "supervisor"));
            const cJSON* r = cJSON_GetObjectItem(body, "reason");
            args->reason = cJSON_IsNumber(r) ? (uint16_t)r->valueint : 0;
            const cJSON* d = cJSON_GetObjectItem(body, "down_s");
            int down_s = cJSON_IsNumber(d) ? d->valueint : 0;
            if (down_s > 600) down_s = 600;
            args->down_ms = down_s > 0 ? (uint32_t)down_s * 1000 : 1500;
        }
        cJSON_Delete(body);
    }
    if (xTaskCreate(wifi_bounce_task, "t_wbounce", 4096, args, 5, NULL) != pdPASS) {
        free(args);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"task create failed\"}");
        return ESP_OK;
    }
    return send_accepted(req);
}

// POST /api/test/wifi-roam {"any":bool,"bogus":bool,"dry":bool}: run a roam
// check now (see wifi_roam_test_run). Replies first; the outcome is logged
// ("test roam ...") and visible in /api/wifi bssid and the event log.
static void wifi_roam_task(void* arg)
{
    const uint32_t f = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(300));
    wifi_roam_test_run(f & 1, f & 2, f & 4);
    vTaskDelete(NULL);
}

static esp_err_t wifi_roam_post_handler(httpd_req_t* req)
{
    uint32_t flags = 0;
    if (req->content_len > 0) {
        char buf[96] = {0};
        if (req->content_len >= sizeof(buf)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large");
            return ESP_FAIL;
        }
        if (httpd_req_recv(req, buf, req->content_len) <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        cJSON* body = cJSON_Parse(buf);
        if (!body) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
            return ESP_FAIL;
        }
        if (cJSON_IsTrue(cJSON_GetObjectItem(body, "any"))) flags |= 1;
        if (cJSON_IsTrue(cJSON_GetObjectItem(body, "bogus"))) flags |= 2;
        if (cJSON_IsTrue(cJSON_GetObjectItem(body, "dry"))) flags |= 4;
        cJSON_Delete(body);
    }
    if (xTaskCreate(wifi_roam_task, "t_wroam", 4096, (void*)(uintptr_t)flags, 5, NULL) != pdPASS) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"task create failed\"}");
        return ESP_OK;
    }
    return send_accepted(req);
}

static esp_err_t api_server_kill_post_handler(httpd_req_t* req)
{
    struct { const char* key; void (*set)(int); int value; } counts[] = {
        {"fail_https_starts", api_server_test_fail_https_starts, 0},
        {"fail_probes", api_server_test_fail_probes, 0},
        {"fail_cert_checks", api_server_test_fail_cert_checks, 0},
        {"fail_integration_starts", api_server_test_fail_integration_starts, 0},
        {"fail_http_starts", api_server_test_fail_http_starts, 0},
    };
    int fail_starts = 0;
    bool stop = true;
    bool reenable_https = false;
    if (req->content_len > 0) {
        char buf[256] = {0};
        if (req->content_len >= sizeof(buf)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large");
            return ESP_FAIL;
        }
        const int received = httpd_req_recv(req, buf, req->content_len);
        if (received <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
            return ESP_FAIL;
        }
        cJSON* body = cJSON_Parse(buf);
        if (!body) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
            return ESP_FAIL;
        }
        auto count = [&](const char* key) {
            const cJSON* n = cJSON_GetObjectItem(body, key);
            if (!cJSON_IsNumber(n) || n->valueint <= 0) return 0;
            return n->valueint > 1000 ? 1000 : n->valueint;
        };
        fail_starts = count("fail_starts");
        for (auto& c : counts) c.value = count(c.key);
        stop = !cJSON_IsFalse(cJSON_GetObjectItem(body, "stop"));
        reenable_https = cJSON_IsTrue(cJSON_GetObjectItem(body, "reenable_https"));
        cJSON_Delete(body);
    }
    // These are only consumed by later starts/probes, so arming them now is
    // safe even though the kill task stops the servers afterwards.
    for (auto& c : counts) c.set(c.value);
    if (reenable_https) api_server_test_reenable_https();
    if (!stop) {
        api_server_test_fail_starts(fail_starts);
        return send_accepted(req);
    }
    if (xTaskCreate(api_kill_task, "t_apikill", 4096,
                    (void*)(intptr_t)fail_starts, 5, NULL) != pdPASS) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"error\":\"task create failed\"}");
        return ESP_OK;
    }
    return send_accepted(req);
}

// ============================================================================
// Registration
// ============================================================================

// Number of /api/test/* handlers that failed to register on the most recent
// test_endpoints_register() call. A non-zero value means the httpd URI-handler
// table overflowed ("no slots left"), which silently turns the affected route
// into a 404 and makes device tests flaky. See uri_handlers in api_server.cpp.
static int s_test_uri_reg_failures = 0;

// Checked wrapper around httpd_register_uri_handler so that a table overflow is
// logged loudly (and counted) instead of being silently ignored.
static void reg_test_uri(httpd_handle_t server, const httpd_uri_t* uri)
{
    esp_err_t err = httpd_register_uri_handler(server, uri);
    if (err != ESP_OK) {
        s_test_uri_reg_failures++;
        ESP_LOGE(TAG,
                 "Failed to register test endpoint '%s': %s — increase "
                 "uri_handlers in api_server.cpp (httpd table is full)",
                 uri->uri, esp_err_to_name(err));
    }
}

void test_endpoints_register_websocket(httpd_handle_t server)
{
    httpd_uri_t websocket_feasibility_uri = {
        .uri = "/api/test/ws-feasibility",
        .method = HTTP_GET,
        .handler = websocket_feasibility_handler,
        .user_ctx = NULL,
        .is_websocket = true,
        .handle_ws_control_frames = false,
        .supported_subprotocol = NULL,
    };
    reg_test_uri(server, &websocket_feasibility_uri);
}

// ============================================================================
// Settings memory rescue fixture (#461). testfw only, API key required,
// one-shot (RTC memory), refused while an OTA image awaits verification.
// The armed boot reads the live settings partition and never writes it; the
// report carries the partition SHA-256 read at that boot and the current one.
// ============================================================================

static bool nvs_fixture_auth(httpd_req_t* req)
{
    char key[64] = {0};
    if (auth_mgr_credentials_change_required()) return false;
    if (httpd_req_get_hdr_value_str(req, "X-API-Key", key, sizeof(key)) != ESP_OK) return false;
    key[AUTH_API_KEY_LEN] = '\0';
    return auth_mgr_validate_api_key(key);
}

static void nvs_fixture_restart_task(void*)
{
    vTaskDelay(pdMS_TO_TICKS(1000));   // let the 202 reach the client
    system_safe_restart();
    vTaskDelete(nullptr);
}

// POST /api/test/nvs-rescue-boot {"variant":"ram|ram_lost|new_version|no_store|no_store_nonet|defaults_ui|no_store_ui|new_version_ui"}
static esp_err_t nvs_rescue_boot_post_handler(httpd_req_t* req)
{
    if (!nvs_fixture_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    if (ota_mgr_is_pending_verify() || ota_mgr_is_busy()) {
        send_json_error(req, "409 Conflict", "An update is pending; commit it first");
        return ESP_OK;
    }
    char body[96];
    const int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", "Empty request body");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON* root = cJSON_Parse(body);
    const cJSON* v = root ? cJSON_GetObjectItem(root, "variant") : nullptr;
    // Optional "fault": "reject" | "unmount" (UI variants) exercises the
    // rejection path; "restart_task" fakes a failed restart scheduling.
    const cJSON* f = root ? cJSON_GetObjectItem(root, "fault") : nullptr;
    const char* fs = cJSON_IsString(f) ? f->valuestring : "";
    const uint32_t fault = strcmp(fs, "reject") == 0    ? NVS_GUARD_TEST_FAULT_REJECT
                           : strcmp(fs, "unmount") == 0 ? NVS_GUARD_TEST_FAULT_UNMOUNT
                                                        : NVS_GUARD_TEST_FAULT_NONE;
    const bool fail_task = strcmp(fs, "restart_task") == 0;
    // reject/unmount are honoured only by the *_ui fixtures; the other
    // variants mount through the real failure path and would ignore them.
    const size_t vlen = cJSON_IsString(v) ? strlen(v->valuestring) : 0;
    const bool ui_variant = vlen > 3 && strcmp(v->valuestring + vlen - 3, "_ui") == 0;
    const bool bad_fault = (f != nullptr && fault == NVS_GUARD_TEST_FAULT_NONE && !fail_task) ||
                           (fault != NVS_GUARD_TEST_FAULT_NONE && !ui_variant);
    // Optional "auth_setup": "factory" | "incomplete" fakes the sign-in setup
    // state for that boot only (the backup export's guard sees it).
    const cJSON* a = root ? cJSON_GetObjectItem(root, "auth_setup") : nullptr;
    const char* as = cJSON_IsString(a) ? a->valuestring : "";
    const uint32_t auth_setup = strcmp(as, "factory") == 0      ? NVS_GUARD_TEST_AUTH_FACTORY
                                : strcmp(as, "incomplete") == 0 ? NVS_GUARD_TEST_AUTH_INCOMPLETE
                                                                : NVS_GUARD_TEST_AUTH_REAL;
    const bool bad_auth = a != nullptr && auth_setup == NVS_GUARD_TEST_AUTH_REAL;
    const bool armed = !bad_fault && !bad_auth && cJSON_IsString(v) &&
                       nvs_guard_test_arm(v->valuestring, fault, auth_setup);
    cJSON_Delete(root);
    if (!armed) {
        send_json_error(req, "400 Bad Request",
                        "variant must be ram, ram_lost, new_version, no_store, no_store_nonet, defaults_ui, no_store_ui or new_version_ui; fault, if given, reject, unmount or restart_task (reject and unmount need a *_ui variant); auth_setup, if given, factory or incomplete");
        return ESP_OK;
    }
    // Schedule the restart before answering: if it can't be scheduled, the arm
    // must not survive to be picked up by some later, unrelated reboot.
    if (fail_task ||
        xTaskCreate(nvs_fixture_restart_task, "nvs_fix_arm", 3072, nullptr, 1, nullptr) != pdPASS) {
        nvs_guard_test_disarm();
        send_json_error(req, "503 Service Unavailable", "Could not schedule the restart; not armed");
        return ESP_OK;
    }
    httpd_resp_set_status(req, "202 Accepted");
    set_json_content_type(req);
    httpd_resp_sendstr(req, "{\"success\":true,\"restarting\":true}");
    return ESP_OK;
}

static void hex32(char out[65], const uint8_t in[32])
{
    for (int i = 0; i < 32; ++i) snprintf(out + i * 2, 3, "%02x", in[i]);
}

// GET /api/test/nvs-rescue-report: the last fixture boot's report (kept in RTC
// memory across the restart that ends it) and the live partition's SHA-256 now.
static esp_err_t nvs_rescue_report_get_handler(httpd_req_t* req)
{
    if (!nvs_fixture_auth(req)) {
        send_json_error(req, "401 Unauthorized", "API key required");
        return ESP_OK;
    }
    cJSON* root = cJSON_CreateObject();
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
    uint8_t sha[32] = {0};
    char hex[65];
    if (part && esp_partition_get_sha256(part, sha) == ESP_OK) {
        hex32(hex, sha);
        cJSON_AddStringToObject(root, "nvs_sha256_now", hex);
    }
    cJSON_AddStringToObject(root, "mode_now", nvs_guard_mode_key(nvs_guard_mode()));
    const char* fixture = nvs_guard_fixture();
    if (fixture) cJSON_AddStringToObject(root, "fixture_now", fixture);
    {
        const uint32_t fake = nvs_guard_test_auth_setup();
        cJSON_AddStringToObject(root, "auth_setup_now",
                                fake == NVS_GUARD_TEST_AUTH_FACTORY      ? "factory"
                                : fake == NVS_GUARD_TEST_AUTH_INCOMPLETE ? "incomplete"
                                                                         : "real");
        cJSON_AddBoolToObject(root, "setup_complete_now", auth_mgr_setup_complete());
    }
    // The snapshot GET /api/diagnostics/nvs-image serves this boot. For the
    // ram/new_version fixtures it is the damaged copy, so it differs from the
    // live partition's SHA, which must stay unchanged before and after.
    size_t snap_len = 0;
    const uint8_t* snap = nvs_guard_snapshot(&snap_len);
    size_t out_len = 0;
    if (snap && psa_hash_compute(PSA_ALG_SHA_256, snap, snap_len, sha, sizeof(sha), &out_len) ==
                    PSA_SUCCESS) {
        hex32(hex, sha);
        cJSON_AddStringToObject(root, "served_snapshot_sha256", hex);
        cJSON_AddNumberToObject(root, "served_snapshot_bytes", snap_len);
    }
    nvs_guard_test_report_t r;
    if (nvs_guard_test_report(&r)) {
        cJSON* rep = cJSON_AddObjectToObject(root, "report");
        cJSON_AddStringToObject(rep, "variant", r.variant);
        cJSON_AddStringToObject(rep, "mode", r.mode);
        cJSON_AddStringToObject(rep, "reason", r.reason);
        if (r.rejected[0]) cJSON_AddStringToObject(rep, "rejected", r.rejected);
        cJSON_AddNumberToObject(rep, "lost", r.lost);
        cJSON_AddBoolToObject(rep, "auto_restarted", r.auto_restarted);
        cJSON_AddNumberToObject(rep, "uptime_s", r.uptime_s);
        hex32(hex, r.nvs_sha256_at_boot);
        cJSON_AddStringToObject(rep, "nvs_sha256_at_boot", hex);
        cJSON* m = cJSON_AddObjectToObject(rep, "metrics");
        cJSON_AddNumberToObject(m, "total_us", r.metrics.total_us);
        cJSON_AddNumberToObject(m, "snapshot_us", r.metrics.snapshot_us);
        cJSON_AddNumberToObject(m, "mount_us", r.metrics.mount_us);
        cJSON_AddNumberToObject(m, "psram_retained", r.metrics.psram_retained);
        cJSON_AddNumberToObject(m, "internal_free_before", r.metrics.internal_free_before);
        cJSON_AddNumberToObject(m, "internal_free_after", r.metrics.internal_free_after);
        cJSON_AddNumberToObject(m, "internal_largest_after", r.metrics.internal_largest_after);
        cJSON_AddNumberToObject(m, "stack_hwm_bytes", r.metrics.stack_hwm_bytes);
        cJSON_AddNumberToObject(m, "max_step_us", r.metrics.max_step_us);
        cJSON_AddNumberToObject(m, "yields", r.metrics.yields);
        cJSON_AddNumberToObject(m, "internal_min_free", r.metrics.internal_min_free);
        cJSON_AddNumberToObject(m, "scan_us", r.metrics.scan_us);
        cJSON_AddNumberToObject(m, "scan_max_step_us", r.metrics.scan_max_step_us);
        cJSON_AddNumberToObject(m, "scan_steps", r.metrics.scan_steps);
        cJSON_AddNumberToObject(m, "scan_yields", r.metrics.scan_yields);
    }
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    set_json_content_type(req);
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    return ESP_OK;
}

void test_endpoints_register(httpd_handle_t server)
{
    s_test_uri_reg_failures = 0;
    httpd_uri_t nvs_rescue_boot_uri = {
        .uri = "/api/test/nvs-rescue-boot",
        .method = HTTP_POST,
        .handler = nvs_rescue_boot_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &nvs_rescue_boot_uri);
    httpd_uri_t nvs_rescue_report_uri = {
        .uri = "/api/test/nvs-rescue-report",
        .method = HTTP_GET,
        .handler = nvs_rescue_report_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &nvs_rescue_report_uri);
    httpd_uri_t integration_identity_uri = {
        .uri = "/api/test/ha-identity",
        .method = HTTP_GET,
        .handler = integration_identity_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_identity_uri);

    httpd_uri_t integration_token_uri = {
        .uri = "/api/test/ha-token",
        .method = HTTP_POST,
        .handler = integration_token_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_token_uri);

    httpd_uri_t integration_token_delete_uri = {
        .uri = "/api/test/ha-token",
        .method = HTTP_DELETE,
        .handler = integration_token_delete_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_token_delete_uri);

    httpd_uri_t integration_clients_uri = {
        .uri = "/api/test/ha-clients",
        .method = HTTP_POST,
        .handler = integration_clients_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_clients_uri);

    httpd_uri_t integration_pairing_uri = {
        .uri = "/api/test/ha-pairing-window",
        .method = HTTP_POST,
        .handler = integration_pairing_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_pairing_uri);

    httpd_uri_t integration_pairing_get_uri = {
        .uri = "/api/test/ha-pairing-window",
        .method = HTTP_GET,
        .handler = integration_pairing_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_pairing_get_uri);

    httpd_uri_t integration_pairing_request_uri = {
        .uri = "/api/test/ha-pairing-request",
        .method = HTTP_POST,
        .handler = integration_pairing_request_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &integration_pairing_request_uri);

    httpd_uri_t test_credentials_uri = {
        .uri = "/api/test/credentials",
        .method = HTTP_POST,
        .handler = test_credentials_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &test_credentials_uri);

    httpd_uri_t ui_state_uri = {
        .uri = "/api/test/ui-state",
        .method = HTTP_GET,
        .handler = ui_state_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &ui_state_uri);

    httpd_uri_t screen_uri = {
        .uri = "/api/test/screen",
        .method = HTTP_GET,
        .handler = screen_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &screen_uri);

    httpd_uri_t click_uri = {
        .uri = "/api/test/click",
        .method = HTTP_POST,
        .handler = click_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &click_uri);

    httpd_uri_t click_options_uri = {
        .uri = "/api/test/click",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &click_options_uri);

    httpd_uri_t set_slider_uri = {
        .uri = "/api/test/set-slider",
        .method = HTTP_POST,
        .handler = set_slider_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_slider_uri);

    httpd_uri_t set_slider_options_uri = {
        .uri = "/api/test/set-slider",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_slider_options_uri);

    httpd_uri_t display_idle_uri = {
        .uri = "/api/test/display-idle",
        .method = HTTP_POST,
        .handler = display_idle_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &display_idle_uri);

    httpd_uri_t display_idle_options_uri = {
        .uri = "/api/test/display-idle",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &display_idle_options_uri);

    httpd_uri_t scroll_uri = {
        .uri = "/api/test/scroll",
        .method = HTTP_POST,
        .handler = scroll_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &scroll_uri);

    httpd_uri_t scroll_options_uri = {
        .uri = "/api/test/scroll",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &scroll_options_uri);

    httpd_uri_t set_roller_uri = {
        .uri = "/api/test/set-roller",
        .method = HTTP_POST,
        .handler = set_roller_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_roller_uri);

    httpd_uri_t set_roller_options_uri = {
        .uri = "/api/test/set-roller",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_roller_options_uri);

    httpd_uri_t toggle_uri = {
        .uri = "/api/test/toggle",
        .method = HTTP_POST,
        .handler = toggle_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &toggle_uri);

    httpd_uri_t toggle_options_uri = {
        .uri = "/api/test/toggle",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &toggle_options_uri);

    httpd_uri_t wifi_mock_uri = {
        .uri = "/api/test/wifi-mock",
        .method = HTTP_POST,
        .handler = wifi_mock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_mock_uri);

    httpd_uri_t wifi_mock_options_uri = {
        .uri = "/api/test/wifi-mock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_mock_options_uri);

    httpd_uri_t wifi_mock_reset_uri = {
        .uri = "/api/test/wifi-mock-reset",
        .method = HTTP_POST,
        .handler = wifi_mock_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_mock_reset_uri);

    httpd_uri_t wifi_mock_reset_options_uri = {
        .uri = "/api/test/wifi-mock-reset",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_mock_reset_options_uri);

    httpd_uri_t wifi_bounce_uri = {
        .uri = "/api/test/wifi-bounce",
        .method = HTTP_POST,
        .handler = wifi_bounce_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_bounce_uri);

    httpd_uri_t wifi_roam_uri = {
        .uri = "/api/test/wifi-roam",
        .method = HTTP_POST,
        .handler = wifi_roam_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &wifi_roam_uri);

    httpd_uri_t api_server_kill_uri = {
        .uri = "/api/test/api-server-kill",
        .method = HTTP_POST,
        .handler = api_server_kill_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &api_server_kill_uri);

    httpd_uri_t httpd_stall_uri = {
        .uri = "/api/test/httpd-stall",
        .method = HTTP_POST,
        .handler = httpd_stall_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &httpd_stall_uri);

    httpd_uri_t heap_window_uri = {
        .uri = "/api/test/heap-window",
        .method = HTTP_POST,
        .handler = heap_window_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &heap_window_uri);

    httpd_uri_t ui_stall_uri = {
        .uri = "/api/test/ui-stall",
        .method = HTTP_POST,
        .handler = ui_stall_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &ui_stall_uri);

    httpd_uri_t hw_reset_uri = {
        .uri = "/api/test/hw-reset",
        .method = HTTP_POST,
        .handler = hw_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &hw_reset_uri);

    httpd_uri_t type_text_uri = {
        .uri = "/api/test/type-text",
        .method = HTTP_POST,
        .handler = type_text_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &type_text_uri);

    httpd_uri_t type_text_options_uri = {
        .uri = "/api/test/type-text",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &type_text_options_uri);

    httpd_uri_t firmware_mock_uri = {
        .uri = "/api/test/firmware-mock",
        .method = HTTP_POST,
        .handler = firmware_mock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &firmware_mock_uri);

    httpd_uri_t firmware_mock_options_uri = {
        .uri = "/api/test/firmware-mock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &firmware_mock_options_uri);

    httpd_uri_t firmware_mock_reset_uri = {
        .uri = "/api/test/firmware-mock-reset",
        .method = HTTP_POST,
        .handler = firmware_mock_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &firmware_mock_reset_uri);

    httpd_uri_t firmware_mock_reset_options_uri = {
        .uri = "/api/test/firmware-mock-reset",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &firmware_mock_reset_options_uri);

    httpd_uri_t geocoding_mock_uri = {
        .uri = "/api/test/geocoding-mock",
        .method = HTTP_POST,
        .handler = geocoding_mock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &geocoding_mock_uri);

    httpd_uri_t geocoding_mock_options_uri = {
        .uri = "/api/test/geocoding-mock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &geocoding_mock_options_uri);

    httpd_uri_t geocoding_mock_reset_uri = {
        .uri = "/api/test/geocoding-mock-reset",
        .method = HTTP_POST,
        .handler = geocoding_mock_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &geocoding_mock_reset_uri);

    httpd_uri_t geocoding_mock_reset_options_uri = {
        .uri = "/api/test/geocoding-mock-reset",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &geocoding_mock_reset_options_uri);

    httpd_uri_t weather_mock_uri = {
        .uri = "/api/test/weather-mock",
        .method = HTTP_POST,
        .handler = weather_mock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &weather_mock_uri);

    httpd_uri_t weather_mock_options_uri = {
        .uri = "/api/test/weather-mock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &weather_mock_options_uri);

    httpd_uri_t weather_mock_reset_uri = {
        .uri = "/api/test/weather-mock-reset",
        .method = HTTP_POST,
        .handler = weather_mock_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &weather_mock_reset_uri);

    httpd_uri_t weather_mock_reset_options_uri = {
        .uri = "/api/test/weather-mock-reset",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &weather_mock_reset_options_uri);

    httpd_uri_t set_preference_uri = {
        .uri = "/api/test/set-preference",
        .method = HTTP_POST,
        .handler = set_preference_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_preference_uri);

    httpd_uri_t set_preference_options_uri = {
        .uri = "/api/test/set-preference",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_preference_options_uri);

    httpd_uri_t set_demo_field_uri = {
        .uri = "/api/test/set-demo-field",
        .method = HTTP_POST,
        .handler = set_demo_field_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_demo_field_uri);

    httpd_uri_t set_demo_register_uri = {
        .uri = "/api/test/set-demo-register",
        .method = HTTP_POST,
        .handler = set_demo_register_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_demo_register_uri);

    httpd_uri_t set_demo_field_options_uri = {
        .uri = "/api/test/set-demo-field",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &set_demo_field_options_uri);

    httpd_uri_t record_reset_reason_uri = {
        .uri = "/api/test/record-reset-reason",
        .method = HTTP_POST,
        .handler = record_reset_reason_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &record_reset_reason_uri);

    httpd_uri_t record_reset_reason_options_uri = {
        .uri = "/api/test/record-reset-reason",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &record_reset_reason_options_uri);

    httpd_uri_t clear_error_history_uri = {
        .uri = "/api/test/clear-error-history",
        .method = HTTP_POST,
        .handler = clear_error_history_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &clear_error_history_uri);

    httpd_uri_t clear_error_history_options_uri = {
        .uri = "/api/test/clear-error-history",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &clear_error_history_options_uri);

    httpd_uri_t inject_fault_uri = {
        .uri = "/api/test/inject-fault",
        .method = HTTP_POST,
        .handler = inject_fault_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &inject_fault_uri);

    httpd_uri_t inject_fault_options_uri = {
        .uri = "/api/test/inject-fault",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &inject_fault_options_uri);

    httpd_uri_t clear_faults_uri = {
        .uri = "/api/test/clear-faults",
        .method = HTTP_POST,
        .handler = clear_faults_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &clear_faults_uri);

    httpd_uri_t clear_faults_options_uri = {
        .uri = "/api/test/clear-faults",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &clear_faults_options_uri);

    httpd_uri_t history_cursor_uri = {
        .uri = "/api/test/history-cursor",
        .method = HTTP_GET,
        .handler = history_cursor_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &history_cursor_uri);

    httpd_uri_t drag_uri = {
        .uri = "/api/test/drag",
        .method = HTTP_POST,
        .handler = drag_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &drag_uri);

    httpd_uri_t populate_temperature_history_uri = {
        .uri = "/api/test/populate-temperature-history",
        .method = HTTP_POST,
        .handler = populate_temperature_history_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &populate_temperature_history_uri);

    httpd_uri_t populate_temperature_history_options_uri = {
        .uri = "/api/test/populate-temperature-history",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &populate_temperature_history_options_uri);

    httpd_uri_t seed_history_uri = {
        .uri = "/api/test/seed-history",
        .method = HTTP_POST,
        .handler = seed_history_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &seed_history_uri);

    httpd_uri_t notification_mock_uri = {
        .uri = "/api/test/notification-mock",
        .method = HTTP_POST,
        .handler = notification_mock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &notification_mock_uri);

    httpd_uri_t notification_mock_options_uri = {
        .uri = "/api/test/notification-mock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &notification_mock_options_uri);

    httpd_uri_t notification_mock_reset_uri = {
        .uri = "/api/test/notification-mock-reset",
        .method = HTTP_POST,
        .handler = notification_mock_reset_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &notification_mock_reset_uri);

    httpd_uri_t notification_mock_reset_options_uri = {
        .uri = "/api/test/notification-mock-reset",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &notification_mock_reset_options_uri);

    httpd_uri_t update_check_suppress_uri = {
        .uri = "/api/test/update-check-suppress",
        .method = HTTP_POST,
        .handler = update_check_suppress_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &update_check_suppress_uri);

    httpd_uri_t update_check_suppress_options_uri = {
        .uri = "/api/test/update-check-suppress",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &update_check_suppress_options_uri);

    // --- Session lock endpoints ---

    httpd_uri_t lock_get_uri = {
        .uri = "/api/test/lock",
        .method = HTTP_GET,
        .handler = lock_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &lock_get_uri);

    httpd_uri_t lock_post_uri = {
        .uri = "/api/test/lock",
        .method = HTTP_POST,
        .handler = lock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &lock_post_uri);

    httpd_uri_t lock_options_uri = {
        .uri = "/api/test/lock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &lock_options_uri);

    httpd_uri_t unlock_uri = {
        .uri = "/api/test/unlock",
        .method = HTTP_POST,
        .handler = unlock_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &unlock_uri);

    httpd_uri_t unlock_options_uri = {
        .uri = "/api/test/unlock",
        .method = HTTP_OPTIONS,
        .handler = test_options_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &unlock_options_uri);

    // Screenshot endpoint
    httpd_uri_t screenshot_uri = {
        .uri = "/api/test/screenshot",
        .method = HTTP_GET,
        .handler = screenshot_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &screenshot_uri);

    httpd_uri_t stack_watermarks_uri = {
        .uri = "/api/test/stack-watermarks",
        .method = HTTP_GET,
        .handler = stack_watermarks_get_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &stack_watermarks_uri);

    httpd_uri_t ext_sensor_outage_timing_uri = {
        .uri = "/api/test/ext-sensor-outage-timing",
        .method = HTTP_POST,
        .handler = ext_sensor_outage_timing_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &ext_sensor_outage_timing_uri);

    httpd_uri_t ota_hold_commit_uri = {
        .uri = "/api/test/ota-hold-commit",
        .method = HTTP_POST,
        .handler = ota_hold_commit_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &ota_hold_commit_uri);

    httpd_uri_t fault_capture_config_uri = {
        .uri = "/api/test/fault-capture-config",
        .method = HTTP_POST,
        .handler = fault_capture_config_post_handler,
        .user_ctx = NULL
    };
    reg_test_uri(server, &fault_capture_config_uri);

    if (s_test_uri_reg_failures > 0) {
        ESP_LOGE(TAG,
                 "%d test endpoint(s) FAILED to register (httpd URI table "
                 "overflow) — these routes will return 404 and device tests "
                 "will be unreliable. Increase uri_handlers in api_server.cpp.",
                 s_test_uri_reg_failures);
    } else {
        ESP_LOGI(TAG, "Test instrumentation endpoints registered");
    }
}

#endif // CONFIG_TEST_ENDPOINTS
