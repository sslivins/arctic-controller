/*
 * Arctic Heat Pump Controller
 * Physical-presence setup/pairing authorization primitive.
 *
 * Generates a short-lived on-device code used to prove physical presence.
 * Consumed by two independent flows: first-boot administrator credential
 * securing and integration client pairing.
 *
 * An integration window always holds the grant its code stands for, and the
 * device screen shows it, so the person reading the code out knows what it
 * grants. Until a client files a request the grant is the legacy default
 * ("Home Assistant", control). A request names the client and scope, and
 * reissues the code so a code read out before the request cannot be used for
 * it. Everything here is RAM only.
 */
#include "setup_pairing.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <mbedtls/platform_util.h>
#include <stdio.h>
#include <string.h>

static const char* TAG = "setup_pairing";

static struct {
    bool active;
    setup_pairing_purpose_t purpose;
    char code[SETUP_PAIRING_CODE_LEN + 1];
    int64_t deadline_us;
    uint8_t failed_attempts;
    uint32_t generation;
    bool requested;
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    auth_integration_scope_t scope;
    auth_integration_scope_t requested_scope;
    char requester_ip[SETUP_PAIRING_IP_MAX + 1];
    // The last integration window timed out; see setup_pairing_status_t.
    bool expired;
} state = {};

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;

static void clear_locked(void)
{
    mbedtls_platform_zeroize(state.code, sizeof(state.code));
    state.active = false;
    state.purpose = SETUP_PAIRING_PURPOSE_INTEGRATION;
    state.deadline_us = 0;
    state.failed_attempts = 0;
    state.requested = false;
    state.name[0] = '\0';
    state.scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    state.requested_scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    state.requester_ip[0] = '\0';
    state.expired = false;
    state.generation++;
}

static bool expired_locked(int64_t now_us)
{
    if (state.active && now_us >= state.deadline_us) {
        const bool integration =
            state.purpose == SETUP_PAIRING_PURPOSE_INTEGRATION;
        clear_locked();
        state.expired = integration;
        return true;
    }
    return false;
}

static bool integration_open_locked(void)
{
    expired_locked(esp_timer_get_time());
    return state.active && state.purpose == SETUP_PAIRING_PURPOSE_INTEGRATION;
}

static bool valid_code_shape(const char* code)
{
    if (code == NULL || strlen(code) != SETUP_PAIRING_CODE_LEN) {
        return false;
    }
    for (size_t i = 0; i < SETUP_PAIRING_CODE_LEN; ++i) {
        if (code[i] < '0' || code[i] > '9') {
            return false;
        }
    }
    return true;
}

static bool constant_time_code_equal(const char* lhs, const char* rhs)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < SETUP_PAIRING_CODE_LEN; ++i) {
        difference |= (uint8_t)lhs[i] ^ (uint8_t)rhs[i];
    }
    return difference == 0;
}

static void generate_code(char* code)
{
    static const uint32_t CODE_SPACE = 1000000U;
    static const uint32_t UNBIASED_LIMIT =
        UINT32_MAX - (UINT32_MAX % CODE_SPACE);
    uint32_t random_value;
    do {
        random_value = esp_random();
    } while (random_value >= UNBIASED_LIMIT);
    snprintf(code, SETUP_PAIRING_CODE_LEN + 1, "%06lu",
             (unsigned long)(random_value % CODE_SPACE));
}

// A new code must differ from the one it replaces, or a code read out before
// a request would still work for it.
static void generate_different_code(char* code, const char* previous)
{
    do {
        generate_code(code);
    } while (previous[0] != '\0' &&
             constant_time_code_equal(code, previous));
}

static bool start(setup_pairing_purpose_t purpose, char* code_out)
{
    if (code_out == NULL) {
        return false;
    }

    char code[SETUP_PAIRING_CODE_LEN + 1];
    generate_code(code);

    portENTER_CRITICAL(&state_lock);
    clear_locked();
    memcpy(state.code, code, sizeof(code));
    state.purpose = purpose;
    state.deadline_us =
        esp_timer_get_time() + (int64_t)SETUP_PAIRING_WINDOW_SECONDS * 1000000LL;
    if (purpose == SETUP_PAIRING_PURPOSE_INTEGRATION) {
        snprintf(state.name, sizeof(state.name), "%s",
                 AUTH_INTEGRATION_DEFAULT_NAME);
    }
    state.active = true;
    memcpy(code_out, code, sizeof(code));
    portEXIT_CRITICAL(&state_lock);

    mbedtls_platform_zeroize(code, sizeof(code));
    ESP_LOGI(TAG, "Physical pairing window opened for %u seconds",
             SETUP_PAIRING_WINDOW_SECONDS);
    return true;
}

bool setup_pairing_start(char* code_out)
{
    return start(SETUP_PAIRING_PURPOSE_INTEGRATION, code_out);
}

bool setup_pairing_start_admin(char* code_out)
{
    return start(SETUP_PAIRING_PURPOSE_ADMIN, code_out);
}

void setup_pairing_cancel(void)
{
    portENTER_CRITICAL(&state_lock);
    clear_locked();
    portEXIT_CRITICAL(&state_lock);
    ESP_LOGI(TAG, "Physical pairing window closed");
}

static bool request_pending_locked(void)
{
    return integration_open_locked() && state.requested;
}

static setup_pairing_status_t status_locked(int64_t now_us)
{
    setup_pairing_status_t result = {};
    expired_locked(now_us);
    result.active = state.active;
    result.failed_attempts = state.failed_attempts;
    result.purpose = state.purpose;
    result.generation = state.generation;
    result.expired = !state.active && state.expired;
    if (state.active) {
        const int64_t remaining_us = state.deadline_us - now_us;
        result.remaining_seconds =
            (uint32_t)((remaining_us + 999999LL) / 1000000LL);
    }
    if (state.active && state.purpose == SETUP_PAIRING_PURPOSE_INTEGRATION) {
        result.state = state.requested ? SETUP_PAIRING_STATE_REQUESTED
                                       : SETUP_PAIRING_STATE_OPEN;
        memcpy(result.name, state.name, sizeof(result.name));
        result.scope = state.scope;
        result.requested_scope = state.requested_scope;
        memcpy(result.requester_ip, state.requester_ip,
               sizeof(result.requester_ip));
    } else {
        result.state = SETUP_PAIRING_STATE_CLOSED;
    }
    return result;
}

setup_pairing_status_t setup_pairing_get_status(void)
{
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const setup_pairing_status_t result = status_locked(now_us);
    portEXIT_CRITICAL(&state_lock);
    return result;
}

void setup_pairing_expire_for_test(void)
{
    portENTER_CRITICAL(&state_lock);
    if (state.active) {
        state.deadline_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&state_lock);
}

bool setup_pairing_copy_integration_code(
    char* code_out,
    setup_pairing_status_t* status_out)
{
    if (code_out == NULL) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const setup_pairing_status_t status = status_locked(now_us);
    const bool open = status.state != SETUP_PAIRING_STATE_CLOSED;
    if (open) {
        memcpy(code_out, state.code, SETUP_PAIRING_CODE_LEN + 1);
    } else {
        code_out[0] = '\0';
    }
    portEXIT_CRITICAL(&state_lock);
    if (status_out != NULL) {
        *status_out = status;
    }
    return open;
}

bool setup_pairing_copy_code(char* code_out, uint32_t* generation_out)
{
    if (code_out == NULL) {
        return false;
    }
    portENTER_CRITICAL(&state_lock);
    expired_locked(esp_timer_get_time());
    const bool active = state.active;
    if (active) {
        memcpy(code_out, state.code, SETUP_PAIRING_CODE_LEN + 1);
    } else {
        code_out[0] = '\0';
    }
    if (generation_out != NULL) {
        *generation_out = state.generation;
    }
    portEXIT_CRITICAL(&state_lock);
    return active;
}

setup_pairing_request_result_t setup_pairing_request(
    const char* name,
    auth_integration_scope_t scope,
    const char* requester_ip)
{
    // Checked first so the approver is never shown a code that cannot work.
    const auth_integration_issue_result_t available =
        auth_mgr_can_issue_integration_token(name);
    char code[SETUP_PAIRING_CODE_LEN + 1];

    portENTER_CRITICAL(&state_lock);
    if (!integration_open_locked()) {
        portEXIT_CRITICAL(&state_lock);
        return SETUP_PAIRING_REQUEST_NOT_OPEN;
    }
    if (state.requested) {
        portEXIT_CRITICAL(&state_lock);
        return SETUP_PAIRING_REQUEST_ALREADY_REQUESTED;
    }
    if (available == AUTH_INTEGRATION_ISSUE_INVALID_NAME) {
        portEXIT_CRITICAL(&state_lock);
        return SETUP_PAIRING_REQUEST_INVALID_NAME;
    }
    if (available != AUTH_INTEGRATION_ISSUE_OK) {
        portEXIT_CRITICAL(&state_lock);
        return SETUP_PAIRING_REQUEST_FULL;
    }

    generate_different_code(code, state.code);
    memcpy(state.code, code, sizeof(code));
    state.requested = true;
    snprintf(state.name, sizeof(state.name), "%s", name);
    state.scope = scope;
    state.requested_scope = scope;
    snprintf(state.requester_ip, sizeof(state.requester_ip), "%s",
             requester_ip != NULL ? requester_ip : "");
    state.failed_attempts = 0;
    state.deadline_us =
        esp_timer_get_time() + (int64_t)SETUP_PAIRING_WINDOW_SECONDS * 1000000LL;
    state.generation++;
    portEXIT_CRITICAL(&state_lock);

    mbedtls_platform_zeroize(code, sizeof(code));
    ESP_LOGI(TAG, "Pairing request filed for \"%s\" (%s)", name,
             auth_mgr_integration_scope_name(scope));
    return SETUP_PAIRING_REQUEST_OK;
}

bool setup_pairing_regenerate(char* code_out)
{
    char code[SETUP_PAIRING_CODE_LEN + 1];
    portENTER_CRITICAL(&state_lock);
    if (!request_pending_locked()) {
        portEXIT_CRITICAL(&state_lock);
        return false;
    }
    generate_different_code(code, state.code);
    memcpy(state.code, code, sizeof(code));
    state.failed_attempts = 0;
    state.generation++;
    if (code_out != NULL) {
        memcpy(code_out, code, sizeof(code));
    }
    portEXIT_CRITICAL(&state_lock);
    mbedtls_platform_zeroize(code, sizeof(code));
    ESP_LOGI(TAG, "Pairing code reissued");
    return true;
}

bool setup_pairing_downgrade(void)
{
    portENTER_CRITICAL(&state_lock);
    const bool open = request_pending_locked();
    if (open) {
        state.scope = AUTH_INTEGRATION_SCOPE_READ;
        state.generation++;
    }
    portEXIT_CRITICAL(&state_lock);
    if (open) {
        ESP_LOGI(TAG, "Pairing grant downgraded to read-only");
    }
    return open;
}

// Counts a failed attempt; closes the window at the limit.
static setup_pairing_claim_result_t fail_attempt_locked(
    setup_pairing_claim_result_t result)
{
    state.failed_attempts++;
    if (state.failed_attempts >= SETUP_PAIRING_MAX_ATTEMPTS) {
        clear_locked();
        return SETUP_PAIRING_CLAIM_LOCKED;
    }
    return result;
}

// Verifies the code (and, for a claim, the client and scope it names) and
// closes the window. The grant is copied out under the same lock, so a
// concurrent downgrade either lands before the claim or not at all.
static setup_pairing_claim_result_t consume_code(
    const char* code,
    bool integration,
    const char* name,
    const auth_integration_scope_t* scope,
    char* name_out,
    auth_integration_scope_t* scope_out)
{
    const bool shape_valid = valid_code_shape(code);
    setup_pairing_claim_result_t result = SETUP_PAIRING_CLAIM_OK;

    portENTER_CRITICAL(&state_lock);
    expired_locked(esp_timer_get_time());
    if (!state.active ||
        (integration && state.purpose != SETUP_PAIRING_PURPOSE_INTEGRATION)) {
        portEXIT_CRITICAL(&state_lock);
        return SETUP_PAIRING_CLAIM_NOT_OPEN;
    }

    if (!shape_valid || !constant_time_code_equal(code, state.code)) {
        result = fail_attempt_locked(SETUP_PAIRING_CLAIM_INVALID_CODE);
    } else if (integration &&
               ((name != NULL &&
                 !auth_mgr_integration_name_equal(name, state.name)) ||
                (scope != NULL && *scope != state.requested_scope))) {
        result = fail_attempt_locked(SETUP_PAIRING_CLAIM_MISMATCH);
    } else {
        if (name_out != NULL) {
            memcpy(name_out, state.name, sizeof(state.name));
        }
        if (scope_out != NULL) {
            *scope_out = state.scope;
        }
        // Close before persisting so concurrent requests cannot claim twice.
        clear_locked();
    }
    portEXIT_CRITICAL(&state_lock);
    if (result != SETUP_PAIRING_CLAIM_OK) {
        ESP_LOGW(TAG, "Rejected pairing claim");
    }
    return result;
}

setup_pairing_claim_result_t setup_pairing_claim(
    const char* code,
    const char* name,
    const auth_integration_scope_t* scope,
    char* token_out,
    uint32_t* id_out,
    char* name_out,
    auth_integration_scope_t* scope_out)
{
    if (token_out == NULL) {
        return SETUP_PAIRING_CLAIM_STORAGE_ERROR;
    }
    token_out[0] = '\0';

    // Checked before the code is consumed, so the user can free a slot and
    // retry with the same code. The grant cannot change name without a new
    // code, so checking the current one is enough.
    const setup_pairing_status_t pairing = setup_pairing_get_status();
    if (pairing.state != SETUP_PAIRING_STATE_CLOSED) {
        const auth_integration_issue_result_t available =
            auth_mgr_can_issue_integration_token(pairing.name);
        if (available == AUTH_INTEGRATION_ISSUE_INVALID_NAME) {
            return SETUP_PAIRING_CLAIM_INVALID_NAME;
        }
        if (available == AUTH_INTEGRATION_ISSUE_FULL) {
            return SETUP_PAIRING_CLAIM_FULL;
        }
    }

    char granted_name[AUTH_INTEGRATION_NAME_MAX + 1] = {};
    auth_integration_scope_t granted_scope = AUTH_INTEGRATION_SCOPE_CONTROL;
    const setup_pairing_claim_result_t authorization = consume_code(
        code, true, name, scope, granted_name, &granted_scope);
    if (authorization != SETUP_PAIRING_CLAIM_OK) {
        return authorization;
    }

    switch (auth_mgr_issue_integration_token(
        granted_name, granted_scope, token_out, id_out)) {
    case AUTH_INTEGRATION_ISSUE_OK:
        break;
    case AUTH_INTEGRATION_ISSUE_FULL:
        // Another pairing took the last slot after the check above.
        return SETUP_PAIRING_CLAIM_FULL;
    case AUTH_INTEGRATION_ISSUE_INVALID_NAME:
        return SETUP_PAIRING_CLAIM_INVALID_NAME;
    default:
        ESP_LOGE(TAG, "Could not persist token for pairing claim");
        return SETUP_PAIRING_CLAIM_STORAGE_ERROR;
    }

    if (name_out != NULL) {
        memcpy(name_out, granted_name, sizeof(granted_name));
    }
    if (scope_out != NULL) {
        *scope_out = granted_scope;
    }
    ESP_LOGI(TAG, "Integration pairing claim completed");
    return SETUP_PAIRING_CLAIM_OK;
}

setup_pairing_claim_result_t setup_pairing_authorize(const char* code)
{
    const setup_pairing_claim_result_t result =
        consume_code(code, false, NULL, NULL, NULL, NULL);
    if (result == SETUP_PAIRING_CLAIM_OK) {
        ESP_LOGI(TAG, "Physical administrator authorization completed");
    }
    return result;
}
