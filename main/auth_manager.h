/*
 * Arctic Heat Pump Controller
 * Authentication Manager - Session and API Key Management
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Session token length (32 hex chars = 128 bits)
#define AUTH_SESSION_TOKEN_LEN 32
// API key length (32 hex chars)
#define AUTH_API_KEY_LEN 32
// Home Assistant integration token length (64 hex chars = 256 bits)
#define AUTH_INTEGRATION_TOKEN_LEN 64
// Maximum concurrent sessions
#define AUTH_MAX_SESSIONS 4
// Session lifetime in seconds (30 days from sign-in). Sessions are kept in
// NVS, so they survive reboots and OTA updates.
#define AUTH_SESSION_LIFETIME_SEC (30 * 24 * 60 * 60)
// Maximum username length
#define AUTH_MAX_USERNAME_LEN 32
// Maximum password length
#define AUTH_MAX_PASSWORD_LEN 64
// Minimum password length, enforced by every path that sets credentials.
//
// NIST SP 800-63B puts the floor at 8 and is explicit that length rules are
// not what stops online guessing -- throttling is. /login applies an
// exponential cooldown after repeated failures (see api_server.cpp), which is
// what makes a password of this length safe; raising this number instead
// would cost every user real effort while barely inconveniencing a dictionary
// attack, since human-chosen 12-character passwords are in the same wordlists
// as 8-character ones.
#define AUTH_MIN_PASSWORD_LEN 8
// Stringify helpers so user-facing messages cannot drift from the value above.
#define AUTH_STRINGIFY_(x) #x
#define AUTH_STRINGIFY(x) AUTH_STRINGIFY_(x)
// Factory sign-in. Shipping units boot with these, and
// auth_mgr_credentials_change_required() reports true while they are in place
// so the web UI forces a replacement before anything else can be done.
#define AUTH_FACTORY_USERNAME "arctic"
#define AUTH_FACTORY_PASSWORD "arctic"

/**
 * @brief Initialize authentication manager
 *        Loads settings from NVS
 */
void auth_mgr_init(void);

// ============================================================================
// Web Authentication (username/password + session)
// ============================================================================

/**
 * @brief Check if web authentication is enabled
 * @return true if web auth is required
 */
bool auth_mgr_web_auth_enabled(void);

/**
 * @brief Enable or disable web authentication
 * @param enabled true to enable, false to disable
 */
void auth_mgr_set_web_auth_enabled(bool enabled);

/**
 * @brief Set web authentication credentials
 * @param username Username (NULL to keep existing)
 * @param password Password (NULL to keep existing, will be hashed)
 * @return true on success
 */
bool auth_mgr_set_credentials(const char* username, const char* password);

/**
 * @brief Check whether the factory credentials still need replacement.
 */
bool auth_mgr_credentials_change_required(void);

/**
 * @brief True when web sign-in setup is complete: a password is set and it
 * isn't the factory one. Gates the settings-backup export.
 */
bool auth_mgr_setup_complete(void);

/**
 * @brief Get the current username
 * @return Username string (empty if not set)
 */
const char* auth_mgr_get_username(void);

/**
 * @brief Validate username/password and create session
 * @param username Username to validate
 * @param password Password to validate
 * @param session_token Buffer to receive session token (must be AUTH_SESSION_TOKEN_LEN+1)
 * @return true if credentials valid and session created
 */
bool auth_mgr_login(const char* username, const char* password, char* session_token);

/**
 * @brief Validate a session token
 * @param token Session token to validate
 * @return true if session is valid and not expired
 */
bool auth_mgr_validate_session(const char* token);

/**
 * @brief Invalidate/logout a session
 * @param token Session token to invalidate
 */
void auth_mgr_logout(const char* token);

/**
 * @brief Invalidate all sessions (force re-login)
 */
void auth_mgr_logout_all(void);

// ============================================================================
// API Key Authentication
// ============================================================================

/**
 * @brief Check if API key authentication is enabled.
 * @return true; remote API authentication is mandatory.
 */
bool auth_mgr_api_auth_enabled(void);

/**
 * @brief Set API key authentication.
 * @param enabled must be true; disabling is rejected.
 */
void auth_mgr_set_api_auth_enabled(bool enabled);

/**
 * @brief Get the current API key
 * @param buffer Buffer to receive key (must be AUTH_API_KEY_LEN+1)
 * @return true if API key exists
 */
bool auth_mgr_get_api_key(char* buffer);

/**
 * @brief Regenerate the API key
 * @param buffer Buffer to receive new key (must be AUTH_API_KEY_LEN+1)
 * @return true on success
 */
bool auth_mgr_regenerate_api_key(char* buffer);

/**
 * @brief Validate an API key
 * @param key API key to validate
 * @return true if key matches
 */
bool auth_mgr_validate_api_key(const char* key);

// ============================================================================
// Integration Clients (Home Assistant and other local integrations)
//
// Up to AUTH_INTEGRATION_MAX_CLIENTS named clients, each with its own token
// and scope. Pairing a client adds or replaces only the slot with that name
// (names compare case-insensitively), so pairing a second consumer never
// rotates the first one's token. Only the SHA-256 of each token is stored.
//
// Every issued token gets a fresh credential id. Sessions that authenticated
// with a token (WebSocket clients, control writes) hold on to that id and stop
// working as soon as the slot is revoked or re-paired.
// ============================================================================

#define AUTH_INTEGRATION_MAX_CLIENTS 4
// Client name, in bytes (UTF-8), excluding the terminator.
#define AUTH_INTEGRATION_NAME_MAX 32
// The slot a pre-named-client controller's single token migrates into, and the
// name a pairing request without a name gets (hass-macon does not send one).
#define AUTH_INTEGRATION_DEFAULT_NAME "Home Assistant"

typedef enum {
    // State, capabilities, diagnostics, the WebSocket and OTA status reads.
    AUTH_INTEGRATION_SCOPE_READ = 0,
    // Everything read allows, plus the control endpoints and OTA installs.
    AUTH_INTEGRATION_SCOPE_CONTROL = 1,
} auth_integration_scope_t;

typedef struct {
    uint32_t id;
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    auth_integration_scope_t scope;
    // Unix seconds; 0 when unknown (the clock was not set, or a token that
    // predates named clients).
    int64_t created_at;
    int64_t last_used_at;
} auth_integration_client_t;

typedef enum {
    AUTH_INTEGRATION_ISSUE_OK,
    AUTH_INTEGRATION_ISSUE_INVALID_NAME,
    // The name is new and every slot is taken.
    AUTH_INTEGRATION_ISSUE_FULL,
    // Hashing or NVS failed; nothing changed.
    AUTH_INTEGRATION_ISSUE_ERROR,
} auth_integration_issue_result_t;

typedef enum {
    AUTH_INTEGRATION_REVOKE_OK,
    AUTH_INTEGRATION_REVOKE_NOT_FOUND,
    AUTH_INTEGRATION_REVOKE_ERROR,
} auth_integration_revoke_result_t;

const char* auth_mgr_integration_scope_name(auth_integration_scope_t scope);
// Parses "read" / "control". Returns false for anything else.
bool auth_mgr_parse_integration_scope(
    const char* text, auth_integration_scope_t* scope_out);
// 1..AUTH_INTEGRATION_NAME_MAX bytes, not blank, no control characters, no
// '"' or '\\'.
bool auth_mgr_integration_name_valid(const char* name);

/**
 * @brief Check whether any integration client is paired.
 */
bool auth_mgr_has_integration_token(void);

/**
 * @brief Copy the paired clients into @p out (oldest slot first).
 * @return The number of clients written.
 */
int auth_mgr_list_integration_clients(auth_integration_client_t* out, int max);

/**
 * @brief Whether pairing @p name would succeed: the name is valid and either
 *        already has a slot or a slot is free. Lets a pairing claim fail
 *        before it consumes the one-time code.
 */
auth_integration_issue_result_t auth_mgr_can_issue_integration_token(
    const char* name);

// Client names are matched case-insensitively (ASCII), as the store does.
bool auth_mgr_integration_name_equal(const char* lhs, const char* rhs);

// Whether a client with @p name is paired (pairing it would replace it).
bool auth_mgr_integration_client_exists(const char* name);

/**
 * @brief Generate and persist a token for the named client.
 *
 * Replaces the token of an existing client with that name (its scope is
 * replaced too), otherwise takes a free slot. Other clients are untouched.
 * The plaintext token is returned once; only its SHA-256 hash is stored.
 * Must only be called from a physically authorized pairing flow.
 *
 * @param buffer Receives the token (AUTH_INTEGRATION_TOKEN_LEN+1). Emptied on
 *        failure.
 * @param id_out Optional; receives the new credential id.
 */
auth_integration_issue_result_t auth_mgr_issue_integration_token(
    const char* name,
    auth_integration_scope_t scope,
    char* buffer,
    uint32_t* id_out);

/**
 * @brief Revoke one client by credential id.
 */
auth_integration_revoke_result_t auth_mgr_revoke_integration_client(
    uint32_t id);

/**
 * @brief Revoke every integration client.
 * @return true when revocation was committed to NVS.
 */
bool auth_mgr_revoke_integration_token(void);

/**
 * @brief Test firmware only: keep a copy of the client table (tokens
 * included) so a test can start from an empty table and put the clients it
 * found back afterwards. Replaces any earlier copy.
 * @return false when out of memory.
 */
bool auth_mgr_save_integration_clients_for_test(void);

/**
 * @brief Test firmware only: replace the client table with the saved copy
 * and drop it. Ids keep counting up, so ids handed out meanwhile are not
 * reused.
 * @return false when nothing is saved or the table cannot be written.
 */
bool auth_mgr_restore_integration_clients_for_test(void);

/**
 * @brief Strictly validate an integration credential.
 *
 * Unlike the legacy API key helper, this never bypasses authentication based
 * on web/API authentication settings.
 */
bool auth_mgr_validate_integration_token(const char* token);

/**
 * @brief Validate a token and return its credential id and scope atomically.
 *
 * Also records the use (last_used_at). Either output may be NULL.
 */
bool auth_mgr_validate_integration_token_ex(
    const char* token,
    uint32_t* id_out,
    auth_integration_scope_t* scope_out);

/**
 * @brief Whether the credential id is still paired. Records a use when it is.
 *
 * Only touches RAM, so it is safe from tasks with PSRAM stacks (the
 * WebSocket push task); the last-used time reaches flash on a later
 * validation.
 */
bool auth_mgr_integration_client_active(uint32_t id);

/**
 * @brief Reserve a control write for an authenticated integration request.
 *
 * Succeeds only while the credential is still paired with control scope. The
 * integration-token transaction mutex remains held until
 * auth_mgr_end_control_write(), preventing re-pairing or revocation from
 * racing the check and the bus write.
 */
bool auth_mgr_begin_control_write(uint32_t id);

/**
 * @brief Release the reservation acquired by auth_mgr_begin_control_write().
 */
void auth_mgr_end_control_write(void);

#ifdef __cplusplus
}
#endif
