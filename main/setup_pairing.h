/*
 * Arctic Heat Pump Controller
 * Physical-presence setup/pairing authorization primitive.
 *
 * Generates a short-lived on-device code proving physical presence. Consumed
 * by first-boot administrator credential securing and Home Assistant pairing.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "auth_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SETUP_PAIRING_CODE_LEN 6
#define SETUP_PAIRING_WINDOW_SECONDS 300
#define SETUP_PAIRING_MAX_ATTEMPTS 5
// Long enough for an IPv6 address in text form.
#define SETUP_PAIRING_IP_MAX 46

typedef enum {
    // Pairs an integration client (Home Assistant, hubs).
    SETUP_PAIRING_PURPOSE_INTEGRATION,
    // Authorizes first-boot credential replacement only; cannot pair a client.
    SETUP_PAIRING_PURPOSE_ADMIN,
} setup_pairing_purpose_t;

// Integration windows only: what the open window will grant.
typedef enum {
    SETUP_PAIRING_STATE_CLOSED,
    // Waiting. The code grants the legacy default, "Home Assistant" with
    // control, unless a client files a request first.
    SETUP_PAIRING_STATE_OPEN,
    // A client asked for a name and scope. The code was reissued and grants
    // exactly that request.
    SETUP_PAIRING_STATE_REQUESTED,
} setup_pairing_state_t;

typedef struct {
    bool active;
    uint32_t remaining_seconds;
    uint8_t failed_attempts;
    setup_pairing_purpose_t purpose;
    // CLOSED unless an integration window is active.
    setup_pairing_state_t state;
    // Changes whenever the code or the grant changes, so the screen knows to
    // re-read them.
    uint32_t generation;
    // The client the code will pair, the scope it will get, and the scope the
    // client asked for (they differ once the approver downgrades).
    char name[AUTH_INTEGRATION_NAME_MAX + 1];
    auth_integration_scope_t scope;
    auth_integration_scope_t requested_scope;
    // Address of the requesting client; empty for the default grant.
    char requester_ip[SETUP_PAIRING_IP_MAX + 1];
    // No window is open and the last integration window closed because its
    // time ran out (not a claim, cancel or deny), so its code expired.
    bool expired;
} setup_pairing_status_t;

typedef enum {
    SETUP_PAIRING_CLAIM_OK,
    SETUP_PAIRING_CLAIM_NOT_OPEN,
    SETUP_PAIRING_CLAIM_INVALID_CODE,
    SETUP_PAIRING_CLAIM_LOCKED,
    SETUP_PAIRING_CLAIM_STORAGE_ERROR,
    // The client name is new and every integration client slot is in use.
    // The code is not consumed.
    SETUP_PAIRING_CLAIM_FULL,
    SETUP_PAIRING_CLAIM_INVALID_NAME,
    // The claim named a client or scope other than the one the window grants.
    // Counts as a failed attempt.
    SETUP_PAIRING_CLAIM_MISMATCH,
} setup_pairing_claim_result_t;

typedef enum {
    SETUP_PAIRING_REQUEST_OK,
    // No integration window is open.
    SETUP_PAIRING_REQUEST_NOT_OPEN,
    // This window already holds a request.
    SETUP_PAIRING_REQUEST_ALREADY_REQUESTED,
    SETUP_PAIRING_REQUEST_INVALID_NAME,
    // The name is new and every client slot is in use.
    SETUP_PAIRING_REQUEST_FULL,
} setup_pairing_request_result_t;

/**
 * @brief Open a new physical pairing window for an integration client.
 *
 * Starting a window does not revoke any integration token. A claim replaces
 * only the token of the client the window grants.
 *
 * @param code_out Receives the six-digit code (SETUP_PAIRING_CODE_LEN + 1).
 */
bool setup_pairing_start(char* code_out);

/**
 * @brief Open a window that can only authorize credential replacement.
 */
bool setup_pairing_start_admin(char* code_out);

/**
 * @brief Cancel and erase the active pairing code (also: deny a request).
 */
void setup_pairing_cancel(void);

/**
 * @brief Read the current pairing-window status.
 */
setup_pairing_status_t setup_pairing_get_status(void);

/**
 * @brief Copy the active code. For the device screen (and test firmware):
 *        a request reissues the code, and the new one is shown only to
 *        someone at the controller or an administrator.
 *
 * Returns the code of any window, including a credential-reset window.
 *
 * @param generation_out Optional; the generation the code belongs to.
 * @return false if no window is active.
 */
bool setup_pairing_copy_code(char* code_out, uint32_t* generation_out);

/**
 * @brief Copy the code and status of the open integration window, atomically.
 *
 * For the admin API. Never returns the code of a credential-reset window.
 *
 * @param status_out Optional; the status the code belongs to.
 * @return false (and an empty code) unless an integration window is open.
 */
bool setup_pairing_copy_integration_code(
    char* code_out,
    setup_pairing_status_t* status_out);

/**
 * @brief File a client's request with the open integration window.
 *
 * The window then grants exactly @p name with @p scope. A fresh code is
 * issued (the old one stops working), the failed-attempt count resets and
 * the window timer restarts. One request per window.
 *
 * @param requester_ip Shown to the approver; may be NULL.
 */
setup_pairing_request_result_t setup_pairing_request(
    const char* name,
    auth_integration_scope_t scope,
    const char* requester_ip);

/**
 * @brief Issue a new code for a pending request, keeping its grant and timer.
 *
 * @return false unless an integration window holds a request.
 */
bool setup_pairing_regenerate(char* code_out);

/**
 * @brief Make a pending request grant read-only access instead.
 *
 * The code stays the same. A claim still names the scope the client asked
 * for; it receives the downgraded one.
 *
 * @return false unless an integration window holds a request.
 */
bool setup_pairing_downgrade(void);

/**
 * @brief Claim the active pairing window and issue the token it grants.
 *
 * Adds the granted client, or replaces its token if it is already paired.
 * Other clients keep their tokens.
 *
 * @param code Six-digit code displayed on the physical controller.
 * @param name Optional (NULL); must match the granted client if given.
 * @param scope Optional (NULL); must match the requested scope if given.
 * @param token_out Receives the one-time plaintext integration token.
 * @param id_out Optional; receives the client's credential id.
 * @param name_out Optional; receives the paired client's name
 *        (AUTH_INTEGRATION_NAME_MAX + 1).
 * @param scope_out Optional; receives the granted scope.
 */
setup_pairing_claim_result_t setup_pairing_claim(
    const char* code,
    const char* name,
    const auth_integration_scope_t* scope,
    char* token_out,
    uint32_t* id_out,
    char* name_out,
    auth_integration_scope_t* scope_out);

/**
 * @brief Test firmware only: end the open window as if its time ran out.
 */
void setup_pairing_expire_for_test(void);

/**
 * @brief Consume the physical pairing code without issuing an HA token.
 *
 * Used for first-boot administrator credential replacement. Accepts the code
 * of any window.
 */
setup_pairing_claim_result_t setup_pairing_authorize(const char* code);

#ifdef __cplusplus
}
#endif
