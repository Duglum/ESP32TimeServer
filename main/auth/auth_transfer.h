// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// The local password and the TOTP tokens in the configuration file (GET and POST /api/config): their JSON form, the
// plan of a token import and the lock-out rules of an import. Pure (cJSON, base32 of auth/totp.cpp, the user name check
// of radius_proto.cpp), host tested (testing/host/auth_transfer_test.cpp).
//
// The form is the same in ESP32-ConsoleServer, ESP32TimeServer_Duglum_fork and ESP32-WebTherm (format 1 of each file).
// What the file carries is what the device stores, so an import gives the same logins as the device that exported it:
// - "web_password": the stored record of the local password, a salted PBKDF2-HMAC-SHA256 (web/web_auth.cpp, one
//   32-byte output block): {"algorithm": "pbkdf2-sha256", "iterations": 10000, "salt": "<32 hex digits>",
//   "hash": "<64 hex digits>"}, or exactly {"default": true} while the default password is in use (it is not stored).
//   Never the password itself. Other members of the object are ignored.
// - "totp_tokens": one object per token (auth/totp_store.cpp): {"user", "secret": "<base32 of the 20-byte key>",
//   "created", "last_used", "last_step", "recovery_salt": "<16 hex digits>", "recovery_codes": [10 entries]}. The key
//   has to be the key itself (a code is computed from it). Each entry of recovery_codes is the stored hash of a
//   recovery code (the first 16 bytes of SHA-256(salt, the code as its 10 lower-case characters without '-'),
//   auth/totp.cpp totp_recovery_hash()) in 32 hex digits, or null for a used code. On import "user" and "secret" are
//   needed; the rest is optional (a token written by hand: 0 for the numbers, no recovery codes).
// - "current_password": not in the file. The page adds it to the request of an import that changes the password.
#pragma once

#include <cstddef>
#include <cstdint>

#include "auth/totp.h"
#include "cJSON.h"

constexpr char AUTH_PASSWORD_MEMBER[] = "web_password";
constexpr char AUTH_TOKENS_MEMBER[] = "totp_tokens";
constexpr char AUTH_CURRENT_MEMBER[] = "current_password";

constexpr char AUTH_PASSWORD_ALGORITHM[] = "pbkdf2-sha256";
constexpr size_t AUTH_PASSWORD_SALT_SIZE = 16;
constexpr size_t AUTH_PASSWORD_HASH_SIZE = 32;
// The iterations a stored record may have, on import and at the start: every firmware writes 10000. A check runs in the
// one task of the web server and blocks it (about 0.06 s per 1000 iterations on the ESP32-P4, measured 2026-12-13; 100000
// held every request for about 7 s), so no more than that.
constexpr uint32_t AUTH_PASSWORD_ITERATIONS_MIN = 1000;
constexpr uint32_t AUTH_PASSWORD_ITERATIONS_MAX = 10000;
constexpr size_t AUTH_CURRENT_PASSWORD_MAX = 128; // WEB_PASSWORD_MAX_LEN of web/web_auth.h
constexpr size_t AUTH_TOTP_USER_SIZE = 65;        // TOTP_USER_SIZE of auth/totp_store.h
constexpr size_t AUTH_TOTP_TOKENS_MAX = 9;        // TOTP_TOKENS_MAX of auth/totp_store.h
constexpr uint64_t AUTH_TIME_MAX_S = 4102444800;  // created and last_used: 2100-01-01
constexpr uint64_t AUTH_STEP_MAX = AUTH_TIME_MAX_S / TOTP_PERIOD_S; // last_step: 136748160
// The two members in the largest file (the record and 9 tokens with user names of 64 characters that all need an escape,
// no recovery code used), as the export prints them: at most this many bytes and JSON separators (',' and ':' outside
// strings). The limits of an import (web/web_server.cpp) add them; checked by the host test.
constexpr size_t AUTH_CONFIG_JSON_MAX = 7168; // 6529 measured
constexpr size_t AUTH_CONFIG_SEPARATORS = 256; // 217 measured

struct auth_password_t
{
    bool is_default; // the default password (nothing stored); the fields below are unused then
    uint32_t iterations;
    uint8_t salt[AUTH_PASSWORD_SALT_SIZE];
    uint8_t hash[AUTH_PASSWORD_HASH_SIZE];
};

struct auth_totp_token_t
{
    char user[AUTH_TOTP_USER_SIZE];
    uint8_t secret[TOTP_SECRET_SIZE];
    uint8_t salt[TOTP_SALT_SIZE];
    uint8_t hashes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH]; // all zero: a used code (null in the file)
    int64_t created_s;
    int64_t last_used_s;
    uint64_t last_step;
};

// ---- The password ----
// The "web_password" object of the file; nullptr without memory
cJSON *auth_password_json(const auth_password_t &password);
// Reads the "web_password" member of a file. false with the reason in err.
bool auth_password_from_json(const cJSON *item, auth_password_t &out, char *err, size_t err_size);
// The same password record: both the default, or the same iterations, salt and hash. The device never has the password
// itself, so "the same password" can only mean "the same stored record": the same password set again has a new salt.
bool auth_password_same(const auth_password_t &a, const auth_password_t &b);

// "current_password" of an import request
enum class auth_current_t : uint8_t
{
    missing, // not there, or an empty text
    invalid, // not a text, or longer than AUTH_CURRENT_PASSWORD_MAX (it cannot be the password; /api/password: wrong)
    given,   // copied into out (out_size > AUTH_CURRENT_PASSWORD_MAX)
};
auth_current_t auth_current_password_from_json(const cJSON *request, char *out, size_t out_size);

// ---- The TOTP tokens ----
// One element of "totp_tokens"; nullptr without memory
cJSON *auth_totp_token_json(const auth_totp_token_t &token);
// Reads the "totp_tokens" member of a file (a list of at most capacity tokens, users unique) into out[0 .. count-1].
// false with the reason in err. out may be partly written then.
bool auth_totp_tokens_from_json(const cJSON *list, auth_totp_token_t *out, size_t capacity, size_t &count, char *err, size_t err_size);
// last_step of every token is at most the time step of now_s plus one (a later one refuses every code of the token);
// now_s 0: the clock is not set, nothing can be checked. false: bad is the index of the first token that is not.
bool auth_totp_steps_valid(const auth_totp_token_t *tokens, size_t count, int64_t now_s, size_t &bad);
// Whether the list has a token of user
bool auth_totp_list_has(const auth_totp_token_t *tokens, size_t count, const char *user);

// A token of the file for the user and key of a stored token (the restore of a backup of the same device): the later
// last_step and last_used are kept, and, with the same recovery salt as well, a code used on the device stays used. An
// older file cannot make a code valid again. Another user or key: file is not changed.
void auth_totp_merge(const auth_totp_token_t &stored, auth_totp_token_t &file);

// The plan of a list that replaces all tokens, decided before anything is written. Each token of the list goes to the
// slot of its user; else to a slot without a token; else, unless the tokens of users not in the list are kept for now
// (keep_others: a change of the network settings waits for its confirmation), to the slot of a token the list deletes.
// Never to the slot of a lost token (sys/record_mark.h: it stays its own until NVS is erased). The tokens of the list
// are stored before the settings, except those that take the slot of a deleted token: the tokens of users not in the
// list are deleted only after the settings are saved, and those tokens are stored then (after_save). A token whose
// user needs a code (now_only: admin or the importing user while their code is required) never waits for that: a
// failed deletion would leave the login without its token. Those tokens take the free slots first.
struct auth_totp_slot_t
{
    bool used;        // a token is stored in the slot
    bool lost;        // the slot's token was lost
    const char *user; // the user of the stored token (used)
};
struct auth_totp_plan_t
{
    int slot_of[AUTH_TOTP_TOKENS_MAX];     // the slot of each token of the list
    bool after_save[AUTH_TOTP_TOKENS_MAX]; // ... the slot of a token the list deletes: stored after the settings are saved
    size_t into_empty;                     // tokens that go to a slot without a token (they need room in NVS)
    size_t bad;                            // lost_user, no_slot, no_slot_now: the index of the token of the list
};
enum class auth_totp_plan_result_t : uint8_t
{
    ok,
    lost_user, // the stored token of the user of the list was lost: the user cannot get a token
    no_slot,   // more tokens than slots for them
    no_slot_now, // a token of now_only would have to wait for the slot of a token the list deletes
};
// slots: AUTH_TOTP_TOKENS_MAX of them; user_lost[k]: the token of tokens[k].user was lost (sys/record_mark.h); now_only[k]
// (nullptr: none): tokens[k] has to be stored before the settings
auth_totp_plan_result_t auth_totp_plan(const auth_totp_slot_t *slots, const auth_totp_token_t *tokens, const bool *user_lost,
                                       const bool *now_only, size_t count, bool keep_others, auth_totp_plan_t &plan);

// ---- The NVS room of an import ----
// The writes of an import in their order (allow-list, own TLS pair, password, TOTP tokens), each as the NVS entries (32
// bytes) it writes at most and those it frees at least once it is done (the old version of the same item). NVS writes
// a new version before it erases the old one, so each write needs its new entries next to what the writes before it
// left; afterwards NVS must keep reserve entries (writing the settings again, also by this import).
struct auth_nvs_write_t
{
    size_t new_entries;
    size_t old_entries;
};
// The free entries the import needs before its first write
size_t auth_import_nvs_needed(const auth_nvs_write_t *writes, size_t count, size_t reserve);

// ---- The lock-out rules of an import for the TOTP tokens ----
// An import cannot leave admin, or the user of the session that imports, unable to log in.
struct auth_import_facts_t
{
    bool running_totp_local;      // web_login.totp_local of the settings in use
    bool running_totp_radius;     // web_login.totp_radius of the settings in use
    bool saved_totp_local;        // web_login.totp_local of the saved settings (a restart before a Save loads them)
    bool saved_totp_radius;       // web_login.totp_radius of the saved settings
    bool candidate_totp_local;    // web_login.totp_local of the file
    bool candidate_totp_radius;   // web_login.totp_radius of the file
    bool file_has_tokens;         // the file has "totp_tokens": the tokens are replaced by its list
    bool file_has_admin;          // ... with a token of admin
    bool device_has_admin;        // admin has a token on the device now
    bool session_radius;          // the session that imports was logged in by RADIUS
    bool file_has_session_user;   // the list has a token of the session's user
    bool device_has_session_user; // the session's user has a token on the device now
};

enum class auth_import_refusal_t : uint8_t
{
    none,
    admin_token_needed,  // 400: totp_local on in the file, admin has no token and the file has no "totp_tokens" (the earlier rule)
    admin_token_missing, // 400: totp_local on in the file, but its list has no token of admin (the file alone)
    admin_token_in_use,  // 409: totp_local is on in the settings in use or the saved ones: the list has no token of admin
    own_token_in_use,    // 409: the session's login requires a code (in the file's settings, the ones in use or the saved
                         // ones), and the import would delete its token
};

auth_import_refusal_t auth_import_totp_check(const auth_import_facts_t &facts);
// Whether the code of admin, and of the importing session's user, is required in the file's settings, the ones in use
// or the saved ones: their tokens are stored before the settings (now_only of auth_totp_plan())
bool auth_import_admin_code_required(const auth_import_facts_t &facts);
bool auth_import_own_code_required(const auth_import_facts_t &facts);
