// ESP32 Time Server (from ESP32-ConsoleServer)
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//

#include "auth/totp_store.h"
#include "custom/nvs_blob.h"
#include "sys/record_mark.h"
#include "sys/secret.h"
#include "web/web_settings.h" // app_restart_not_kept()

#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

namespace
{
    const char *const TAG = "totp";
    constexpr uint32_t MAGIC = 0x544F5450u; // "TOTP"
    constexpr time_t TIME_SET_AFTER = 1767225600; // 2026-01-01: the clock was set from GNSS

    struct record_t
    {
        uint32_t magic;
        char user[TOTP_USER_SIZE];
        uint8_t secret[TOTP_SECRET_SIZE];
        uint8_t salt[TOTP_SALT_SIZE];
        uint8_t hashes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH];
        int64_t created_s;
        int64_t last_used_s;
        uint64_t last_step;
        uint32_t crc;
    };

    // One NVS chunk: nvs_set_blob() of ESP-IDF 6.1.1 recognises an unchanged record (see custom/nvs_blob.h)
    static_assert(sizeof(record_t) <= NVS_BLOB_ONE_CHUNK_MAX, "a larger record needs nvs_blob_set_if_changed()");
    // The configuration file (auth/auth_transfer.h) carries the fields of the record
    static_assert(AUTH_TOTP_USER_SIZE == TOTP_USER_SIZE && AUTH_TOTP_TOKENS_MAX == TOTP_TOKENS_MAX, "the tokens of the file");

    // The tokens (about 2.7 kB, magic 0: free), taken by totp_store_init
    struct table_t
    {
        record_t token[TOTP_TOKENS_MAX];
    };
    table_t *s_table = nullptr;
    // Slots whose stored token was lost (its mark without a valid record, sys/record_mark.h), found at the start: the
    // mark holds record_mark_text_hash() of the user. That user is refused and gets no new token; the slot is not
    // given to another user. Until NVS is erased over USB.
    bool s_lost[TOTP_TOKENS_MAX] = {};
    uint64_t s_lost_user[TOTP_TOKENS_MAX] = {};
    size_t s_nvs_reserve_entries = 0;

    // NVS entries of 32 bytes for a blob of n bytes: the data, a header per chunk (a blob may span pages) and its index
    constexpr size_t nvs_entries_for(size_t n)
    {
        return (n + 31) / 32 + 4;
    }

    // NVS keeps room for n new tokens and the reserve
    bool nvs_room_for_tokens(size_t n)
    {
        nvs_stats_t stats{};
        if (nvs_get_stats(nullptr, &stats) != ESP_OK)
            return true; // unknown: nvs_set_blob tells
        const size_t needed = n * nvs_entries_for(sizeof(record_t)) + s_nvs_reserve_entries;
        if (stats.available_entries >= needed)
            return true;
        ESP_LOGW(TAG, "TOTP: NVS has %u free entries, %u new tokens need %u (with the room for the settings)",
                 static_cast<unsigned>(stats.available_entries), static_cast<unsigned>(n), static_cast<unsigned>(needed));
        return false;
    }

    bool nvs_room_for_token()
    {
        return nvs_room_for_tokens(1);
    }
    SemaphoreHandle_t s_lock = nullptr;
    // A dummy token: a user without one gets the same work as a wrong code
    uint8_t s_dummy_secret[TOTP_SECRET_SIZE];
    uint8_t s_dummy_salt[TOTP_SALT_SIZE];

    class lock_t
    {
    public:
        lock_t() { xSemaphoreTake(s_lock, portMAX_DELAY); }
        ~lock_t() { xSemaphoreGive(s_lock); }
        lock_t(const lock_t &) = delete;
        lock_t &operator=(const lock_t &) = delete;
    };

    uint32_t crc_of(const record_t &r)
    {
        return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&r), offsetof(record_t, crc));
    }

    void key_of(size_t i, char (&key)[4])
    {
        snprintf(key, sizeof(key), "t%u", static_cast<unsigned>(i));
    }

    record_t *find(const char *user)
    {
        for (record_t &r : s_table->token)
            if (r.magic == MAGIC && strcmp(r.user, user) == 0)
                return &r;
        return nullptr;
    }

    bool lost(const char *user)
    {
        const uint64_t hash = record_mark_text_hash(user);
        for (size_t i = 0; i < TOTP_TOKENS_MAX; ++i)
            if (s_lost[i] && s_lost_user[i] == hash)
                return true;
        return false;
    }

    esp_err_t save(size_t i)
    {
        record_t &r = s_table->token[i];
        r.crc = crc_of(r);
        nvs_handle_t handle = 0;
        esp_err_t err = nvs_open(TOTP_NVS_NAMESPACE, NVS_READWRITE_PURGE, &handle);
        if (err != ESP_OK)
            return err;
        char key[4];
        key_of(i, key);
        err = nvs_set_blob(handle, key, &r, sizeof(r));
        if (err == ESP_OK)
            err = nvs_commit(handle);
        nvs_close(handle);
        // The mark after the record (sys/record_mark.h); written only when it is missing or names another user
        if (err == ESP_OK)
        {
            const esp_err_t mark_err = record_mark_set(TOTP_NVS_NAMESPACE, key, record_mark_text_hash(r.user));
            if (mark_err != ESP_OK)
                ESP_LOGW(TAG, "TOTP: the mark of token %u could not be stored (%s)", static_cast<unsigned>(i), esp_err_to_name(mark_err));
        }
        return err;
    }

    esp_err_t erase(size_t i)
    {
        char key[4];
        key_of(i, key);
        // The mark before the record (sys/record_mark.h): without it the record stays and is loaded at the next start
        esp_err_t err = record_mark_clear(TOTP_NVS_NAMESPACE, key);
        if (err != ESP_OK)
            return err;
        nvs_handle_t handle = 0;
        err = nvs_open(TOTP_NVS_NAMESPACE, NVS_READWRITE_PURGE, &handle);
        if (err != ESP_OK)
            return err;
        err = nvs_erase_key(handle, key);
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND)
            err = nvs_commit(handle);
        nvs_close(handle);
        return err;
    }

    // The plan of a list that replaces all tokens (auth_totp_plan() of auth/auth_transfer.h) on the table now, with the
    // NVS room for the tokens that go to empty slots. ESP_ERR_INVALID_STATE a user whose token was lost (*bad: its
    // index), ESP_ERR_NO_MEM not enough slots (*bad: the first token without one; *why: no_slot or no_slot_now),
    // ESP_ERR_NVS_NOT_ENOUGH_SPACE no room in NVS for the new tokens with the reserve. Called with the lock held.
    esp_err_t plan_replace(const auth_totp_token_t *tokens, const bool *now_only, size_t count, bool keep_others, auth_totp_plan_t &plan,
                           size_t *bad, auth_totp_plan_result_t *why)
    {
        auth_totp_slot_t slots[TOTP_TOKENS_MAX];
        for (size_t i = 0; i < TOTP_TOKENS_MAX; ++i)
            slots[i] = {s_table->token[i].magic == MAGIC, s_lost[i], s_table->token[i].user};
        bool user_lost[TOTP_TOKENS_MAX] = {};
        for (size_t k = 0; k < count && k < TOTP_TOKENS_MAX; ++k)
            user_lost[k] = lost(tokens[k].user);
        const auth_totp_plan_result_t result = auth_totp_plan(slots, tokens, user_lost, now_only, count, keep_others, plan);
        if (bad != nullptr)
            *bad = plan.bad;
        if (why != nullptr)
            *why = result;
        if (result == auth_totp_plan_result_t::lost_user)
            return ESP_ERR_INVALID_STATE;
        if (result != auth_totp_plan_result_t::ok)
            return ESP_ERR_NO_MEM;
        return plan.into_empty > 0 && !nvs_room_for_tokens(plan.into_empty) ? ESP_ERR_NVS_NOT_ENOUGH_SPACE : ESP_OK;
    }

    void token_of(const record_t &r, auth_totp_token_t &out)
    {
        out = auth_totp_token_t{};
        snprintf(out.user, sizeof(out.user), "%s", r.user);
        memcpy(out.secret, r.secret, sizeof(out.secret));
        memcpy(out.salt, r.salt, sizeof(out.salt));
        memcpy(out.hashes, r.hashes, sizeof(out.hashes));
        out.created_s = r.created_s;
        out.last_used_s = r.last_used_s;
        out.last_step = r.last_step;
    }

    int64_t now_s()
    {
        const time_t now = time(nullptr);
        return now > TIME_SET_AFTER ? static_cast<int64_t>(now) : 0;
    }
} // namespace

void totp_store_init(size_t nvs_reserve_bytes)
{
    s_nvs_reserve_entries = nvs_reserve_bytes > 0 ? nvs_entries_for(nvs_reserve_bytes) : 0;
    if (s_table == nullptr)
        s_table = static_cast<table_t *>(heap_caps_calloc(1, sizeof(table_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (s_table == nullptr)
    {
        ESP_LOGE(TAG, "TOTP: no memory for the tokens: logins that need a code are refused");
        return;
    }
    if (s_lock == nullptr)
        s_lock = xSemaphoreCreateMutex();
    esp_fill_random(s_dummy_secret, sizeof(s_dummy_secret));
    esp_fill_random(s_dummy_salt, sizeof(s_dummy_salt));
    nvs_handle_t handle = 0;
    const esp_err_t open_err = nvs_open(TOTP_NVS_NAMESPACE, NVS_READONLY, &handle);
    // Without memory for the handle (nvs_open() allocates it) nothing about the tokens is known. Taken for "not
    // stored", every stored token would read as lost (its mark): its logins refused for the whole run and a line that
    // says to erase NVS. A restart instead (as for the settings, web/web_settings.cpp)
    if (open_err == ESP_ERR_NO_MEM)
    {
        ESP_LOGE(TAG, "TOTP: the stored tokens could not be read (out of memory): restart");
        app_restart_not_kept("nvs_no_memory");
    }
    const bool opened = open_err == ESP_OK;
    size_t loaded = 0;
    size_t lost_count = 0;
    for (size_t i = 0; i < TOTP_TOKENS_MAX; ++i)
    {
        char key[4];
        key_of(i, key);
        record_t r{};
        const secret_wipe_t wipe_r(&r, sizeof(r)); // the secret of the token
        size_t length = sizeof(r);
        const bool valid = opened && nvs_get_blob(handle, key, &r, &length) == ESP_OK && length == sizeof(r) && r.magic == MAGIC &&
                           r.crc == crc_of(r) && memchr(r.user, '\0', sizeof(r.user)) != nullptr && r.user[0] != '\0';
        if (valid)
        {
            s_table->token[i] = r;
            ++loaded;
        }
        // Every slot, also without the namespace: a mark can be all that is left of a token
        uint64_t user = 0;
        if (record_mark_check(TOTP_NVS_NAMESPACE, key, valid, valid ? record_mark_text_hash(r.user) : 0, &user) == record_mark_state_t::lost)
        {
            s_lost[i] = true;
            s_lost_user[i] = user;
            ++lost_count;
        }
    }
    if (opened)
        nvs_close(handle);
    if (loaded > 0)
        ESP_LOGI(TAG, "TOTP: %u tokens", static_cast<unsigned>(loaded));
    if (lost_count > 0)
        ESP_LOGE(TAG, "TOTP: %u stored tokens were lost (NVS): their users are refused and cannot set up a new token. "
                      "Erase NVS over the USB port to start again with the defaults (README, Lost stored security data)",
                 static_cast<unsigned>(lost_count));
}

bool totp_store_lost(const char *user)
{
    if (s_lock == nullptr || user == nullptr)
        return false;
    lock_t lock;
    return lost(user);
}

size_t totp_store_lost_count()
{
    size_t n = 0;
    for (const bool l : s_lost)
        n += l ? 1 : 0;
    return n;
}

bool totp_store_has(const char *user)
{
    if (s_lock == nullptr || user == nullptr)
        return false;
    lock_t lock;
    return find(user) != nullptr;
}

size_t totp_store_list(totp_token_info_t *out, size_t capacity)
{
    if (s_lock == nullptr)
        return 0;
    lock_t lock;
    size_t n = 0;
    static constexpr uint8_t USED[TOTP_RECOVERY_HASH] = {};
    for (const record_t &r : s_table->token)
    {
        if (r.magic != MAGIC || n == capacity)
            continue;
        totp_token_info_t &o = out[n++];
        snprintf(o.user, sizeof(o.user), "%s", r.user);
        o.created_s = r.created_s;
        o.last_used_s = r.last_used_s;
        o.recovery_left = 0;
        for (const auto &h : r.hashes)
            o.recovery_left += memcmp(h, USED, sizeof(USED)) != 0 ? 1u : 0u;
    }
    return n;
}

size_t totp_store_count()
{
    if (s_lock == nullptr)
        return 0;
    lock_t lock;
    size_t n = 0;
    for (const record_t &r : s_table->token)
        n += r.magic == MAGIC ? 1 : 0;
    return n;
}

void totp_store_new_codes(char codes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_TEXT_SIZE])
{
    for (size_t i = 0; i < TOTP_RECOVERY_CODES; ++i)
    {
        uint8_t random[7];
        const secret_wipe_t wipe_random(random, sizeof(random));
        esp_fill_random(random, sizeof(random));
        totp_recovery_text(random, codes[i]);
    }
}

esp_err_t totp_store_add(const char *user, const uint8_t secret[TOTP_SECRET_SIZE], uint64_t step,
                         const char codes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_TEXT_SIZE])
{
    if (s_lock == nullptr)
        return ESP_ERR_INVALID_STATE;
    if (user == nullptr || user[0] == '\0' || strlen(user) >= TOTP_USER_SIZE)
        return ESP_ERR_INVALID_ARG;
    lock_t lock;
    if (lost(user))
        return ESP_ERR_INVALID_STATE;
    record_t *slot = find(user);
    if (slot == nullptr)
        for (size_t i = 0; i < TOTP_TOKENS_MAX; ++i)
            if (s_table->token[i].magic != MAGIC && !s_lost[i]) // the slot of a lost token stays its own
            {
                slot = &s_table->token[i];
                break;
            }
    if (slot == nullptr)
        return ESP_ERR_NO_MEM;
    if (slot->magic != MAGIC && !nvs_room_for_token()) // a new token (one replaced keeps its size)
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    record_t r{};
    const secret_wipe_t wipe_r(&r, sizeof(r)); // the secret and the hashes of the recovery codes, at every exit
    r.magic = MAGIC;
    snprintf(r.user, sizeof(r.user), "%s", user);
    memcpy(r.secret, secret, TOTP_SECRET_SIZE);
    esp_fill_random(r.salt, sizeof(r.salt));
    for (size_t i = 0; i < TOTP_RECOVERY_CODES; ++i)
    {
        char normalised[11]; // a recovery code as it is checked
        const secret_wipe_t wipe_normalised(normalised, sizeof(normalised));
        if (!totp_recovery_normalise(codes[i], normalised) || !totp_recovery_hash(r.salt, normalised, r.hashes[i]))
            return ESP_FAIL;
    }
    r.created_s = now_s();
    r.last_step = step; // the confirming code is used (the steps of a replaced token belong to its old key)
    record_t previous = *slot; // the token it replaces, for a failed store
    const secret_wipe_t wipe_previous(&previous, sizeof(previous));
    *slot = r;
    const esp_err_t err = save(static_cast<size_t>(slot - s_table->token));
    if (err != ESP_OK)
    {
        *slot = previous;
        ESP_LOGW(TAG, "TOTP: the token of '%s' could not be stored (%s)", user, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "TOTP: token of '%s' stored", user);
    return ESP_OK;
}

bool totp_store_remove(const char *user)
{
    if (s_lock == nullptr || user == nullptr)
        return false;
    lock_t lock;
    record_t *r = find(user);
    if (r == nullptr)
        return false;
    const size_t i = static_cast<size_t>(r - s_table->token);
    mbedtls_platform_zeroize(r, sizeof(*r));
    if (erase(i) != ESP_OK)
        ESP_LOGW(TAG, "TOTP: the token %u could not be erased in NVS", static_cast<unsigned>(i));
    ESP_LOGI(TAG, "TOTP: token of '%s' deleted", user);
    return true;
}

bool totp_store_time_ok()
{
    return now_s() != 0;
}

totp_check_t totp_store_check(const char *user, const char *typed)
{
    if (s_lock == nullptr || user == nullptr || typed == nullptr)
        return totp_check_t::wrong;
    lock_t lock;
    record_t *r = find(user);
    const uint8_t *secret = r != nullptr ? r->secret : s_dummy_secret;
    const int64_t now = now_s();
    uint64_t step = 0;
    // a TOTP code (needs the clock) or a recovery code; the same work with the dummy token
    const bool code = now != 0 && totp_verify(secret, TOTP_SECRET_SIZE, now, typed, r != nullptr ? r->last_step : 0, step);
    static uint8_t dummy_hashes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH];
    const int recovery = code ? -1 : totp_recovery_find(r != nullptr ? r->salt : s_dummy_salt, r != nullptr ? r->hashes : dummy_hashes, typed);
    if (r == nullptr)
        return totp_check_t::no_token;
    if (!code && recovery < 0)
        return totp_check_t::wrong;
    if (code)
        r->last_step = step;
    else
        memset(r->hashes[recovery], 0, TOTP_RECOVERY_HASH);
    r->last_used_s = now;
    if (save(static_cast<size_t>(r - s_table->token)) != ESP_OK)
        ESP_LOGW(TAG, "TOTP: the use of the token of '%s' could not be stored", user);
    if (!code)
        ESP_LOGW(TAG, "TOTP: '%s' used a recovery code", user);
    return code ? totp_check_t::code : totp_check_t::recovery;
}

size_t totp_store_export(auth_totp_token_t *out, size_t capacity)
{
    if (s_lock == nullptr)
        return 0;
    lock_t lock;
    size_t n = 0;
    for (const record_t &r : s_table->token)
    {
        if (r.magic != MAGIC || n == capacity)
            continue;
        token_of(r, out[n++]);
    }
    return n;
}

esp_err_t totp_store_replace_check(const auth_totp_token_t *tokens, const bool *now_only, size_t count, bool keep_others, size_t *bad,
                                   auth_totp_plan_result_t *why)
{
    if (s_lock == nullptr)
        return ESP_ERR_INVALID_STATE;
    if (count > TOTP_TOKENS_MAX)
        return ESP_ERR_NO_MEM;
    lock_t lock;
    auth_totp_plan_t plan{};
    return plan_replace(tokens, now_only, count, keep_others, plan, bad, why);
}

bool totp_store_has_others(const auth_totp_token_t *tokens, size_t count)
{
    if (s_lock == nullptr)
        return false;
    lock_t lock;
    for (const record_t &r : s_table->token)
        if (r.magic == MAGIC && !auth_totp_list_has(tokens, count, r.user))
            return true;
    return false;
}

void totp_store_replace_nvs(const auth_totp_token_t *tokens, const bool *now_only, size_t count, bool keep_others, size_t &new_entries,
                            size_t &old_entries)
{
    new_entries = 0;
    old_entries = 0;
    if (s_lock == nullptr || count > TOTP_TOKENS_MAX)
        return;
    lock_t lock;
    auth_totp_plan_t plan{};
    const esp_err_t planned = plan_replace(tokens, now_only, count, keep_others, plan, nullptr, nullptr);
    if (planned != ESP_OK && planned != ESP_ERR_NVS_NOT_ENOUGH_SPACE)
        return; // refused before (totp_store_replace_check())
    // The tokens stored before the settings (each in its own slot, as if it changed, or in a free one with its mark); the
    // tokens stored after the save take the room of the tokens erased then
    for (size_t k = 0; k < count; ++k)
    {
        if (plan.after_save[k] || plan.slot_of[k] < 0)
            continue;
        new_entries += nvs_entries_for(sizeof(record_t));
        if (s_table->token[plan.slot_of[k]].magic == MAGIC)
            old_entries += (sizeof(record_t) + 31) / 32 + 2;
        else
            new_entries += 1;
    }
}

esp_err_t totp_store_replace(const auth_totp_token_t *tokens, const bool *now_only, size_t count, bool keep_others, bool *changed)
{
    if (changed != nullptr)
        *changed = false;
    if (s_lock == nullptr)
        return ESP_ERR_INVALID_STATE;
    if (count > TOTP_TOKENS_MAX)
        return ESP_ERR_NO_MEM;
    lock_t lock;
    auth_totp_plan_t plan{};
    esp_err_t err = plan_replace(tokens, now_only, count, keep_others, plan, nullptr, nullptr);
    if (err != ESP_OK)
        return err;
    size_t written = 0;
    for (size_t k = 0; k < count; ++k)
    {
        if (plan.after_save[k])
            continue; // the slot of a token the list deletes: totp_store_finish_replace()
        const size_t i = static_cast<size_t>(plan.slot_of[k]);
        record_t &slot = s_table->token[i];
        // The token of the file, with what the device knows of the same key since (auth_totp_merge(): a used code or
        // recovery code stays used)
        auth_totp_token_t t = tokens[k];
        const secret_wipe_t wipe_t(&t, sizeof(t));
        if (slot.magic == MAGIC)
        {
            auth_totp_token_t stored{};
            const secret_wipe_t wipe_stored(&stored, sizeof(stored));
            token_of(slot, stored);
            auth_totp_merge(stored, t);
        }
        record_t r{};
        const secret_wipe_t wipe_r(&r, sizeof(r)); // the key and the hashes of the recovery codes, at every exit
        r.magic = MAGIC;
        snprintf(r.user, sizeof(r.user), "%s", t.user);
        memcpy(r.secret, t.secret, sizeof(r.secret));
        memcpy(r.salt, t.salt, sizeof(r.salt));
        memcpy(r.hashes, t.hashes, sizeof(r.hashes));
        r.created_s = t.created_s;
        r.last_used_s = t.last_used_s;
        r.last_step = t.last_step;
        r.crc = crc_of(r);
        if (memcmp(&slot, &r, sizeof(r)) == 0)
            continue; // the same token (the round trip of an export)
        record_t previous = slot; // for a failed store
        const secret_wipe_t wipe_previous(&previous, sizeof(previous));
        slot = r;
        err = save(i);
        if (err != ESP_OK)
        {
            slot = previous;
            ESP_LOGW(TAG, "TOTP: the token of '%s' could not be stored (%s)", t.user, esp_err_to_name(err));
            return err;
        }
        ++written;
        if (changed != nullptr)
            *changed = true;
    }
    ESP_LOGI(TAG, "TOTP: tokens of a configuration file stored (%u in the list, %u written)", static_cast<unsigned>(count),
             static_cast<unsigned>(written));
    return ESP_OK;
}

esp_err_t totp_store_finish_replace(const auth_totp_token_t *tokens, size_t count, bool *changed)
{
    if (changed != nullptr)
        *changed = false;
    if (s_lock == nullptr)
        return ESP_ERR_INVALID_STATE;
    lock_t lock;
    size_t erased = 0;
    size_t written = 0;
    esp_err_t result = ESP_OK;
    // The tokens of users not in the list
    for (size_t i = 0; i < TOTP_TOKENS_MAX; ++i)
    {
        record_t &r = s_table->token[i];
        if (r.magic != MAGIC || auth_totp_list_has(tokens, count, r.user))
            continue;
        const esp_err_t err = erase(i);
        if (err != ESP_OK)
        {
            // Still in use: its record is in NVS. The others are tried all the same.
            ESP_LOGW(TAG, "TOTP: the token %u could not be erased in NVS (%s)", static_cast<unsigned>(i), esp_err_to_name(err));
            result = err;
            continue;
        }
        mbedtls_platform_zeroize(&r, sizeof(r));
        ++erased;
        if (changed != nullptr)
            *changed = true;
    }
    // The tokens of the list that waited for those slots (never admin's or the importing user's while their code is
    // required: auth_totp_plan()); the slot of a lost token stays its own
    for (size_t k = 0; k < count; ++k)
    {
        if (find(tokens[k].user) != nullptr || lost(tokens[k].user))
            continue;
        size_t i = 0;
        while (i < TOTP_TOKENS_MAX && (s_table->token[i].magic == MAGIC || s_lost[i]))
            ++i;
        if (i == TOTP_TOKENS_MAX)
        {
            ESP_LOGW(TAG, "TOTP: no slot for the token of '%s' (a token could not be erased)", tokens[k].user);
            result = ESP_ERR_NO_MEM;
            continue;
        }
        record_t &slot = s_table->token[i];
        slot = record_t{};
        slot.magic = MAGIC;
        snprintf(slot.user, sizeof(slot.user), "%s", tokens[k].user);
        memcpy(slot.secret, tokens[k].secret, sizeof(slot.secret));
        memcpy(slot.salt, tokens[k].salt, sizeof(slot.salt));
        memcpy(slot.hashes, tokens[k].hashes, sizeof(slot.hashes));
        slot.created_s = tokens[k].created_s;
        slot.last_used_s = tokens[k].last_used_s;
        slot.last_step = tokens[k].last_step;
        const esp_err_t err = save(i);
        if (err != ESP_OK)
        {
            mbedtls_platform_zeroize(&slot, sizeof(slot)); // the slot was free
            ESP_LOGW(TAG, "TOTP: the token of '%s' could not be stored (%s)", tokens[k].user, esp_err_to_name(err));
            result = err;
            continue;
        }
        ++written;
        if (changed != nullptr)
            *changed = true;
    }
    if (erased > 0 || written > 0)
        ESP_LOGI(TAG, "TOTP: configuration file: %u tokens of users not in it deleted, %u stored in their slots", static_cast<unsigned>(erased),
                 static_cast<unsigned>(written));
    return result;
}
