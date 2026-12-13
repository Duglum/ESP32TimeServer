// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//

#include "auth/auth_transfer.h"
#include "auth/radius_proto.h" // radius_user_valid(): the user names a token may have (as /api/totp/enroll)
#include "sys/secret.h"

#include <cmath>
#include <cstdio>
#include <cstring>

static_assert(AUTH_TOTP_USER_SIZE == RADIUS_USER_MAX + 1, "a token's user is a RADIUS user name");
static_assert(TOTP_BASE32_SIZE - 1 == (8 * TOTP_SECRET_SIZE + 4) / 5 && 8 * TOTP_SECRET_SIZE % 5 == 0,
              "the key is exactly 32 base32 characters, without bits left over");

namespace
{
    constexpr size_t BASE32_SECRET_LENGTH = TOTP_BASE32_SIZE - 1; // 32 characters: 160 bits

    void hex_encode(const uint8_t *data, size_t length, char *out)
    {
        static constexpr char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < length; ++i)
        {
            out[2 * i] = digits[data[i] >> 4];
            out[2 * i + 1] = digits[data[i] & 0x0F];
        }
        out[2 * length] = '\0';
    }

    int hex_digit(char c)
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    // Exactly length bytes as 2 * length hex digits (either case)
    bool hex_decode(const cJSON *item, uint8_t *out, size_t length)
    {
        if (!cJSON_IsString(item) || strlen(item->valuestring) != 2 * length)
            return false;
        const char *text = item->valuestring;
        for (size_t i = 0; i < length; ++i)
        {
            const int high = hex_digit(text[2 * i]);
            const int low = hex_digit(text[2 * i + 1]);
            if (high < 0 || low < 0)
                return false;
            out[i] = static_cast<uint8_t>(high << 4 | low);
        }
        return true;
    }

    // A whole number from 0 to max (max at most 2^53: every whole number up to it is exact in a double)
    bool whole_number(const cJSON *item, uint64_t max, uint64_t &out)
    {
        if (!cJSON_IsNumber(item))
            return false;
        const double value = item->valuedouble;
        if (!(value >= 0.0) || value > static_cast<double>(max) || std::floor(value) != value)
            return false;
        out = static_cast<uint64_t>(value);
        return true;
    }

    // An optional whole number from 0 to max: missing = 0
    bool optional_number(const cJSON *object, const char *name, uint64_t max, uint64_t &out)
    {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
        out = 0;
        return item == nullptr || whole_number(item, max, out);
    }

    bool add_hex(cJSON *object, const char *name, const uint8_t *data, size_t length)
    {
        char text[2 * AUTH_PASSWORD_HASH_SIZE + 1]; // the longest: the hash of the password
        const secret_wipe_t wipe_text(text, sizeof(text));
        if (2 * length + 1 > sizeof(text))
            return false;
        hex_encode(data, length, text);
        return cJSON_AddStringToObject(object, name, text) != nullptr;
    }

    bool all_zero(const uint8_t *data, size_t length)
    {
        uint8_t any = 0;
        for (size_t i = 0; i < length; ++i)
            any |= data[i];
        return any == 0;
    }

    // "recovery_codes": 10 entries, each the hash in hex or null (a used code)
    bool add_recovery_codes(cJSON *object, const uint8_t (&hashes)[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH])
    {
        cJSON *list = cJSON_AddArrayToObject(object, "recovery_codes");
        if (list == nullptr)
            return false;
        for (const auto &hash : hashes)
        {
            cJSON *entry = nullptr;
            if (all_zero(hash, sizeof(hash)))
                entry = cJSON_CreateNull();
            else
            {
                char text[2 * TOTP_RECOVERY_HASH + 1];
                const secret_wipe_t wipe_text(text, sizeof(text));
                hex_encode(hash, sizeof(hash), text);
                entry = cJSON_CreateString(text);
            }
            if (entry == nullptr || !cJSON_AddItemToArray(list, entry))
            {
                cJSON_Delete(entry);
                return false;
            }
        }
        return true;
    }

    bool recovery_codes_from_json(const cJSON *list, uint8_t (&hashes)[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH])
    {
        if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) != static_cast<int>(TOTP_RECOVERY_CODES))
            return false;
        size_t i = 0;
        const cJSON *entry = nullptr;
        cJSON_ArrayForEach(entry, list)
        {
            if (cJSON_IsNull(entry))
                memset(hashes[i], 0, TOTP_RECOVERY_HASH);
            else if (!hex_decode(entry, hashes[i], TOTP_RECOVERY_HASH))
                return false;
            ++i;
        }
        return true;
    }

    // The key: exactly 32 base32 characters (spaces, '-' and '=' ignored) for the 20 bytes, so no character or bit is
    // left over
    bool secret_from_text(const char *text, uint8_t (&secret)[TOTP_SECRET_SIZE])
    {
        size_t characters = 0;
        for (const char *p = text; *p != '\0'; ++p)
            characters += *p == '=' || *p == ' ' || *p == '-' ? 0 : 1;
        size_t length = 0;
        return characters == BASE32_SECRET_LENGTH && totp_base32_decode(text, secret, TOTP_SECRET_SIZE, length) &&
               length == TOTP_SECRET_SIZE;
    }
} // namespace

cJSON *auth_password_json(const auth_password_t &password)
{
    cJSON *object = cJSON_CreateObject();
    if (object == nullptr)
        return nullptr;
    bool ok = true;
    if (password.is_default)
        ok = cJSON_AddBoolToObject(object, "default", true) != nullptr;
    else
        ok = cJSON_AddStringToObject(object, "algorithm", AUTH_PASSWORD_ALGORITHM) != nullptr &&
             cJSON_AddNumberToObject(object, "iterations", password.iterations) != nullptr &&
             add_hex(object, "salt", password.salt, AUTH_PASSWORD_SALT_SIZE) &&
             add_hex(object, "hash", password.hash, AUTH_PASSWORD_HASH_SIZE);
    if (!ok)
    {
        cJSON_Delete(object);
        return nullptr;
    }
    return object;
}

bool auth_password_from_json(const cJSON *item, auth_password_t &out, char *err, size_t err_size)
{
    out = auth_password_t{};
    const cJSON *is_default = cJSON_GetObjectItemCaseSensitive(item, "default");
    const cJSON *algorithm = cJSON_GetObjectItemCaseSensitive(item, "algorithm");
    uint64_t iterations = 0;
    bool ok = cJSON_IsObject(item);
    if (ok && is_default != nullptr)
    {
        // {"default": true}; {"default": false} says nothing about the password, and with a member of a record it would
        // be ambiguous
        ok = cJSON_IsTrue(is_default) && algorithm == nullptr && cJSON_GetObjectItemCaseSensitive(item, "iterations") == nullptr &&
             cJSON_GetObjectItemCaseSensitive(item, "salt") == nullptr && cJSON_GetObjectItemCaseSensitive(item, "hash") == nullptr;
        out.is_default = ok;
    }
    else if (ok)
    {
        ok = cJSON_IsString(algorithm) && strcmp(algorithm->valuestring, AUTH_PASSWORD_ALGORITHM) == 0 &&
             whole_number(cJSON_GetObjectItemCaseSensitive(item, "iterations"), AUTH_PASSWORD_ITERATIONS_MAX, iterations) &&
             iterations >= AUTH_PASSWORD_ITERATIONS_MIN &&
             hex_decode(cJSON_GetObjectItemCaseSensitive(item, "salt"), out.salt, AUTH_PASSWORD_SALT_SIZE) &&
             hex_decode(cJSON_GetObjectItemCaseSensitive(item, "hash"), out.hash, AUTH_PASSWORD_HASH_SIZE);
        out.iterations = static_cast<uint32_t>(iterations);
    }
    if (!ok)
    {
        out = auth_password_t{};
        snprintf(err, err_size, "Configuration file: web_password: {\"default\": true} or algorithm pbkdf2-sha256 with iterations "
                                "(1000 to 10000), salt (32 hex digits) and hash (64 hex digits) expected");
    }
    return ok;
}

bool auth_password_same(const auth_password_t &a, const auth_password_t &b)
{
    if (a.is_default || b.is_default)
        return a.is_default == b.is_default;
    return a.iterations == b.iterations && memcmp(a.salt, b.salt, AUTH_PASSWORD_SALT_SIZE) == 0 &&
           memcmp(a.hash, b.hash, AUTH_PASSWORD_HASH_SIZE) == 0;
}

auth_current_t auth_current_password_from_json(const cJSON *request, char *out, size_t out_size)
{
    if (out_size > 0)
        out[0] = '\0';
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(request, AUTH_CURRENT_MEMBER);
    if (item == nullptr)
        return auth_current_t::missing;
    if (!cJSON_IsString(item))
        return auth_current_t::invalid;
    const size_t length = strlen(item->valuestring);
    if (length == 0)
        return auth_current_t::missing;
    if (length > AUTH_CURRENT_PASSWORD_MAX || length >= out_size)
        return auth_current_t::invalid;
    memcpy(out, item->valuestring, length + 1);
    return auth_current_t::given;
}

cJSON *auth_totp_token_json(const auth_totp_token_t &token)
{
    cJSON *object = cJSON_CreateObject();
    if (object == nullptr)
        return nullptr;
    char secret[TOTP_BASE32_SIZE];
    const secret_wipe_t wipe_secret(secret, sizeof(secret));
    const bool ok = totp_base32_encode(token.secret, TOTP_SECRET_SIZE, secret, sizeof(secret)) == BASE32_SECRET_LENGTH &&
                    cJSON_AddStringToObject(object, "user", token.user) != nullptr &&
                    cJSON_AddStringToObject(object, "secret", secret) != nullptr &&
                    cJSON_AddNumberToObject(object, "created", static_cast<double>(token.created_s)) != nullptr &&
                    cJSON_AddNumberToObject(object, "last_used", static_cast<double>(token.last_used_s)) != nullptr &&
                    cJSON_AddNumberToObject(object, "last_step", static_cast<double>(token.last_step)) != nullptr &&
                    add_hex(object, "recovery_salt", token.salt, TOTP_SALT_SIZE) && add_recovery_codes(object, token.hashes);
    if (!ok)
    {
        cJSON_Delete(object);
        return nullptr;
    }
    return object;
}

bool auth_totp_tokens_from_json(const cJSON *list, auth_totp_token_t *out, size_t capacity, size_t &count, char *err, size_t err_size)
{
    count = 0;
    if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) > static_cast<int>(capacity))
    {
        snprintf(err, err_size, "Configuration file: totp_tokens: a list of at most %u tokens expected", static_cast<unsigned>(capacity));
        return false;
    }
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, list)
    {
        auth_totp_token_t &t = out[count];
        t = auth_totp_token_t{};
        const unsigned number = static_cast<unsigned>(count + 1);
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(item, "user");
        const cJSON *secret = cJSON_GetObjectItemCaseSensitive(item, "secret");
        if (!cJSON_IsObject(item) || !cJSON_IsString(user) || !radius_user_valid(user->valuestring, strlen(user->valuestring)) ||
            !cJSON_IsString(secret) || !secret_from_text(secret->valuestring, t.secret))
        {
            t = auth_totp_token_t{};
            snprintf(err, err_size, "Configuration file: TOTP token %u: user (1 to 64 characters, no control characters) and secret (base32 of 20 bytes: 32 characters) expected", number);
            return false;
        }
        snprintf(t.user, sizeof(t.user), "%s", user->valuestring);
        for (size_t i = 0; i < count; ++i)
            if (strcmp(out[i].user, t.user) == 0)
            {
                snprintf(err, err_size, "Configuration file: TOTP tokens %u and %u have the same user", static_cast<unsigned>(i + 1), number);
                return false;
            }
        uint64_t created = 0;
        uint64_t last_used = 0;
        if (!optional_number(item, "created", AUTH_TIME_MAX_S, created) || !optional_number(item, "last_used", AUTH_TIME_MAX_S, last_used) ||
            !optional_number(item, "last_step", AUTH_STEP_MAX, t.last_step))
        {
            snprintf(err, err_size, "Configuration file: TOTP token %u: created and last_used (0 to 4102444800) and last_step (0 to 136748160): whole numbers expected", number);
            return false;
        }
        t.created_s = static_cast<int64_t>(created);
        t.last_used_s = static_cast<int64_t>(last_used);
        // The recovery codes: both members or neither (none: the token has no recovery codes)
        const cJSON *salt = cJSON_GetObjectItemCaseSensitive(item, "recovery_salt");
        const cJSON *codes = cJSON_GetObjectItemCaseSensitive(item, "recovery_codes");
        if ((salt != nullptr || codes != nullptr) && !(hex_decode(salt, t.salt, TOTP_SALT_SIZE) && recovery_codes_from_json(codes, t.hashes)))
        {
            snprintf(err, err_size, "Configuration file: TOTP token %u: recovery_salt (16 hex digits) and recovery_codes (10 entries: 32 hex digits or null) expected", number);
            return false;
        }
        ++count;
    }
    return true;
}

bool auth_totp_steps_valid(const auth_totp_token_t *tokens, size_t count, int64_t now_s, size_t &bad)
{
    bad = 0;
    if (now_s <= 0)
        return true;
    const uint64_t latest = static_cast<uint64_t>(now_s) / TOTP_PERIOD_S + 1; // totp_verify() accepts one step ahead
    for (size_t k = 0; k < count; ++k)
        if (tokens[k].last_step > latest)
        {
            bad = k;
            return false;
        }
    return true;
}

bool auth_totp_list_has(const auth_totp_token_t *tokens, size_t count, const char *user)
{
    if (user == nullptr || user[0] == '\0')
        return false;
    for (size_t k = 0; k < count; ++k)
        if (strcmp(tokens[k].user, user) == 0)
            return true;
    return false;
}

void auth_totp_merge(const auth_totp_token_t &stored, auth_totp_token_t &file)
{
    if (strcmp(stored.user, file.user) != 0 || memcmp(stored.secret, file.secret, TOTP_SECRET_SIZE) != 0)
        return;
    if (stored.last_step > file.last_step)
        file.last_step = stored.last_step;
    if (stored.last_used_s > file.last_used_s)
        file.last_used_s = stored.last_used_s;
    if (memcmp(stored.salt, file.salt, TOTP_SALT_SIZE) != 0)
        return; // other recovery codes
    for (size_t i = 0; i < TOTP_RECOVERY_CODES; ++i)
        if (all_zero(stored.hashes[i], TOTP_RECOVERY_HASH))
            memset(file.hashes[i], 0, TOTP_RECOVERY_HASH);
}

auth_totp_plan_result_t auth_totp_plan(const auth_totp_slot_t *slots, const auth_totp_token_t *tokens, const bool *user_lost,
                                       const bool *now_only, size_t count, bool keep_others, auth_totp_plan_t &plan)
{
    plan = auth_totp_plan_t{};
    for (int &slot : plan.slot_of)
        slot = -1;
    if (count > AUTH_TOTP_TOKENS_MAX)
    {
        plan.bad = AUTH_TOTP_TOKENS_MAX;
        return auth_totp_plan_result_t::no_slot;
    }
    bool taken[AUTH_TOTP_TOKENS_MAX] = {};
    // A slot whose token the list deletes (the user is not in it)
    bool dropped[AUTH_TOTP_TOKENS_MAX] = {};
    for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
        dropped[i] = slots[i].used && !auth_totp_list_has(tokens, count, slots[i].user);
    // The slot of the user's own token
    for (size_t k = 0; k < count; ++k)
    {
        if (user_lost[k])
        {
            plan.bad = k;
            return auth_totp_plan_result_t::lost_user;
        }
        for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
            if (slots[i].used && strcmp(slots[i].user, tokens[k].user) == 0)
            {
                plan.slot_of[k] = static_cast<int>(i);
                taken[i] = true;
                break;
            }
    }
    // The others: the tokens of now_only first, then the rest. A free slot first (stored before the settings; a
    // deleted token is then erased, not overwritten), then the slot of a token the list deletes (stored after the
    // settings are saved), unless those are kept for now or the token cannot wait.
    for (int group = 0; group < 2; ++group)
        for (size_t k = 0; k < count; ++k)
        {
            const bool now = now_only != nullptr && now_only[k];
            if (plan.slot_of[k] >= 0 || now != (group == 0))
                continue;
            for (int pass = 0; pass < (keep_others || now ? 1 : 2) && plan.slot_of[k] < 0; ++pass)
                for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
                {
                    const bool fits = pass == 0 ? !slots[i].used : dropped[i];
                    if (taken[i] || slots[i].lost || !fits)
                        continue;
                    plan.slot_of[k] = static_cast<int>(i);
                    plan.after_save[k] = pass == 1;
                    taken[i] = true;
                    plan.into_empty += pass == 0 ? 1 : 0;
                    break;
                }
            if (plan.slot_of[k] < 0)
            {
                plan.bad = k;
                // A token that could wait for the slot of a deleted token, but must not
                bool would_fit_later = false;
                for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX && now && !keep_others; ++i)
                    would_fit_later = would_fit_later || (dropped[i] && !taken[i]);
                return would_fit_later ? auth_totp_plan_result_t::no_slot_now : auth_totp_plan_result_t::no_slot;
            }
        }
    return auth_totp_plan_result_t::ok;
}

size_t auth_import_nvs_needed(const auth_nvs_write_t *writes, size_t count, size_t reserve)
{
    // grown: the entries the writes so far added (negative: freed), as a signed sum
    long long grown = 0;
    long long needed = 0;
    for (size_t k = 0; k < count; ++k)
    {
        const long long at_write = grown + static_cast<long long>(writes[k].new_entries);
        needed = at_write > needed ? at_write : needed;
        grown += static_cast<long long>(writes[k].new_entries) - static_cast<long long>(writes[k].old_entries);
    }
    const long long after = grown + static_cast<long long>(reserve);
    needed = after > needed ? after : needed;
    return static_cast<size_t>(needed);
}

bool auth_import_admin_code_required(const auth_import_facts_t &f)
{
    return f.candidate_totp_local || f.running_totp_local || f.saved_totp_local;
}

bool auth_import_own_code_required(const auth_import_facts_t &f)
{
    return f.session_radius ? f.candidate_totp_radius || f.running_totp_radius || f.saved_totp_radius : auth_import_admin_code_required(f);
}

auth_import_refusal_t auth_import_totp_check(const auth_import_facts_t &f)
{
    if (f.candidate_totp_local)
    {
        if (f.file_has_tokens && !f.file_has_admin)
            return auth_import_refusal_t::admin_token_missing;
        // A file without "totp_tokens" keeps the tokens: the rule of /api/apply and /api/save
        if (!f.file_has_tokens && !f.device_has_admin)
            return auth_import_refusal_t::admin_token_needed;
    }
    // A list without admin while a code of admin is required in the settings in use or the saved ones (a restart before
    // the network confirmation, or a failed write of the settings after the tokens, loads them)
    if (f.file_has_tokens && !f.file_has_admin && (f.running_totp_local || f.saved_totp_local))
        return auth_import_refusal_t::admin_token_in_use;
    // As /api/totp/delete: the own token while the own login requires it (in any of the three settings)
    if (f.file_has_tokens && f.device_has_session_user && !f.file_has_session_user && auth_import_own_code_required(f))
        return auth_import_refusal_t::own_token_in_use;
    return auth_import_refusal_t::none;
}
