/*
 * Arctic Heat Pump Controller
 * WiFi Manager Implementation - ESP-Hosted WiFi via ESP32-C6
 */
#include "wifi_manager.h"
#include <atomic>
#include "time_manager.h"
#include "api_server.h"
#include "wifi_drops.h"
#include "dhcp_hostname.h"
#include "wifi_supervisor.h"
#include "app_preferences.h"
#include "nvs_guard.h"
#include "net_diag.h"
#include <string.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <nvs_flash.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <bsp/m5stack_tab5.h>
#include <esp_hosted.h>
#include <lwip_default_hooks.h>

static const char* TAG = "wifi_mgr";

// Per-boot link-health counters for device diagnostics (RAM only).
static std::atomic<uint32_t> s_disconnect_count{0};
static std::atomic<uint16_t> s_last_disconnect_reason{0};

// Event group bits
#define WIFI_CONNECTED_BIT   BIT0
#define WIFI_FAIL_BIT        BIT1
#define WIFI_SCAN_DONE_BIT   BIT2
#define WIFI_STA_STARTED_BIT BIT3

// Maximum number of APs to store from scan
#define MAX_SCAN_RESULTS 20

// Internal state
static struct {
    bool initialized;
    wifi_mgr_state_t state;
    char connected_ssid[33];
    char current_ip[16];
    
    EventGroupHandle_t event_group;
    esp_netif_t* sta_netif;
    
    // Scan state
    wifi_mgr_scan_done_cb_t scan_callback;
    wifi_mgr_ap_info_t scan_results[MAX_SCAN_RESULTS];
    uint16_t scan_count;
    
    // Connection state callback
    wifi_mgr_state_cb_t state_callback;

    // ESP32-C6 co-processor ESP-Hosted firmware version, read once at init.
    bool coproc_ver_valid;
    uint32_t coproc_ver_major;
    uint32_t coproc_ver_minor;
    uint32_t coproc_ver_patch;

} wifi_state = {};

static char s_hostname[DHCP_HOSTNAME_MAX + 1] = "arctic";
static uint8_t s_sta_mac[6] = {0};

// Roam scans (wifi_mgr_scan_bss) share the radio's single scan with the
// settings screen but keep their results out of it.
#define MAX_ROAM_BSS 8
static std::atomic<bool> s_roam_scan{false};
static const char* s_roam_ssid = nullptr;
static wifi_mgr_bss_t s_roam_bss[MAX_ROAM_BSS];
static int s_roam_bss_count = 0;

static TaskHandle_t s_api_svc_task = NULL;
static std::atomic<uint32_t> s_api_req_gen{0};
static std::atomic<uint32_t> s_api_done_gen{0};
static std::atomic<bool> s_api_last_ok{false};
// A start request may first stop the servers (restart) and/or disable HTTPS.
static constexpr uint32_t API_REQ_RESTART = 1u << 0;
static constexpr uint32_t API_REQ_DISABLE_HTTPS = 1u << 1;
static std::atomic<uint32_t> s_api_req_flags{0};
static std::atomic<int> s_api_disable_cause{0};
static std::atomic<uint32_t> s_probe_req_gen{0};
static std::atomic<uint32_t> s_probe_done_gen{0};
static std::atomic<bool> s_probe_last_ok{true};

// Forward declarations
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data);
static void ip_event_handler(void* arg, esp_event_base_t event_base,
                             int32_t event_id, void* event_data);
static void notify_state_change(wifi_mgr_state_t new_state);

// Single owner of server (re)starts: GOT_IP and the supervisor's safety net
// both just post a request here, so two starts can never run concurrently.
//
// The task lives for the whole boot and is created at init, while the heap is
// unfragmented. Its stack is in PSRAM: a start only builds configs, creates
// the httpd tasks and registers routes (no NVS or flash access, measured peak
// ~6 KB), so it must not take a large INTERNAL block -- that is exactly what
// the httpd stacks it is about to create need.
//
// It also runs the supervisor's self-probe, so a probe never overlaps a start
// or stop, and a task stuck in a hung server stop makes the probe time out
// (a failure) instead of passing.
static void api_service_task(void* arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint32_t gen = s_api_req_gen.load();
        if (gen != s_api_done_gen.load()) {
            const uint32_t flags = s_api_req_flags.exchange(0);
            bool ok = false;
            if (wifi_state.current_ip[0] != '\0' && !api_server_is_shut_down()) {
                if (flags & API_REQ_DISABLE_HTTPS) {
                    api_server_disable_https(
                        (api_start_error_t)s_api_disable_cause.load());
                }
                if (flags & API_REQ_RESTART) {
                    api_server_stop();
                }
                // mDNS is best effort: a failure must never keep the API down.
                if (!api_server_init_mdns()) {
                    ESP_LOGW(TAG, "mDNS unavailable; starting API server anyway");
                }
                ok = api_server_ensure_running();
                if (!ok) {
                    ESP_LOGE(TAG, "API server startup failed");
                }
            }
            s_api_last_ok.store(ok);
            s_api_done_gen.store(gen);
        }
        const uint32_t probe_gen = s_probe_req_gen.load();
        if (probe_gen != s_probe_done_gen.load()) {
            s_probe_last_ok.store(api_server_probe());
            s_probe_done_gen.store(probe_gen);
        }
    }
}

void wifi_mgr_request_api_start(void)
{
    if (s_api_svc_task == NULL) {
        return;
    }
    s_api_req_gen.fetch_add(1);
    xTaskNotifyGive(s_api_svc_task);
}

static bool wait_api_gen(const std::atomic<uint32_t>& done, uint32_t gen,
                         const std::atomic<bool>& result, uint32_t timeout_ms)
{
    const TickType_t step = pdMS_TO_TICKS(100);
    for (uint32_t waited = 0; waited < timeout_ms; waited += 100) {
        if ((int32_t)(done.load() - gen) >= 0) {
            return result.load();
        }
        vTaskDelay(step);
    }
    return false;
}

bool wifi_mgr_api_ensure_running(uint32_t timeout_ms)
{
    if (s_api_svc_task == NULL) {
        return false;
    }
    const uint32_t gen = s_api_req_gen.fetch_add(1) + 1;
    xTaskNotifyGive(s_api_svc_task);
    return wait_api_gen(s_api_done_gen, gen, s_api_last_ok, timeout_ms);
}

bool wifi_mgr_api_restart(bool disable_https, int cause, uint32_t timeout_ms)
{
    if (s_api_svc_task == NULL) {
        return false;
    }
    uint32_t flags = API_REQ_RESTART;
    if (disable_https) {
        s_api_disable_cause.store(cause);
        flags |= API_REQ_DISABLE_HTTPS;
    }
    s_api_req_flags.fetch_or(flags);
    const uint32_t gen = s_api_req_gen.fetch_add(1) + 1;
    xTaskNotifyGive(s_api_svc_task);
    return wait_api_gen(s_api_done_gen, gen, s_api_last_ok, timeout_ms);
}

bool wifi_mgr_api_probe(uint32_t timeout_ms)
{
    if (s_api_svc_task == NULL) {
        return true;  // nothing can (re)start the servers either
    }
    const uint32_t gen = s_probe_req_gen.fetch_add(1) + 1;
    xTaskNotifyGive(s_api_svc_task);
    return wait_api_gen(s_probe_done_gen, gen, s_probe_last_ok, timeout_ms);
}

static void start_api_service_task(void)
{
    if (s_api_svc_task != NULL) {
        return;
    }
    if (xTaskCreatePinnedToCoreWithCaps(
            api_service_task, "api_svc", 12288, NULL, 5, &s_api_svc_task,
            tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return;
    }
    s_api_svc_task = NULL;
    ESP_LOGE(TAG, "PSRAM API service task failed; falling back to internal RAM");
    if (xTaskCreate(api_service_task, "api_svc", 8192, NULL, 5,
                    &s_api_svc_task) != pdPASS) {
        s_api_svc_task = NULL;
        ESP_LOGE(TAG, "Failed to create API service task");
    }
}

// ============================================================================
// Public API
// ============================================================================

bool wifi_mgr_init(void)
{
    if (wifi_state.initialized) {
        ESP_LOGW(TAG, "WiFi manager already initialized");
        return true;
    }

    // No settings store at all (#461): network features stay off for this
    // boot. Nothing set up now could be kept, the web sign-in would be the
    // factory one, and Wi-Fi itself keeps its state in NVS. Local control on
    // the touchscreen keeps working.
    if (!nvs_guard_has_store()) {
        ESP_LOGW(TAG, "No settings store: WiFi stays off this boot");
        return false;
    }
    
    ESP_LOGI(TAG, "Initializing WiFi manager...");
    
    // Power-cycle the ESP32-C6 WiFi module.
    // A P4-only reset (e.g. after an OTA/watchdog reset) does NOT power-cycle
    // the C6, so if the C6's SDIO/esp_hosted link was wedged it stays wedged
    // across the reboot. Explicitly drive the power rail low, let it fully
    // discharge, then bring it back up so every boot starts the C6 from a
    // clean power-on state (mimics a hardware power cycle).
    ESP_LOGI(TAG, "Power-cycling ESP32-C6 WiFi module...");
    bsp_feature_enable(BSP_FEATURE_WIFI, false);
    vTaskDelay(pdMS_TO_TICKS(500));   // Hold power off long enough for the rail to discharge
    bsp_feature_enable(BSP_FEATURE_WIFI, true);
    // ESP-Hosted requires adequate time for C6 to boot and initialize SDIO
    vTaskDelay(pdMS_TO_TICKS(1500));  // Give C6 time to boot
    
    // NVS is already initialized in app_main
    
    // Create event group
    wifi_state.event_group = xEventGroupCreate();
    if (wifi_state.event_group == NULL) {
        ESP_LOGE(TAG, "Failed to create event group");
        return false;
    }
    
    // Initialize TCP/IP stack
    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(ret));
        return false;
    }
    net_diag_set_tcpip_ready();
    
    // Create default event loop
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        // ESP_ERR_INVALID_STATE means already created, which is OK
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    // Create default WiFi station
    wifi_state.sta_netif = esp_netif_create_default_wifi_sta();
    if (wifi_state.sta_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create default WiFi STA");
        return false;
    }
    
    // Initialize WiFi with default config
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    // Register event handlers
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler, NULL, NULL));
    
    // Set WiFi mode to station
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    
    // Start WiFi
    ret = esp_wifi_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(ret));
        return false;
    }

    // Disable WiFi modem-sleep power save. This is a mains-powered, always-on
    // wall controller that must stay promptly reachable for CMS/HA polling and
    // OTA. The IDF default (WIFI_PS_MIN_MODEM) parks the C6 radio between DTIM
    // beacons, which on a marginal link shows up as ~100ms+ ICMP latency,
    // heavy packet loss, and TLS handshakes timing out (the device looks
    // "unreachable" while the local stack is perfectly healthy). WIFI_PS_NONE
    // keeps the radio awake so downlink frames are delivered immediately.
    ret = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(WIFI_PS_NONE) failed: %s",
                 esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "WiFi power save disabled (WIFI_PS_NONE)");
    }
    
    // Wait for WIFI_EVENT_STA_START before considering init complete
    // ESP-Hosted needs time to establish RPC communication with C6
    ESP_LOGI(TAG, "Waiting for WiFi STA to start...");
    EventBits_t bits = xEventGroupWaitBits(wifi_state.event_group,
                                            WIFI_STA_STARTED_BIT,
                                            pdFALSE,  // Don't clear on exit
                                            pdTRUE,   // Wait for all bits
                                            pdMS_TO_TICKS(10000));  // 10 second timeout
    
    if (!(bits & WIFI_STA_STARTED_BIT)) {
        ESP_LOGE(TAG, "Timeout waiting for WiFi STA to start");
        return false;
    }
    
    // Additional delay for ESP-Hosted RPC to stabilize after STA start
    // The co-processor needs time to complete internal initialization
    ESP_LOGI(TAG, "WiFi STA started, waiting for RPC to stabilize...");
    vTaskDelay(pdMS_TO_TICKS(1500));

    // Read the ESP32-C6 co-processor's ESP-Hosted firmware version once, now that
    // the RPC link is up. Exposed via GET /api/info (wifi_module_fw_version) so the
    // host/slave ESP-Hosted version compatibility can be checked across the fleet.
    esp_hosted_coprocessor_fwver_t c6_ver = {};
    esp_err_t c6_ver_err = esp_hosted_get_coprocessor_fwversion(&c6_ver);
    if (c6_ver_err == ESP_OK) {
        wifi_state.coproc_ver_valid = true;
        wifi_state.coproc_ver_major = c6_ver.major1;
        wifi_state.coproc_ver_minor = c6_ver.minor1;
        wifi_state.coproc_ver_patch = c6_ver.patch1;
        ESP_LOGI(TAG, "ESP32-C6 ESP-Hosted co-processor FW version: %u.%u.%u",
                 (unsigned)c6_ver.major1, (unsigned)c6_ver.minor1, (unsigned)c6_ver.patch1);
    } else {
        wifi_state.coproc_ver_valid = false;
        ESP_LOGW(TAG, "Could not read ESP32-C6 co-processor FW version: %s",
                 esp_err_to_name(c6_ver_err));
    }

    // Identify ourselves to the DHCP server. Without this lwIP sends
    // "espressif", which is what router UIs (UniFi etc.) show for the client.
    // Both must be set before DHCP starts.
    esp_wifi_get_mac(WIFI_IF_STA, s_sta_mac);
    wifi_mgr_refresh_hostname();
    // esp_netif_dhcpc_option() can't do this: it needs the per-netif DHCP
    // state, which only exists once DHCP has started, and SET is rejected
    // after that. The vendor class is a single global lwIP buffer, so set it
    // directly before the first connect.
    static const char VENDOR_CLASS[] = "Arctic Controller";
    if (dhcp_set_vendor_class_identifier(sizeof(VENDOR_CLASS) - 1, VENDOR_CLASS) != 0) {
        ESP_LOGW(TAG, "DHCP vendor class not set");
    }

    wifi_state.initialized = true;
    wifi_state.state = WIFI_MGR_STATE_DISCONNECTED;
    start_api_service_task();
    
    ESP_LOGI(TAG, "WiFi manager initialized successfully");
    return true;
}

void wifi_mgr_deinit(void)
{
    if (!wifi_state.initialized) {
        return;
    }
    
    ESP_LOGI(TAG, "Deinitializing WiFi manager...");
    
    wifi_drops_note_local_disconnect();
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    
    if (wifi_state.event_group) {
        vEventGroupDelete(wifi_state.event_group);
        wifi_state.event_group = NULL;
    }
    
    // Power off C6
    bsp_feature_enable(BSP_FEATURE_WIFI, false);
    
    wifi_state.initialized = false;
    wifi_state.state = WIFI_MGR_STATE_NOT_INITIALIZED;
}

bool wifi_mgr_is_initialized(void)
{
    return wifi_state.initialized;
}

bool wifi_mgr_start_scan(wifi_mgr_scan_done_cb_t callback)
{
    if (!wifi_state.initialized) {
        ESP_LOGE(TAG, "WiFi not initialized");
        return false;
    }
    
    ESP_LOGI(TAG, "Starting WiFi scan...");
    
    wifi_state.scan_callback = callback;
    wifi_state.scan_count = 0;
    
    // Clear the scan done bit
    xEventGroupClearBits(wifi_state.event_group, WIFI_SCAN_DONE_BIT);
    
    // Start scan
    wifi_scan_config_t scan_config = {};
    scan_config.ssid = NULL;
    scan_config.bssid = NULL;
    scan_config.channel = 0;
    scan_config.show_hidden = true;
    scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan_config.scan_time.active.min = 100;
    scan_config.scan_time.active.max = 300;
    
    esp_err_t ret = esp_wifi_scan_start(&scan_config, false);  // Non-blocking
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    return true;
}

uint16_t wifi_mgr_get_scan_results(wifi_mgr_ap_info_t* out, uint16_t max_out)
{
    if (!out || max_out == 0) return 0;
    uint16_t count = wifi_state.scan_count < max_out ? wifi_state.scan_count : max_out;
    memcpy(out, wifi_state.scan_results, count * sizeof(wifi_mgr_ap_info_t));
    return count;
}

static bool connect_internal(const char* ssid, const char* password,
                             wifi_mgr_state_cb_t state_callback,
                             const uint8_t* bssid, uint8_t channel)
{
    if (!wifi_state.initialized) {
        ESP_LOGE(TAG, "WiFi not initialized");
        return false;
    }
    
    if (ssid == NULL || strlen(ssid) == 0) {
        ESP_LOGE(TAG, "Invalid SSID");
        return false;
    }
    
    if (bssid) {
        ESP_LOGI(TAG, "Connecting to '%s' via %02x:%02x:%02x:%02x:%02x:%02x (ch %u)...",
                 ssid, bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5],
                 (unsigned)channel);
    } else {
        ESP_LOGI(TAG, "Connecting to '%s'...", ssid);
    }
    
    // Preserve any previously-registered state callback when the caller passes
    // NULL (e.g. the WiFi health supervisor reconnecting in the background) so
    // UI/status updates keep flowing to the app's handler.
    if (state_callback != NULL) {
        wifi_state.state_callback = state_callback;
    }
    
    // Configure WiFi
    wifi_config_t wifi_config = {};
    memset(&wifi_config, 0, sizeof(wifi_config));
    strncpy((char*)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password && strlen(password) > 0) {
        strncpy((char*)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;  // Accept any auth mode
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;
    // Look at every channel and join the strongest access point of the
    // network. The default fast scan takes the first match it finds, which
    // with several APs sharing the SSID can be a distant one.
    wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // A join that fails at the strongest AP (e.g. one still holding a stale
    // association after an unclean reset) is retried there before the C6
    // falls back to a weaker AP.
    wifi_config.sta.failure_retry_cnt = 2;
    if (bssid) {
        wifi_config.sta.bssid_set = true;
        memcpy(wifi_config.sta.bssid, bssid, 6);
        wifi_config.sta.channel = channel;
    }
    
    // Clear event bits
    xEventGroupClearBits(wifi_state.event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    
    // Switching networks while connected drops the current link on purpose.
    if (wifi_state.state == WIFI_MGR_STATE_CONNECTED) {
        wifi_drops_note_local_disconnect();
    }

    // Apply config and connect
    esp_err_t ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(ret));
        return false;
    }
    
    // Store SSID for later
    strncpy(wifi_state.connected_ssid, ssid, sizeof(wifi_state.connected_ssid) - 1);
    
    notify_state_change(WIFI_MGR_STATE_CONNECTING);
    
    return true;
}

bool wifi_mgr_connect(const char* ssid, const char* password, wifi_mgr_state_cb_t state_callback)
{
    return connect_internal(ssid, password, state_callback, nullptr, 0);
}

bool wifi_mgr_connect_bss(const char* ssid, const char* password,
                          const uint8_t bssid[6], uint8_t channel)
{
    if (bssid == NULL) {
        return false;
    }
    return connect_internal(ssid, password, nullptr, bssid, channel);
}

bool wifi_mgr_get_current_bss(wifi_mgr_bss_t* out)
{
    if (out == NULL || wifi_state.state != WIFI_MGR_STATE_CONNECTED) {
        return false;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return false;
    }
    memcpy(out->bssid, ap.bssid, 6);
    out->rssi = ap.rssi;
    out->channel = ap.primary;
    return true;
}

int wifi_mgr_scan_bss(const char* ssid, wifi_mgr_bss_t* out, int max_out,
                      uint32_t timeout_ms)
{
    if (!wifi_state.initialized || ssid == NULL || out == NULL || max_out <= 0) {
        return -1;
    }
    bool expected = false;
    if (!s_roam_scan.compare_exchange_strong(expected, true)) {
        return -1;
    }
    s_roam_ssid = ssid;
    s_roam_bss_count = 0;
    xEventGroupClearBits(wifi_state.event_group, WIFI_SCAN_DONE_BIT);

    wifi_scan_config_t cfg = {};
    cfg.ssid = (uint8_t*)ssid;
    cfg.channel = 0;
    cfg.show_hidden = false;
    cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    // Short dwell: we stay associated and every off-channel slot delays our
    // own traffic a little.
    cfg.scan_time.active.min = 60;
    cfg.scan_time.active.max = 120;
    esp_err_t ret = esp_wifi_scan_start(&cfg, false);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "roam scan not started: %s", esp_err_to_name(ret));
        s_roam_scan.store(false);
        return -1;
    }
    EventBits_t bits = xEventGroupWaitBits(wifi_state.event_group, WIFI_SCAN_DONE_BIT,
                                           pdTRUE, pdTRUE, pdMS_TO_TICKS(timeout_ms));
    if (!(bits & WIFI_SCAN_DONE_BIT)) {
        esp_wifi_scan_stop();
        s_roam_scan.store(false);
        ESP_LOGW(TAG, "roam scan timed out");
        return -1;
    }
    const int n = s_roam_bss_count < max_out ? s_roam_bss_count : max_out;
    memcpy(out, s_roam_bss, n * sizeof(wifi_mgr_bss_t));
    return n;
}

const char* wifi_mgr_get_hostname(void)
{
    return s_hostname;
}

void wifi_mgr_refresh_hostname(void)
{
    if (wifi_state.sta_netif == NULL) {
        return;
    }
    char name[sizeof(s_hostname)];
    dhcp_hostname_build(app_prefs_get_device_name(), s_sta_mac, name, sizeof(name));
    if (strcmp(name, s_hostname) == 0 && wifi_state.initialized) {
        return;
    }
    // A rename reaches the router at the next DHCP renewal or reconnect; we
    // don't drop the link just to announce it sooner.
    esp_err_t ret = esp_netif_set_hostname(wifi_state.sta_netif, name);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "DHCP hostname not set: %s", esp_err_to_name(ret));
        return;
    }
    memcpy(s_hostname, name, sizeof(s_hostname));
    ESP_LOGI(TAG, "DHCP hostname '%s'", s_hostname);
}

static void collect_roam_scan(void)
{
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    wifi_ap_record_t* recs = n ? (wifi_ap_record_t*)malloc(sizeof(wifi_ap_record_t) * n) : NULL;
    int kept = 0;
    if (recs) {
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int i = 0; i < n && kept < MAX_ROAM_BSS; i++) {
            if (s_roam_ssid && strcmp((const char*)recs[i].ssid, s_roam_ssid) != 0) {
                continue;
            }
            memcpy(s_roam_bss[kept].bssid, recs[i].bssid, 6);
            s_roam_bss[kept].rssi = recs[i].rssi;
            s_roam_bss[kept].channel = recs[i].primary;
            kept++;
        }
        free(recs);
    } else {
        // Records must be freed even when we can't read them.
        esp_wifi_clear_ap_list();
    }
    s_roam_bss_count = kept;
}

void wifi_mgr_disconnect(void)
{
    if (!wifi_state.initialized) {
        return;
    }
    
    ESP_LOGI(TAG, "Disconnecting...");
    wifi_drops_note_local_disconnect();
    esp_wifi_disconnect();
    wifi_state.connected_ssid[0] = '\0';
    wifi_state.current_ip[0] = '\0';
    notify_state_change(WIFI_MGR_STATE_DISCONNECTED);
}

wifi_mgr_state_t wifi_mgr_get_state(void)
{
    return wifi_state.state;
}

const char* wifi_mgr_get_connected_ssid(void)
{
    if (wifi_state.state == WIFI_MGR_STATE_CONNECTED) {
        return wifi_state.connected_ssid;
    }
    return NULL;
}

bool wifi_mgr_get_ip_addr(char* buf, size_t buf_len)
{
    if (wifi_state.state != WIFI_MGR_STATE_CONNECTED || wifi_state.current_ip[0] == '\0') {
        return false;
    }
    strncpy(buf, wifi_state.current_ip, buf_len - 1);
    buf[buf_len - 1] = '\0';
    return true;
}

bool wifi_mgr_get_ip_info(uint32_t* ip_out, uint32_t* netmask_out)
{
    if (wifi_state.state != WIFI_MGR_STATE_CONNECTED || wifi_state.sta_netif == NULL ||
        ip_out == NULL || netmask_out == NULL) {
        return false;
    }
    esp_netif_ip_info_t info = {};
    if (esp_netif_get_ip_info(wifi_state.sta_netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    *ip_out = info.ip.addr;
    *netmask_out = info.netmask.addr;
    return true;
}

int8_t wifi_mgr_get_rssi(void)
{
    if (wifi_state.state != WIFI_MGR_STATE_CONNECTED) {
        return 0;
    }
    
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return 0;
}

// ============================================================================
// Event Handlers
// ============================================================================

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data)
{
    switch (event_id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "WiFi STA started");
            xEventGroupSetBits(wifi_state.event_group, WIFI_STA_STARTED_BIT);
            break;
            
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t* event = (wifi_event_sta_disconnected_t*)event_data;
            ESP_LOGW(TAG, "Disconnected from AP, reason: %d", event->reason);
            s_disconnect_count.fetch_add(1);
            s_last_disconnect_reason.store(event->reason);
            wifi_drops_note_down(event->reason);
            wifi_state.current_ip[0] = '\0';
            
            // Deliberately do NOT stop the servers here. Their listening
            // sockets are bound to INADDR_ANY and survive the link going down
            // and coming back (even on a new address); lwIP aborts only the
            // established connections when the netif goes down. Stopping them
            // used to free their stacks, and on reconnect the 16 KB internal
            // blocks were often gone -> start failed -> device unreachable
            // until power-cycled.
            
            xEventGroupSetBits(wifi_state.event_group, WIFI_FAIL_BIT);
            notify_state_change(WIFI_MGR_STATE_DISCONNECTED);
            wifi_supervisor_notify_disconnect();
            break;
        }
        
        case WIFI_EVENT_STA_CONNECTED:
            ESP_LOGI(TAG, "Connected to AP");
            break;
            
        case WIFI_EVENT_SCAN_DONE: {
            ESP_LOGI(TAG, "Scan complete");

            if (s_roam_scan.load()) {
                collect_roam_scan();
                s_roam_scan.store(false);
                xEventGroupSetBits(wifi_state.event_group, WIFI_SCAN_DONE_BIT);
                break;
            }
            
            // Get scan results
            uint16_t ap_count = 0;
            esp_wifi_scan_get_ap_num(&ap_count);
            
            if (ap_count > MAX_SCAN_RESULTS) {
                ap_count = MAX_SCAN_RESULTS;
            }
            
            wifi_ap_record_t* ap_records = NULL;
            if (ap_count > 0) {
                ap_records = (wifi_ap_record_t*)malloc(sizeof(wifi_ap_record_t) * ap_count);
                if (ap_records) {
                    esp_wifi_scan_get_ap_records(&ap_count, ap_records);
                    
                    // Convert to our format
                    for (int i = 0; i < ap_count; i++) {
                        strncpy(wifi_state.scan_results[i].ssid, 
                               (char*)ap_records[i].ssid, 
                               sizeof(wifi_state.scan_results[i].ssid) - 1);
                        wifi_state.scan_results[i].rssi = ap_records[i].rssi;
                        wifi_state.scan_results[i].authmode = ap_records[i].authmode;
                    }
                    wifi_state.scan_count = ap_count;
                    
                    free(ap_records);
                }
            }
            
            ESP_LOGI(TAG, "Found %d networks", wifi_state.scan_count);
            
            xEventGroupSetBits(wifi_state.event_group, WIFI_SCAN_DONE_BIT);
            
            // Call callback if set
            if (wifi_state.scan_callback) {
                wifi_state.scan_callback(wifi_state.scan_results, wifi_state.scan_count);
            }
            break;
        }
        
        default:
            ESP_LOGD(TAG, "WiFi event: %ld", event_id);
            break;
    }
}

static void ip_event_handler(void* arg, esp_event_base_t event_base,
                             int32_t event_id, void* event_data)
{
    if (event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)event_data;
        snprintf(wifi_state.current_ip, sizeof(wifi_state.current_ip),
                 IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", wifi_state.current_ip);
        wifi_drops_note_up();
        wifi_supervisor_notify_connected();
        
        // Start NTP time synchronization
        time_mgr_start_sync();
        
        // Route registration is intentionally kept off the system event task:
        // WebSocket-enabled URI descriptors make the startup frame too large
        // for that shared infrastructure stack. No-op if already healthy.
        wifi_mgr_request_api_start();
        
        xEventGroupSetBits(wifi_state.event_group, WIFI_CONNECTED_BIT);
        notify_state_change(WIFI_MGR_STATE_CONNECTED);
    }
}

static void notify_state_change(wifi_mgr_state_t new_state)
{
    wifi_state.state = new_state;
    
    if (wifi_state.state_callback) {
        const char* ssid = (new_state == WIFI_MGR_STATE_CONNECTED) ? 
                           wifi_state.connected_ssid : NULL;
        wifi_state.state_callback(new_state, ssid);
    }
}

// ============================================================================
// NVS Credential Storage
// ============================================================================

#define NVS_NAMESPACE "wifi_creds"
#define NVS_KEY_SSID "ssid"
#define NVS_KEY_PASSWORD "password"

bool wifi_mgr_save_credentials(const char* ssid, const char* password)
{
    if (!ssid || strlen(ssid) == 0) {
        ESP_LOGE(TAG, "Invalid SSID for saving");
        return false;
    }
    
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
        return false;
    }
    
    err = nvs_set_str(nvs, NVS_KEY_SSID, ssid);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save SSID: %s", esp_err_to_name(err));
        nvs_close(nvs);
        return false;
    }
    
    // Save password (empty string if NULL)
    err = nvs_set_str(nvs, NVS_KEY_PASSWORD, password ? password : "");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save password: %s", esp_err_to_name(err));
        nvs_close(nvs);
        return false;
    }
    
    err = nvs_commit(nvs);
    nvs_close(nvs);
    
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit NVS: %s", esp_err_to_name(err));
        return false;
    }
    
    ESP_LOGI(TAG, "WiFi credentials saved for '%s'", ssid);
    return true;
}

bool wifi_mgr_load_credentials(char* ssid, size_t ssid_len, char* password, size_t password_len)
{
    if (!ssid || ssid_len < 33 || !password || password_len < 65) {
        ESP_LOGE(TAG, "Invalid buffers for loading credentials");
        return false;
    }
    
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "No saved credentials (NVS open failed)");
        return false;
    }
    
    size_t len = ssid_len;
    err = nvs_get_str(nvs, NVS_KEY_SSID, ssid, &len);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "No saved SSID");
        nvs_close(nvs);
        return false;
    }
    
    len = password_len;
    err = nvs_get_str(nvs, NVS_KEY_PASSWORD, password, &len);
    if (err != ESP_OK) {
        // Password might not exist, that's OK for open networks
        password[0] = '\0';
    }
    
    nvs_close(nvs);
    
    ESP_LOGI(TAG, "Loaded saved credentials for '%s'", ssid);
    return true;
}

bool wifi_mgr_has_saved_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        return false;
    }
    
    size_t len = 0;
    err = nvs_get_str(nvs, NVS_KEY_SSID, NULL, &len);
    nvs_close(nvs);
    
    return (err == ESP_OK && len > 1);  // len includes null terminator
}

void wifi_mgr_clear_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return;
    }
    
    nvs_erase_key(nvs, NVS_KEY_SSID);
    nvs_erase_key(nvs, NVS_KEY_PASSWORD);
    nvs_commit(nvs);
    nvs_close(nvs);
    
    ESP_LOGI(TAG, "WiFi credentials cleared");
}

bool wifi_mgr_get_mac_addr(uint8_t* mac)
{
    if (mac == NULL || !wifi_state.initialized) {
        return false;
    }
    
    // Get MAC from current connection or use default
    // For now, return the station MAC
    esp_err_t err = esp_wifi_get_mac(WIFI_IF_STA, mac);
    return (err == ESP_OK);
}

bool wifi_mgr_get_coprocessor_version(uint32_t* major, uint32_t* minor, uint32_t* patch)
{
    if (!wifi_state.coproc_ver_valid) {
        return false;
    }
    if (major) *major = wifi_state.coproc_ver_major;
    if (minor) *minor = wifi_state.coproc_ver_minor;
    if (patch) *patch = wifi_state.coproc_ver_patch;
    return true;
}

uint32_t wifi_mgr_get_disconnect_count(void)
{
    return s_disconnect_count.load();
}

uint16_t wifi_mgr_get_last_disconnect_reason(void)
{
    return s_last_disconnect_reason.load();
}
