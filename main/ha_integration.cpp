/*
 * Home Assistant integration identity and versioned state serialization.
 */
#include "ha_integration.h"
#include "app_preferences.h"
#include "device_diagnostics.h"
#include "api_server.h"
#include "heatpump_controller.h"
#include "heatpump_errors.h"
#include "fault_help_links.h"
#include "macon_state.h"
#include "macon_master_iface.h"
#include "wifi_manager.h"

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <psa/crypto.h>
#include <stdio.h>
#include <string.h>

namespace arctic::ha {
namespace {

constexpr size_t SHA256_LEN = 32;
constexpr size_t DEVICE_ID_LEN = 20;
constexpr size_t BOOT_ID_LEN = 33;

const char* TAG = "ha_integration";
char s_device_id[DEVICE_ID_LEN] = {};
char s_boot_id[BOOT_ID_LEN] = {};
uint8_t s_state_hash[SHA256_LEN] = {};
uint64_t s_revision = 0;
bool s_has_state_hash = false;
bool s_initialized = false;
SemaphoreHandle_t s_revision_mutex = nullptr;

void bytesToHex(const uint8_t* bytes, size_t count, char* output)
{
    static constexpr char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < count; ++i) {
        output[i * 2] = HEX[bytes[i] >> 4];
        output[i * 2 + 1] = HEX[bytes[i] & 0x0f];
    }
    output[count * 2] = '\0';
}

void addSetpointLimits(cJSON* parent)
{
    const struct {
        const char* key;
        SetpointKind kind;
    } limit_kinds[] = {
        {"cooling", SetpointKind::Cooling},
        {"heating", SetpointKind::Heating},
        {"hot_water", SetpointKind::HotWater},
    };

    for (const auto& item : limit_kinds) {
        const SetpointLimits limits = setpoint_limits(item.kind);
        cJSON* value = cJSON_AddObjectToObject(parent, item.key);
        cJSON_AddNumberToObject(value, "min", limits.min_c);
        cJSON_AddNumberToObject(value, "max", limits.max_c);
    }
}

// Running energy totals for Home Assistant's total_increasing sensors.
// Null until the ledger has loaded after boot, never zeros, because a drop
// to 0 would read as a meter reset. reset_id changes only when the store
// starts over (factory reset). Kept out of line so its locals aren't added
// to createStateObject's frame on the HA push task.
__attribute__((noinline)) void addEnergyTotals(cJSON* state)
{
    arctic::EnergyTotals totals = {};
    if (arctic::getEnergyTotals(&totals)) {
        cJSON* totals_obj = cJSON_AddObjectToObject(state, "energy");
        if (totals.have_reset_id) {
            char id[9];
            snprintf(id, sizeof(id), "%08lx", (unsigned long)totals.reset_id);
            cJSON_AddStringToObject(totals_obj, "reset_id", id);
        } else {
            cJSON_AddNullToObject(totals_obj, "reset_id");
        }
        cJSON_AddNumberToObject(totals_obj, "electrical_wh", totals.elec_wh);
        cJSON* thermal = cJSON_AddObjectToObject(totals_obj, "thermal_wh");
        cJSON_AddNumberToObject(thermal, "heating", totals.thermal_wh[energy::BUCKET_HEATING]);
        cJSON_AddNumberToObject(thermal, "cooling", totals.thermal_wh[energy::BUCKET_COOLING]);
        cJSON_AddNumberToObject(thermal, "hot_water", totals.thermal_wh[energy::BUCKET_HOT_WATER]);
    } else {
        cJSON_AddNullToObject(state, "energy");
    }
}

cJSON* createStateObject(const HeatPumpState& hp)
{
    cJSON* state = cJSON_CreateObject();
    if (state == nullptr) {
        return nullptr;
    }

    cJSON_AddBoolToObject(state, "connected", hp.connected);
    cJSON_AddBoolToObject(state, "unit_on", hp.unit_on);
    cJSON_AddStringToObject(state, "mode", workingModeToString(hp.working_mode));
    cJSON_AddStringToObject(state, "operation",
                            heatPumpOperationToString(hp.operation));
    cJSON_AddBoolToObject(state, "defrosting", hp.isDefrosting());

    cJSON* components = cJSON_AddObjectToObject(state, "components");
    cJSON_AddBoolToObject(components, "compressor", hp.isCompressorRunning());
    cJSON_AddBoolToObject(components, "fan", hp.isFanRunning());
    cJSON_AddNumberToObject(components, "fan_level", hp.getFanSpeedLevel());
    cJSON_AddBoolToObject(components, "water_pump", hp.isWaterPumpRunning());
    cJSON_AddBoolToObject(components, "backup_heater", hp.isBackupHeaterOn());
    cJSON_AddBoolToObject(
        components, "reversing_valve_request",
        hp.reversing_valve_cooling);

    cJSON* temperatures = cJSON_AddObjectToObject(state, "temperatures_c");
    cJSON_AddNumberToObject(temperatures, "tank", hp.water_tank_temp);
    cJSON_AddNumberToObject(temperatures, "outlet", hp.outlet_water_temp);
    cJSON_AddNumberToObject(temperatures, "inlet", hp.inlet_water_temp);
    cJSON_AddNumberToObject(
        temperatures, "outdoor_ambient", hp.outdoor_ambient_temp);
    cJSON_AddNumberToObject(temperatures, "discharge", hp.discharge_temp);
    cJSON_AddNumberToObject(temperatures, "suction", hp.suction_temp);
    cJSON_AddNumberToObject(
        temperatures, "outdoor_coil", hp.outdoor_coil_temp);
    cJSON_AddNumberToObject(
        temperatures, "indoor_coil", hp.indoor_coil_temp);
    cJSON_AddNumberToObject(temperatures, "ipm", hp.ipm_temp);

    // Direction of the water temperatures, as the home screen arrows show it:
    // "rising", "falling", "steady" or "unknown" (too few readings, or no link).
    cJSON* trends = cJSON_AddObjectToObject(state, "trends");
    const auto trend = [&hp](TempTrend t) {
        return temp_trend_to_string(hp.connected ? t : TempTrend::UNKNOWN);
    };
    cJSON_AddStringToObject(trends, "tank", trend(hp.water_tank_trend));
    cJSON_AddStringToObject(trends, "outlet", trend(hp.outlet_water_trend));
    cJSON_AddStringToObject(trends, "inlet", trend(hp.inlet_water_trend));

    cJSON* setpoints = cJSON_AddObjectToObject(state, "setpoints_c");
    cJSON_AddNumberToObject(setpoints, "cooling", hp.cooling_setpoint);
    cJSON_AddNumberToObject(setpoints, "heating", hp.heating_setpoint);
    cJSON_AddNumberToObject(setpoints, "hot_water", hp.hot_water_setpoint);

    cJSON* readings = cJSON_AddObjectToObject(state, "readings");
    cJSON_AddNumberToObject(
        readings, "compressor_frequency_hz", hp.compressor_freq);
    cJSON_AddNumberToObject(readings, "fan_rpm", hp.fan_speed);
    // Primary EEV opening, in motor steps.
    //
    // Emitted as null rather than 0 when the reading is invalid. 0 steps means
    // the valve is fully CLOSED, which is a real and alarming state, so
    // collapsing "unknown" onto 0 would make consumers confidently display a
    // fault that is not occurring.
    //
    // The key name matches the device's own /api/heatpump/status payload so the
    // two representations stay consistent. The value is motor steps (the macon
    // library scales the wire byte x10). The 500-step full travel is a library
    // assumption (arctic-macon REGISTERS.md), so this stays raw steps and HA
    // is not sent a percentage.
    if (hp.primary_eev_valid) {
        cJSON_AddNumberToObject(readings, "primary_eev", hp.primary_eev_opening);
    } else {
        cJSON_AddNullToObject(readings, "primary_eev");
    }
    // Auxiliary (EVI/economizer) EEV opening, same steps unit and null rule.
    if (hp.aux_eev_valid) {
        cJSON_AddNumberToObject(readings, "aux_eev", hp.aux_eev_opening);
    } else {
        cJSON_AddNullToObject(readings, "aux_eev");
    }
    // Electrical readings follow the same null-when-invalid rule: 0 V / 0 A are
    // all legitimate measured values, so they must not double as "unknown".
    if (hp.ac_voltage_valid) {
        cJSON_AddNumberToObject(readings, "ac_voltage", hp.ac_voltage);
    } else {
        cJSON_AddNullToObject(readings, "ac_voltage");
    }
    if (hp.ac_current_valid) {
        cJSON_AddNumberToObject(readings, "ac_current", hp.ac_current);
    } else {
        cJSON_AddNullToObject(readings, "ac_current");
    }
    if (hp.dc_voltage_valid) {
        cJSON_AddNumberToObject(readings, "dc_voltage", hp.getDcVoltageV());
    } else {
        cJSON_AddNullToObject(readings, "dc_voltage");
    }
    cJSON_AddNumberToObject(readings, "power_w", hp.realtime_power_w);
    // Always a number: pymacon rejects a null thermal_w.
    cJSON_AddNumberToObject(readings, "thermal_w", hp.thermal_w);
    if (hp.cop_valid) {
        cJSON_AddNumberToObject(readings, "cop", hp.cop_x100 / 100.0);
    } else {
        cJSON_AddNullToObject(readings, "cop");
    }
    cJSON_AddNumberToObject(readings, "flow_lpm", hp.flow_lpm_x10 / 10.0);
    cJSON_AddStringToObject(readings, "perf_source", hp.perf_external ? "external" : "heat_pump");
    cJSON_AddBoolToObject(readings, "perf_fallback", hp.perf_fallback);
    // Loop water from the same source as the estimate. Nullable: pymacon
    // treats a missing or null key as unknown.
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

    addEnergyTotals(state);

    cJSON* error = cJSON_AddObjectToObject(state, "error");
    cJSON_AddBoolToObject(error, "active", hp.hasAnyError());
    if (hp.hasAnyError()) {
        // Surface the primary (highest-severity) active fault so the HA
        // integration can expose a stable code + severity. The full active
        // list and suggested resolutions remain a device-local convenience
        // (see /api/heatpump/errors).
        ActiveError actives[16];
        int active_count = getActiveErrors(actives, 16);
        const ActiveError* primary = nullptr;
        for (int i = 0; i < active_count; ++i) {
            if (primary == nullptr ||
                actives[i].severity > primary->severity) {
                primary = &actives[i];
            }
        }
        if (primary != nullptr) {
            cJSON_AddStringToObject(error, "code", primary->code);
            cJSON_AddStringToObject(error, "name", primary->name);
            cJSON_AddStringToObject(
                error, "description", primary->description);
            cJSON_AddStringToObject(
                error, "severity", severityToString(primary->severity));
            cJSON_AddStringToObject(
                error, "help_url", faultHelpUrl(primary->code));
        } else {
            // Error bits set but unmapped — fall back to concatenated text.
            char descriptions[256];
            getErrorDescriptions(descriptions, sizeof(descriptions));
            cJSON_AddNullToObject(error, "code");
            cJSON_AddNullToObject(error, "name");
            cJSON_AddStringToObject(error, "description", descriptions);
            cJSON_AddNullToObject(error, "severity");
            cJSON_AddNullToObject(error, "help_url");
        }
    } else {
        cJSON_AddNullToObject(error, "code");
        cJSON_AddNullToObject(error, "name");
        cJSON_AddNullToObject(error, "description");
        cJSON_AddNullToObject(error, "severity");
        cJSON_AddNullToObject(error, "help_url");
    }

    return state;
}

bool calculateHash(const cJSON* value, uint8_t* hash)
{
    char* serialized = cJSON_PrintUnformatted(value);
    if (serialized == nullptr) {
        return false;
    }

    size_t hash_len = 0;
    const psa_status_t status = psa_hash_compute(
        PSA_ALG_SHA_256, reinterpret_cast<const uint8_t*>(serialized),
        strlen(serialized), hash, SHA256_LEN, &hash_len);
    cJSON_free(serialized);
    return status == PSA_SUCCESS;
}

// The friendly name lives outside "state" in the snapshot, but a rename must
// still bump the revision: clients drop snapshots whose revision they have
// already seen, so an unbumped rename would never reach Home Assistant.
bool calculateSnapshotHash(const cJSON* state, const char* device_name, uint8_t* hash)
{
    uint8_t state_hash[SHA256_LEN];
    if (!calculateHash(state, state_hash)) {
        return false;
    }
    cJSON* keyed = cJSON_CreateObject();
    if (keyed == nullptr) {
        return false;
    }
    char hex[SHA256_LEN * 2 + 1];
    bytesToHex(state_hash, SHA256_LEN, hex);
    cJSON_AddStringToObject(keyed, "state", hex);
    cJSON_AddStringToObject(keyed, "device_name", device_name);
    const bool ok = calculateHash(keyed, hash);
    cJSON_Delete(keyed);
    return ok;
}

bool assignRevision(const cJSON* state, const char* device_name, uint64_t* revision)
{
    uint8_t hash[SHA256_LEN];
    if (!calculateSnapshotHash(state, device_name, hash)) {
        return false;
    }

    if (xSemaphoreTake(s_revision_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out acquiring revision mutex");
        return false;
    }

    if (!s_has_state_hash ||
        memcmp(hash, s_state_hash, sizeof(s_state_hash)) != 0) {
        memcpy(s_state_hash, hash, sizeof(s_state_hash));
        s_has_state_hash = true;
        ++s_revision;
    }
    *revision = s_revision;
    xSemaphoreGive(s_revision_mutex);
    return true;
}

}  // namespace

bool init()
{
    if (s_initialized) {
        return true;
    }

    uint8_t mac[6];
    if (!wifi_mgr_get_mac_addr(mac)) {
        ESP_LOGE(TAG, "Unable to derive stable device identity");
        return false;
    }
    snprintf(
        s_device_id, sizeof(s_device_id),
        "arctic-%02x%02x%02x%02x%02x%02x",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    uint8_t boot_random[16];
    esp_fill_random(boot_random, sizeof(boot_random));
    bytesToHex(boot_random, sizeof(boot_random), s_boot_id);

    s_revision_mutex = xSemaphoreCreateMutex();
    if (s_revision_mutex == nullptr) {
        ESP_LOGE(TAG, "Unable to create revision mutex");
        return false;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Initialized device_id=%s", s_device_id);
    return true;
}

const char* deviceId()
{
    return s_device_id;
}

const char* bootId()
{
    return s_boot_id;
}

cJSON* createCapabilities()
{
    if (!s_initialized) {
        return nullptr;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return nullptr;
    }

    const esp_app_desc_t* app = esp_app_get_description();
    const HeatPumpState hp = getState();
    const bool connected = hp.connected;
    const bool demo_controls = connected && isDemoMode();
    const bool active_master_controls =
        connected && macon_master::is_active();
    const bool cooling_setpoint =
        demo_controls || active_master_controls;
    const bool hot_water_setpoint =
        demo_controls || active_master_controls;
    const bool heating_setpoint = demo_controls || active_master_controls;
    const bool mode_control = demo_controls || active_master_controls;

    cJSON_AddNumberToObject(root, "protocol_version", PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    const char* friendly_name = app_prefs_get_device_name();
    if (friendly_name[0]) {
        cJSON_AddStringToObject(root, "device_name", friendly_name);
    } else {
        cJSON_AddNullToObject(root, "device_name");
    }
    cJSON_AddStringToObject(root, "model", "Arctic Heat Pump Controller");
    cJSON_AddStringToObject(root, "firmware_version", app->version);

    cJSON* transports = cJSON_AddObjectToObject(root, "transports");
    cJSON_AddBoolToObject(transports, "rest", true);
    cJSON_AddBoolToObject(transports, "websocket", true);

    cJSON* capabilities = cJSON_AddObjectToObject(root, "capabilities");
    cJSON_AddBoolToObject(capabilities, "read_state", true);
    cJSON_AddBoolToObject(capabilities, "control_power", connected && arctic::unitPowerSupported());
    cJSON_AddBoolToObject(capabilities, "control_mode", mode_control);
    cJSON_AddBoolToObject(
        capabilities, "control_setpoints",
        cooling_setpoint || heating_setpoint || hot_water_setpoint);
    cJSON_AddBoolToObject(capabilities, "advanced_parameters", false);
    cJSON_AddBoolToObject(capabilities, "raw_registers", false);
    cJSON_AddBoolToObject(capabilities, "diagnostics", true);
    cJSON_AddBoolToObject(capabilities, "restart", true);

    cJSON* modes = cJSON_AddArrayToObject(capabilities, "supported_modes");
    if (mode_control) {
        cJSON_AddItemToArray(modes, cJSON_CreateString("cooling"));
        cJSON_AddItemToArray(modes, cJSON_CreateString("heating"));
        cJSON_AddItemToArray(modes, cJSON_CreateString("hot_water"));
        cJSON_AddItemToArray(
            modes, cJSON_CreateString("hot_water_cooling"));
    }

    cJSON* setpoint_controls =
        cJSON_AddObjectToObject(capabilities, "setpoint_controls");
    cJSON_AddBoolToObject(setpoint_controls, "cooling", cooling_setpoint);
    cJSON_AddBoolToObject(setpoint_controls, "heating", heating_setpoint);
    cJSON_AddBoolToObject(
        setpoint_controls, "hot_water", hot_water_setpoint);

    cJSON* limits = cJSON_AddObjectToObject(root, "setpoint_limits_c");
    addSetpointLimits(limits);

    // Network identity so Home Assistant can surface how it reaches the
    // controller. Served on the integration server (port 8443), which is the
    // only server the HA integration talks to. ip_address reflects the current
    // DHCP lease (null when WiFi is down); local_hostname is the stable mDNS
    // name (e.g. "arctic-e540.local").
    cJSON* network = cJSON_AddObjectToObject(root, "network");
    char ip[16];
    if (wifi_mgr_get_ip_addr(ip, sizeof(ip))) {
        cJSON_AddStringToObject(network, "ip_address", ip);
    } else {
        cJSON_AddNullToObject(network, "ip_address");
    }
    char local_hostname[40];
    snprintf(local_hostname, sizeof(local_hostname), "%s.local",
             api_server_get_hostname());
    cJSON_AddStringToObject(network, "local_hostname", local_hostname);

    return root;
}

cJSON* createStateSnapshot()
{
    if (!s_initialized) {
        return nullptr;
    }

    const HeatPumpState hp = getState();
    cJSON* state = createStateObject(hp);
    if (state == nullptr) {
        return nullptr;
    }

    const char* friendly_name = app_prefs_get_device_name();
    uint64_t revision = 0;
    if (!assignRevision(state, friendly_name, &revision)) {
        cJSON_Delete(state);
        return nullptr;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        cJSON_Delete(state);
        return nullptr;
    }

    cJSON_AddNumberToObject(root, "protocol_version", PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    if (friendly_name[0]) {
        cJSON_AddStringToObject(root, "device_name", friendly_name);
    } else {
        cJSON_AddNullToObject(root, "device_name");
    }
    cJSON_AddStringToObject(root, "boot_id", s_boot_id);
    cJSON_AddNumberToObject(root, "revision", static_cast<double>(revision));
    cJSON_AddNumberToObject(
        root, "captured_at_ms",
        static_cast<double>(esp_timer_get_time() / 1000));
    cJSON_AddItemToObject(root, "state", state);
    return root;
}

cJSON* createDiagnostics()
{
    if (!s_initialized) {
        return nullptr;
    }
    cJSON* diagnostics = device_diagnostics_create();
    if (diagnostics == nullptr) {
        return nullptr;
    }
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        cJSON_Delete(diagnostics);
        return nullptr;
    }
    cJSON_AddNumberToObject(root, "protocol_version", PROTOCOL_VERSION);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON_AddStringToObject(root, "boot_id", s_boot_id);
    cJSON_AddItemToObject(root, "diagnostics", diagnostics);
    return root;
}

}  // namespace arctic::ha
