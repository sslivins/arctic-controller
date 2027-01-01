/*
 * Arctic Heat Pump Controller
 * Persisted auth blob layouts and their validators.
 *
 * Shared by auth_manager.cpp (the writer and loader) and nvs_guard.cpp (the
 * #461 sanity check on a recovered RAM copy), so both judge a stored blob by
 * the same rules. Header-only so the IDF host harness can use it as well.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "auth_manager.h"

namespace auth_blobs {

// Blob: header, then `count` records. Only active clients are written.
constexpr uint8_t kClientsVersion = 1;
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

// Sessions: version, count, then `count` records.
constexpr uint8_t kSessionsVersion = 1;
typedef struct __attribute__((packed)) {
    int64_t created_at;
    uint8_t token_hash[32];
} stored_session_t;
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t count;
    stored_session_t sessions[AUTH_MAX_SESSIONS];
} stored_sessions_t;

constexpr size_t kPassHashLen = 32;

// 1..AUTH_INTEGRATION_NAME_MAX bytes, not blank, no control characters, no
// quote or backslash.
inline bool name_valid(const char* name)
{
    if (name == nullptr) return false;
    const size_t len = strlen(name);
    if (len == 0 || len > AUTH_INTEGRATION_NAME_MAX) return false;
    bool visible = false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') return false;
        if (c != ' ') visible = true;
    }
    return visible;
}

// The client table as the loader accepts it: version, count, exact length,
// and every record with a non-zero id, a known scope and a unique valid name.
// `stored` is a NUL-padded copy (len <= sizeof(stored_clients_t)); record
// names are NUL-terminated in place.
inline bool clients_valid(stored_clients_t* stored, size_t len)
{
    const size_t header = offsetof(stored_clients_t, clients);
    if (len < header || len > sizeof(stored_clients_t)) return false;
    if (stored->version != kClientsVersion || stored->count > AUTH_INTEGRATION_MAX_CLIENTS ||
        len != header + stored->count * sizeof(stored_client_t)) {
        return false;
    }
    for (int i = 0; i < stored->count; ++i) {
        stored_client_t* r = &stored->clients[i];
        r->name[AUTH_INTEGRATION_NAME_MAX] = '\0';
        if (r->id == 0 || r->scope > AUTH_INTEGRATION_SCOPE_CONTROL || !name_valid(r->name)) {
            return false;
        }
        for (int j = 0; j < i; ++j) {
            if (strcmp(stored->clients[j].name, r->name) == 0) return false;
        }
    }
    return true;
}

inline bool sessions_valid(const stored_sessions_t* blob, size_t len)
{
    const size_t header = offsetof(stored_sessions_t, sessions);
    return len >= header && len <= sizeof(stored_sessions_t) &&
           blob->version == kSessionsVersion && blob->count <= AUTH_MAX_SESSIONS &&
           len == header + blob->count * sizeof(stored_session_t);
}

// Usernames as auth_mgr_set_credentials stores them: 1..AUTH_MAX_USERNAME_LEN
// bytes of any encoding (UTF-8 included), no embedded NUL.
inline bool username_valid(const char* p, size_t n)
{
    return n >= 1 && n <= AUTH_MAX_USERNAME_LEN && strnlen(p, n) == n;
}

// The API key generate_random_hex writes: AUTH_API_KEY_LEN hex digits.
inline bool api_key_valid(const char* p, size_t n)
{
    if (n != AUTH_API_KEY_LEN) return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = p[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

}  // namespace auth_blobs
