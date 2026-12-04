// Native tests for main/setup_pairing.cpp: the pairing window state machine
// (Closed -> Open -> Requested) and the rule that a code grants exactly what
// the device screen showed when it was read out.
//
// setup_pairing and auth_manager keep file-scope state, so each test runs in
// its own forked child (as test_auth_manager.cpp does).

#include "setup_pairing.h"

#include "auth_manager.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs_fake.h"
#include "psa/crypto.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

constexpr auth_integration_scope_t READ = AUTH_INTEGRATION_SCOPE_READ;
constexpr auth_integration_scope_t CONTROL = AUTH_INTEGRATION_SCOPE_CONTROL;
constexpr const char *HUB = "BlackDiamondHub";
constexpr const char *IP = "192.168.1.50";

void boot() {
    nvs_fake::reset();
    random_fake::reset();
    psa_fake::reset();
    timer_fake::set_us(1000000);
    auth_mgr_init();
}

std::string current_code() {
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    return setup_pairing_copy_code(code, nullptr) ? std::string(code) : "";
}

std::string open_window() {
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_start(code));
    return code;
}

setup_pairing_claim_result_t claim(const std::string &code,
                                   const char *name = nullptr,
                                   const auth_integration_scope_t *scope = nullptr,
                                   std::string *name_out = nullptr,
                                   auth_integration_scope_t *scope_out = nullptr) {
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {};
    char granted[AUTH_INTEGRATION_NAME_MAX + 1] = {};
    auth_integration_scope_t granted_scope = CONTROL;
    const setup_pairing_claim_result_t result = setup_pairing_claim(
        code.c_str(), name, scope, token, nullptr, granted, &granted_scope);
    if (name_out) *name_out = granted;
    if (scope_out) *scope_out = granted_scope;
    return result;
}

// Any six digits other than `code`.
std::string wrong_code(const std::string &code) {
    return code == "000000" ? "000001" : "000000";
}

const auth_integration_client_t *find_client(
    auth_integration_client_t *list, int count, const char *name) {
    for (int i = 0; i < count; ++i) {
        if (auth_mgr_integration_name_equal(list[i].name, name)) return &list[i];
    }
    return nullptr;
}

// --- tests -----------------------------------------------------------------

// Open with no request: the window shows, and a legacy code-only claim gets,
// Home Assistant with control (hass-macon today).
void test_open_window_grants_home_assistant_control() {
    boot();
    const std::string code = open_window();
    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(status.state == SETUP_PAIRING_STATE_OPEN);
    CHECK(std::strcmp(status.name, AUTH_INTEGRATION_DEFAULT_NAME) == 0);
    CHECK(status.scope == CONTROL);
    CHECK(status.requester_ip[0] == '\0');
    CHECK(current_code() == code);

    std::string name;
    auth_integration_scope_t scope = READ;
    CHECK(claim(code, nullptr, nullptr, &name, &scope) == SETUP_PAIRING_CLAIM_OK);
    CHECK(name == AUTH_INTEGRATION_DEFAULT_NAME);
    CHECK(scope == CONTROL);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(auth_mgr_integration_client_exists(AUTH_INTEGRATION_DEFAULT_NAME));
}

void test_request_outside_window_is_rejected() {
    boot();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_NOT_OPEN);
    char code[SETUP_PAIRING_CODE_LEN + 1];
    CHECK(setup_pairing_start_admin(code));
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_NOT_OPEN);
}

// A request reissues the code (a code read out before it must not work),
// restarts the timer and records who asked.
void test_request_reissues_code_and_restarts_timer() {
    boot();
    const std::string before = open_window();
    timer_fake::advance_ms(200 * 1000);
    const uint32_t generation = setup_pairing_get_status().generation;
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);

    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(status.state == SETUP_PAIRING_STATE_REQUESTED);
    CHECK(std::strcmp(status.name, HUB) == 0);
    CHECK(status.scope == READ);
    CHECK(status.requested_scope == READ);
    CHECK(std::strcmp(status.requester_ip, IP) == 0);
    CHECK(status.remaining_seconds == SETUP_PAIRING_WINDOW_SECONDS);
    CHECK(status.generation != generation);

    const std::string after = current_code();
    CHECK(after.size() == SETUP_PAIRING_CODE_LEN);
    CHECK(after != before);
    CHECK(claim(before) == SETUP_PAIRING_CLAIM_INVALID_CODE);

    std::string name;
    auth_integration_scope_t scope = CONTROL;
    CHECK(claim(after, nullptr, nullptr, &name, &scope) == SETUP_PAIRING_CLAIM_OK);
    CHECK(name == HUB);
    CHECK(scope == READ);
}

void test_second_request_conflicts() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string code = current_code();
    CHECK(setup_pairing_request("Intruder", CONTROL, "10.0.0.9") ==
          SETUP_PAIRING_REQUEST_ALREADY_REQUESTED);
    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(std::strcmp(status.name, HUB) == 0);
    CHECK(std::strcmp(status.requester_ip, IP) == 0);
    CHECK(current_code() == code);
}

// Name and slot problems surface at request time, before the approver is
// shown a code that could not work.
void test_request_validates_name_and_slots() {
    boot();
    open_window();
    CHECK(setup_pairing_request("bad\"name", READ, IP) ==
          SETUP_PAIRING_REQUEST_INVALID_NAME);
    CHECK(setup_pairing_request("", READ, IP) == SETUP_PAIRING_REQUEST_INVALID_NAME);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_OPEN);

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1];
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        const std::string name = "client" + std::to_string(i);
        CHECK(auth_mgr_issue_integration_token(name.c_str(), READ, token, nullptr) ==
              AUTH_INTEGRATION_ISSUE_OK);
    }
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_FULL);
    // Replacing an existing name needs no free slot.
    CHECK(setup_pairing_request("CLIENT0", CONTROL, IP) == SETUP_PAIRING_REQUEST_OK);
}

// Naming a client or scope other than the one shown is a failed attempt, and
// five of them close the window like five wrong codes do.
void test_mismatch_counts_as_failed_attempt() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string code = current_code();
    const auth_integration_scope_t control = CONTROL;
    const auth_integration_scope_t read = READ;

    CHECK(claim(code, "Other", &read) == SETUP_PAIRING_CLAIM_MISMATCH);
    CHECK(claim(code, HUB, &control) == SETUP_PAIRING_CLAIM_MISMATCH);
    CHECK(setup_pairing_get_status().failed_attempts == 2);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_REQUESTED);
    for (int i = 2; i < SETUP_PAIRING_MAX_ATTEMPTS - 1; ++i) {
        CHECK(claim(code, "Other") == SETUP_PAIRING_CLAIM_MISMATCH);
    }
    CHECK(claim(code, "Other") == SETUP_PAIRING_CLAIM_LOCKED);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(claim(code) == SETUP_PAIRING_CLAIM_NOT_OPEN);
    CHECK(!auth_mgr_integration_client_exists(HUB));
}

// A matching name is case-insensitive, like the slot lookup.
void test_matching_claim_succeeds() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, CONTROL, IP) == SETUP_PAIRING_REQUEST_OK);
    const auth_integration_scope_t control = CONTROL;
    std::string name;
    CHECK(claim(current_code(), "blackdiamondhub", &control, &name) ==
          SETUP_PAIRING_CLAIM_OK);
    CHECK(name == HUB);
}

// The approver can grant less than asked. The client still names the scope it
// asked for, and gets read.
void test_downgrade_grants_read() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, CONTROL, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string code = current_code();
    const uint32_t generation = setup_pairing_get_status().generation;
    CHECK(setup_pairing_downgrade());
    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(status.scope == READ);
    CHECK(status.requested_scope == CONTROL);
    CHECK(status.generation != generation);
    CHECK(current_code() == code);

    const auth_integration_scope_t control = CONTROL;
    auth_integration_scope_t scope = CONTROL;
    CHECK(claim(code, HUB, &control, nullptr, &scope) == SETUP_PAIRING_CLAIM_OK);
    CHECK(scope == READ);
    auth_integration_client_t list[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count = auth_mgr_list_integration_clients(list, AUTH_INTEGRATION_MAX_CLIENTS);
    const auth_integration_client_t *hub = find_client(list, count, HUB);
    CHECK(hub != nullptr && hub->scope == READ);
}

void test_regenerate_keeps_grant() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string old_code = current_code();
    CHECK(claim(wrong_code(old_code)) == SETUP_PAIRING_CLAIM_INVALID_CODE);
    char fresh[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_regenerate(fresh));
    CHECK(old_code != fresh);
    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(status.state == SETUP_PAIRING_STATE_REQUESTED);
    CHECK(std::strcmp(status.name, HUB) == 0);
    CHECK(status.failed_attempts == 0);
    CHECK(claim(old_code) == SETUP_PAIRING_CLAIM_INVALID_CODE);
    std::string name;
    CHECK(claim(fresh, nullptr, nullptr, &name) == SETUP_PAIRING_CLAIM_OK);
    CHECK(name == HUB);
}

// Deny is a plain cancel: the window and the request are gone.
void test_cancel_clears_request() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string code = current_code();
    setup_pairing_cancel();
    const setup_pairing_status_t status = setup_pairing_get_status();
    CHECK(status.state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(status.requester_ip[0] == '\0');
    CHECK(current_code().empty());
    CHECK(claim(code) == SETUP_PAIRING_CLAIM_NOT_OPEN);
    // A new window starts with the default grant again.
    open_window();
    CHECK(std::strcmp(setup_pairing_get_status().name, AUTH_INTEGRATION_DEFAULT_NAME) == 0);
}

void test_request_window_expires() {
    boot();
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    const std::string code = current_code();
    timer_fake::advance_ms((SETUP_PAIRING_WINDOW_SECONDS - 1) * 1000LL);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_REQUESTED);
    CHECK(!setup_pairing_get_status().expired);
    timer_fake::advance_ms(1000);
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(setup_pairing_get_status().expired);
    CHECK(claim(code) == SETUP_PAIRING_CLAIM_NOT_OPEN);
    // A new window clears it.
    open_window();
    CHECK(!setup_pairing_get_status().expired);
}

// Only a timeout counts as expired: a cancel (deny) does not, and neither
// does a credential-reset window running out.
void test_expired_only_after_timeout() {
    boot();
    open_window();
    setup_pairing_cancel();
    CHECK(!setup_pairing_get_status().expired);

    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_start_admin(code));
    timer_fake::advance_ms(SETUP_PAIRING_WINDOW_SECONDS * 1000LL);
    CHECK(!setup_pairing_get_status().active);
    CHECK(!setup_pairing_get_status().expired);

    open_window();
    setup_pairing_expire_for_test();
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(setup_pairing_get_status().expired);
}

// The admin (credential reset) window shares the code machinery but can
// never pair a client; it still authorizes the credential change.
void test_admin_window_cannot_pair() {
    boot();
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_start_admin(code));
    CHECK(setup_pairing_get_status().state == SETUP_PAIRING_STATE_CLOSED);
    CHECK(setup_pairing_get_status().active);
    CHECK(!setup_pairing_downgrade());
    CHECK(claim(code) == SETUP_PAIRING_CLAIM_NOT_OPEN);
    CHECK(setup_pairing_authorize(code) == SETUP_PAIRING_CLAIM_OK);
    CHECK(!setup_pairing_get_status().active);
}

// Pairing a second client leaves the first one's slot alone.
void test_second_client_keeps_first() {
    boot();
    CHECK(claim(open_window()) == SETUP_PAIRING_CLAIM_OK);
    open_window();
    CHECK(setup_pairing_request(HUB, READ, IP) == SETUP_PAIRING_REQUEST_OK);
    CHECK(claim(current_code()) == SETUP_PAIRING_CLAIM_OK);
    auth_integration_client_t list[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count = auth_mgr_list_integration_clients(list, AUTH_INTEGRATION_MAX_CLIENTS);
    CHECK(count == 2);
    const auth_integration_client_t *ha =
        find_client(list, count, AUTH_INTEGRATION_DEFAULT_NAME);
    CHECK(ha != nullptr && ha->scope == CONTROL);
}

// The admin API reads the code through copy_integration_code: it follows the
// integration window (open or requested) and never returns the code of a
// credential-reset window.
void test_integration_code_copy_skips_admin_window() {
    boot();
    char code[SETUP_PAIRING_CODE_LEN + 1] = {};
    setup_pairing_status_t status = {};
    CHECK(!setup_pairing_copy_integration_code(code, &status));
    CHECK(code[0] == '\0');

    const std::string opened = open_window();
    CHECK(setup_pairing_copy_integration_code(code, &status));
    CHECK(opened == code);
    CHECK(status.state == SETUP_PAIRING_STATE_OPEN);

    CHECK(setup_pairing_request(HUB, CONTROL, IP) == SETUP_PAIRING_REQUEST_OK);
    CHECK(setup_pairing_copy_integration_code(code, &status));
    CHECK(current_code() == code);
    CHECK(status.state == SETUP_PAIRING_STATE_REQUESTED);
    CHECK(std::strcmp(status.name, HUB) == 0);
    CHECK(status.generation == setup_pairing_get_status().generation);

    char admin[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_start_admin(admin));
    CHECK(!setup_pairing_copy_integration_code(code, &status));
    CHECK(code[0] == '\0');
    CHECK(status.state == SETUP_PAIRING_STATE_CLOSED);
}

// Read-only and New Code act on a pending request only (the device screen and
// the admin API offer them only then), and never on a credential-reset window.
void test_downgrade_and_regenerate_need_request() {
    boot();
    const std::string code = open_window();
    char fresh[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(!setup_pairing_downgrade());
    CHECK(!setup_pairing_regenerate(fresh));
    CHECK(setup_pairing_get_status().scope == CONTROL);
    CHECK(current_code() == code);

    char admin[SETUP_PAIRING_CODE_LEN + 1] = {};
    CHECK(setup_pairing_start_admin(admin));
    CHECK(!setup_pairing_regenerate(fresh));
    CHECK(current_code() == admin);
}

using Test = void (*)();

int run_test(const char *name, Test fn) {
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        g_failures = 0;
        fn();
        std::fflush(stdout);
        _exit(g_failures == 0 ? 0 : 1);
    }
    if (pid < 0) {
        std::printf("FAIL [%s]: fork failed\n", name);
        return 1;
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::printf("FAIL [%s]\n", name);
        return 1;
    }
    return 0;
}

}  // namespace

int main() {
    int failed = 0;
    int total = 0;
#define TEST(fn)                     \
    do {                             \
        ++total;                     \
        failed += run_test(#fn, fn); \
    } while (0)
    TEST(test_open_window_grants_home_assistant_control);
    TEST(test_request_outside_window_is_rejected);
    TEST(test_request_reissues_code_and_restarts_timer);
    TEST(test_second_request_conflicts);
    TEST(test_request_validates_name_and_slots);
    TEST(test_mismatch_counts_as_failed_attempt);
    TEST(test_matching_claim_succeeds);
    TEST(test_downgrade_grants_read);
    TEST(test_regenerate_keeps_grant);
    TEST(test_cancel_clears_request);
    TEST(test_request_window_expires);
    TEST(test_expired_only_after_timeout);
    TEST(test_admin_window_cannot_pair);
    TEST(test_second_client_keeps_first);
    TEST(test_integration_code_copy_skips_admin_window);
    TEST(test_downgrade_and_regenerate_need_request);
    std::printf("%d/%d setup_pairing tests passed\n", total - failed, total);
    return failed == 0 ? 0 : 1;
}
