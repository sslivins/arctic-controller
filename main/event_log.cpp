/*
 * Arctic Heat Pump Controller
 * Event Log Implementation - RAM ring backed by a raw-flash journal
 */

#include "sdkconfig.h"
#include "event_log.h"
#include "boot_stats.h"
#include "history_storage.h"
#include "task_report.h"
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>
#include <time.h>
#include <esp_attr.h>
#include <nvs.h>
#include <stdio.h>

static const char* TAG = "event_log";

// Version that ran last boot, for EVENT_FIRMWARE_UPDATED.
#define FW_NVS_NAMESPACE "event_log"
#define FW_NVS_KEY       "fw_version"

EXT_RAM_BSS_ATTR static event_entry_t s_buffer[EVENT_LOG_MAX_ENTRIES];
EXT_RAM_BSS_ATTR static uint32_t s_event_ids[EVENT_LOG_MAX_ENTRIES];
static int s_head = 0;
static int s_count = 0;
static uint32_t s_next_event_id = 1;
static uint32_t s_boot_id = 0;
static uint32_t s_revision = 0;
static SemaphoreHandle_t s_mutex = nullptr;
static bool s_storage_ready = false;

static uint64_t get_uptime_ms(void) {
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static uint32_t get_unix_timestamp(void) {
    time_t now;
    time(&now);
    return now < 1704067200 ? 0 : (uint32_t)now;
}

static void compact_locked(void) {
    if (!s_storage_ready) return;
    esp_err_t err = history_storage_replace_events(
        s_buffer, s_event_ids, EVENT_LOG_MAX_ENTRIES, s_head, s_count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to compact event journal: %s", esp_err_to_name(err));
    }
}

static const char* s_event_names[] = {
    "system_start",
    "power_on",
    "power_off",
    "mode_changed",
    "setpoint_changed",
    "compressor_on",
    "compressor_off",
    "fan_on",
    "fan_off",
    "pump_on",
    "pump_off",
    "aux_heater_on",
    "aux_heater_off",
    "defrost_start",
    "defrost_end",
    "error_appeared",
    "error_cleared",
    "connected",
    "disconnected",
    "brownout_reset",
    "application_crash",
    "watchdog_reset",
    "network_unreachable",
    "network_recovered",
    "web_server_down",
    "web_server_recovered",
    "wifi_lost",
    "wifi_restored",
    "wifi_unstable",
    "wifi_roamed",
    "firmware_updated",
    "https_fallback",
    "ext_sensor_lost",
    "ext_sensor_restored",
    "param_changed",
    "fault_capture_suppressed",
    "settings_memory_damaged",
    "settings_backup_downloaded",
};

static_assert(sizeof(s_event_names) / sizeof(s_event_names[0]) == EVENT_TYPE_COUNT,
               "s_event_names must match EVENT_TYPE_COUNT");

static const char* s_category_names[] = {
    "problems",
    "equipment",
    "changes",
    "system",
};

static_assert(sizeof(s_category_names) / sizeof(s_category_names[0]) == EVENT_CATEGORY_COUNT,
               "s_category_names must match EVENT_CATEGORY_COUNT");

void event_log_init(void) {
    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
        task_report_register_lock("event log", s_mutex);
    }
    if (s_mutex == nullptr) {
        ESP_LOGE(TAG, "Failed to create event-log mutex");
        return;
    }

    s_head = 0;
    s_count = 0;
    s_next_event_id = 1;
    s_revision = 0;
    do {
        s_boot_id = esp_random();
    } while (s_boot_id == 0);
    memset(s_buffer, 0, sizeof(s_buffer));
    memset(s_event_ids, 0, sizeof(s_event_ids));

    esp_err_t err = history_storage_init();
    if (err == ESP_OK) {
        size_t restored = 0;
        err = history_storage_load_events(
            s_buffer, s_event_ids, EVENT_LOG_MAX_ENTRIES,
            &restored, &s_next_event_id);
        if (err == ESP_OK) {
            s_count = (int)restored;
            s_head = s_count % EVENT_LOG_MAX_ENTRIES;
            s_storage_ready = true;
        }
    }
    if (err != ESP_OK) {
        s_storage_ready = false;
        ESP_LOGE(TAG, "Event persistence unavailable: %s", esp_err_to_name(err));
    }

    int restored_count = s_count;
    event_log_record(EVENT_SYSTEM_START, 0);
    ESP_LOGI(TAG, "Event log initialized (%d entry capacity, %d restored)",
             EVENT_LOG_MAX_ENTRIES, restored_count);
}

void event_log_record(event_type_t type, uint32_t payload) {
    if (s_mutex == nullptr) {
        ESP_LOGE(TAG, "Cannot record event before initialization");
        return;
    }
    if (type >= EVENT_TYPE_COUNT) {
        ESP_LOGW(TAG, "Ignoring invalid event type %d", (int)type);
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    const int index = s_head;
    event_entry_t* entry = &s_buffer[index];
    entry->timestamp = get_unix_timestamp();
    entry->boot_id = s_boot_id;
    entry->uptime_ms = get_uptime_ms();
    entry->type = type;
    entry->payload = payload;

    uint32_t event_id = s_next_event_id++;
    if (s_next_event_id == 0) s_next_event_id = 1;
    s_event_ids[index] = event_id;

    s_head = (s_head + 1) % EVENT_LOG_MAX_ENTRIES;
    if (s_count < EVENT_LOG_MAX_ENTRIES) s_count++;
    s_revision++;

    if (s_storage_ready) {
        esp_err_t err = history_storage_append_event(event_id, entry);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Journal append failed (%s); compacting",
                     esp_err_to_name(err));
            compact_locked();
        }
    }

    xSemaphoreGive(s_mutex);

    if (payload != 0) {
        ESP_LOGI(TAG, "Event: %s (payload: 0x%08lx)",
                 event_type_name(type), (unsigned long)payload);
    } else {
        ESP_LOGI(TAG, "Event: %s", event_type_name(type));
    }
}

void event_log_record_reset_reason(esp_reset_reason_t reason, uint32_t raw_reason) {
    switch (reason) {
        case ESP_RST_BROWNOUT:
            event_log_record(EVENT_BROWNOUT_RESET, 0);
            break;
        case ESP_RST_PANIC:
        case ESP_RST_CPU_LOCKUP:
            event_log_record(EVENT_APPLICATION_CRASH, 0);
            break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            event_log_record(EVENT_WATCHDOG_RESET,
                             ((raw_reason & 0xFF) << 8) | (uint32_t)reason);
            break;
        default:
            break;
    }
}

bool event_log_record_firmware_change(const char* running_version, const char* previous_hint) {
    if (running_version == nullptr || running_version[0] == '\0') return false;

    nvs_handle_t nvs;
    if (nvs_open(FW_NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGW(TAG, "Cannot open NVS to track the firmware version");
        return false;
    }
    char saved[40] = "";
    size_t len = sizeof(saved);
    esp_err_t err = nvs_get_str(nvs, FW_NVS_KEY, saved, &len);
    const char* previous = nullptr;
    if (err == ESP_OK) {
        previous = saved;
    } else if (err == ESP_ERR_NVS_NOT_FOUND && previous_hint != nullptr && previous_hint[0] != '\0') {
        previous = previous_hint;
    }

    bool recorded = false;
    if (previous != nullptr && strcmp(previous, running_version) != 0) {
        ESP_LOGI(TAG, "Firmware changed: %s -> %s", previous, running_version);
        event_log_record(EVENT_FIRMWARE_UPDATED,
                         ((uint32_t)event_firmware_version_pack(previous) << 16) |
                             event_firmware_version_pack(running_version));
        recorded = true;
    }
    if (err != ESP_OK || strcmp(saved, running_version) != 0) {
        err = nvs_set_str(nvs, FW_NVS_KEY, running_version);
        if (err == ESP_OK) err = nvs_commit(nvs);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to save firmware version: %s", esp_err_to_name(err));
        }
    }
    nvs_close(nvs);
    return recorded;
}

uint16_t event_firmware_version_pack(const char* version) {
    if (version == nullptr) return 0;
    if (*version == 'v' || *version == 'V') ++version;
    if (*version < '0' || *version > '9') return 0;
    unsigned major = 0, minor = 0, patch = 0;
    if (sscanf(version, "%u.%u.%u", &major, &minor, &patch) != 3) return 0;
    if (major > 15 || minor > 31 || patch > 127) return 0;
    return (uint16_t)((major << 12) | (minor << 7) | patch);
}

bool event_firmware_version_format(uint16_t packed, char* buf, size_t size) {
    if (buf == nullptr || size == 0) return false;
    if (packed == 0) {
        snprintf(buf, size, "?");
        return false;
    }
    snprintf(buf, size, "%u.%u.%u", (unsigned)(packed >> 12), (unsigned)((packed >> 7) & 0x1F),
             (unsigned)(packed & 0x7F));
    return true;
}

int event_log_count(void) {
    if (s_mutex == nullptr) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int count = s_count;
    xSemaphoreGive(s_mutex);
    return count;
}

int event_log_get(event_entry_t* out, int max_out, int offset) {
    if (s_mutex == nullptr || out == nullptr || max_out <= 0 || offset < 0) return 0;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int available = s_count - offset;
    if (available <= 0) {
        xSemaphoreGive(s_mutex);
        return 0;
    }

    int to_copy = available < max_out ? available : max_out;
    for (int i = 0; i < to_copy; i++) {
        int idx = (s_head - 1 - offset - i + EVENT_LOG_MAX_ENTRIES * 2) %
                  EVENT_LOG_MAX_ENTRIES;
        out[i] = s_buffer[idx];
    }
    xSemaphoreGive(s_mutex);
    return to_copy;
}

uint32_t event_log_revision(void) {
    if (s_mutex == nullptr) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t revision = s_revision;
    xSemaphoreGive(s_mutex);
    return revision;
}

uint32_t event_log_current_boot_id(void) {
    return s_boot_id;
}

void event_log_time_synced(const struct timeval* synced_time) {
    if (s_mutex == nullptr || synced_time == nullptr) return;

    uint64_t uptime_ms = get_uptime_ms();
    int64_t sync_ms = ((int64_t)synced_time->tv_sec * 1000) +
                      (synced_time->tv_usec / 1000);
    int64_t boot_epoch_ms = sync_ms - (int64_t)uptime_ms;
    int updated = 0;
    bool compact = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count; i++) {
        int idx = (s_head - 1 - i + EVENT_LOG_MAX_ENTRIES * 2) %
                  EVENT_LOG_MAX_ENTRIES;
        event_entry_t* entry = &s_buffer[idx];
        if (entry->boot_id != s_boot_id || entry->timestamp != 0) continue;

        int64_t event_epoch_ms = boot_epoch_ms + (int64_t)entry->uptime_ms;
        if (event_epoch_ms < 1704067200000LL) continue;

        entry->timestamp = (uint32_t)(event_epoch_ms / 1000);
        updated++;
        if (s_storage_ready && !compact) {
            esp_err_t err = history_storage_append_event(s_event_ids[idx], entry);
            if (err != ESP_OK) compact = true;
        }
    }
    if (compact) compact_locked();
    if (updated > 0) s_revision++;
    xSemaphoreGive(s_mutex);

    if (updated > 0) {
        ESP_LOGI(TAG, "Backfilled and persisted timestamps for %d event(s)", updated);
    }
}

void event_log_clear(void) {
    if (s_mutex == nullptr) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_head = 0;
    s_count = 0;
    memset(s_buffer, 0, sizeof(s_buffer));
    memset(s_event_ids, 0, sizeof(s_event_ids));
    s_revision++;
    compact_locked();
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Event log cleared");
}

#ifdef CONFIG_TEST_ENDPOINTS
void event_log_seed_for_test(const event_entry_t* entries, int count) {
    if (s_mutex == nullptr || entries == nullptr || count < 0) return;
    // Oldest first; only the newest EVENT_LOG_MAX_ENTRIES fit.
    if (count > EVENT_LOG_MAX_ENTRIES) {
        entries += count - EVENT_LOG_MAX_ENTRIES;
        count = EVENT_LOG_MAX_ENTRIES;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(s_buffer, 0, sizeof(s_buffer));
    memset(s_event_ids, 0, sizeof(s_event_ids));
    for (int i = 0; i < count; i++) {
        s_buffer[i] = entries[i];
        s_event_ids[i] = s_next_event_id++;
        if (s_next_event_id == 0) s_next_event_id = 1;
    }
    s_count = count;
    s_head = count % EVENT_LOG_MAX_ENTRIES;
    s_revision++;
    compact_locked();
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Event log seeded with %d entries", count);
}
#endif

void event_log_prepare_factory_reset(void) {
    if (s_mutex == nullptr) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_storage_ready = false;
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Event persistence disabled for factory reset");
}

const char* event_type_name(event_type_t type) {
    if (type >= EVENT_TYPE_COUNT) return "unknown";
    return s_event_names[type];
}

event_category_t event_type_category(event_type_t type) {
    switch (type) {
        case EVENT_ERROR_APPEARED:
        case EVENT_ERROR_CLEARED:
        case EVENT_DISCONNECTED:
        case EVENT_BROWNOUT_RESET:
        case EVENT_APPLICATION_CRASH:
        case EVENT_WATCHDOG_RESET:
        case EVENT_NETWORK_UNREACHABLE:
        case EVENT_NETWORK_RECOVERED:
        case EVENT_WEB_SERVER_DOWN:
        case EVENT_WEB_SERVER_RECOVERED:
        case EVENT_WIFI_LOST:
        case EVENT_WIFI_RESTORED:
        case EVENT_WIFI_UNSTABLE:
        case EVENT_HTTPS_FALLBACK:
        case EVENT_EXT_SENSOR_LOST:
        case EVENT_EXT_SENSOR_RESTORED:
        case EVENT_SETTINGS_MEMORY_DAMAGED:
            return EVENT_CATEGORY_PROBLEMS;

        case EVENT_COMPRESSOR_ON:
        case EVENT_COMPRESSOR_OFF:
        case EVENT_FAN_ON:
        case EVENT_FAN_OFF:
        case EVENT_PUMP_ON:
        case EVENT_PUMP_OFF:
        case EVENT_AUX_HEATER_ON:
        case EVENT_AUX_HEATER_OFF:
        case EVENT_DEFROST_START:
        case EVENT_DEFROST_END:
            return EVENT_CATEGORY_EQUIPMENT;

        case EVENT_POWER_ON:
        case EVENT_POWER_OFF:
        case EVENT_MODE_CHANGED:
        case EVENT_SETPOINT_CHANGED:
        case EVENT_PARAM_CHANGED:
            return EVENT_CATEGORY_CHANGES;

        case EVENT_SYSTEM_START:
        case EVENT_CONNECTED:
        case EVENT_WIFI_ROAMED:
        case EVENT_FIRMWARE_UPDATED:
        case EVENT_FAULT_CAPTURE_SUPPRESSED:
        case EVENT_SETTINGS_BACKUP_DOWNLOADED:
        default:
            return EVENT_CATEGORY_SYSTEM;
    }
}

const char* event_category_name(event_category_t category) {
    if (category >= EVENT_CATEGORY_COUNT) return "system";
    return s_category_names[category];
}

const char* event_setpoint_key(uint32_t payload) {
    switch (event_payload_setpoint(payload)) {
        case EVENT_SETPOINT_COOLING:   return "cooling";
        case EVENT_SETPOINT_HEATING:   return "heating";
        case EVENT_SETPOINT_HOT_WATER: return "hot_water";
        default:                       return NULL;
    }
}

const char* event_watchdog_key(uint32_t payload) {
    const uint32_t reason = payload & 0xFF;
    if (boot_stats_is_startup_stall((esp_reset_reason_t)reason, (payload >> 8) & 0xFF)) {
        return "startup";
    }
    switch (reason) {
        case ESP_RST_INT_WDT:  return "interrupt";
        case ESP_RST_TASK_WDT: return "task";
        default:               return "other";
    }
}

const char* event_network_recovery_key(uint32_t payload) {
    switch (payload) {
        case EVENT_NETWORK_RECOVERED_SELF:        return "self";
        case EVENT_NETWORK_RECOVERED_WIFI_BOUNCE: return "wifi_bounce";
        case EVENT_NETWORK_RECOVERED_REBOOT:      return "reboot";
        default:                                  return NULL;
    }
}

const char* event_web_server_cause_key(uint32_t payload) {
    switch (payload) {
        case EVENT_WEB_SERVER_CAUSE_NO_MEMORY:    return "no_memory";
        case EVENT_WEB_SERVER_CAUSE_NO_IDENTITY:  return "no_identity";
        case EVENT_WEB_SERVER_CAUSE_START_FAILED: return "start_failed";
        case EVENT_WEB_SERVER_CAUSE_TEST:         return "test";
        case EVENT_WEB_SERVER_CAUSE_BAD_CERT:     return "bad_certificate";
        case EVENT_WEB_SERVER_CAUSE_UNRESPONSIVE: return "unresponsive";
        default:                                  return "unknown";
    }
}

const char* event_web_server_recovery_key(uint32_t payload) {
    switch (payload) {
        case EVENT_WEB_SERVER_RECOVERED_RESTARTED: return "restarted";
        case EVENT_WEB_SERVER_RECOVERED_REBOOT:    return "reboot";
        default:                                   return NULL;
    }
}

const char* event_ext_sensor_slot_key(uint32_t payload) {
    switch (event_ext_sensor_slot(payload)) {
        case 0:  return "supply";
        case 1:  return "return";
        default: return NULL;
    }
}

const char* event_ext_sensor_cause_key(uint32_t payload) {
    switch (event_ext_sensor_cause(payload)) {
        case EVENT_EXT_SENSOR_CAUSE_UNREACHABLE: return "unreachable";
        case EVENT_EXT_SENSOR_CAUSE_NO_ANSWER:   return "no_answer";
        case EVENT_EXT_SENSOR_CAUSE_REFUSED:     return "refused";
        case EVENT_EXT_SENSOR_CAUSE_NO_READING:  return "no_reading";
        case EVENT_EXT_SENSOR_CAUSE_REPLACED:    return "replaced";
        default:                                 return "other";
    }
}

// wifi_err_reason_t values, as numbers so the host build needs no WiFi headers.
const char* event_wifi_reason_key(uint32_t payload) {
    switch (payload) {
        case 200:                                   // BEACON_TIMEOUT
            return "signal_lost";
        case 201: case 210: case 211: case 212:     // NO_AP_FOUND*
            return "network_not_found";
        case 2: case 14: case 15: case 16: case 23: // AUTH_EXPIRE, MIC, 4-way, group key, 802.1X
        case 202: case 204:                         // AUTH_FAIL, HANDSHAKE_TIMEOUT
            return "auth_failed";
        case 3: case 4: case 5: case 6: case 7: case 8:
        case 12: case 34: case 39: case 46: case 47:
            return "ap_disconnected";
        case 206:                                   // AP_TSF_RESET
            return "ap_restarted";
        default:
            return "other";
    }
}
