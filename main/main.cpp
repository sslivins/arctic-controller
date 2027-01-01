/*
 * Arctic Heat Pump Controller
 * Main entry point for ESP32-P4 Tab5
 */
#include <stdio.h>
#include <bsp/m5stack_tab5.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include "nvs_guard.h"
#include "settings_memory_ui.h"
#include <mooncake_log.h>
#include "startup_anim.h"
#include "wifi_manager.h"
#include "time_manager.h"
#include "location_manager.h"
#include "status_bar.h"
#include "weather.h"
#include "ota_manager.h"
#include "ota_commit.h"
#include "esp_ota_ops.h"
#if CONFIG_ARCTIC_POISON_FIRMWARE
#include "esp_rom_sys.h"
#include <stdlib.h>
#include <stdio.h>
#endif
#include "settings/settings_menu.h"
#include "settings/settings_wifi_screen.h"
#include "settings/settings_firmware_screen.h"
#include "settings/settings_time_screen.h"
#include "settings/settings_language_screen.h"
#include "settings/settings_display_screen.h"
#include "settings/settings_perf_screen.h"
#include "display_idle.h"
#include "app_navigation.h"
#include "i18n/i18n.h"
#include "auth_manager.h"
#include "tls_manager.h"
#include "heatpump_controller.h"
#include "tuya/tuya_listener.h"
#include "tuya/macon_master_iface.h"
#include "heatpump_screen.h"
#include "heatpump_control_screen.h"
#include "history_tab.h"
#include "event_log_screen.h"
#include "nav_bar.h"
#include "tab_shell.h"
#include "app_preferences.h"
#include "event_log.h"
#include "boot_stats.h"
#include "fault_notice.h"
#include "ext_sensor_notice.h"
#include "wifi_supervisor.h"
#include "wifi_roam.h"
#include "telemetry_history.h"
#include "fault_capture.h"
#include "ui_common.h"
#include "log_buffer.h"
#include "log_persist.h"
#include "ext_temp_sensors.h"
#include "crash_dump.h"
#include "boot_evidence.h"
#include "ui_watch.h"
#include "esp_task_wdt.h"
#include "esp_netif.h"
#include "net_diag.h"
#include <cJSON.h>

static const char* TAG = "main";

// Main screen reference (for returning from WiFi screen)
static lv_obj_t* main_screen = NULL;

void app_navigation_return_home(void)
{
    if (!main_screen) return;

    event_log_screen_dismiss_overlays();
    heatpump_control_dismiss_overlays();

    // Owners of top-layer dialogs get to tear their own down first: they hold
    // raw pointers to those objects, so sweeping the top layer before they run
    // would leave them deleting dangling pointers.
    if (settings_menu_is_visible()) {
        settings_menu_force_close(main_screen);
    } else {
        if (wifi_screen_is_visible()) wifi_screen_close();
        if (firmware_screen_is_visible()) firmware_screen_close();
        if (time_screen_is_visible()) time_screen_close();
        if (language_screen_is_visible()) language_screen_close();
        if (display_screen_is_visible()) display_screen_close();
        if (perf_screen_is_visible()) perf_screen_close();
        if (lv_screen_active() != main_screen) {
            lv_screen_load_anim(main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
        }
    }

    // Anything left on the top layer has no owner to close it.
    lv_obj_clean(lv_layer_top());

    tab_shell_select(NAV_TAB_HOME);
}

// Forward declarations
void create_ui(void);
static void on_startup_complete(void);
static void on_status_bar_wifi_click(void);
static void on_status_bar_settings_click(void);
static void on_status_bar_notify_item_click(status_bar_notify_type_t type);
static void on_wifi_connect(const char* ssid, const char* password);
static void on_wifi_scan(void);
static void on_wifi_disconnect(void);
static void on_settings_close(void);
static void on_wifi_screen_close(void);  // For WiFi opened from status bar
static void wifi_init_task(void* param);
static void on_update_check_complete(bool update_available, const char* new_version);

// Heat pump fault notice -> notification bell. The notice itself lives in
// fault_notice (written by the poll path); the bell mirrors it from the LVGL
// timer below so status-bar calls stay on the UI task.
static uint32_t s_fault_notice_rev = 0;             // revision last shown in the bell

// Runs on the LVGL task with the display lock held.
static void sync_fault_notice_bell(void)
{
    fault_notice_tick((uint32_t)(esp_timer_get_time() / 1000000));
    const uint32_t rev = fault_notice_revision();
    if (rev == s_fault_notice_rev) return;
    s_fault_notice_rev = rev;
    fault_notice_t fn;
    if (fault_notice_get(&fn)) {
        // The stored message is English (it is what /api/notifications
        // reports); the dropdown builds its own text in the device language.
        char msg[128];
        fault_notice_format(msg, sizeof(msg), &fn, LANG_ENGLISH);
        status_bar_add_notification(STATUS_BAR_NOTIFY_HEATPUMP_FAULT, msg);
    } else {
        status_bar_clear_notification(STATUS_BAR_NOTIFY_HEATPUMP_FAULT);
    }
}

// External temperature sensor outages -> notification bell, mirrored the same
// way (the notice is written by the sensor worker task).
static uint32_t s_ext_sensor_notice_rev = 0;
static lv_obj_t* s_ext_sensor_return_screen = nullptr;

// Runs on the LVGL task with the display lock held.
static void sync_ext_sensor_notice_bell(void)
{
    const uint32_t rev = ext_sensor_notice_revision();
    if (rev == s_ext_sensor_notice_rev) return;
    s_ext_sensor_notice_rev = rev;
    ext_sensor_notice_t n;
    if (ext_sensor_notice_get(&n)) {
        char msg[128];
        ext_sensor_notice_format(msg, sizeof(msg), &n, LANG_ENGLISH);
        status_bar_add_notification(STATUS_BAR_NOTIFY_EXT_SENSOR, msg);
    } else {
        status_bar_clear_notification(STATUS_BAR_NOTIFY_EXT_SENSOR);
    }
}

// Flag to track when to show main UI
static bool show_main_ui = false;

// Flag to track WiFi init completion (set by background task)
static volatile bool wifi_init_complete = false;

// Periodic update check timer
static lv_timer_t* update_check_timer = NULL;
#define UPDATE_CHECK_INTERVAL_MS (60 * 60 * 1000)  // 1 hour

// WiFi stability tracking
#define WIFI_UNSTABLE_THRESHOLD 3       // Number of disconnects to trigger "unstable" notification
#define WIFI_UNSTABLE_WINDOW_MS 300000  // 5 minute window to count disconnects
static uint32_t wifi_disconnect_times[WIFI_UNSTABLE_THRESHOLD] = {0};
static int wifi_disconnect_index = 0;

// Periodic heap monitor callback (detects memory leaks leading to crashes)
static void heap_monitor_cb(void* arg)
{
    size_t free_heap = esp_get_free_heap_size();
    size_t min_heap = esp_get_minimum_free_heap_size();
    ESP_LOGI(TAG, "HEAP: free=%lu min_ever=%lu",
             (unsigned long)free_heap, (unsigned long)min_heap);
    if (free_heap < 50000) {
        ESP_LOGW(TAG, "*** LOW HEAP WARNING: %lu bytes free ***", (unsigned long)free_heap);
    }
}

// Helper to show error message on current screen
static void show_error_message(const char* message)
{
    lv_obj_t* dialog = ui_dialog_create("Error", message);
    ui_dialog_add_action(dialog, i18n_get(STR_CLOSE), "error_dialog_close",
                         UI_DIALOG_ACTION_PRIMARY, ui_dialog_dismiss_cb);
}

// cJSON trees are hundreds of sub-512-byte nodes, which SPIRAM_MALLOC_ALWAYSINTERNAL
// would place in internal RAM. One 128-entry /api/events response drained it to
// ~23 bytes and starved lwIP (#247), so keep every cJSON allocation in PSRAM.
static void* cjson_psram_malloc(size_t size)
{
    void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(size);
}

static void cjson_free(void* p)
{
    heap_caps_free(p);
}

extern "C" void app_main(void)
{
    // First: the RS485 DE pin floats through reset with no external pull-down,
    // so pin it to receive before anything else can delay us.
    macon_master::drive_de_low_early();

    // Boot evidence (#459): read and arm the LP STORE15 reset marker before
    // anything else runs. Observation only; RAM until boot_evidence_record().
    boot_evidence_arm_marker();

    // Initialize log buffer first to capture boot logs
    log_buffer_init();

    cJSON_Hooks cjson_hooks = { cjson_psram_malloc, cjson_free };
    cJSON_InitHooks(&cjson_hooks);

    // Log reset reason (survives reboot - reads from hardware registers).
    // ESP-IDF folds several hardware watchdogs into ESP_RST_WDT; the raw ROM
    // code tells a startup stall (often a power blip) from a runtime hang.
    esp_reset_reason_t reset_reason = esp_reset_reason();
    const uint32_t raw_reset_reason = (uint32_t)esp_rom_get_reset_reason(0);
    const char* reason_str = "UNKNOWN";
    switch (reset_reason) {
        case ESP_RST_POWERON:  reason_str = "POWER_ON"; break;
        case ESP_RST_EXT:      reason_str = "EXTERNAL"; break;
        case ESP_RST_SW:       reason_str = "SOFTWARE"; break;
        case ESP_RST_PANIC:    reason_str = "PANIC (crash)"; break;
        case ESP_RST_INT_WDT:  reason_str = "INTERRUPT_WDT"; break;
        case ESP_RST_TASK_WDT: reason_str = "TASK_WDT"; break;
        case ESP_RST_WDT:      reason_str = "OTHER_WDT"; break;
        case ESP_RST_DEEPSLEEP:reason_str = "DEEP_SLEEP"; break;
        case ESP_RST_BROWNOUT: reason_str = "BROWNOUT"; break;
        case ESP_RST_SDIO:     reason_str = "SDIO"; break;
        case ESP_RST_USB:      reason_str = "USB"; break;
        case ESP_RST_JTAG:     reason_str = "JTAG"; break;
        case ESP_RST_EFUSE:    reason_str = "EFUSE_ERROR"; break;
        case ESP_RST_PWR_GLITCH: reason_str = "POWER_GLITCH"; break;
        case ESP_RST_CPU_LOCKUP: reason_str = "CPU_LOCKUP (crash)"; break;
        default: break;
    }
    ESP_LOGW(TAG, "========================================");
    ESP_LOGW(TAG, "RESET REASON: %s (%d), rst:0x%02lx%s", reason_str, (int)reset_reason,
             (unsigned long)raw_reset_reason,
             boot_stats_is_startup_stall(reset_reason, raw_reset_reason)
                 ? " - startup stalled, likely a power interruption" : "");
    ESP_LOGW(TAG, "Free heap: %lu bytes, min ever: %lu bytes",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)esp_get_minimum_free_heap_size());
    ESP_LOGW(TAG, "========================================");

    mclog::tagInfo(TAG, "Arctic Heat Pump Controller Starting...");

    // Mount the settings store. Never erases it: on a damaged or newer-format
    // partition the unit runs from a RAM copy or built-in defaults (#461).
    mclog::tagInfo(TAG, "Initializing NVS...");
    nvs_guard_init();

    // Initialize i18n (localization) system
    i18n_init();

    // Initialize I2C (required for IO expander and other peripherals)
    mclog::tagInfo(TAG, "Initializing I2C...");
    bsp_i2c_init();

    // Initialize IO expander (required for display control)
    mclog::tagInfo(TAG, "Initializing IO expander...");
    bsp_io_expander_init();

    // Reset touch panel.
    // Upstream BSP has no bsp_reset_tp(); replicate the vendored pulse exactly:
    // it drove IO-expander pins 4 and 5 low, waited 100 ms, then drove them high.
    // Those pins are BSP_LCD_EN (4) and BSP_TOUCH_EN (5), so this is an LCD+touch
    // rail power-cycle, not merely a touch enable.
    gpio_reset_pin(GPIO_NUM_23);
    bsp_feature_enable(BSP_FEATURE_LCD, false);
    bsp_feature_enable(BSP_FEATURE_TOUCH, false);
    vTaskDelay(pdMS_TO_TICKS(100));
    bsp_feature_enable(BSP_FEATURE_LCD, true);
    bsp_feature_enable(BSP_FEATURE_TOUCH, true);
    vTaskDelay(pdMS_TO_TICKS(100));

    // Initialize Tab5 BSP (display, touch, etc.)
    // NOTE: sw_rotate is disabled because it causes visible tearing during scrolling.
    // The PPA-accelerated rotation process isn't synchronized with VSync, resulting in
    // horizontal tear lines on animated content. Using native portrait mode (720x1280)
    // eliminates tearing. MADCTL hardware rotation was tested but ST7123 DSI panel
    // doesn't support it. If landscape is needed, re-enable sw_rotate and accept tearing.
    bsp_display_cfg_t display_cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_V_RES,
        .double_buffer = true,
        .flags = {
            .buff_dma = true,
            .buff_spiram = true,
            .sw_rotate = false,  // Disabled - causes tearing during scroll (see note above)
        }
    };
    display_cfg.lvgl_port_cfg.task_priority = 5;
    // LVGL 9.5's roller/label draw pipeline (layer-based draw descriptors +
    // lv_text_get_size_attributes) is noticeably deeper than 9.2's and overflows
    // the esp_lvgl_port default 7168-byte task stack when the enum-roller editor
    // opens, panicking taskLVGL with a "Stack protection fault". Give it headroom.
    display_cfg.lvgl_port_cfg.task_stack = 16384;
    
    lv_display_t* display = bsp_display_start_with_config(&display_cfg);
    if (display == NULL) {
        mclog::tagError(TAG, "Failed to initialize display!");
        return;
    }

    // Portrait mode - rotation has no effect with sw_rotate disabled
    lv_display_set_rotation(display, LV_DISPLAY_ROTATION_0);
    bsp_display_backlight_on();
    
    // Initialize display brightness from saved settings
    display_screen_init_brightness();

    mclog::tagInfo(TAG, "Display initialized: {}x{}", BSP_LCD_H_RES, BSP_LCD_V_RES);

    // Start the startup animation
    bsp_display_lock(0);
    display_idle_init();
    startup_anim_init(on_startup_complete);
    bsp_display_unlock();

    mclog::tagInfo(TAG, "Startup animation started");

    // Initialize time manager (NTP will start when WiFi connects)
    time_mgr_init();

    // Initialize location manager (seeds default location; applies automatic
    // timezone derived from the location when auto-mode is enabled).
    location_mgr_init();

    // Initialize app preferences (demo mode, temp units, etc.)
    app_prefs_init();

    // Initialize the persistent event log.
    event_log_init();

    // Initialize the persistent debug log: mounts the dbglog flash region and
    // loads the previous boot's log tail (available via GET /api/logs/persisted)
    // BEFORE anything else this boot can overwrite it. This is the run-up to any
    // wedge/crash from the prior boot. The background snapshot task is started
    // later, once the network stack is up.
    log_persist_init();
    crash_dump_report_at_boot();

    // Persistent boot/reset stats: count brownouts across reboots (NVS) and
    // drop a durable event-log entry when THIS boot was caused by a brownout,
    // so supply sags (e.g. the Tab5 running off the heat-pump RS485 rail) are
    // visible after the fact instead of only on the serial console. Requires
    // NVS, which was initialized above.
    boot_stats_init(reset_reason, raw_reset_reason);
    event_log_record_reset_reason(reset_reason, raw_reset_reason);
    // After the crash accounting and the reset event are persisted, so a
    // failing evidence write can't get in the way of crash recovery.
    boot_evidence_record(reset_reason, raw_reset_reason);

    // Settings memory (#461): record once per boot when the saved settings
    // didn't mount from flash. The event log lives on the history partition,
    // not NVS, so this survives the restart that ends RAM/Defaults mode.
    if (nvs_guard_mode() != NVS_STORE_FLASH) {
        event_log_record(EVENT_SETTINGS_MEMORY_DAMAGED,
                         event_settings_memory_pack(
                             static_cast<uint32_t>(nvs_guard_mode()),
                             static_cast<uint32_t>(nvs_guard_reason()),
                             nvs_guard_lost_count()));
    }

    // Note a firmware update (or rollback) in the event log. The first boot of
    // a freshly OTA'd image is still pending verification, so the other slot
    // holds the version it replaced; use that when NVS has none saved yet.
    {
        esp_app_desc_t prev_desc = {};
        const char* prev_hint = nullptr;
        if (ota_mgr_is_pending_verify()) {
            const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
            if (other && esp_ota_get_partition_description(other, &prev_desc) == ESP_OK) {
                prev_desc.version[sizeof(prev_desc.version) - 1] = '\0';
                prev_hint = prev_desc.version;
            }
        }
        event_log_record_firmware_change(esp_app_get_description()->version, prev_hint);
    }

    // Heat pump problems the user has not acknowledged yet (NVS), so the bell
    // shows them again after a reboot or firmware update.
    fault_notice_init();

    // Crash-loop recovery: if the device has crash-rebooted repeatedly, boot
    // into SAFE MODE and skip optional/risky subsystems (e.g. demo mode) so a
    // crashing optional path cannot hold the device in an unrecoverable loop.
    const bool safe_mode = boot_stats_in_safe_mode();
    if (safe_mode) {
        ESP_LOGE(TAG, "*** SAFE MODE active (%lu consecutive crash reboots) — "
                 "optional subsystems disabled this boot ***",
                 (unsigned long)boot_stats_panic_streak());
    }

    // Heat output & COP settings, and the external Modbus TCP sensor worker
    // (started only when a sensor uses it; not at all in safe mode). Before
    // the heat pump state is first decoded, which reads these settings.
    ext_temp::init(!safe_mode);

    // Initialize demo state or one of the two Macon/Tuya bus modes.
    //
    // Safe-mode policy: safe mode disables the OPTIONAL demo subsystem (the
    // crash-prone path) but never the bus, which is the device's core function.
    // A demo-configured unit that enters safe mode must NOT fall through to the
    // active bus master (a degraded demo unit must not start driving RS485), so
    // it runs a passive, no-I/O feed instead. A production (non-demo) unit runs
    // its bus integration normally even in safe mode.
    bool demo_wanted = false;
#if CONFIG_DEMO_MODE
    demo_wanted = app_prefs_is_demo_mode();
    if (demo_wanted && !safe_mode) {
        mclog::tagInfo(TAG, "Demo mode enabled - initializing demo state");
        arctic::initDemoState();
        arctic::startDemoSync();
    } else if (demo_wanted && safe_mode) {
        mclog::tagWarn(TAG, "SAFE MODE: demo suppressed and active bus NOT started on a demo device");
        arctic::initExternalFeed();
    } else
#endif
    {
#if CONFIG_ARCTIC_TUYA_LISTEN
        // Passive Tuya listen mode: RX-only decode of the existing bus.
        // The Tab5 stays silent on RS485.
        arctic::initExternalFeed();
        esp_err_t tuya_ret = tuya::listener_init();
        if (tuya_ret == ESP_OK) {
            tuya::listener_start();
            mclog::tagInfo(TAG, "Tuya passive listen mode started (RX-only)");
        } else {
            mclog::tagError(TAG, "Failed to init Tuya listener: {}", (int)tuya_ret);
        }
#elif CONFIG_ARCTIC_TUYA_MASTER
        // Active Tuya master mode: the Tab5 drives the bus (poll + setpoint
        // writes). Decoded telemetry feeds the same HeatPumpState the passive
        // listener uses. Requires the OEM controller to be disconnected;
        // macon_master::start() runs a bus-idle preflight and refuses to
        // transmit if another master is detected.
        arctic::initExternalFeed();
        esp_err_t master_init = macon_master::init();
        if (master_init == ESP_OK) {
            esp_err_t master_start = macon_master::start();
            if (master_start == ESP_OK) {
                mclog::tagInfo(TAG, "Tuya ACTIVE MASTER mode started");
            } else {
                mclog::tagError(TAG,
                    "Tuya master NOT activated (bus not idle?) - staying passive, no telemetry");
            }
        } else {
            mclog::tagError(TAG, "Failed to init Tuya master: {}", (int)master_init);
        }
#endif
    }

    // Fault capture (#429): PSRAM ring + store; flash work runs on the
    // telemetry recorder task started next.
    fault_capture::init();

    esp_err_t telemetry_ret = telemetry_history_init();
    if (telemetry_ret != ESP_OK) {
        mclog::tagError(TAG, "Failed to start telemetry history: {}",
                        (int)telemetry_ret);
    }

    // Initialize authentication manager
    auth_mgr_init();

    // Initialize TLS certificate manager (loads certs from NVS if available)
    tls_mgr_init();

    // Initialize OTA manager
    ota_mgr_init();
    ota_commit_init();

    // NOTE: ota_mgr_mark_valid() is NOT called here.  With rollback enabled,
    // new firmware boots in PENDING_VERIFY state.  The commit decision is
    // owned by ota_commit_eval(), driven from the main loop: the UI must come
    // up AND (on a commissioned device) the network must have been reachable
    // at least once this boot.  An image that crash-loops, or that boots but
    // cannot reach the network, is never committed and the bootloader rolls
    // back to the previous version.
    if (ota_mgr_is_pending_verify()) {
        ESP_LOGW(TAG, "*** First boot after OTA — firmware pending verification ***");
        ESP_LOGW(TAG, "*** Will mark valid once the UI is up and the network is reachable ***");
    }

#if CONFIG_ARCTIC_POISON_FIRMWARE
    // Deliberate fault injection, built only by the OTA rollback-validation job
    // (#252 T-02) and never by a release. Proves that an image which boots but
    // dies before commit is rolled back rather than bricking the device — the
    // failure mode a field device cannot recover from, having no serial console.
    //
    // Crashing is gated on this image actually being the unverified OTA copy.
    // That guard is what keeps the rig recoverable: there is no factory
    // partition on this device (only ota_0/ota_1), so USB recovery works by
    // writing the app plus a fresh ota_data_initial, which boots the slot as
    // already-valid. A poison image recovered that way therefore reports
    // non-pending, suppresses the abort and comes up normally, instead of
    // crash-looping with no rollback target.
    //
    // The state is read directly rather than via ota_mgr_is_pending_verify(),
    // which folds "query failed" into "not pending". For a safety guard that
    // fail-open behaviour is right, but the test must be able to tell a
    // suppressed poison from a confirmed one, so all three outcomes are
    // reported distinctly and CI accepts only POISON_ABORT_NOW.
    {
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        esp_err_t err = running ? esp_ota_get_state_partition(running, &st)
                                : ESP_ERR_NOT_FOUND;
        ESP_LOGW(TAG, "POISON_BUILD_ACTIVE partition=%s state=%d err=%d",
                 running ? running->label : "<none>", (int)st, (int)err);
        if (err == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
            // Paired with POISON_BUILD_ACTIVE above, this marker bounds the one
            // panic CI is allowed to see. Flush before aborting: the panic
            // handler reboots immediately and an unflushed marker would make a
            // real crash indistinguishable from the intended one.
            ESP_LOGE(TAG, "POISON_ABORT_NOW deliberate pre-commit crash for rollback validation");
            fflush(stdout);
            esp_rom_delay_us(200000);
            abort();
        }
        ESP_LOGW(TAG, "POISON_SUPPRESSED reason=%s",
                 (err != ESP_OK) ? "ota_state_query_failed" : "not_pending_verify");
    }
#endif

    // Start WiFi initialization in background task (runs parallel to animation)
    // Internal stack: wifi_init_task writes NVS.
    // With no settings store at all (#461) the network stays off this boot:
    // no Wi-Fi, so no web/API, Home Assistant or OTA. wifi_mgr_init() refuses
    // too, so the touchscreen can't start it either.
    if (!nvs_guard_has_store()) {
        mclog::tagWarn(TAG, "No settings store: network features off this boot");
        // Still start lwIP's tcpip thread (no Wi-Fi, no interface): without it
        // any lwIP call (net_diag's PCB sample from log_persist, sockets,
        // getaddrinfo) asserts "Invalid mbox" and panics, which boot-loops a
        // unit whose settings memory can't be used. With it they just fail.
        // If even that fails, net_diag skips its tcpip samples (the flag
        // stays clear) and nothing else here touches lwIP.
        const char* fx = nvs_guard_fixture();
        const bool fake_fail = fx != nullptr && strcmp(fx, "no_store_nonet") == 0;  // testfw
        esp_err_t nerr = fake_fail ? ESP_ERR_NO_MEM : esp_netif_init();
        if (nerr == ESP_OK) {
            net_diag_set_tcpip_ready();
        } else {
            mclog::tagError(TAG, "esp_netif_init failed: {}", esp_err_to_name(nerr));
        }
        wifi_init_complete = true;
    } else if (xTaskCreate(wifi_init_task, "wifi_init", 4096, NULL, 5, NULL) != pdPASS) {
        // Silent failure here means the device never joins WiFi and never says
        // why - the single most confusing way for this board to come up.
        ESP_LOGE(TAG, "Failed to create wifi_init task (largest free internal block=%u)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }

    // Start the WiFi health supervisor: recovers from prolonged connection loss
    // (reconnect, then reboot as a last resort). Passive while WiFi is healthy.
    if (nvs_guard_has_store()) wifi_supervisor_start();

    // Start the persistent debug-log task now that the network stack is up: it
    // periodically snapshots the log tail to flash and emits netdiag lines
    // (heap + lwIP TCP PCB counts) so a load-induced network wedge leaves a
    // durable trail across the reboot used to recover it.
    log_persist_start();

    // Start periodic heap monitor (every 60s) to detect memory leaks
    {
        esp_timer_handle_t heap_timer;
        const esp_timer_create_args_t heap_timer_args = {
            .callback = heap_monitor_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "heap_mon",
            .skip_unhandled_events = true,
        };
        esp_timer_create(&heap_timer_args, &heap_timer);
        esp_timer_start_periodic(heap_timer, 60 * 1000000ULL);  // 60 seconds
    }

    // Subscribe the main service loop to the Task Watchdog. With
    // CONFIG_ESP_TASK_WDT_PANIC=y a hung loop (or a starved idle task) now
    // triggers a recoverable reset instead of a silent hang. The 60s window is
    // generous; the loop below feeds it every iteration.
    esp_err_t twdt_add = esp_task_wdt_add(NULL);
    if (twdt_add != ESP_OK) {
        ESP_LOGW(TAG, "Failed to subscribe main loop to Task Watchdog: %s",
                 esp_err_to_name(twdt_add));
    }

    // Crash-loop health: clear the consecutive crash-reboot streak only after
    // the device has stayed up for a stability window (not merely reached the
    // UI). This is deliberately decoupled from OTA mark-valid: a firmware that
    // boots but then panics a minute later (e.g. in a background subsystem, the
    // signature of the outage this guards against) must accumulate its streak
    // and eventually trip safe mode, which an at-UI-creation clear would defeat.
    const int64_t boot_us = esp_timer_get_time();
    const int64_t HEALTH_WINDOW_US = 180LL * 1000000LL;  // 3 minutes
    bool health_marked = false;
    int64_t next_health_attempt_us = HEALTH_WINDOW_US;

    const int64_t COMMIT_EVAL_INTERVAL_US = 1000000LL;  // 1 s
    int64_t next_commit_eval_us = 0;

    // Main loop
    while (1) {
        esp_task_wdt_reset();

        // Update startup animation if running
        if (startup_anim_is_running()) {
            bsp_display_lock(0);
            startup_anim_update();
            bsp_display_unlock();
        }
        
        // Check if we should show the main UI after animation completes
        if (show_main_ui) {
            bsp_display_lock(0);
            create_ui();
            startup_anim_release();
            bsp_display_unlock();
            mclog::tagInfo(TAG, "UI Created");
            show_main_ui = false;  // Only create once

            // Display init succeeded, LVGL is running, the UI rendered, the
            // heat-pump integration started and the event log is up. That is
            // one of the commit criteria — NOT the commit itself.
            //
            // The commit decision deliberately does not live in this block.
            // This block runs exactly once, about a second into boot, whereas
            // association and DHCP typically land several seconds later. A
            // commit check here would observe "no network", never re-run, and
            // leave every OTA'd unit uncommitted until it rolled itself back.
            // ota_commit_eval() below re-evaluates until the criteria are met.
            ota_commit_note_ui_ready();
        }

        // Decide whether this firmware has earned the right to commit itself.
        // See ota_commit.h — a commissioned device must have been reachable at
        // least once this boot, so an image that boots and renders but has
        // broken networking is rolled back instead of stranding the device.
        // Throttled: the loop runs at ~100 Hz and the evaluation reads the OTA
        // partition state.
        if (esp_timer_get_time() >= next_commit_eval_us) {
            next_commit_eval_us = esp_timer_get_time() + COMMIT_EVAL_INTERVAL_US;
            ota_commit_eval();
            // Persist a learned Thermux ROM ID; the sensor worker's PSRAM
            // stack can't write flash itself.
            ext_temp::service();
        }

        // Once the device has run for the stability window, declare it healthy
        // and clear the crash streak. On a (rare) NVS persist failure, retry at
        // a coarse cadence rather than hammering NVS every loop iteration.
        if (!health_marked) {
            int64_t uptime_us = esp_timer_get_time() - boot_us;
            if (uptime_us >= next_health_attempt_us) {
                if (boot_stats_note_healthy()) {
                    health_marked = true;
                } else {
                    next_health_attempt_us = uptime_us + 5LL * 1000000LL;  // retry in 5s
                }
            }
        }
        
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void on_startup_complete(void)
{
    mclog::tagInfo(TAG, "Startup animation complete");
    show_main_ui = true;
}

void create_ui(void)
{
    // Get the active screen and save reference
    lv_obj_t* scr = lv_scr_act();
    main_screen = scr;
    
    // Set background color
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x1a1a2e), LV_PART_MAIN);
    
    // Create status bar at the top (time + WiFi icon)
    status_bar_config_t bar_config = {
        .parent = scr,
        .on_wifi_click = on_status_bar_wifi_click,
        .on_time_click = NULL,  // Time click disabled - use Settings > Time instead
        .on_settings_click = on_status_bar_settings_click,
        .on_notify_item_click = on_status_bar_notify_item_click,
    };
    status_bar_create(&bar_config);
    settings_memory_ui_set_wifi_handler(on_status_bar_wifi_click);
    
    // Start the status-bar weather service. The periodic timer and the
    // on-WiFi-connect trigger (see the WIFI_MGR_STATE_CONNECTED handler) drive
    // the actual fetches; this just arms the refresh timer.
    weather_service_init();
    
    // Build the single-screen tab shell (Home / Status / Control / Events) with
    // the persistent top status bar already in place and the persistent bottom
    // nav bar. Home is shown initially.
    tab_shell_create(scr);
    
    // WiFi init happens in background task, just update status bar when ready
    if (wifi_init_complete && wifi_mgr_get_state() == WIFI_MGR_STATE_CONNECTED) {
        status_bar_set_wifi_state(true, wifi_mgr_get_connected_ssid());
    }

    // Surface a brownout warning in the notification bell. The brownout counter
    // is persisted in NVS (boot_stats), so a supply sag survives the reboot it
    // causes and stays visible until the user acknowledges it (which clears the
    // counter). Called with the display lock already held by the caller.
    uint32_t brownouts = boot_stats_brownout_count();
    if (brownouts > 0) {
        char msg[64];
        char count[12];
        snprintf(msg, sizeof(msg), "Brownout detected (%lu) - check power supply",
                 (unsigned long)brownouts);
        snprintf(count, sizeof(count), "%lu", (unsigned long)brownouts);
        status_bar_add_notification_detail(STATUS_BAR_NOTIFY_BROWNOUT, msg, count);
    }

    // Heat pump problems: show any restored from NVS now, then keep the bell in
    // step with new faults and with acknowledgements made from the web UI.
    sync_fault_notice_bell();
    sync_ext_sensor_notice_bell();
    lv_timer_create([](lv_timer_t* t) {
        (void)t;
        sync_fault_notice_bell();
        sync_ext_sensor_notice_bell();
    }, 1000, NULL);

    ui_watch_start();
}

// ============================================================================
// WiFi Screen Integration
// ============================================================================

// Pending credentials to save on successful connection
static char pending_ssid[33] = {};
static char pending_password[65] = {};

// Callback when scan completes (runs in sys_evt task - use ESP_LOGI to avoid stack overflow)
static void on_scan_done(const wifi_mgr_ap_info_t* ap_list, uint16_t count)
{
    ESP_LOGI(TAG, "Scan complete, found %d networks", count);
    
    // Convert to settings_screen format
    settings_wifi_network_t* networks = new settings_wifi_network_t[count];
    for (uint16_t i = 0; i < count; i++) {
        strncpy(networks[i].ssid, ap_list[i].ssid, sizeof(networks[i].ssid) - 1);
        networks[i].rssi = ap_list[i].rssi;
        networks[i].authmode = ap_list[i].authmode;
    }
    
    // Update WiFi screen if visible.
    // Skip when mock mode is active: a test has injected fake networks and a
    // real scan completing here would clobber them (device-test race, #wifi-mock).
    bsp_display_lock(0);
    if (wifi_screen_is_visible() && !wifi_screen_is_mock_mode()) {
        wifi_screen_set_scanning(false);
        wifi_screen_update_networks(networks, count);
    }
    bsp_display_unlock();
    
    delete[] networks;
}

// Callback when connection state changes (runs in sys_evt task - use ESP_LOGI)
static void on_wifi_state_changed(wifi_mgr_state_t state, const char* ssid)
{
    bsp_display_lock(0);
    
    switch (state) {
        case WIFI_MGR_STATE_CONNECTING:
            ESP_LOGI(TAG, "WiFi connecting...");
            status_bar_set_wifi_connecting(true);
            // Immediate feedback on the WiFi screen (if open) that an attempt
            // is underway. ssid isn't passed for CONNECTING, so use the target
            // we just initiated the connection to.
            if (wifi_screen_is_visible()) {
                wifi_screen_show_connecting(pending_ssid[0] ? pending_ssid : NULL);
            }
            break;
            
        case WIFI_MGR_STATE_CONNECTED: {
            ESP_LOGI(TAG, "WiFi connected to '%s'", ssid ? ssid : "?");
            char ip[16] = {};
            wifi_mgr_get_ip_addr(ip, sizeof(ip));
            settings_menu_update_wifi_status(true, ssid);
            status_bar_set_wifi_state(true, ssid);
            // The WiFi screen may be open directly from the status-bar icon
            // (which bypasses settings_menu's sub-screen tracking), so refresh
            // it directly whenever it's visible rather than relying solely on
            // settings_menu forwarding. Fixes the connected card not appearing
            // after a live connect until the screen is exited and reopened.
            if (wifi_screen_is_visible()) {
                wifi_screen_update_connection(true, ssid, ip);
            }
            // Save credentials on successful connection
            if (pending_ssid[0] != '\0') {
                wifi_mgr_save_credentials(pending_ssid, pending_password);
                pending_ssid[0] = '\0';
                pending_password[0] = '\0';
            }
            // Start periodic firmware update checks (if not already running)
            if (!update_check_timer) {
                // Check immediately on first connect
                firmware_screen_check_for_updates_async(on_update_check_complete);
                // Then check periodically
                update_check_timer = lv_timer_create([](lv_timer_t* t) {
                    (void)t;
                    if (wifi_mgr_get_state() == WIFI_MGR_STATE_CONNECTED) {
                        ESP_LOGI("main", "Periodic firmware update check...");
                        firmware_screen_check_for_updates_async(on_update_check_complete);
                    }
                }, UPDATE_CHECK_INTERVAL_MS, NULL);
            }
            // Clear WiFi unstable notification since we're connected now
            // (but keep tracking - it will reappear if we keep disconnecting)

            // Refresh the status-bar weather now that we have connectivity.
            weather_service_refresh();
            break;
        }
            
        case WIFI_MGR_STATE_DISCONNECTED: {
            ESP_LOGI(TAG, "WiFi disconnected");
            settings_menu_update_wifi_status(false, NULL);
            status_bar_set_wifi_state(false, NULL);
            if (wifi_screen_is_visible()) {
                wifi_screen_update_connection(false, NULL, NULL);
            }
            
            // Track disconnect for instability detection (a roam's deliberate
            // disconnect isn't instability)
            uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);  // Current time in ms
            if (wifi_roam_in_progress()) {
                break;
            }
            wifi_disconnect_times[wifi_disconnect_index] = now;
            wifi_disconnect_index = (wifi_disconnect_index + 1) % WIFI_UNSTABLE_THRESHOLD;
            
            // Count disconnects within the time window
            int recent_disconnects = 0;
            for (int i = 0; i < WIFI_UNSTABLE_THRESHOLD; i++) {
                if (wifi_disconnect_times[i] > 0 && 
                    (now - wifi_disconnect_times[i]) < WIFI_UNSTABLE_WINDOW_MS) {
                    recent_disconnects++;
                }
            }
            
            // Show notification if WiFi is unstable
            if (recent_disconnects >= WIFI_UNSTABLE_THRESHOLD) {
                ESP_LOGW(TAG, "WiFi unstable: %d disconnects in last %d seconds", 
                         recent_disconnects, WIFI_UNSTABLE_WINDOW_MS / 1000);
                bsp_display_lock(0);
                status_bar_add_notification(STATUS_BAR_NOTIFY_WIFI_UNSTABLE, 
                    "WiFi unstable - frequent disconnects");
                bsp_display_unlock();
            }
            break;
        }
            
        case WIFI_MGR_STATE_ERROR:
            ESP_LOGE(TAG, "WiFi error");
            show_error_message("Connection failed.\nPlease check password and try again.");
            status_bar_set_wifi_state(false, NULL);
            // Clear the "connecting" indicator on the WiFi screen so it doesn't
            // hang after a failed attempt (e.g. wrong password).
            if (wifi_screen_is_visible()) {
                wifi_screen_update_connection(false, NULL, NULL);
            }
            // Clear pending credentials on error
            pending_ssid[0] = '\0';
            pending_password[0] = '\0';
            break;
            
        default:
            break;
    }
    
    bsp_display_unlock();
}

static void on_status_bar_wifi_click(void)
{
    if (nvs_guard_show_no_store()) {
        // No settings store (#461): WiFi is off this boot; explain instead.
        bsp_display_lock(0);
        settings_memory_ui_show_dialog();
        bsp_display_unlock();
        return;
    }
    mclog::tagInfo(TAG, "Status bar WiFi clicked - opening WiFi settings directly");
    
    // WiFi manager is initialized at startup, but check just in case
    if (!wifi_mgr_is_initialized()) {
        mclog::tagWarn(TAG, "WiFi not initialized, initializing now...");
        if (!wifi_mgr_init()) {
            mclog::tagError(TAG, "Failed to initialize WiFi!");
        }
    }
    
    // Open WiFi screen directly from the status bar.
    bsp_display_lock(0);
    wifi_screen_config_t wifi_cfg = {
        .on_wifi_scan = on_wifi_scan,
        .on_wifi_connect = on_wifi_connect,
        .on_wifi_disconnect = on_wifi_disconnect,
        .on_back = on_wifi_screen_close,
        .use_instant_transition = true,
    };
    wifi_screen_create(&wifi_cfg);
    bsp_display_unlock();
}

static void on_wifi_connect(const char* ssid, const char* password)
{
    mclog::tagInfo(TAG, "WiFi connect requested: SSID='{}'", ssid);
    
    if (!wifi_mgr_is_initialized()) {
        show_error_message("WiFi not initialized.\nPlease try again.");
        return;
    }
    
    // Save credentials to be persisted on successful connection
    strncpy(pending_ssid, ssid, sizeof(pending_ssid) - 1);
    strncpy(pending_password, password ? password : "", sizeof(pending_password) - 1);
    
    if (!wifi_mgr_connect(ssid, password, on_wifi_state_changed)) {
        show_error_message("Failed to start connection.\nPlease try again.");
    }
}

static void on_wifi_scan(void)
{
    mclog::tagInfo(TAG, "WiFi scan requested");
    
    if (!wifi_mgr_is_initialized()) {
        mclog::tagInfo(TAG, "Initializing WiFi manager for scan...");
        if (!wifi_mgr_init()) {
            wifi_screen_set_scanning(false);
            return;
        }
    }
    
    wifi_screen_set_scanning(true);
    
    if (!wifi_mgr_start_scan(on_scan_done)) {
        wifi_screen_set_scanning(false);
    }
}

static void on_wifi_disconnect(void)
{
    mclog::tagInfo(TAG, "WiFi disconnect requested");
    
    if (wifi_mgr_is_initialized()) {
        wifi_mgr_disconnect();
    }
}

// Settings screen callbacks
static void on_status_bar_settings_click(void)
{
    mclog::tagInfo(TAG, "Status bar settings clicked");
    
    // Ensure WiFi is initialized
    if (!wifi_mgr_is_initialized()) {
        mclog::tagWarn(TAG, "WiFi not initialized, initializing now...");
        wifi_mgr_init();
    }
    
    bsp_display_lock(0);
    settings_menu_config_t config = {
        .on_close = on_settings_close,
        .on_wifi_scan = on_wifi_scan,
        .on_wifi_connect = on_wifi_connect,
        .on_wifi_disconnect = on_wifi_disconnect,
        .on_check_updates = nullptr,
        .on_update_firmware = nullptr,
    };
    settings_menu_create(&config);
    bsp_display_unlock();
}

static void on_settings_close(void)
{
    mclog::tagInfo(TAG, "Settings screen closed");
    
    bsp_display_lock(0);
    
    // Return immediately; auto_del deletes the settings menu screen.
    if (main_screen) {
        lv_screen_load_anim(main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
    }
    
    // Mark settings as closed (screen will be auto-deleted by LVGL)
    settings_menu_close();
    
    bsp_display_unlock();
}

// Called when WiFi screen (opened from status bar) back button is pressed
// Note: wifi_screen_close() is called by the WiFi screen's back_btn_cb after this returns
static void on_wifi_screen_close(void)
{
    mclog::tagInfo(TAG, "WiFi screen closed (from status bar)");
    
    // Return immediately; auto_del deletes the WiFi screen.
    if (main_screen) {
        lv_screen_load_anim(main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
    }
}

// Notification item clicked - handle based on type
static void on_status_bar_notify_item_click(status_bar_notify_type_t type)
{
    mclog::tagInfo(TAG, "Notification item clicked: type={}", (int)type);
    
    // Clear the notification that was clicked
    bsp_display_lock(0);
    status_bar_clear_notification(type);
    bsp_display_unlock();
    
    // Handle specific actions based on type
    switch (type) {
        case STATUS_BAR_NOTIFY_FIRMWARE_UPDATE: {
            // Open firmware screen directly from the notification.
            bsp_display_lock(0);
            firmware_screen_config_t fw_cfg = {
                .on_back = []() {
                    extern lv_obj_t* main_screen;
                    if (main_screen) {
                        lv_screen_load_anim(main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true);
                    }
                    firmware_screen_close();
                },
            };
            firmware_screen_create(&fw_cfg);
            bsp_display_unlock();
            break;
        }
        
        case STATUS_BAR_NOTIFY_WIFI_UNSTABLE:
            // Open WiFi screen - user might want to switch networks
            on_status_bar_wifi_click();
            // Reset the disconnect tracking since user acknowledged
            for (int i = 0; i < WIFI_UNSTABLE_THRESHOLD; i++) {
                wifi_disconnect_times[i] = 0;
            }
            break;
        
        case STATUS_BAR_NOTIFY_LOW_BATTERY:
            // Just clear (already done above) - no additional action
            break;

        case STATUS_BAR_NOTIFY_BROWNOUT:
            // Acknowledge the power warning: clear the persistent brownout
            // counter so it does not re-raise on the next boot. (RAM
            // notification already cleared above.)
            boot_stats_clear();
            break;

        case STATUS_BAR_NOTIFY_HEATPUMP_FAULT: {
            // Acknowledge the problems (also forgets the saved copy) and show
            // History › Faults, which has the details and the history.
            fault_notice_clear();
            s_fault_notice_rev = fault_notice_revision();
            bsp_display_lock(0);
            app_navigation_return_home();
            history_tab_open(HISTORY_SEG_FAULTS);
            bsp_display_unlock();
            break;
        }

        case STATUS_BAR_NOTIFY_EXT_SENSOR: {
            // Acknowledge and show the sensor settings, which have each
            // sensor's live status.
            ext_sensor_notice_clear();
            s_ext_sensor_notice_rev = ext_sensor_notice_revision();
            bsp_display_lock(0);
            if (!perf_screen_is_visible()) {
                s_ext_sensor_return_screen = lv_scr_act();
                perf_screen_config_t perf_cfg = {
                    .on_back = []() {
                        if (s_ext_sensor_return_screen) {
                            lv_screen_load_anim(s_ext_sensor_return_screen, LV_SCR_LOAD_ANIM_NONE,
                                                0, 0, true);
                            s_ext_sensor_return_screen = nullptr;
                        }
                    },
                };
                perf_screen_create(&perf_cfg);
            }
            bsp_display_unlock();
            break;
        }

        default:
            mclog::tagWarn(TAG, "Unknown notification type: {}", (int)type);
            break;
    }
}

// Callback when background update check completes
static void on_update_check_complete(bool update_available, const char* new_version)
{
    if (update_available) {
        mclog::tagInfo(TAG, "Firmware update available: {}", new_version ? new_version : "?");
    } else {
        mclog::tagInfo(TAG, "Firmware is up to date");
    }
    // Shared helper keeps the auto/manual/mock badge logic in one place (issue #145).
    bsp_display_lock(0);
    firmware_screen_apply_update_notification(update_available, new_version);
    bsp_display_unlock();
}

// Background task to initialize WiFi during startup animation
static void wifi_init_task(void* param)
{
    (void)param;
    
    mclog::tagInfo(TAG, "[BG] Starting WiFi initialization...");
    
    // Initialize WiFi manager (this takes ~4 seconds)
    if (!wifi_mgr_init()) {
        mclog::tagError(TAG, "[BG] Failed to initialize WiFi manager");
        wifi_init_complete = true;
        vTaskDelete(NULL);
        return;
    }
    
    mclog::tagInfo(TAG, "[BG] WiFi manager initialized");
    
    // Check if we have saved credentials to auto-connect
    if (wifi_mgr_has_saved_credentials()) {
        char ssid[33];
        char password[65];
        
        if (wifi_mgr_load_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
            mclog::tagInfo(TAG, "[BG] Auto-connecting to: {}", ssid);
            
            // Store as pending for state callback
            strncpy(pending_ssid, ssid, sizeof(pending_ssid) - 1);
            strncpy(pending_password, password, sizeof(pending_password) - 1);
            
            // Connect (callback will update UI when connected)
            wifi_mgr_connect(ssid, password, on_wifi_state_changed);
        }
    } else {
        mclog::tagInfo(TAG, "[BG] No saved credentials - WiFi ready for manual config");
    }
    
    wifi_init_complete = true;
    mclog::tagInfo(TAG, "[BG] WiFi init task complete");
    
    vTaskDelete(NULL);
}
