// Native unit tests for main/auth_manager.cpp -- the two things the device
// suite structurally cannot reach: persistence failures and concurrency.
//
// What existed before: tests/api/test_auth.py, which logs in over HTTP against
// the one physical controller. It exercises the happy path only. It cannot
// make NVS fail, so every "return false when the write fails" branch in this
// file was unreachable; and it issues requests one at a time, so the
// integration-token mutex and the control-write guard -- whose entire purpose
// is to serialise concurrent writers -- were never contended even once.
//
// The claims under test are the ones the code makes about itself:
//   * "a silent failure here would leave the running config and the persisted
//     config disagreeing" (auth_manager.cpp, save_to_nvs)
//   * a token that could not be persisted is not accepted afterwards
//   * a failed begin_control_write() gives the lock back (a leak here wedges
//     every later control write on the device, forever)
//   * "zeroing cannot match a real SHA-256 of a password" (hash_password)
//
// ISOLATION: auth_manager.cpp keeps its state in a file-scope `state` struct
// and creates its mutex once. Running two tests in one process therefore lets
// the first contaminate the second. Each test runs in its own forked child, so
// statics start cold -- the same reason test_history_storage.cpp forks.
//
// Refs #217 (T17).

#include "auth_manager.h"

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_fake.h"
#include "psa/crypto.h"
#include "time_fake.h"

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

constexpr const char *NS = "auth";
constexpr const char *KEY_PASS_HASH = "pass_hash";
constexpr const char *KEY_INTEGRATION_HASH = "ha_hash";
constexpr const char *KEY_CLIENTS = "ha_clients";
constexpr const char *HA = AUTH_INTEGRATION_DEFAULT_NAME;
constexpr auth_integration_scope_t READ = AUTH_INTEGRATION_SCOPE_READ;
constexpr auth_integration_scope_t CONTROL = AUTH_INTEGRATION_SCOPE_CONTROL;
// Stored client table: 8-byte header, then 86-byte records
// {id u32, scope u8, name[33], created i64, last_used i64, hash[32]}.
constexpr size_t CLIENTS_HEADER = 8;
constexpr size_t CLIENT_RECORD = 86;
constexpr size_t CLIENT_LAST_USED_OFFSET = 4 + 1 + 33 + 8;
constexpr const char *KEY_SESSIONS = "sessions";
constexpr const char *USER = "arctic";
constexpr const char *GOOD_PASS = "correct horse";
constexpr const char *OTHER_PASS = "battery staple";

// A booted device with credentials the tests can log in with.
void boot_with_credentials() {
    nvs_fake::reset();
    random_fake::reset();
    psa_fake::reset();
    auth_mgr_init();
    CHECK(auth_mgr_set_credentials(USER, GOOD_PASS));
    nvs_fake::clear_failures();
}

std::string login_or_empty(const char *password) {
    char token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
    if (!auth_mgr_login(USER, password, token)) {
        return std::string();
    }
    return std::string(token);
}

bool issue(char *token, const char *name = HA,
           auth_integration_scope_t scope = CONTROL, uint32_t *id = nullptr) {
    return auth_mgr_issue_integration_token(name, scope, token, id) ==
           AUTH_INTEGRATION_ISSUE_OK;
}

// The id of the client a token belongs to, or 0 when it does not validate.
uint32_t id_of(const char *token) {
    uint32_t id = 0;
    return auth_mgr_validate_integration_token_ex(token, &id, nullptr) ? id : 0;
}

std::vector<auth_integration_client_t> clients() {
    std::vector<auth_integration_client_t> out(AUTH_INTEGRATION_MAX_CLIENTS);
    out.resize(auth_mgr_list_integration_clients(out.data(), (int)out.size()));
    return out;
}

std::vector<uint8_t> sha256(const std::string &text) {
    std::vector<uint8_t> out(32);
    size_t len = 0;
    CHECK(psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)text.data(),
                           text.size(), out.data(), out.size(),
                           &len) == PSA_SUCCESS);
    return out;
}

// ---------------------------------------------------------------------------
// Crypto. The module stores only digests, so a broken hash makes every other
// assertion in this file meaningless. Pin it to the published vectors.
// ---------------------------------------------------------------------------

std::string hex(const uint8_t *bytes, size_t len) {
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < len; ++i) {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 0x0F];
    }
    return out;
}

void sha256_matches_the_published_vectors() {
    uint8_t out[32];
    size_t len = 0;
    CHECK(psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)"abc", 3, out,
                           sizeof(out), &len) == PSA_SUCCESS);
    CHECK(len == 32);
    CHECK(hex(out, 32) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    CHECK(psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)"", 0, out,
                           sizeof(out), &len) == PSA_SUCCESS);
    CHECK(hex(out, 32) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

// ---------------------------------------------------------------------------
// Persistence failures.
// ---------------------------------------------------------------------------

// The reason set_credentials returns a bool at all: the caller has to be able
// to tell the user the new password did not stick.
void a_credential_write_that_fails_is_reported() {
    boot_with_credentials();

    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    const bool saved = auth_mgr_set_credentials(USER, OTHER_PASS);
    CHECK(!saved);
    // It must have tried; a pass because nothing was written would be worthless.
    CHECK(nvs_fake::call_count(nvs_fake::Op::Commit) > 0);
}

// The divergence that failure leaves behind: the new password is live in RAM
// but flash still holds the old one, so a reboot silently reverts it. This is
// what "the running config and the persisted config disagreeing" means, and it
// is a real behaviour of the shipped firmware -- documented here so a change
// to it is a deliberate one.
void a_failed_credential_write_leaves_ram_ahead_of_flash() {
    boot_with_credentials();
    std::vector<uint8_t> before;
    CHECK(nvs_fake::peek_blob(NS, KEY_PASS_HASH, &before));

    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(!auth_mgr_set_credentials(USER, OTHER_PASS));
    nvs_fake::clear_failures();

    // In RAM the change took effect...
    CHECK(login_or_empty(GOOD_PASS).empty());
    CHECK(!login_or_empty(OTHER_PASS).empty());

    // ...but flash never moved, so the next boot resurrects the old password.
    std::vector<uint8_t> after;
    CHECK(nvs_fake::peek_blob(NS, KEY_PASS_HASH, &after));
    CHECK(before == after);
}

// Fail-closed: a token whose hash could not be stored must not be usable. If
// it were, the integration would work until the next reboot and then stop,
// which is the worst possible failure mode to debug.
void a_token_that_could_not_be_persisted_is_not_accepted() {
    boot_with_credentials();

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1];
    std::memset(token, 'x', sizeof(token));
    nvs_fake::fail_next(nvs_fake::Op::SetBlob, ESP_FAIL);
    CHECK(!issue(token));

    CHECK(token[0] == '\0');
    CHECK(!auth_mgr_has_integration_token());
    CHECK(!auth_mgr_validate_integration_token(token));
    CHECK(clients().empty());
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));
    CHECK(!nvs_fake::peek_blob(NS, KEY_CLIENTS, nullptr));
}

void a_commit_failure_also_rejects_the_token() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(!issue(token));
    CHECK(!auth_mgr_has_integration_token());
}

// The mirror image: a revoke that could not be persisted must NOT report
// success, because the caller would tell the user the token is dead while the
// device still honours it.
void a_revoke_that_could_not_be_persisted_reports_failure() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t id = 0;
    CHECK(issue(token, HA, CONTROL, &id));

    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(!auth_mgr_revoke_integration_token());
    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(auth_mgr_revoke_integration_client(id) == AUTH_INTEGRATION_REVOKE_ERROR);
    nvs_fake::clear_failures();

    // Still armed: nothing changed.
    CHECK(auth_mgr_has_integration_token());
    CHECK(id_of(token) == id);
}

void a_revoke_that_succeeds_invalidates_the_token() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));
    char reader[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(reader, "Hub", READ));

    CHECK(auth_mgr_revoke_integration_token());
    CHECK(!auth_mgr_has_integration_token());
    CHECK(!auth_mgr_validate_integration_token(token));
    CHECK(!auth_mgr_validate_integration_token(reader));
    CHECK(clients().empty());
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));
}

// Revoking when nothing is armed is a no-op, not an error: NOT_FOUND from
// erase_key is mapped to OK on purpose.
void revoking_an_absent_token_succeeds() {
    boot_with_credentials();
    CHECK(auth_mgr_revoke_integration_token());
    CHECK(!auth_mgr_has_integration_token());
}

// Tests on a shared controller wipe the table and put back what they found.
void restoring_saved_clients_brings_back_their_tokens() {
    boot_with_credentials();
    CHECK(!auth_mgr_restore_integration_clients_for_test());
    char kept[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(kept, "Hub", READ));
    const uint32_t kept_id = id_of(kept);
    CHECK(auth_mgr_save_integration_clients_for_test());

    CHECK(auth_mgr_revoke_integration_token());
    char temporary[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(temporary, "Test Hub", READ));
    const uint32_t temporary_id = id_of(temporary);

    CHECK(auth_mgr_restore_integration_clients_for_test());
    CHECK(auth_mgr_validate_integration_token(kept));
    CHECK(id_of(kept) == kept_id);
    CHECK(!auth_mgr_validate_integration_token(temporary));
    CHECK(clients().size() == 1);
    // Ids keep counting up past the ones handed out meanwhile.
    char next[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(next, "Other", READ));
    CHECK(id_of(next) > temporary_id);
    // The copy is used up.
    CHECK(!auth_mgr_restore_integration_clients_for_test());
}

// ---------------------------------------------------------------------------
// Hash failures. Injectable only from the host; on the device this branch is
// dead code that has never once executed.
// ---------------------------------------------------------------------------

// The dangerous case. hash_password zeroes its output on failure and claims
// "zeroing cannot match a real SHA-256 of a password" -- true only if the
// STORED hash is a real one. If hashing fails while the password is being set,
// the stored hash is all zeros; if it then fails again at login, the input
// hash is all zeros too, and the comparison succeeds for ANY password.
void a_hash_failure_never_authenticates() {
    nvs_fake::reset();
    psa_fake::reset();
    auth_mgr_init();

    psa_fake::fail_next_hash(1);
    // Setting a password whose hash could not be computed must not leave the
    // account in a state where anything logs in.
    (void)auth_mgr_set_credentials(USER, GOOD_PASS);
    nvs_fake::clear_failures();

    psa_fake::fail_next_hash(1);
    CHECK(login_or_empty("anything at all").empty());

    psa_fake::reset();
    CHECK(login_or_empty("anything at all").empty());
    CHECK(login_or_empty(GOOD_PASS).empty());
}

void a_hash_failure_during_login_rejects_a_correct_password() {
    boot_with_credentials();
    psa_fake::fail_next_hash(1);
    CHECK(login_or_empty(GOOD_PASS).empty());
    // And recovers once hashing works again.
    CHECK(!login_or_empty(GOOD_PASS).empty());
}

void a_hash_failure_while_issuing_a_token_is_not_accepted() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1];
    std::memset(token, 'x', sizeof(token));
    psa_fake::fail_next_hash(1);
    // Issuing anyway would hand out a token that is dead on arrival, and would
    // store a zeroed digest that a later hash failure makes universally valid.
    CHECK(!issue(token));
    psa_fake::reset();
    CHECK(token[0] == '\0');
    CHECK(!auth_mgr_has_integration_token());
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));
}

// The settings-backup export gate (#461) must fail closed: if hashing the
// factory password fails, setup is not proven complete.
void a_hash_failure_never_reports_setup_complete() {
    boot_with_credentials();
    CHECK(auth_mgr_setup_complete());
    psa_fake::fail_next_hash(1);
    CHECK(!auth_mgr_setup_complete());
    // And recovers once hashing works again.
    CHECK(auth_mgr_setup_complete());
}

void factory_credentials_are_not_setup_complete() {
    nvs_fake::reset();
    psa_fake::reset();
    auth_mgr_init();  // no saved credentials: factory sign-in
    CHECK(auth_mgr_credentials_change_required());
    CHECK(!auth_mgr_setup_complete());
}

// The other half of the same fail-open: even with a good stored digest, a hash
// failure while VALIDATING must reject rather than compare zeroes.
void a_hash_failure_while_validating_rejects_the_token() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));
    CHECK(auth_mgr_validate_integration_token(token));

    psa_fake::fail_next_hash(1);
    CHECK(!auth_mgr_validate_integration_token(token));
    psa_fake::reset();
    CHECK(auth_mgr_validate_integration_token(token));
}

// A device that ran the firmware BEFORE the fail-closed fix can have a zeroed
// digest sitting in flash: the old hash_password zeroed its output on failure
// and the caller stored it regardless. Upgrading does not clean that up. So
// the validator must still refuse a token it could not hash, even though the
// caller-side fix means new devices can never reach this state.
void a_zeroed_digest_left_by_old_firmware_never_validates() {
    nvs_fake::reset();
    psa_fake::reset();
    random_fake::reset();
    nvs_fake::seed_blob(NS, KEY_INTEGRATION_HASH, std::vector<uint8_t>(32, 0));
    auth_mgr_init();
    CHECK(auth_mgr_has_integration_token());

    std::string any(AUTH_INTEGRATION_TOKEN_LEN, 'a');
    // Hashing works: a real digest cannot be all zeros, so this fails anyway.
    CHECK(!auth_mgr_validate_integration_token(any.c_str()));
    // Hashing fails: without the guard the zeroed input would match the
    // zeroed stored digest and admit an attacker-chosen token.
    psa_fake::fail_next_hash(1);
    CHECK(!auth_mgr_validate_integration_token(any.c_str()));
}

// ---------------------------------------------------------------------------
// Sessions.
// ---------------------------------------------------------------------------

void a_wrong_password_creates_no_session() {
    boot_with_credentials();
    CHECK(login_or_empty(OTHER_PASS).empty());
    CHECK(!auth_mgr_validate_session(""));
    // All four slots are still free.
    for (int i = 0; i < AUTH_MAX_SESSIONS; ++i) {
        CHECK(!login_or_empty(GOOD_PASS).empty());
    }
}

// Not exhaustion: find_free_session() evicts the least recently used slot once
// all four are taken, so a fifth login succeeds and the oldest session ends.
// Asserted here because the alternative -- refusing the fifth login -- would
// lock a user out of their own controller, and the difference is invisible
// over HTTP unless five sessions are held open at once.
void a_fifth_login_evicts_the_oldest_session() {
    boot_with_credentials();
    std::vector<std::string> tokens;
    for (int i = 0; i < AUTH_MAX_SESSIONS; ++i) {
        std::string t = login_or_empty(GOOD_PASS);
        CHECK(!t.empty());
        tokens.push_back(t);
    }
    // Every issued token is distinct: a collision would let one browser's
    // logout end another's session.
    CHECK(std::set<std::string>(tokens.begin(), tokens.end()).size() ==
          tokens.size());
    for (const auto &t : tokens) {
        CHECK(auth_mgr_validate_session(t.c_str()));
    }

    std::string fifth = login_or_empty(GOOD_PASS);
    CHECK(!fifth.empty());
    CHECK(auth_mgr_validate_session(fifth.c_str()));
    // Exactly one session was displaced, and it is the oldest.
    CHECK(!auth_mgr_validate_session(tokens[0].c_str()));
    for (size_t i = 1; i < tokens.size(); ++i) {
        CHECK(auth_mgr_validate_session(tokens[i].c_str()));
    }
}

// Logins and requests land within the same second (time() has 1 s resolution),
// so recency must not tie: using the first session makes the second the LRU.
void a_recently_used_session_survives_eviction_within_one_second() {
    boot_with_credentials();
    std::vector<std::string> tokens;
    for (int i = 0; i < AUTH_MAX_SESSIONS; ++i) {
        tokens.push_back(login_or_empty(GOOD_PASS));
    }
    CHECK(auth_mgr_validate_session(tokens[0].c_str()));

    CHECK(!login_or_empty(GOOD_PASS).empty());
    CHECK(auth_mgr_validate_session(tokens[0].c_str()));
    CHECK(!auth_mgr_validate_session(tokens[1].c_str()));
    CHECK(auth_mgr_validate_session(tokens[2].c_str()));
    CHECK(auth_mgr_validate_session(tokens[3].c_str()));
}

void a_logged_out_slot_is_reused_before_anything_is_evicted() {
    boot_with_credentials();
    std::vector<std::string> tokens;
    for (int i = 0; i < AUTH_MAX_SESSIONS; ++i) {
        tokens.push_back(login_or_empty(GOOD_PASS));
    }
    auth_mgr_logout(tokens[1].c_str());
    CHECK(!auth_mgr_validate_session(tokens[1].c_str()));

    CHECK(!login_or_empty(GOOD_PASS).empty());
    // The free slot absorbed the new session, so nothing else was evicted.
    CHECK(auth_mgr_validate_session(tokens[0].c_str()));
    CHECK(auth_mgr_validate_session(tokens[2].c_str()));
    CHECK(auth_mgr_validate_session(tokens[3].c_str()));
}

// Changing the password must end every existing session, or a stolen cookie
// outlives the reason the user changed it.
void changing_credentials_invalidates_live_sessions() {
    boot_with_credentials();
    std::string a = login_or_empty(GOOD_PASS);
    std::string b = login_or_empty(GOOD_PASS);
    CHECK(!a.empty());
    CHECK(!b.empty());

    CHECK(auth_mgr_set_credentials(USER, OTHER_PASS));
    CHECK(!auth_mgr_validate_session(a.c_str()));
    CHECK(!auth_mgr_validate_session(b.c_str()));
    CHECK(login_or_empty(GOOD_PASS).empty());
    CHECK(!login_or_empty(OTHER_PASS).empty());
}

// ...including when the write failed. The sessions are dropped either way; if
// they were kept only on the success path, a failed save would leave sessions
// authenticated against a password the user believes is gone.
void a_failed_credential_write_still_invalidates_sessions() {
    boot_with_credentials();
    std::string a = login_or_empty(GOOD_PASS);
    CHECK(!a.empty());

    nvs_fake::fail_next(nvs_fake::Op::Commit, ESP_FAIL);
    CHECK(!auth_mgr_set_credentials(USER, OTHER_PASS));
    CHECK(!auth_mgr_validate_session(a.c_str()));
}

void an_unknown_session_token_is_rejected() {
    boot_with_credentials();
    std::string good = login_or_empty(GOOD_PASS);
    CHECK(!good.empty());
    CHECK(!auth_mgr_validate_session(nullptr));
    CHECK(!auth_mgr_validate_session(""));
    std::string tampered = good;
    tampered[0] = (tampered[0] == 'a') ? 'b' : 'a';
    CHECK(!auth_mgr_validate_session(tampered.c_str()));
    CHECK(auth_mgr_validate_session(good.c_str()));
}

void logout_all_ends_every_session() {
    boot_with_credentials();
    std::vector<std::string> tokens;
    for (int i = 0; i < AUTH_MAX_SESSIONS; ++i) {
        tokens.push_back(login_or_empty(GOOD_PASS));
    }
    auth_mgr_logout_all();
    for (const auto &t : tokens) {
        CHECK(!auth_mgr_validate_session(t.c_str()));
    }
    CHECK(!login_or_empty(GOOD_PASS).empty());
}

// ---------------------------------------------------------------------------
// Sessions across a reboot. auth_mgr_init() runs once per process, so the
// earlier boot runs in a forked child and only its committed NVS is carried
// back -- RAM is gone, exactly as after an OTA update or a power cut.
// ---------------------------------------------------------------------------

struct PreviousBoot {
    bool ok;
    char tokens[2][AUTH_SESSION_TOKEN_LEN + 1];
    char username[AUTH_MAX_USERNAME_LEN + 1];
    char api_key[AUTH_API_KEY_LEN + 1];
    uint8_t pass_hash[32];
    bool has_sessions;
    size_t sessions_len;
    uint8_t sessions[512];
    char integration[3][AUTH_INTEGRATION_TOKEN_LEN + 1];
    uint32_t ids[3];
    bool has_ha_hash;
    uint8_t ha_hash[32];
    bool has_clients;
    size_t clients_len;
    uint8_t clients[512];
};

void copy_token(char *dst, const std::string &token) {
    std::snprintf(dst, AUTH_SESSION_TOKEN_LEN + 1, "%s", token.c_str());
}

// `between` edits what survived in flash before the next boot -- e.g. what
// older firmware would leave behind after an OTA rollback.
PreviousBoot reboot_after(void (*previous_boot)(PreviousBoot *),
                          void (*between)(PreviousBoot *) = nullptr) {
    auto *shared = static_cast<PreviousBoot *>(
        mmap(nullptr, sizeof(PreviousBoot), PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    std::memset(shared, 0, sizeof(*shared));
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        previous_boot(shared);
        std::string s;
        std::vector<uint8_t> b;
        if (nvs_fake::peek_str(NS, "username", &s)) {
            std::snprintf(shared->username, sizeof(shared->username), "%s", s.c_str());
        }
        if (nvs_fake::peek_str(NS, "api_key", &s)) {
            std::snprintf(shared->api_key, sizeof(shared->api_key), "%s", s.c_str());
        }
        if (nvs_fake::peek_blob(NS, KEY_PASS_HASH, &b) && b.size() == 32) {
            std::memcpy(shared->pass_hash, b.data(), 32);
        }
        if (nvs_fake::peek_blob(NS, KEY_SESSIONS, &b) &&
            b.size() <= sizeof(shared->sessions)) {
            shared->has_sessions = true;
            shared->sessions_len = b.size();
            std::memcpy(shared->sessions, b.data(), b.size());
        }
        if (nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, &b) && b.size() == 32) {
            shared->has_ha_hash = true;
            std::memcpy(shared->ha_hash, b.data(), 32);
        }
        if (nvs_fake::peek_blob(NS, KEY_CLIENTS, &b) &&
            b.size() <= sizeof(shared->clients)) {
            shared->has_clients = true;
            shared->clients_len = b.size();
            std::memcpy(shared->clients, b.data(), b.size());
        }
        shared->ok = g_failures == 0;
        std::fflush(stdout);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    PreviousBoot snap = *shared;
    munmap(shared, sizeof(PreviousBoot));
    CHECK(snap.ok);
    if (between != nullptr) {
        between(&snap);
    }

    nvs_fake::reset();
    psa_fake::reset();
    nvs_fake::seed_str(NS, "username", snap.username);
    nvs_fake::seed_str(NS, "api_key", snap.api_key);
    nvs_fake::seed_blob(NS, KEY_PASS_HASH,
                        std::vector<uint8_t>(snap.pass_hash, snap.pass_hash + 32));
    if (snap.has_sessions) {
        nvs_fake::seed_blob(NS, KEY_SESSIONS,
                            std::vector<uint8_t>(snap.sessions,
                                                 snap.sessions + snap.sessions_len));
    }
    if (snap.has_ha_hash) {
        nvs_fake::seed_blob(NS, KEY_INTEGRATION_HASH,
                            std::vector<uint8_t>(snap.ha_hash, snap.ha_hash + 32));
    }
    if (snap.has_clients) {
        nvs_fake::seed_blob(NS, KEY_CLIENTS,
                            std::vector<uint8_t>(snap.clients,
                                                 snap.clients + snap.clients_len));
    }
    auth_mgr_init();
    return snap;
}

void a_session_survives_a_reboot() {
    PreviousBoot before = reboot_after([](PreviousBoot *out) {
        boot_with_credentials();
        copy_token(out->tokens[0], login_or_empty(GOOD_PASS));
    });
    CHECK(std::strlen(before.tokens[0]) == AUTH_SESSION_TOKEN_LEN);
    CHECK(auth_mgr_validate_session(before.tokens[0]));
    std::string tampered = before.tokens[0];
    tampered[0] = (tampered[0] == 'a') ? 'b' : 'a';
    CHECK(!auth_mgr_validate_session(tampered.c_str()));
}

void a_logged_out_session_stays_out_after_a_reboot() {
    PreviousBoot before = reboot_after([](PreviousBoot *out) {
        boot_with_credentials();
        std::string kept = login_or_empty(GOOD_PASS);
        std::string gone = login_or_empty(GOOD_PASS);
        auth_mgr_logout(gone.c_str());
        copy_token(out->tokens[0], kept);
        copy_token(out->tokens[1], gone);
    });
    CHECK(auth_mgr_validate_session(before.tokens[0]));
    CHECK(!auth_mgr_validate_session(before.tokens[1]));
}

// A stolen cookie must not come back to life on the next boot just because
// the credential change only cleared RAM.
void changing_credentials_clears_the_saved_sessions() {
    PreviousBoot before = reboot_after([](PreviousBoot *out) {
        boot_with_credentials();
        copy_token(out->tokens[0], login_or_empty(GOOD_PASS));
        CHECK(auth_mgr_set_credentials(USER, OTHER_PASS));
    });
    CHECK(!auth_mgr_validate_session(before.tokens[0]));
}

// Flash holds digests only: reading the partition must not yield a cookie.
void flash_holds_no_usable_session_token() {
    boot_with_credentials();
    std::string token = login_or_empty(GOOD_PASS);
    std::vector<uint8_t> blob;
    CHECK(nvs_fake::peek_blob(NS, KEY_SESSIONS, &blob));
    std::string raw(blob.begin(), blob.end());
    CHECK(raw.find(token) == std::string::npos);
    CHECK(raw.find(token.substr(0, 8)) == std::string::npos);
}

void an_unreadable_saved_session_blob_is_ignored() {
    nvs_fake::reset();
    psa_fake::reset();
    nvs_fake::seed_str(NS, "username", USER);
    uint8_t hash[32];
    size_t len = 0;
    CHECK(psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)GOOD_PASS,
                           std::strlen(GOOD_PASS), hash, sizeof(hash),
                           &len) == PSA_SUCCESS);
    nvs_fake::seed_blob(NS, KEY_PASS_HASH, std::vector<uint8_t>(hash, hash + 32));
    nvs_fake::seed_blob(NS, KEY_SESSIONS, std::vector<uint8_t>(7, 0xFF));
    auth_mgr_init();
    CHECK(!auth_mgr_validate_session(std::string(AUTH_SESSION_TOKEN_LEN, 'f').c_str()));
    std::string fresh = login_or_empty(GOOD_PASS);
    CHECK(!fresh.empty());
    CHECK(auth_mgr_validate_session(fresh.c_str()));
}
// ---------------------------------------------------------------------------

// generate_random_hex maps esp_random() onto hex digits. Forcing the RNG to
// repeat proves the tests would notice a token collision rather than relying
// on 2^-128 luck to hide one.
void a_repeating_rng_produces_a_repeating_token() {
    boot_with_credentials();
    char first[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char second[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};

    random_fake::force_next(7, AUTH_INTEGRATION_TOKEN_LEN);
    CHECK(issue(first));
    random_fake::force_next(7, AUTH_INTEGRATION_TOKEN_LEN);
    CHECK(issue(second));
    CHECK(std::strcmp(first, second) == 0);

    // And the ordinary sequence does not repeat.
    char third[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char fourth[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(third));
    CHECK(issue(fourth));
    CHECK(std::strcmp(third, fourth) != 0);
}

void a_token_of_the_wrong_length_is_rejected_before_hashing() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));

    const int hashes = psa_fake::hash_calls();
    CHECK(!auth_mgr_validate_integration_token(nullptr));
    CHECK(!auth_mgr_validate_integration_token(""));
    std::string truncated(token, AUTH_INTEGRATION_TOKEN_LEN - 1);
    CHECK(!auth_mgr_validate_integration_token(truncated.c_str()));
    CHECK(psa_fake::hash_calls() == hashes);
}

// ---------------------------------------------------------------------------
// Concurrency. The device suite issues one request at a time and can never
// reach any of this.
// ---------------------------------------------------------------------------

constexpr int THREADS = 8;
constexpr int ROUNDS = 40;

// N threads issuing tokens at once. The invariant is that the module is never
// observed half-updated: the one client left must carry the id of the last
// issue, so every issue took exactly one id under the lock.
void concurrent_issues_leave_a_consistent_state() {
    boot_with_credentials();
    sem_fake::reset_totals();

    std::atomic<int> issued{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; ++t) {
        threads.emplace_back([&issued]() {
            for (int i = 0; i < ROUNDS; ++i) {
                char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
                if (issue(token)) {
                    issued.fetch_add(1);
                    // The token this thread was handed must be a real one:
                    // 64 hex chars, never a partially-written buffer.
                    if (std::strlen(token) != AUTH_INTEGRATION_TOKEN_LEN) {
                        std::abort();
                    }
                }
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }

    CHECK(issued.load() == THREADS * ROUNDS);
    const auto listed = clients();
    CHECK(listed.size() == 1);
    CHECK(!listed.empty() && listed[0].id == (uint32_t)issued.load());
    CHECK(auth_mgr_has_integration_token());
    // A test that never contended is not a concurrency test.
    CHECK(sem_fake::total_contended().load() > 0);
    // Every take was matched: no path leaked the lock.
    CHECK(sem_fake::total_takes().load() == sem_fake::total_gives().load());
}

// Readers racing writers. validate() takes the spinlock, not the mutex, so it
// must never see a half-published client table.
void validation_races_issue_without_tearing() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));

    std::atomic<bool> stop{false};
    std::atomic<int> reads{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&stop, &reads]() {
            while (!stop.load()) {
                uint32_t id = 0;
                // A stale token must simply fail; it must never crash, and it
                // must never come back valid.
                char stale[AUTH_INTEGRATION_TOKEN_LEN + 1];
                std::memset(stale, 'a', AUTH_INTEGRATION_TOKEN_LEN);
                stale[AUTH_INTEGRATION_TOKEN_LEN] = '\0';
                if (auth_mgr_validate_integration_token_ex(stale, &id, nullptr)) {
                    std::abort();
                }
                (void)auth_mgr_has_integration_token();
                reads.fetch_add(1);
            }
        });
    }

    for (int i = 0; i < 200; ++i) {
        char fresh[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
        CHECK(issue(fresh, (i % 2) ? HA : "Hub", (i % 2) ? CONTROL : READ));
        CHECK(auth_mgr_validate_integration_token(fresh));
    }
    stop.store(true);
    for (auto &th : readers) {
        th.join();
    }
    CHECK(reads.load() > 0);
}

// The control-write guard's whole job: a control write authorised against a
// token that has since been replaced must be refused.
void a_replaced_client_cannot_begin_a_control_write() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t stale = 0;
    CHECK(issue(token, HA, CONTROL, &stale));

    uint32_t current = 0;
    CHECK(issue(token, HA, CONTROL, &current));
    CHECK(current != stale);

    sem_fake::reset_totals();
    CHECK(!auth_mgr_begin_control_write(stale));
    // The refusal path must give the lock back. If it does not, the next
    // begin_control_write on the device blocks forever -- a wedge that would
    // need a power cycle to clear, and that no HTTP test could ever see.
    CHECK(sem_fake::total_takes().load() == sem_fake::total_gives().load());

    CHECK(auth_mgr_begin_control_write(current));
    auth_mgr_end_control_write();
    CHECK(sem_fake::total_takes().load() == sem_fake::total_gives().load());
}

void a_control_write_is_refused_once_the_token_is_revoked() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t id = 0;
    CHECK(issue(token, HA, CONTROL, &id));

    CHECK(auth_mgr_revoke_integration_token());
    sem_fake::reset_totals();
    CHECK(!auth_mgr_begin_control_write(id));
    CHECK(sem_fake::total_takes().load() == sem_fake::total_gives().load());
}

// A control write holds the mutex, so a concurrent token change must wait for
// it rather than swapping the token mid-write.
void a_token_change_waits_for_an_in_flight_control_write() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));

    CHECK(auth_mgr_begin_control_write(id_of(token)));

    std::atomic<bool> revoked{false};
    std::thread revoker([&revoked]() {
        auth_mgr_revoke_integration_token();
        revoked.store(true);
    });

    // While the write is in flight the revoke must be blocked. This is a
    // negative observation over a window, so it is deliberately generous: a
    // slow machine must not turn it red, but a missing mutex would let the
    // revoke through immediately every time.
    for (int i = 0; i < 20 && !revoked.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(!revoked.load());
    CHECK(auth_mgr_has_integration_token());

    auth_mgr_end_control_write();
    revoker.join();
    CHECK(revoked.load());
    CHECK(!auth_mgr_has_integration_token());
}

// Many threads logging in and out at once. Every login and logout now writes
// NVS, so the session table is guarded by its own mutex; the end state must be
// usable -- a fresh login must still work and validate, and no more than
// AUTH_MAX_SESSIONS may be live.
//
// (On the device these calls run on the httpd task, but the lock means a
// second HTTP worker would be safe too.)
void a_login_storm_leaves_the_session_table_usable() {
    boot_with_credentials();

    std::atomic<int> succeeded{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; ++t) {
        threads.emplace_back([&succeeded]() {
            for (int i = 0; i < 20; ++i) {
                char token[AUTH_SESSION_TOKEN_LEN + 1] = {0};
                if (auth_mgr_login(USER, GOOD_PASS, token)) {
                    succeeded.fetch_add(1);
                    (void)auth_mgr_validate_session(token);
                    auth_mgr_logout(token);
                }
            }
        });
    }
    for (auto &th : threads) {
        th.join();
    }
    CHECK(succeeded.load() > 0);

    auth_mgr_logout_all();
    std::string fresh = login_or_empty(GOOD_PASS);
    CHECK(!fresh.empty());
    CHECK(auth_mgr_validate_session(fresh.c_str()));
    CHECK(login_or_empty(OTHER_PASS).empty());
}

// ---------------------------------------------------------------------------
// Named, scoped integration clients.
// ---------------------------------------------------------------------------

// The reason for named clients: pairing a second consumer must not rotate the
// first one's token.
void pairing_a_second_client_keeps_the_first() {
    boot_with_credentials();
    char ha[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t ha_id = 0;
    uint32_t hub_id = 0;
    CHECK(issue(ha, HA, CONTROL, &ha_id));
    CHECK(issue(hub, "BlackDiamondHub", READ, &hub_id));
    CHECK(ha_id != 0 && hub_id != 0 && ha_id != hub_id);

    uint32_t id = 0;
    auth_integration_scope_t scope = READ;
    CHECK(auth_mgr_validate_integration_token_ex(ha, &id, &scope));
    CHECK(id == ha_id && scope == CONTROL);
    CHECK(auth_mgr_validate_integration_token_ex(hub, &id, &scope));
    CHECK(id == hub_id && scope == READ);

    const auto listed = clients();
    CHECK(listed.size() == 2);
    CHECK(listed.size() == 2 && std::strcmp(listed[0].name, HA) == 0 &&
          listed[0].scope == CONTROL && listed[0].id == ha_id);
    CHECK(listed.size() == 2 &&
          std::strcmp(listed[1].name, "BlackDiamondHub") == 0 &&
          listed[1].scope == READ && listed[1].id == hub_id);
}

// Re-pairing a name (case-insensitively) rotates only that client, and may
// change its scope.
void re_pairing_a_name_replaces_only_that_client() {
    boot_with_credentials();
    char ha[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char hub2[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t hub_id = 0;
    uint32_t hub2_id = 0;
    CHECK(issue(ha));
    CHECK(issue(hub, "Hub", READ, &hub_id));
    CHECK(issue(hub2, "HUB", CONTROL, &hub2_id));

    CHECK(!auth_mgr_validate_integration_token(hub));
    CHECK(!auth_mgr_integration_client_active(hub_id));
    CHECK(auth_mgr_integration_client_active(hub2_id));
    CHECK(id_of(hub2) == hub2_id && hub2_id > hub_id);
    CHECK(auth_mgr_validate_integration_token(ha));
    const auto listed = clients();
    CHECK(listed.size() == 2);
    CHECK(listed.size() == 2 && std::strcmp(listed[1].name, "HUB") == 0 &&
          listed[1].scope == CONTROL);
}

// Full means full: a fifth name is refused without disturbing anyone, while
// the existing names can still re-pair.
void a_fifth_name_is_refused_when_every_slot_is_taken() {
    boot_with_credentials();
    const char *names[] = {HA, "Hub", "Logger", "Spare"};
    char tokens[4][AUTH_INTEGRATION_TOKEN_LEN + 1] = {};
    for (int i = 0; i < 4; ++i) {
        CHECK(issue(tokens[i], names[i], i == 0 ? CONTROL : READ));
    }
    CHECK(auth_mgr_can_issue_integration_token("Fifth") ==
          AUTH_INTEGRATION_ISSUE_FULL);
    CHECK(auth_mgr_can_issue_integration_token("logger") ==
          AUTH_INTEGRATION_ISSUE_OK);

    char fifth[AUTH_INTEGRATION_TOKEN_LEN + 1];
    std::memset(fifth, 'x', sizeof(fifth));
    const int commits = nvs_fake::call_count(nvs_fake::Op::Commit);
    CHECK(auth_mgr_issue_integration_token("Fifth", READ, fifth, nullptr) ==
          AUTH_INTEGRATION_ISSUE_FULL);
    CHECK(fifth[0] == '\0');
    CHECK(nvs_fake::call_count(nvs_fake::Op::Commit) == commits);
    for (int i = 0; i < 4; ++i) {
        CHECK(auth_mgr_validate_integration_token(tokens[i]));
    }

    CHECK(issue(tokens[2], "Logger", READ));
    CHECK(clients().size() == 4);
    CHECK(auth_mgr_validate_integration_token(tokens[2]));
}

void client_names_and_scopes_are_validated() {
    boot_with_credentials();
    const std::string longest(AUTH_INTEGRATION_NAME_MAX, 'n');
    const std::string too_long(AUTH_INTEGRATION_NAME_MAX + 1, 'n');
    CHECK(auth_mgr_integration_name_valid(longest.c_str()));
    CHECK(auth_mgr_integration_name_valid("Hub (garage) - 2"));
    CHECK(!auth_mgr_integration_name_valid(nullptr));
    CHECK(!auth_mgr_integration_name_valid(""));
    CHECK(!auth_mgr_integration_name_valid(too_long.c_str()));
    CHECK(!auth_mgr_integration_name_valid("a\"b"));
    CHECK(!auth_mgr_integration_name_valid("a\\b"));
    CHECK(!auth_mgr_integration_name_valid("a\nb"));
    CHECK(!auth_mgr_integration_name_valid("a\x7f"));

    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(auth_mgr_issue_integration_token("", READ, token, nullptr) ==
          AUTH_INTEGRATION_ISSUE_INVALID_NAME);
    CHECK(auth_mgr_issue_integration_token(too_long.c_str(), READ, token,
                                           nullptr) ==
          AUTH_INTEGRATION_ISSUE_INVALID_NAME);
    CHECK(auth_mgr_can_issue_integration_token("a\"b") ==
          AUTH_INTEGRATION_ISSUE_INVALID_NAME);
    CHECK(clients().empty());

    auth_integration_scope_t scope = CONTROL;
    CHECK(auth_mgr_parse_integration_scope("read", &scope) && scope == READ);
    CHECK(auth_mgr_parse_integration_scope("control", &scope) && scope == CONTROL);
    CHECK(!auth_mgr_parse_integration_scope("admin", &scope));
    CHECK(!auth_mgr_parse_integration_scope("READ", &scope));
    CHECK(!auth_mgr_parse_integration_scope(nullptr, &scope));
    CHECK(std::strcmp(auth_mgr_integration_scope_name(READ), "read") == 0);
    CHECK(std::strcmp(auth_mgr_integration_scope_name(CONTROL), "control") == 0);
}

// Scope enforcement at the last line: even a validated read token's id can
// never reserve a control write, and the refusal gives the lock back.
void a_read_client_cannot_begin_a_control_write() {
    boot_with_credentials();
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t id = 0;
    CHECK(issue(token, "Hub", READ, &id));
    CHECK(id_of(token) == id);

    sem_fake::reset_totals();
    CHECK(!auth_mgr_begin_control_write(id));
    CHECK(!auth_mgr_begin_control_write(0));
    CHECK(sem_fake::total_takes().load() == sem_fake::total_gives().load());
}

void revoking_one_client_leaves_the_others() {
    boot_with_credentials();
    char ha[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t ha_id = 0;
    uint32_t hub_id = 0;
    CHECK(issue(ha, HA, CONTROL, &ha_id));
    CHECK(issue(hub, "Hub", READ, &hub_id));

    CHECK(auth_mgr_revoke_integration_client(hub_id) == AUTH_INTEGRATION_REVOKE_OK);
    CHECK(!auth_mgr_validate_integration_token(hub));
    CHECK(!auth_mgr_integration_client_active(hub_id));
    CHECK(auth_mgr_integration_client_active(ha_id));
    CHECK(id_of(ha) == ha_id);
    CHECK(clients().size() == 1);

    CHECK(auth_mgr_revoke_integration_client(hub_id) ==
          AUTH_INTEGRATION_REVOKE_NOT_FOUND);
    CHECK(auth_mgr_revoke_integration_client(0) ==
          AUTH_INTEGRATION_REVOKE_NOT_FOUND);
    CHECK(auth_mgr_revoke_integration_client(9999) ==
          AUTH_INTEGRATION_REVOKE_NOT_FOUND);

    // A freed slot is reused, but its id never is.
    char again[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t again_id = 0;
    CHECK(issue(again, "Hub", READ, &again_id));
    CHECK(again_id > hub_id);
}

// Older firmware reads only ha_hash, so it must always hold the Home Assistant
// control client's digest -- and nothing else.
void the_home_assistant_control_client_is_mirrored_for_rollback() {
    boot_with_credentials();
    char ha[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    std::vector<uint8_t> mirror;

    CHECK(issue(hub, "Hub", CONTROL));
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));

    uint32_t ha_id = 0;
    CHECK(issue(ha, HA, CONTROL, &ha_id));
    CHECK(nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, &mirror));
    CHECK(mirror == sha256(ha));
    // Flash holds digests only.
    std::vector<uint8_t> table;
    CHECK(nvs_fake::peek_blob(NS, KEY_CLIENTS, &table));
    CHECK(table.size() == CLIENTS_HEADER + 2 * CLIENT_RECORD);
    const std::string raw(table.begin(), table.end());
    CHECK(raw.find(std::string(ha, 16)) == std::string::npos);
    CHECK(raw.find(std::string(hub, 16)) == std::string::npos);

    CHECK(auth_mgr_revoke_integration_client(ha_id) == AUTH_INTEGRATION_REVOKE_OK);
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));

    // A read-only "Home Assistant" is not what older firmware would grant.
    CHECK(issue(ha, "home assistant", READ));
    CHECK(!nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, nullptr));
}

// A controller paired before named clients upgrades without a re-pair: its
// token becomes the "Home Assistant" control client.
void a_token_from_before_named_clients_migrates() {
    nvs_fake::reset();
    psa_fake::reset();
    random_fake::reset();
    const std::string legacy(AUTH_INTEGRATION_TOKEN_LEN, 'c');
    nvs_fake::seed_blob(NS, KEY_INTEGRATION_HASH, sha256(legacy));
    auth_mgr_init();

    uint32_t id = 0;
    auth_integration_scope_t scope = READ;
    CHECK(auth_mgr_validate_integration_token_ex(legacy.c_str(), &id, &scope));
    CHECK(scope == CONTROL && id != 0);
    const auto listed = clients();
    CHECK(listed.size() == 1);
    CHECK(listed.size() == 1 && std::strcmp(listed[0].name, HA) == 0 &&
          listed[0].created_at == 0);

    std::vector<uint8_t> table;
    CHECK(nvs_fake::peek_blob(NS, KEY_CLIENTS, &table));
    CHECK(table.size() == CLIENTS_HEADER + CLIENT_RECORD);
    CHECK(table.size() > 1 && table[0] == 1 && table[1] == 1);
    std::vector<uint8_t> mirror;
    CHECK(nvs_fake::peek_blob(NS, KEY_INTEGRATION_HASH, &mirror));
    CHECK(mirror == sha256(legacy));

    // Pairing another client afterwards leaves the migrated one alone.
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(hub, "Hub", READ));
    CHECK(id_of(legacy.c_str()) == id);
}

void clients_survive_a_reboot() {
    PreviousBoot before = reboot_after([](PreviousBoot *out) {
        boot_with_credentials();
        CHECK(issue(out->integration[0], HA, CONTROL, &out->ids[0]));
        CHECK(issue(out->integration[1], "Hub", READ, &out->ids[1]));
        char gone[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
        CHECK(issue(gone, "Gone", READ, &out->ids[2]));
        CHECK(auth_mgr_revoke_integration_client(out->ids[2]) ==
              AUTH_INTEGRATION_REVOKE_OK);
    });

    uint32_t id = 0;
    auth_integration_scope_t scope = READ;
    CHECK(auth_mgr_validate_integration_token_ex(before.integration[0], &id, &scope));
    CHECK(id == before.ids[0] && scope == CONTROL);
    CHECK(auth_mgr_validate_integration_token_ex(before.integration[1], &id, &scope));
    CHECK(id == before.ids[1] && scope == READ);
    const auto listed = clients();
    CHECK(listed.size() == 2);
    CHECK(listed.size() == 2 && std::strcmp(listed[1].name, "Hub") == 0 &&
          listed[1].created_at == time_fake::DEFAULT_NOW);

    // Ids keep counting past the revoked one rather than reusing it.
    char next[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    uint32_t next_id = 0;
    CHECK(issue(next, "Other", READ, &next_id));
    CHECK(next_id > before.ids[2]);
}

// OTA rollback to firmware without named clients, which then re-pairs Home
// Assistant: it rewrites only ha_hash. The next boot adopts that token and
// keeps every other client.
void a_re_pair_by_older_firmware_is_adopted() {
    PreviousBoot before = reboot_after(
        [](PreviousBoot *out) {
            boot_with_credentials();
            CHECK(issue(out->integration[0], HA, CONTROL, &out->ids[0]));
            CHECK(issue(out->integration[1], "Hub", READ, &out->ids[1]));
        },
        [](PreviousBoot *snap) {
            const auto digest = sha256(std::string(AUTH_INTEGRATION_TOKEN_LEN, 'b'));
            std::memcpy(snap->ha_hash, digest.data(), 32);
        });

    const std::string repaired(AUTH_INTEGRATION_TOKEN_LEN, 'b');
    CHECK(!auth_mgr_validate_integration_token(before.integration[0]));
    uint32_t id = 0;
    auth_integration_scope_t scope = READ;
    CHECK(auth_mgr_validate_integration_token_ex(repaired.c_str(), &id, &scope));
    CHECK(scope == CONTROL && id > before.ids[1]);
    CHECK(id_of(before.integration[1]) == before.ids[1]);
    CHECK(clients().size() == 2);
    std::vector<uint8_t> table;
    CHECK(nvs_fake::peek_blob(NS, KEY_CLIENTS, &table));
    CHECK(table.size() == CLIENTS_HEADER + 2 * CLIENT_RECORD);
}

// ...or revokes it, which erases ha_hash: the client goes too.
void a_revoke_by_older_firmware_is_adopted() {
    PreviousBoot before = reboot_after(
        [](PreviousBoot *out) {
            boot_with_credentials();
            CHECK(issue(out->integration[0], HA, CONTROL, &out->ids[0]));
            CHECK(issue(out->integration[1], "Hub", READ, &out->ids[1]));
        },
        [](PreviousBoot *snap) { snap->has_ha_hash = false; });

    CHECK(!auth_mgr_validate_integration_token(before.integration[0]));
    CHECK(!auth_mgr_integration_client_active(before.ids[0]));
    CHECK(id_of(before.integration[1]) == before.ids[1]);
    CHECK(clients().size() == 1);
}

// A damaged table is not trusted; Home Assistant still gets in through the
// mirrored single-token hash.
void an_unreadable_client_table_falls_back_to_the_legacy_token() {
    nvs_fake::reset();
    psa_fake::reset();
    const std::string legacy(AUTH_INTEGRATION_TOKEN_LEN, 'd');
    nvs_fake::seed_blob(NS, KEY_INTEGRATION_HASH, sha256(legacy));
    nvs_fake::seed_blob(NS, KEY_CLIENTS, std::vector<uint8_t>(7, 0xFF));
    auth_mgr_init();

    uint32_t id = 0;
    auth_integration_scope_t scope = READ;
    CHECK(auth_mgr_validate_integration_token_ex(legacy.c_str(), &id, &scope));
    CHECK(scope == CONTROL);
    CHECK(clients().size() == 1);
    std::vector<uint8_t> table;
    CHECK(nvs_fake::peek_blob(NS, KEY_CLIENTS, &table));
    CHECK(table.size() == CLIENTS_HEADER + CLIENT_RECORD);
}

int64_t stored_last_used(int record) {
    std::vector<uint8_t> table;
    int64_t value = -1;
    const size_t at = CLIENTS_HEADER + record * CLIENT_RECORD + CLIENT_LAST_USED_OFFSET;
    if (nvs_fake::peek_blob(NS, KEY_CLIENTS, &table) && table.size() >= at + 8) {
        std::memcpy(&value, table.data() + at, 8);
    }
    return value;
}

// Last use is tracked in RAM on every request but written to flash at most
// hourly; times are unknown (0) while the clock is unset.
void last_used_is_tracked_and_persisted_at_most_hourly() {
    boot_with_credentials();
    const time_t t0 = time_fake::DEFAULT_NOW;
    char token[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(token));
    auto listed = clients();
    CHECK(listed.size() == 1 && listed[0].created_at == t0 &&
          listed[0].last_used_at == 0);

    time_fake::set(t0 + 10);
    CHECK(auth_mgr_validate_integration_token(token));
    CHECK(clients()[0].last_used_at == t0 + 10);
    CHECK(stored_last_used(0) == t0 + 10);

    time_fake::set(t0 + 20);
    CHECK(auth_mgr_validate_integration_token(token));
    CHECK(clients()[0].last_used_at == t0 + 20);
    CHECK(stored_last_used(0) == t0 + 10);

    time_fake::set(t0 + 10 + 3600);
    CHECK(auth_mgr_integration_client_active(clients()[0].id));
    CHECK(clients()[0].last_used_at == t0 + 10 + 3600);
    CHECK(auth_mgr_validate_integration_token(token));
    CHECK(stored_last_used(0) == t0 + 10 + 3600);

    // Clock not set: nothing is stamped.
    time_fake::set(1000);
    char hub[AUTH_INTEGRATION_TOKEN_LEN + 1] = {0};
    CHECK(issue(hub, "Hub", READ));
    CHECK(auth_mgr_validate_integration_token(hub));
    listed = clients();
    CHECK(listed.size() == 2 && listed[1].created_at == 0 &&
          listed[1].last_used_at == 0);
    time_fake::reset();
}

// ---------------------------------------------------------------------------
// Mandatory-auth invariants (auth_manager.cpp:265-270, :295-300).
// ---------------------------------------------------------------------------

void authentication_cannot_be_turned_off() {
    boot_with_credentials();
    CHECK(auth_mgr_web_auth_enabled());
    CHECK(auth_mgr_api_auth_enabled());

    auth_mgr_set_web_auth_enabled(false);
    auth_mgr_set_api_auth_enabled(false);
    CHECK(auth_mgr_web_auth_enabled());
    CHECK(auth_mgr_api_auth_enabled());

    // Not even by seeding flash with the disabled flags a previous firmware
    // might have written.
    nvs_fake::seed_u8(NS, "web_en", 0);
    nvs_fake::seed_u8(NS, "api_en", 0);
    auth_mgr_init();
    CHECK(auth_mgr_web_auth_enabled());
    CHECK(auth_mgr_api_auth_enabled());
}

void factory_credentials_are_flagged_for_change() {
    nvs_fake::reset();
    psa_fake::reset();
    auth_mgr_init();
    CHECK(auth_mgr_credentials_change_required());
    CHECK(auth_mgr_set_credentials(USER, GOOD_PASS));
    CHECK(!auth_mgr_credentials_change_required());
}

void an_api_key_is_regenerated_and_the_old_one_stops_working() {
    boot_with_credentials();
    char first[AUTH_API_KEY_LEN + 1] = {0};
    CHECK(auth_mgr_regenerate_api_key(first));
    CHECK(std::strlen(first) == AUTH_API_KEY_LEN);
    CHECK(auth_mgr_validate_api_key(first));

    char second[AUTH_API_KEY_LEN + 1] = {0};
    CHECK(auth_mgr_regenerate_api_key(second));
    CHECK(std::strcmp(first, second) != 0);
    CHECK(!auth_mgr_validate_api_key(first));
    CHECK(auth_mgr_validate_api_key(second));
    CHECK(!auth_mgr_validate_api_key(""));
    CHECK(!auth_mgr_validate_api_key(nullptr));
}

// ---------------------------------------------------------------------------

using Test = void (*)();

// Each test runs in its own child: auth_manager's `state` is a file-scope
// static and its mutex is created once, so in-process reuse would let tests
// contaminate each other.
int run_test(const char *name, Test fn) {
    std::fflush(stdout);
    pid_t pid = fork();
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
    if (WIFSIGNALED(status)) {
        std::printf("FAIL [%s]: crashed with signal %d\n", name, WTERMSIG(status));
        return 1;
    }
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

#define TEST(name, fn)          \
    do {                        \
        ++total;                \
        failed += run_test(name, fn); \
    } while (0)

    TEST("sha256 matches the published vectors",
         sha256_matches_the_published_vectors);

    TEST("a credential write that fails is reported",
         a_credential_write_that_fails_is_reported);
    TEST("a failed credential write leaves ram ahead of flash",
         a_failed_credential_write_leaves_ram_ahead_of_flash);
    TEST("a token that could not be persisted is not accepted",
         a_token_that_could_not_be_persisted_is_not_accepted);
    TEST("a commit failure also rejects the token",
         a_commit_failure_also_rejects_the_token);
    TEST("a revoke that could not be persisted reports failure",
         a_revoke_that_could_not_be_persisted_reports_failure);
    TEST("a revoke that succeeds invalidates the token",
         a_revoke_that_succeeds_invalidates_the_token);
    TEST("revoking an absent token succeeds", revoking_an_absent_token_succeeds);
    TEST("restoring saved clients brings back their tokens",
         restoring_saved_clients_brings_back_their_tokens);

    TEST("a hash failure never authenticates", a_hash_failure_never_authenticates);
    TEST("a hash failure during login rejects a correct password",
         a_hash_failure_during_login_rejects_a_correct_password);
    TEST("a hash failure while issuing a token is not accepted",
         a_hash_failure_while_issuing_a_token_is_not_accepted);
    TEST("a hash failure while validating rejects the token",
         a_hash_failure_while_validating_rejects_the_token);
    TEST("a hash failure never reports setup complete",
         a_hash_failure_never_reports_setup_complete);
    TEST("factory credentials are not setup complete",
         factory_credentials_are_not_setup_complete);
    TEST("a zeroed digest left by old firmware never validates",
         a_zeroed_digest_left_by_old_firmware_never_validates);

    TEST("a wrong password creates no session", a_wrong_password_creates_no_session);
    TEST("a fifth login evicts the oldest session",
         a_fifth_login_evicts_the_oldest_session);
    TEST("a recently used session survives eviction within one second",
         a_recently_used_session_survives_eviction_within_one_second);
    TEST("a logged out slot is reused before anything is evicted",
         a_logged_out_slot_is_reused_before_anything_is_evicted);
    TEST("changing credentials invalidates live sessions",
         changing_credentials_invalidates_live_sessions);
    TEST("a failed credential write still invalidates sessions",
         a_failed_credential_write_still_invalidates_sessions);
    TEST("an unknown session token is rejected",
         an_unknown_session_token_is_rejected);
    TEST("logout all ends every session", logout_all_ends_every_session);

    TEST("a session survives a reboot", a_session_survives_a_reboot);
    TEST("a logged out session stays out after a reboot",
         a_logged_out_session_stays_out_after_a_reboot);
    TEST("changing credentials clears the saved sessions",
         changing_credentials_clears_the_saved_sessions);
    TEST("flash holds no usable session token",
         flash_holds_no_usable_session_token);
    TEST("an unreadable saved session blob is ignored",
         an_unreadable_saved_session_blob_is_ignored);

    TEST("a repeating rng produces a repeating token",
         a_repeating_rng_produces_a_repeating_token);
    TEST("a token of the wrong length is rejected before hashing",
         a_token_of_the_wrong_length_is_rejected_before_hashing);

    TEST("concurrent issues leave a consistent state",
         concurrent_issues_leave_a_consistent_state);
    TEST("validation races issue without tearing",
         validation_races_issue_without_tearing);
    TEST("a replaced client cannot begin a control write",
         a_replaced_client_cannot_begin_a_control_write);
    TEST("a control write is refused once the token is revoked",
         a_control_write_is_refused_once_the_token_is_revoked);
    TEST("a token change waits for an in flight control write",
         a_token_change_waits_for_an_in_flight_control_write);
    TEST("a login storm leaves the session table usable",
         a_login_storm_leaves_the_session_table_usable);

    TEST("pairing a second client keeps the first",
         pairing_a_second_client_keeps_the_first);
    TEST("re-pairing a name replaces only that client",
         re_pairing_a_name_replaces_only_that_client);
    TEST("a fifth name is refused when every slot is taken",
         a_fifth_name_is_refused_when_every_slot_is_taken);
    TEST("client names and scopes are validated",
         client_names_and_scopes_are_validated);
    TEST("a read client cannot begin a control write",
         a_read_client_cannot_begin_a_control_write);
    TEST("revoking one client leaves the others",
         revoking_one_client_leaves_the_others);
    TEST("the home assistant control client is mirrored for rollback",
         the_home_assistant_control_client_is_mirrored_for_rollback);
    TEST("a token from before named clients migrates",
         a_token_from_before_named_clients_migrates);
    TEST("clients survive a reboot", clients_survive_a_reboot);
    TEST("a re-pair by older firmware is adopted",
         a_re_pair_by_older_firmware_is_adopted);
    TEST("a revoke by older firmware is adopted",
         a_revoke_by_older_firmware_is_adopted);
    TEST("an unreadable client table falls back to the legacy token",
         an_unreadable_client_table_falls_back_to_the_legacy_token);
    TEST("last used is tracked and persisted at most hourly",
         last_used_is_tracked_and_persisted_at_most_hourly);

    TEST("authentication cannot be turned off", authentication_cannot_be_turned_off);
    TEST("factory credentials are flagged for change",
         factory_credentials_are_flagged_for_change);
    TEST("an api key is regenerated and the old one stops working",
         an_api_key_is_regenerated_and_the_old_one_stops_working);

    std::printf("%s: %d/%d scenarios passed\n", failed == 0 ? "PASS" : "FAIL",
                total - failed, total);
    return failed == 0 ? 0 : 1;
}
