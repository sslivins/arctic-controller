/*
 * Arctic Heat Pump Controller
 * Authentication Manager - Session and API Key Implementation
 */
#include "auth_manager.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <psa/crypto.h>
#include <mbedtls/platform_util.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

static const char* TAG = "auth_mgr";

// NVS namespace and keys
static const char* NVS_NAMESPACE = "auth";
static const char* NVS_KEY_WEB_ENABLED = "web_en";
static const char* NVS_KEY_API_ENABLED = "api_en";
static const char* NVS_KEY_USERNAME = "username";
static const char* NVS_KEY_PASS_HASH = "pass_hash";
static const char* NVS_KEY_API_KEY = "api_key";
// Single-token format (before named clients). Still written as a mirror of the
// "Home Assistant" control client, see persist_integration_clients().
static const char* NVS_KEY_INTEGRATION_HASH = "ha_hash";
static const char* NVS_KEY_INTEGRATION_CLIENTS = "ha_clients";
static const char* NVS_KEY_SESSIONS = "sessions";

// A paired integration client. Slots keep their position, so revoking one
// never moves the others.
typedef struct {
    bool active;
    uint32_t id;
    uint8_t scope;
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    int64_t created_at;
    int64_t last_used_at;
    uint8_t token_hash[32];
} integration_client_t;

// Blob: header, then `count` records. Only active clients are written.
static constexpr uint8_t CLIENTS_BLOB_VERSION = 1;
typedef struct __attribute__((packed)) {
    uint32_t id;
    uint8_t scope;
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    int64_t created_at;
    int64_t last_used_at;
    uint8_t token_hash[32];
} stored_client_t;
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t count;
    uint16_t reserved;
    uint32_t next_id;
    stored_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
} stored_clients_t;
static_assert(sizeof(stored_client_t) == 86, "stored client layout is persisted");
static_assert(offsetof(stored_clients_t, clients) == 8, "stored clients header is persisted");

// Last-used times are written back at most this often, so a busy client does
// not wear the flash. Up to this much recency is lost on a reboot.
static constexpr int64_t LAST_USED_PERSIST_SEC = 60 * 60;
// Before this the wall clock has not been set (SNTP), so times are unknown.
static constexpr int64_t MIN_PLAUSIBLE_TIME = 1704067200;  // 2024-01-01

// Session structure. Only the SHA-256 of the token is held, in RAM and in
// flash, so reading the NVS partition does not yield a usable cookie.
typedef struct {
    bool active;
    uint8_t token_hash[32];
    time_t created_at;
    // Recency for LRU eviction. A counter, not time(NULL): logins and requests
    // within one second would otherwise tie and evict an arbitrary slot.
    uint32_t last_used_seq;
} session_t;

// Sessions are saved so a reboot (an OTA update, a power cut) does not sign
// every browser out. Blob: version, count, then `count` records.
static constexpr uint8_t SESSIONS_BLOB_VERSION = 1;
typedef struct __attribute__((packed)) {
    int64_t created_at;
    uint8_t token_hash[32];
} stored_session_t;
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t count;
    stored_session_t sessions[AUTH_MAX_SESSIONS];
} stored_sessions_t;

// Local state
static struct {
    bool initialized;
    bool web_auth_enabled;
    bool api_auth_enabled;
    char username[AUTH_MAX_USERNAME_LEN + 1];
    uint8_t password_hash[32];  // SHA-256
    bool password_set;
    char api_key[AUTH_API_KEY_LEN + 1];
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    int64_t clients_persisted_last_used[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_client_id;
    bool clients_table_loaded;
    bool legacy_hash_loaded;
    uint8_t legacy_hash[32];
    session_t sessions[AUTH_MAX_SESSIONS];
    uint32_t session_use_seq;
} state = {};
static portMUX_TYPE integration_token_lock = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t integration_token_mutex_buffer;
static SemaphoreHandle_t integration_token_mutex = NULL;
// Guards the session table and its NVS copy.
static StaticSemaphore_t session_mutex_buffer;
static SemaphoreHandle_t session_mutex = NULL;

// ============================================================================
// Helper Functions
// ============================================================================

static void generate_random_hex(char* buffer, size_t len)
{
    static const char hex_chars[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        buffer[i] = hex_chars[esp_random() % 16];
    }
    buffer[len] = '\0';
}

// Returns false when the digest could not be computed. Callers must fail
// closed on false: zeroing the buffer is not enough on its own, because if a
// hash failure happens while a password is being SET, the stored digest is
// also all zeros, and a later failure at login would then compare equal for
// any password at all.
static bool hash_password(const char* password, uint8_t* hash_out)
{
    size_t hash_len = 0;
    const psa_status_t status = psa_hash_compute(
        PSA_ALG_SHA_256, (const uint8_t*)password, strlen(password),
        hash_out, PSA_HASH_LENGTH(PSA_ALG_SHA_256), &hash_len);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_hash_compute failed: %d", (int)status);
        memset(hash_out, 0, PSA_HASH_LENGTH(PSA_ALG_SHA_256));
        return false;
    }
    return true;
}

static bool constant_time_equal(const uint8_t* lhs, const uint8_t* rhs, size_t len)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < len; ++i) {
        difference |= lhs[i] ^ rhs[i];
    }
    return difference == 0;
}

// ============================================================================
// Integration client storage
// ============================================================================

static int64_t integration_now(void)
{
    const time_t now = time(NULL);
    return (int64_t)now >= MIN_PLAUSIBLE_TIME ? (int64_t)now : 0;
}

static bool name_equal(const char* lhs, const char* rhs)
{
    for (;; ++lhs, ++rhs) {
        unsigned char a = (unsigned char)*lhs;
        unsigned char b = (unsigned char)*rhs;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return false;
        if (a == 0) return true;
    }
}

static bool is_default_control_client(const integration_client_t* client)
{
    return client->active &&
           client->scope == AUTH_INTEGRATION_SCOPE_CONTROL &&
           name_equal(client->name, AUTH_INTEGRATION_DEFAULT_NAME);
}

static int find_client_by_name(const integration_client_t* clients, const char* name)
{
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (clients[i].active && name_equal(clients[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static int find_free_client(const integration_client_t* clients)
{
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (!clients[i].active) {
            return i;
        }
    }
    return -1;
}

static uint32_t take_client_id(uint32_t* next_id)
{
    uint32_t id = *next_id;
    if (id == 0) {
        id = 1;
    }
    *next_id = id + 1 == 0 ? 1 : id + 1;
    return id;
}

// Reads the stored table and the single-token hash. Reconciling the two needs
// the mutex and a writable handle, so it happens later in
// reconcile_integration_clients().
static void load_integration_clients(nvs_handle_t nvs)
{
    memset(state.clients, 0, sizeof(state.clients));
    state.next_client_id = 1;
    state.clients_table_loaded = false;

    stored_clients_t stored;
    memset(&stored, 0, sizeof(stored));
    size_t len = sizeof(stored);
    esp_err_t err = nvs_get_blob(nvs, NVS_KEY_INTEGRATION_CLIENTS, &stored, &len);
    if (err == ESP_OK) {
        const size_t header = offsetof(stored_clients_t, clients);
        bool ok = len >= header && stored.version == CLIENTS_BLOB_VERSION &&
                  stored.count <= AUTH_INTEGRATION_MAX_CLIENTS &&
                  len == header + stored.count * sizeof(stored_client_t);
        for (int i = 0; ok && i < stored.count; ++i) {
            stored_client_t* record = &stored.clients[i];
            record->name[AUTH_INTEGRATION_NAME_MAX] = '\0';
            ok = record->id != 0 && record->scope <= AUTH_INTEGRATION_SCOPE_CONTROL &&
                 auth_mgr_integration_name_valid(record->name) &&
                 find_client_by_name(state.clients, record->name) < 0;
            if (!ok) {
                break;
            }
            integration_client_t* client = &state.clients[i];
            client->active = true;
            client->id = record->id;
            client->scope = record->scope;
            memcpy(client->name, record->name, sizeof(client->name));
            client->created_at = record->created_at;
            client->last_used_at = record->last_used_at;
            memcpy(client->token_hash, record->token_hash, sizeof(client->token_hash));
            state.clients_persisted_last_used[i] = record->last_used_at;
            if (record->id >= state.next_client_id) {
                state.next_client_id = record->id + 1;
            }
        }
        if (ok && stored.next_id > state.next_client_id) {
            state.next_client_id = stored.next_id;
        }
        if (ok) {
            state.clients_table_loaded = true;
        } else {
            // Fall back to the single-token hash rather than trust a damaged
            // table. Clients other than Home Assistant have to pair again.
            ESP_LOGE(TAG, "Ignoring unreadable integration client table (len=%d)",
                     (int)len);
            memset(state.clients, 0, sizeof(state.clients));
        }
        mbedtls_platform_zeroize(&stored, sizeof(stored));
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Failed to load integration clients: %s", esp_err_to_name(err));
    }

    len = sizeof(state.legacy_hash);
    err = nvs_get_blob(nvs, NVS_KEY_INTEGRATION_HASH, state.legacy_hash, &len);
    state.legacy_hash_loaded = err == ESP_OK && len == sizeof(state.legacy_hash);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Failed to load integration token hash: %s",
                 esp_err_to_name(err));
    }
}

// Writes the client table, plus the single-token hash for the "Home Assistant"
// control client. Firmware from before named clients reads only that key, so
// after an OTA rollback Home Assistant keeps working; the hash is erased when
// that client is revoked or re-paired read-only.
// Caller holds integration_token_mutex.
static bool persist_integration_clients(const integration_client_t* clients,
                                        uint32_t next_id)
{
    stored_clients_t stored;
    memset(&stored, 0, sizeof(stored));
    stored.version = CLIENTS_BLOB_VERSION;
    stored.next_id = next_id;
    const integration_client_t* mirror = NULL;
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (!clients[i].active) {
            continue;
        }
        stored_client_t* record = &stored.clients[stored.count++];
        record->id = clients[i].id;
        record->scope = clients[i].scope;
        memcpy(record->name, clients[i].name, sizeof(record->name));
        record->created_at = clients[i].created_at;
        record->last_used_at = clients[i].last_used_at;
        memcpy(record->token_hash, clients[i].token_hash, sizeof(record->token_hash));
        if (mirror == NULL && is_default_control_client(&clients[i])) {
            mirror = &clients[i];
        }
    }
    const size_t len = offsetof(stored_clients_t, clients) +
                       stored.count * sizeof(stored_client_t);

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, NVS_KEY_INTEGRATION_CLIENTS, &stored, len);
    }
    if (err == ESP_OK) {
        if (mirror != NULL) {
            err = nvs_set_blob(nvs, NVS_KEY_INTEGRATION_HASH, mirror->token_hash,
                               sizeof(mirror->token_hash));
        } else {
            err = nvs_erase_key(nvs, NVS_KEY_INTEGRATION_HASH);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    if (nvs != 0) {
        nvs_close(nvs);
    }
    mbedtls_platform_zeroize(&stored, sizeof(stored));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to persist integration clients: %s",
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

// Caller holds integration_token_mutex. Publishes a table that has been
// persisted.
static void publish_integration_clients(const integration_client_t* clients,
                                        uint32_t next_id)
{
    portENTER_CRITICAL(&integration_token_lock);
    memcpy(state.clients, clients, sizeof(state.clients));
    state.next_client_id = next_id;
    portEXIT_CRITICAL(&integration_token_lock);
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        state.clients_persisted_last_used[i] = clients[i].last_used_at;
    }
}

static void snapshot_integration_clients(integration_client_t* out, uint32_t* next_id)
{
    portENTER_CRITICAL(&integration_token_lock);
    memcpy(out, state.clients, sizeof(state.clients));
    *next_id = state.next_client_id;
    portEXIT_CRITICAL(&integration_token_lock);
}

// Brings the table in line with the single-token hash at boot:
//  - no table yet: the hash is a token from before named clients, so it
//    becomes the "Home Assistant" control client (no re-pair needed);
//  - the hash differs from the mirrored client: older firmware (after a
//    rollback) re-paired Home Assistant, so adopt its token;
//  - the hash is gone but the client is not: older firmware revoked it.
static void reconcile_integration_clients(void)
{
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    memcpy(clients, state.clients, sizeof(clients));
    uint32_t next_id = state.next_client_id;
    bool changed = false;

    int mirror = -1;
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (is_default_control_client(&clients[i])) {
            mirror = i;
            break;
        }
    }

    if (state.legacy_hash_loaded) {
        const bool matches = mirror >= 0 &&
                             constant_time_equal(clients[mirror].token_hash,
                                                 state.legacy_hash,
                                                 sizeof(state.legacy_hash));
        if (!matches) {
            int slot = mirror;
            if (slot < 0) {
                slot = find_client_by_name(clients, AUTH_INTEGRATION_DEFAULT_NAME);
            }
            if (slot < 0) {
                slot = find_free_client(clients);
            }
            if (slot >= 0) {
                integration_client_t* client = &clients[slot];
                memset(client, 0, sizeof(*client));
                client->active = true;
                client->id = take_client_id(&next_id);
                client->scope = AUTH_INTEGRATION_SCOPE_CONTROL;
                strncpy(client->name, AUTH_INTEGRATION_DEFAULT_NAME,
                        sizeof(client->name) - 1);
                memcpy(client->token_hash, state.legacy_hash,
                       sizeof(client->token_hash));
                changed = true;
                ESP_LOGI(TAG, "%s integration token as client '%s'",
                         state.clients_table_loaded ? "Adopted re-paired" : "Migrated",
                         AUTH_INTEGRATION_DEFAULT_NAME);
            } else {
                ESP_LOGE(TAG, "No free integration client slot for the legacy token");
            }
        }
    } else if (state.clients_table_loaded && mirror >= 0) {
        mbedtls_platform_zeroize(&clients[mirror], sizeof(clients[mirror]));
        changed = true;
        ESP_LOGI(TAG, "Integration client '%s' was revoked by older firmware",
                 AUTH_INTEGRATION_DEFAULT_NAME);
    }
    mbedtls_platform_zeroize(state.legacy_hash, sizeof(state.legacy_hash));
    state.legacy_hash_loaded = false;

    if (changed) {
        // Use the result even when it cannot be saved: the next boot simply
        // reconciles again from the same flash contents.
        (void)persist_integration_clients(clients, next_id);
        publish_integration_clients(clients, next_id);
    }
    mbedtls_platform_zeroize(clients, sizeof(clients));
}

static bool load_from_nvs(void)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No auth settings in NVS (err=%s), will use defaults", esp_err_to_name(err));
        return false;
    }
    
    // Web auth enabled
    uint8_t enabled = 0;
    if (nvs_get_u8(nvs, NVS_KEY_WEB_ENABLED, &enabled) == ESP_OK) {
        state.web_auth_enabled = enabled != 0;
        ESP_LOGI(TAG, "Loaded web_auth_enabled=%d from NVS", enabled);
    } else {
        ESP_LOGI(TAG, "web_auth_enabled not in NVS, defaulting to false");
    }
    
    // API auth enabled
    if (nvs_get_u8(nvs, NVS_KEY_API_ENABLED, &enabled) == ESP_OK) {
        state.api_auth_enabled = enabled != 0;
        ESP_LOGI(TAG, "Loaded api_auth_enabled=%d from NVS", enabled);
    }
    
    // Username
    size_t len = sizeof(state.username);
    err = nvs_get_str(nvs, NVS_KEY_USERNAME, state.username, &len);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Loaded username='%s' from NVS (len=%d)", state.username, (int)len);
    } else {
        state.username[0] = '\0';
        ESP_LOGI(TAG, "Username not in NVS (err=%s)", esp_err_to_name(err));
    }
    
    // Password hash
    len = sizeof(state.password_hash);
    err = nvs_get_blob(nvs, NVS_KEY_PASS_HASH, state.password_hash, &len);
    if (err == ESP_OK) {
        state.password_set = true;
        ESP_LOGI(TAG, "Loaded password hash from NVS (len=%d)", (int)len);
    } else {
        ESP_LOGI(TAG, "Password hash not in NVS (err=%s)", esp_err_to_name(err));
    }
    
    // API key
    len = sizeof(state.api_key);
    if (nvs_get_str(nvs, NVS_KEY_API_KEY, state.api_key, &len) != ESP_OK) {
        state.api_key[0] = '\0';
    }

    load_integration_clients(nvs);
    
    nvs_close(nvs);
    return true;
}

static bool save_to_nvs(void)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
        return false;
    }
    
    ESP_LOGI(TAG, "Saving to NVS: web_auth=%d, api_auth=%d", 
             state.web_auth_enabled ? 1 : 0, state.api_auth_enabled ? 1 : 0);
    
    // Track every write: a silent failure here would leave the running config
    // and the persisted config disagreeing, so a reboot would resurrect
    // credentials the user believes they have already replaced.
    esp_err_t first_err = ESP_OK;
    auto record = [&first_err](const char* what, esp_err_t e) {
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "Failed to persist %s: %s", what, esp_err_to_name(e));
            if (first_err == ESP_OK) first_err = e;
        }
    };

    record("web_auth_enabled",
           nvs_set_u8(nvs, NVS_KEY_WEB_ENABLED, state.web_auth_enabled ? 1 : 0));
    record("api_auth_enabled",
           nvs_set_u8(nvs, NVS_KEY_API_ENABLED, state.api_auth_enabled ? 1 : 0));
    
    if (state.username[0] != '\0') {
        record("username", nvs_set_str(nvs, NVS_KEY_USERNAME, state.username));
    }
    
    if (state.password_set) {
        record("password hash",
               nvs_set_blob(nvs, NVS_KEY_PASS_HASH, state.password_hash,
                            sizeof(state.password_hash)));
    }
    
    if (state.api_key[0] != '\0') {
        record("api key", nvs_set_str(nvs, NVS_KEY_API_KEY, state.api_key));
    }
    
    record("commit", nvs_commit(nvs));
    nvs_close(nvs);
    return first_err == ESP_OK;
}

class SessionLock {
public:
    SessionLock() { if (session_mutex) xSemaphoreTake(session_mutex, portMAX_DELAY); }
    ~SessionLock() { if (session_mutex) xSemaphoreGive(session_mutex); }
    SessionLock(const SessionLock&) = delete;
    SessionLock& operator=(const SessionLock&) = delete;
};

// Caller holds the session lock. A failed write only costs the sessions at the
// next reboot, so it is logged rather than failing the request.
static void save_sessions(void)
{
    stored_sessions_t blob = {};
    blob.version = SESSIONS_BLOB_VERSION;
    for (int i = 0; i < AUTH_MAX_SESSIONS; i++) {
        const session_t& s = state.sessions[i];
        if (!s.active) continue;
        stored_session_t& out = blob.sessions[blob.count++];
        out.created_at = (int64_t)s.created_at;
        memcpy(out.token_hash, s.token_hash, sizeof(out.token_hash));
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        const size_t len = offsetof(stored_sessions_t, sessions) +
                           blob.count * sizeof(stored_session_t);
        err = nvs_set_blob(nvs, NVS_KEY_SESSIONS, &blob, len);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to save sessions: %s", esp_err_to_name(err));
    }
}

static void load_sessions(void)
{
    nvs_handle_t nvs = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return;
    stored_sessions_t blob = {};
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(nvs, NVS_KEY_SESSIONS, &blob, &len);
    nvs_close(nvs);
    if (err != ESP_OK) return;

    const size_t header = offsetof(stored_sessions_t, sessions);
    if (len < header || blob.version != SESSIONS_BLOB_VERSION ||
        blob.count > AUTH_MAX_SESSIONS ||
        len != header + blob.count * sizeof(stored_session_t)) {
        ESP_LOGW(TAG, "Ignoring unreadable saved sessions (len=%u)", (unsigned)len);
        return;
    }
    for (int i = 0; i < blob.count; i++) {
        session_t& s = state.sessions[i];
        s.active = true;
        memcpy(s.token_hash, blob.sessions[i].token_hash, sizeof(s.token_hash));
        s.created_at = (time_t)blob.sessions[i].created_at;
        s.last_used_seq = ++state.session_use_seq;
    }
    ESP_LOGI(TAG, "Restored %d saved session(s)", blob.count);
}

// Caller holds the session lock.
static session_t* find_session(const char* token)
{
    if (token == NULL || strlen(token) != AUTH_SESSION_TOKEN_LEN) return NULL;

    uint8_t hash[32];
    if (!hash_password(token, hash)) return NULL;
    session_t* found = NULL;
    for (int i = 0; i < AUTH_MAX_SESSIONS; i++) {
        if (state.sessions[i].active &&
            constant_time_equal(state.sessions[i].token_hash, hash, sizeof(hash))) {
            found = &state.sessions[i];
        }
    }
    return found;
}

// Caller holds the session lock.
static session_t* find_free_session(void)
{
    session_t* oldest = NULL;
    
    for (int i = 0; i < AUTH_MAX_SESSIONS; i++) {
        if (!state.sessions[i].active) {
            return &state.sessions[i];
        }
        // Track least recently used for eviction if needed
        if (oldest == NULL || state.sessions[i].last_used_seq < oldest->last_used_seq) {
            oldest = &state.sessions[i];
        }
    }
    
    // All slots full - evict oldest
    if (oldest != NULL) {
        ESP_LOGW(TAG, "Evicting oldest session to make room");
        oldest->active = false;
        return oldest;
    }
    
    return NULL;
}

static bool is_session_expired(const session_t* session)
{
    if (session == NULL || !session->active) return true;
    
    time_t now = time(NULL);
    return (now - session->created_at) > AUTH_SESSION_LIFETIME_SEC;
}

// ============================================================================
// Public API
// ============================================================================

void auth_mgr_init(void)
{
    if (state.initialized) return;
    
    ESP_LOGI(TAG, "Initializing authentication manager...");

    integration_token_mutex =
        xSemaphoreCreateMutexStatic(&integration_token_mutex_buffer);
    if (integration_token_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create integration token mutex");
        return;
    }
    session_mutex = xSemaphoreCreateMutexStatic(&session_mutex_buffer);
    if (session_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create session mutex");
        return;
    }
    
    memset(&state, 0, sizeof(state));
    bool loaded = load_from_nvs();
    reconcile_integration_clients();
    
    // Set default credentials only if BOTH username and password are missing
    // This ensures we don't overwrite user-set credentials
    if (!loaded || (!state.password_set && state.username[0] == '\0')) {
        ESP_LOGI(TAG, "No credentials found in NVS, setting defaults (arctic/arctic)");
        strncpy(state.username, AUTH_FACTORY_USERNAME, sizeof(state.username) - 1);
        state.username[sizeof(state.username) - 1] = '\0';
        // A zeroed hash must never be treated as a usable credential: leaving
        // password_set true here would mean any password hashed by a second
        // failure would match it.
        state.password_set = hash_password(AUTH_FACTORY_PASSWORD, state.password_hash);
        save_to_nvs();
    } else {
        ESP_LOGI(TAG, "Credentials loaded from NVS: username='%s', password_set=%d", 
                 state.username, state.password_set ? 1 : 0);
        // Sessions belong to these credentials; with factory defaults above
        // any saved ones are stale and stay unloaded.
        load_sessions();
    }

    // Remote administration is always authenticated. The factory credential
    // may only be used to sign in and replace itself.
    if (!state.web_auth_enabled || !state.api_auth_enabled) {
        state.web_auth_enabled = true;
        state.api_auth_enabled = true;
        save_to_nvs();
    }
    
    // Generate API key if not set
    if (state.api_key[0] == '\0') {
        generate_random_hex(state.api_key, AUTH_API_KEY_LEN);
        save_to_nvs();
        ESP_LOGI(TAG, "Generated new API key");
    }
    
    state.initialized = true;
    
    ESP_LOGI(TAG, "Auth manager initialized - web_auth=%s, api_auth=%s",
             state.web_auth_enabled ? "enabled" : "disabled",
             state.api_auth_enabled ? "enabled" : "disabled");
}

// ============================================================================
// Web Authentication
// ============================================================================

bool auth_mgr_web_auth_enabled(void)
{
    return state.web_auth_enabled;
}

void auth_mgr_set_web_auth_enabled(bool enabled)
{
    if (!enabled) {
        ESP_LOGW(TAG, "Ignoring attempt to disable mandatory web authentication");
        return;
    }
    if (state.web_auth_enabled != enabled) {
        state.web_auth_enabled = enabled;
        save_to_nvs();
        ESP_LOGI(TAG, "Web auth %s", enabled ? "enabled" : "disabled");
        
        // If disabling, clear all sessions
        if (!enabled) {
            auth_mgr_logout_all();
        }
    }
}

bool auth_mgr_set_credentials(const char* username, const char* password)
{
    bool changed = false;
    
    ESP_LOGI(TAG, "set_credentials called: username='%s', password=%s",
             username ? username : "(null)", 
             password ? (password[0] ? "(provided)" : "(empty)") : "(null)");
    
    if (username != NULL && username[0] != '\0') {
        strncpy(state.username, username, AUTH_MAX_USERNAME_LEN);
        state.username[AUTH_MAX_USERNAME_LEN] = '\0';
        changed = true;
        ESP_LOGI(TAG, "Username updated to '%s'", state.username);
    }
    
    if (password != NULL && password[0] != '\0') {
        if (!hash_password(password, state.password_hash)) {
            // Refuse rather than store a zeroed digest, which a later hash
            // failure at login would match for any password.
            ESP_LOGE(TAG, "Refusing to store credentials: hashing failed");
            state.password_set = false;
            auth_mgr_logout_all();
            return false;
        }
        state.password_set = true;
        changed = true;
        ESP_LOGI(TAG, "Password hash updated");
    }
    
    if (changed) {
        bool saved = save_to_nvs();
        ESP_LOGI(TAG, "Credentials updated, NVS save %s", saved ? "successful" : "FAILED");
        
        // Invalidate all sessions when credentials change for security
        auth_mgr_logout_all();
        ESP_LOGI(TAG, "All sessions invalidated due to credential change");
        return saved;
    } else {
        ESP_LOGW(TAG, "No credential changes to save");
    }
    
    return true;
}

bool auth_mgr_credentials_change_required(void)
{
    uint8_t default_hash[32];
    if (!hash_password(AUTH_FACTORY_PASSWORD, default_hash)) {
        mbedtls_platform_zeroize(default_hash, sizeof(default_hash));
        return false;
    }
    const bool factory_credentials =
        state.password_set &&
        constant_time_equal(
            state.password_hash, default_hash, sizeof(default_hash));
    mbedtls_platform_zeroize(default_hash, sizeof(default_hash));
    return factory_credentials;
}

const char* auth_mgr_get_username(void)
{
    return state.username;
}

bool auth_mgr_login(const char* username, const char* password, char* session_token)
{
    if (username == NULL || password == NULL) {
        ESP_LOGW(TAG, "Login failed: null credentials");
        return false;
    }
    
    // Check username
    if (strcmp(username, state.username) != 0) {
        ESP_LOGW(TAG, "Login failed: invalid username");
        return false;
    }
    
    // Check password
    if (!state.password_set) {
        ESP_LOGW(TAG, "Login failed: no password set");
        return false;
    }
    
    uint8_t input_hash[32];
    if (!hash_password(password, input_hash)) {
        mbedtls_platform_zeroize(input_hash, sizeof(input_hash));
        ESP_LOGW(TAG, "Login failed: could not hash the supplied password");
        return false;
    }
    
    const bool password_matches =
        constant_time_equal(input_hash, state.password_hash, sizeof(input_hash));
    mbedtls_platform_zeroize(input_hash, sizeof(input_hash));
    if (!password_matches) {
        ESP_LOGW(TAG, "Login failed: invalid password");
        return false;
    }
    
    // Create session
    char token[AUTH_SESSION_TOKEN_LEN + 1];
    generate_random_hex(token, AUTH_SESSION_TOKEN_LEN);
    uint8_t token_hash[32];
    if (!hash_password(token, token_hash)) {
        ESP_LOGE(TAG, "Login failed: could not hash the session token");
        return false;
    }

    {
        SessionLock lock;
        session_t* session = find_free_session();
        if (session == NULL) {
            ESP_LOGE(TAG, "Login failed: no session slots");
            return false;
        }
        session->active = true;
        memcpy(session->token_hash, token_hash, sizeof(token_hash));
        session->created_at = time(NULL);
        session->last_used_seq = ++state.session_use_seq;
        save_sessions();
    }
    
    if (session_token != NULL) {
        strcpy(session_token, token);
    }
    mbedtls_platform_zeroize(token, sizeof(token));
    
    ESP_LOGI(TAG, "Login successful, session created");
    return true;
}

bool auth_mgr_validate_session(const char* token)
{
    SessionLock lock;
    session_t* session = find_session(token);
    if (session == NULL) {
        return false;
    }
    
    if (is_session_expired(session)) {
        ESP_LOGI(TAG, "Session expired");
        session->active = false;
        save_sessions();
        return false;
    }
    
    // Update recency (RAM only; it only orders evictions)
    session->last_used_seq = ++state.session_use_seq;
    return true;
}

void auth_mgr_logout(const char* token)
{
    SessionLock lock;
    session_t* session = find_session(token);
    if (session != NULL) {
        session->active = false;
        save_sessions();
        ESP_LOGI(TAG, "Session logged out");
    }
}

void auth_mgr_logout_all(void)
{
    SessionLock lock;
    for (int i = 0; i < AUTH_MAX_SESSIONS; i++) {
        state.sessions[i].active = false;
    }
    save_sessions();
    ESP_LOGI(TAG, "All sessions logged out");
}

// ============================================================================
// API Key Authentication
// ============================================================================

bool auth_mgr_api_auth_enabled(void)
{
    return state.api_auth_enabled;
}

void auth_mgr_set_api_auth_enabled(bool enabled)
{
    if (!enabled) {
        ESP_LOGW(TAG, "Ignoring attempt to disable mandatory API authentication");
        return;
    }
    if (state.api_auth_enabled != enabled) {
        state.api_auth_enabled = enabled;
        save_to_nvs();
        ESP_LOGI(TAG, "API auth %s", enabled ? "enabled" : "disabled");
    }
}

bool auth_mgr_get_api_key(char* buffer)
{
    if (buffer == NULL) return false;
    
    if (state.api_key[0] == '\0') {
        buffer[0] = '\0';
        return false;
    }
    
    strcpy(buffer, state.api_key);
    return true;
}

bool auth_mgr_regenerate_api_key(char* buffer)
{
    generate_random_hex(state.api_key, AUTH_API_KEY_LEN);
    save_to_nvs();
    
    if (buffer != NULL) {
        strcpy(buffer, state.api_key);
    }
    
    ESP_LOGI(TAG, "API key regenerated");
    return true;
}

bool auth_mgr_validate_api_key(const char* key)
{
    if (key == NULL || key[0] == '\0') {
        return false;
    }
    
    return strcmp(key, state.api_key) == 0;
}

// ============================================================================
// Integration Clients
// ============================================================================

const char* auth_mgr_integration_scope_name(auth_integration_scope_t scope)
{
    return scope == AUTH_INTEGRATION_SCOPE_CONTROL ? "control" : "read";
}

bool auth_mgr_parse_integration_scope(const char* text,
                                      auth_integration_scope_t* scope_out)
{
    if (text == NULL || scope_out == NULL) {
        return false;
    }
    if (strcmp(text, "control") == 0) {
        *scope_out = AUTH_INTEGRATION_SCOPE_CONTROL;
        return true;
    }
    if (strcmp(text, "read") == 0) {
        *scope_out = AUTH_INTEGRATION_SCOPE_READ;
        return true;
    }
    return false;
}

bool auth_mgr_integration_name_valid(const char* name)
{
    if (name == NULL) {
        return false;
    }
    const size_t len = strlen(name);
    if (len == 0 || len > AUTH_INTEGRATION_NAME_MAX) {
        return false;
    }
    bool visible = false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') {
            return false;
        }
        if (c != ' ') {
            visible = true;
        }
    }
    return visible;
}

bool auth_mgr_has_integration_token(void)
{
    bool configured = false;
    portENTER_CRITICAL(&integration_token_lock);
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        configured = configured || state.clients[i].active;
    }
    portEXIT_CRITICAL(&integration_token_lock);
    return configured;
}

int auth_mgr_list_integration_clients(auth_integration_client_t* out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(clients, &next_id);
    int count = 0;
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS && count < max; ++i) {
        if (!clients[i].active) {
            continue;
        }
        auth_integration_client_t* entry = &out[count++];
        memset(entry, 0, sizeof(*entry));
        entry->id = clients[i].id;
        memcpy(entry->name, clients[i].name, sizeof(entry->name));
        entry->scope = (auth_integration_scope_t)clients[i].scope;
        entry->created_at = clients[i].created_at;
        entry->last_used_at = clients[i].last_used_at;
    }
    mbedtls_platform_zeroize(clients, sizeof(clients));
    return count;
}

auth_integration_issue_result_t auth_mgr_can_issue_integration_token(
    const char* name)
{
    if (!auth_mgr_integration_name_valid(name)) {
        return AUTH_INTEGRATION_ISSUE_INVALID_NAME;
    }
    bool available = false;
    portENTER_CRITICAL(&integration_token_lock);
    available = find_client_by_name(state.clients, name) >= 0 ||
                find_free_client(state.clients) >= 0;
    portEXIT_CRITICAL(&integration_token_lock);
    return available ? AUTH_INTEGRATION_ISSUE_OK : AUTH_INTEGRATION_ISSUE_FULL;
}

bool auth_mgr_integration_name_equal(const char* lhs, const char* rhs)
{
    return lhs != NULL && rhs != NULL && name_equal(lhs, rhs);
}

bool auth_mgr_integration_client_exists(const char* name)
{
    if (name == NULL) {
        return false;
    }
    portENTER_CRITICAL(&integration_token_lock);
    const bool exists = find_client_by_name(state.clients, name) >= 0;
    portEXIT_CRITICAL(&integration_token_lock);
    return exists;
}

auth_integration_issue_result_t auth_mgr_issue_integration_token(
    const char* name,
    auth_integration_scope_t scope,
    char* buffer,
    uint32_t* id_out)
{
    if (buffer == NULL) {
        return AUTH_INTEGRATION_ISSUE_ERROR;
    }
    buffer[0] = '\0';
    if (!auth_mgr_integration_name_valid(name)) {
        return AUTH_INTEGRATION_ISSUE_INVALID_NAME;
    }
    if (scope != AUTH_INTEGRATION_SCOPE_READ &&
        scope != AUTH_INTEGRATION_SCOPE_CONTROL) {
        return AUTH_INTEGRATION_ISSUE_ERROR;
    }
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return AUTH_INTEGRATION_ISSUE_ERROR;
    }

    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(clients, &next_id);
    int slot = find_client_by_name(clients, name);
    const bool replacing = slot >= 0;
    if (slot < 0) {
        slot = find_free_client(clients);
    }
    if (slot < 0) {
        mbedtls_platform_zeroize(clients, sizeof(clients));
        xSemaphoreGive(integration_token_mutex);
        ESP_LOGW(TAG, "Refusing to pair '%s': all %d integration client slots are in use",
                 name, AUTH_INTEGRATION_MAX_CLIENTS);
        return AUTH_INTEGRATION_ISSUE_FULL;
    }

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1];
    integration_client_t* client = &clients[slot];
    memset(client, 0, sizeof(*client));
    generate_random_hex(token, AUTH_INTEGRATION_TOKEN_LEN);
    if (!hash_password(token, client->token_hash)) {
        // Persisting a zeroed digest would both hand out a token that cannot
        // be validated and make any token match after a second failure.
        ESP_LOGE(TAG, "Refusing to issue integration token: hashing failed");
        mbedtls_platform_zeroize(token, sizeof(token));
        mbedtls_platform_zeroize(clients, sizeof(clients));
        xSemaphoreGive(integration_token_mutex);
        return AUTH_INTEGRATION_ISSUE_ERROR;
    }
    client->active = true;
    client->id = take_client_id(&next_id);
    client->scope = (uint8_t)scope;
    strncpy(client->name, name, sizeof(client->name) - 1);
    client->created_at = integration_now();
    const uint32_t id = client->id;

    if (!persist_integration_clients(clients, next_id)) {
        mbedtls_platform_zeroize(token, sizeof(token));
        mbedtls_platform_zeroize(clients, sizeof(clients));
        xSemaphoreGive(integration_token_mutex);
        return AUTH_INTEGRATION_ISSUE_ERROR;
    }
    publish_integration_clients(clients, next_id);
    memcpy(buffer, token, sizeof(token));
    if (id_out != NULL) {
        *id_out = id;
    }
    mbedtls_platform_zeroize(token, sizeof(token));
    mbedtls_platform_zeroize(clients, sizeof(clients));
    xSemaphoreGive(integration_token_mutex);
    ESP_LOGI(TAG, "Integration client '%s' %s (%s, id %u)", name,
             replacing ? "re-paired" : "paired",
             auth_mgr_integration_scope_name(scope), (unsigned)id);
    return AUTH_INTEGRATION_ISSUE_OK;
}

auth_integration_revoke_result_t auth_mgr_revoke_integration_client(uint32_t id)
{
    if (id == 0) {
        return AUTH_INTEGRATION_REVOKE_NOT_FOUND;
    }
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return AUTH_INTEGRATION_REVOKE_ERROR;
    }
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(clients, &next_id);
    int slot = -1;
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (clients[i].active && clients[i].id == id) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        mbedtls_platform_zeroize(clients, sizeof(clients));
        xSemaphoreGive(integration_token_mutex);
        return AUTH_INTEGRATION_REVOKE_NOT_FOUND;
    }
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    memcpy(name, clients[slot].name, sizeof(name));
    mbedtls_platform_zeroize(&clients[slot], sizeof(clients[slot]));
    const bool saved = persist_integration_clients(clients, next_id);
    if (saved) {
        publish_integration_clients(clients, next_id);
    }
    mbedtls_platform_zeroize(clients, sizeof(clients));
    xSemaphoreGive(integration_token_mutex);
    if (!saved) {
        return AUTH_INTEGRATION_REVOKE_ERROR;
    }
    ESP_LOGI(TAG, "Integration client '%s' revoked (id %u)", name, (unsigned)id);
    return AUTH_INTEGRATION_REVOKE_OK;
}

bool auth_mgr_revoke_integration_token(void)
{
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(clients, &next_id);
    mbedtls_platform_zeroize(clients, sizeof(clients));
    // The table is kept (empty) rather than erased so next_id carries on and
    // a revoked credential id is never handed out again.
    const bool saved = persist_integration_clients(clients, next_id);
    if (saved) {
        publish_integration_clients(clients, next_id);
    }
    xSemaphoreGive(integration_token_mutex);
    if (!saved) {
        ESP_LOGE(TAG, "Failed to revoke integration clients");
        return false;
    }
    ESP_LOGI(TAG, "All integration clients revoked");
    return true;
}

// Held in PSRAM, and only while a test has one saved.
typedef struct {
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id;
} saved_clients_t;
static saved_clients_t* saved_clients_for_test = NULL;

bool auth_mgr_save_integration_clients_for_test(void)
{
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    if (saved_clients_for_test == NULL) {
        saved_clients_for_test = static_cast<saved_clients_t*>(
            heap_caps_calloc(1, sizeof(saved_clients_t), MALLOC_CAP_SPIRAM));
    }
    const bool ok = saved_clients_for_test != NULL;
    if (ok) {
        snapshot_integration_clients(saved_clients_for_test->clients,
                                     &saved_clients_for_test->next_id);
    }
    xSemaphoreGive(integration_token_mutex);
    return ok;
}

bool auth_mgr_restore_integration_clients_for_test(void)
{
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    saved_clients_t* saved = saved_clients_for_test;
    if (saved == NULL) {
        xSemaphoreGive(integration_token_mutex);
        return false;
    }
    integration_client_t current[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(current, &next_id);
    mbedtls_platform_zeroize(current, sizeof(current));
    if (saved->next_id > next_id) {
        next_id = saved->next_id;
    }
    const bool saved_ok = persist_integration_clients(saved->clients, next_id);
    if (saved_ok) {
        publish_integration_clients(saved->clients, next_id);
        mbedtls_platform_zeroize(saved, sizeof(*saved));
        heap_caps_free(saved);
        saved_clients_for_test = NULL;
    }
    xSemaphoreGive(integration_token_mutex);
    if (saved_ok) {
        ESP_LOGI(TAG, "Integration clients restored for a test");
    }
    return saved_ok;
}

// Writes last-used times back once they are LAST_USED_PERSIST_SEC newer than
// flash. Never waits for the mutex: a pairing or control write in progress
// just defers it to a later validation.
static void persist_last_used_if_due(void)
{
    bool due = false;
    portENTER_CRITICAL(&integration_token_lock);
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        if (state.clients[i].active &&
            state.clients[i].last_used_at - state.clients_persisted_last_used[i] >=
                LAST_USED_PERSIST_SEC) {
            due = true;
        }
    }
    portEXIT_CRITICAL(&integration_token_lock);
    if (!due || integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, 0) != pdTRUE) {
        return;
    }
    integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    uint32_t next_id = 0;
    snapshot_integration_clients(clients, &next_id);
    if (persist_integration_clients(clients, next_id)) {
        for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
            state.clients_persisted_last_used[i] = clients[i].last_used_at;
        }
    }
    mbedtls_platform_zeroize(clients, sizeof(clients));
    xSemaphoreGive(integration_token_mutex);
}

bool auth_mgr_validate_integration_token(const char* token)
{
    return auth_mgr_validate_integration_token_ex(token, NULL, NULL);
}

bool auth_mgr_validate_integration_token_ex(const char* token,
                                            uint32_t* id_out,
                                            auth_integration_scope_t* scope_out)
{
    if (token == NULL || strlen(token) != AUTH_INTEGRATION_TOKEN_LEN) {
        return false;
    }

    uint8_t token_hash[32];
    if (!hash_password(token, token_hash)) {
        return false;
    }
    const int64_t now = integration_now();
    bool valid = false;
    uint32_t id = 0;
    uint8_t scope = AUTH_INTEGRATION_SCOPE_READ;
    portENTER_CRITICAL(&integration_token_lock);
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        integration_client_t* client = &state.clients[i];
        // Every slot is compared so the time taken does not reveal which one
        // matched.
        const bool match = client->active &&
                           constant_time_equal(token_hash, client->token_hash,
                                               sizeof(token_hash));
        if (match && !valid) {
            valid = true;
            id = client->id;
            scope = client->scope;
            if (now != 0) {
                client->last_used_at = now;
            }
        }
    }
    portEXIT_CRITICAL(&integration_token_lock);
    mbedtls_platform_zeroize(token_hash, sizeof(token_hash));
    if (!valid) {
        return false;
    }
    if (id_out != NULL) {
        *id_out = id;
    }
    if (scope_out != NULL) {
        *scope_out = (auth_integration_scope_t)scope;
    }
    persist_last_used_if_due();
    return true;
}

bool auth_mgr_integration_client_active(uint32_t id)
{
    if (id == 0) {
        return false;
    }
    const int64_t now = integration_now();
    bool active = false;
    portENTER_CRITICAL(&integration_token_lock);
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        integration_client_t* client = &state.clients[i];
        if (client->active && client->id == id) {
            active = true;
            if (now != 0) {
                client->last_used_at = now;
            }
            break;
        }
    }
    portEXIT_CRITICAL(&integration_token_lock);
    return active;
}

bool auth_mgr_begin_control_write(uint32_t id)
{
    if (integration_token_mutex == NULL ||
        xSemaphoreTake(integration_token_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    bool valid = false;
    portENTER_CRITICAL(&integration_token_lock);
    for (int i = 0; id != 0 && i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        const integration_client_t* client = &state.clients[i];
        if (client->active && client->id == id) {
            valid = client->scope == AUTH_INTEGRATION_SCOPE_CONTROL;
            break;
        }
    }
    portEXIT_CRITICAL(&integration_token_lock);
    if (!valid) {
        xSemaphoreGive(integration_token_mutex);
    }
    return valid;
}

void auth_mgr_end_control_write(void)
{
    if (integration_token_mutex != NULL) {
        xSemaphoreGive(integration_token_mutex);
    }
}
