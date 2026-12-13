// ESP32 Time Server host tests: the local password and the TOTP tokens in the configuration file
// (main/auth/auth_transfer.cpp): their JSON form (export) read back unchanged (import), every refused form, a token
// written by hand, the base32 key against the code it gives, "current_password", the plan and the merge of a token
// import, the lock-out rules of an import, and the size of the two members.
#define TEST_NAME "auth_transfer_test"
//
// Fuzz target: the input as a configuration file (its "web_password", "totp_tokens" and "current_password") and as
// the value of each member itself. An accepted value must give the same JSON again (export) and read back to the same
// bytes; the plan of an accepted list puts every token into its own slot.

#include "check.h"

#include "auth/auth_transfer.h"
#include "cJSON.h"
#include "web/config_limits.h"
#include "web/web_settings.h"

#include <string>

extern "C"
{
#include "psa/crypto.h"
}

namespace
{
    char g_err[256];

    cJSON *parse(const char *text)
    {
        cJSON *root = cJSON_Parse(text);
        CHECK(root != nullptr);
        return root;
    }

    bool password_ok(const char *json, auth_password_t &out)
    {
        cJSON *root = parse(json);
        g_err[0] = '\0';
        const bool ok = auth_password_from_json(root, out, g_err, sizeof(g_err));
        cJSON_Delete(root);
        return ok;
    }

    bool tokens_ok(const char *json, auth_totp_token_t *out, size_t &count)
    {
        cJSON *root = parse(json);
        g_err[0] = '\0';
        const bool ok = auth_totp_tokens_from_json(root, out, AUTH_TOTP_TOKENS_MAX, count, g_err, sizeof(g_err));
        cJSON_Delete(root);
        return ok;
    }

    bool same_token(const auth_totp_token_t &a, const auth_totp_token_t &b)
    {
        return strcmp(a.user, b.user) == 0 && memcmp(a.secret, b.secret, sizeof(a.secret)) == 0 && memcmp(a.salt, b.salt, sizeof(a.salt)) == 0 &&
               memcmp(a.hashes, b.hashes, sizeof(a.hashes)) == 0 && a.created_s == b.created_s && a.last_used_s == b.last_used_s &&
               a.last_step == b.last_step;
    }

    std::string print(cJSON *item)
    {
        char *text = cJSON_PrintUnformatted(item);
        std::string out = text != nullptr ? text : "";
        cJSON_free(text);
        return out;
    }

    // ',' and ':' outside strings, as json_shape_ok() of web/web_server.cpp counts them
    size_t separators(const std::string &text)
    {
        size_t n = 0;
        bool in_string = false;
        for (size_t i = 0; i < text.size(); ++i)
        {
            const char c = text[i];
            if (in_string)
            {
                if (c == '\\')
                    ++i;
                else if (c == '"')
                    in_string = false;
            }
            else if (c == '"')
                in_string = true;
            else if (c == ',' || c == ':')
                ++n;
        }
        return n;
    }

    const char *const SALT = "\"salt\":\"a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\"";
    const char *const HASH = "\"hash\":\"00070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9\"";

    std::string record(const std::string &iterations)
    {
        return std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":") + iterations + "," + SALT + "," + HASH + "}";
    }

    void test_password()
    {
        // The stored record of the board's form: iterations, 16-byte salt, 32-byte hash, in hex
        auth_password_t p{};
        p.iterations = 10000;
        for (size_t i = 0; i < sizeof(p.salt); ++i)
            p.salt[i] = static_cast<uint8_t>(0xA0 + i);
        for (size_t i = 0; i < sizeof(p.hash); ++i)
            p.hash[i] = static_cast<uint8_t>(i * 7);
        cJSON *json = auth_password_json(p);
        const std::string printed = print(json);
        CHECK_STR(printed.c_str(),
                  "{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,\"salt\":\"a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\","
                  "\"hash\":\"00070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9\"}");
        auth_password_t back{};
        g_err[0] = '\0';
        CHECK(auth_password_from_json(json, back, g_err, sizeof(g_err)));
        CHECK(auth_password_same(p, back) && !back.is_default);
        cJSON_Delete(json);

        // The default password: {"default": true}, and back
        auth_password_t d{};
        d.is_default = true;
        json = auth_password_json(d);
        const std::string printed_default = print(json);
        CHECK_STR(printed_default.c_str(), "{\"default\":true}");
        cJSON_Delete(json);
        CHECK(password_ok("{\"default\": true}", back) && back.is_default);
        CHECK(password_ok("{\"default\": true, \"note\": 1}", back) && back.is_default); // other members ignored

        // Upper case hex, the limits of the iterations, other members ignored
        CHECK(password_ok("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":1000,\"salt\":\"A0A1A2A3A4A5A6A7A8A9AAABACADAEAF\","
                          "\"hash\":\"00070E151C232A31383F464D545B626970777E858C939AA1A8AFB6BDC4CBD2D9\",\"comment\":\"x\"}",
                          back));
        CHECK(back.iterations == 1000 && back.salt[15] == 0xAF && back.hash[31] == 0xD9);
        CHECK(password_ok(record("10000").c_str(), back) && back.iterations == 10000);
        CHECK(password_ok(record("1e4").c_str(), back) && back.iterations == 10000);

        // "The same password": the same record, or both the default (the device has no password text to compare)
        auth_password_t q = p;
        CHECK(auth_password_same(p, q));
        q.salt[0] ^= 1; // the same password set again: another salt, so another record
        CHECK(!auth_password_same(p, q));
        q = p;
        q.hash[31] ^= 1;
        CHECK(!auth_password_same(p, q));
        q = p;
        q.iterations = 9999;
        CHECK(!auth_password_same(p, q));
        CHECK(auth_password_same(d, d) && !auth_password_same(d, p) && !auth_password_same(p, d));

        // Refused, each with the same message
        const std::string bad[] = {
            "\"web_password\"",
            "null",
            "[]",
            "{}",
            "{\"default\": false}",
            "{\"default\": 1}",
            "{\"default\": null}",
            std::string("{\"default\": true, \"algorithm\":\"pbkdf2-sha256\"}"),
            std::string("{\"default\": true, \"iterations\":10000}"),
            std::string("{\"default\": true, ") + SALT + "}",
            std::string("{\"default\": true, ") + HASH + "}",
            std::string("{\"default\": false,\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,") + SALT + "," + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha1\",\"iterations\":10000,") + SALT + "," + HASH + "}",
            std::string("{\"algorithm\":\"PBKDF2-SHA256\",\"iterations\":10000,") + SALT + "," + HASH + "}",
            std::string("{\"iterations\":10000,") + SALT + "," + HASH + "}",
            record("999"),
            record("10001"), // more blocks the one task of the web server (review F2)
            record("100000"),
            record("1000000"),
            record("-10000"),
            record("10000.5"),
            record("\"10000\""),
            record("null"),
            std::string("{\"algorithm\":\"pbkdf2-sha256\",") + SALT + "," + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,") + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,") + SALT + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,\"salt\":\"a0a1a2a3a4a5a6a7a8a9aaabacadae\",") + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,\"salt\":\"a0a1a2a3a4a5a6a7a8a9aaabacadaeaf00\",") + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,\"salt\":\"g0a1a2a3a4a5a6a7a8a9aaabacadaeaf\",") + HASH + "}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,") + SALT +
                ",\"hash\":\"00070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2\"}",
            std::string("{\"algorithm\":\"pbkdf2-sha256\",\"iterations\":10000,") + SALT + ",\"hash\":32}",
        };
        for (const std::string &text : bad)
        {
            back.iterations = 7;
            const bool ok = password_ok(text.c_str(), back);
            if (ok)
                fprintf(stderr, "accepted: %s\n", text.c_str());
            CHECK(!ok);
            CHECK(back.iterations == 0 && !back.is_default); // cleared
            CHECK(strstr(g_err, "Configuration file: web_password:") == g_err);
            CHECK(strstr(g_err, "(1000 to 10000)") != nullptr);
        }
    }

    void test_current_password()
    {
        char out[AUTH_CURRENT_PASSWORD_MAX + 1];
        const auto read = [&](const std::string &json) {
            cJSON *root = parse(json.c_str());
            memset(out, 'x', sizeof(out));
            const auth_current_t r = auth_current_password_from_json(root, out, sizeof(out));
            cJSON_Delete(root);
            return r;
        };
        CHECK(read("{}") == auth_current_t::missing && out[0] == '\0');
        CHECK(read("{\"current_password\":\"\"}") == auth_current_t::missing && out[0] == '\0');
        CHECK(read("{\"Current_password\":\"abc\"}") == auth_current_t::missing); // the name is case sensitive
        // Not a text: never a 400 (only looked at when the file changes the password; then "wrong", as /api/password)
        for (const char *v : {"5", "null", "true", "false", "[]", "{}", "[\"pw\"]"})
        {
            CHECK(read(std::string("{\"current_password\":") + v + "}") == auth_current_t::invalid);
            CHECK(out[0] == '\0');
        }
        CHECK(read("{\"current_password\":\"pass word \\u00e4\"}") == auth_current_t::given);
        CHECK_STR(out, "pass word \xc3\xa4");
        const std::string longest(AUTH_CURRENT_PASSWORD_MAX, 'p');
        CHECK(read("{\"current_password\":\"" + longest + "\"}") == auth_current_t::given && strlen(out) == AUTH_CURRENT_PASSWORD_MAX);
        CHECK(read("{\"current_password\":\"" + longest + "p\"}") == auth_current_t::invalid && out[0] == '\0');
        // A buffer too small for the text: invalid, nothing written past it
        cJSON *root = parse("{\"current_password\":\"abcdef\"}");
        char small[4] = {'x', 'x', 'x', 'x'};
        CHECK(auth_current_password_from_json(root, small, sizeof(small)) == auth_current_t::invalid && small[0] == '\0');
        cJSON_Delete(root);
    }

    // The token of RFC 6238 appendix B (SHA-1 key "12345678901234567890"): its code at 59 s is 287082 (8 digits
    // 94287082), so the key read from base32 is the key itself
    constexpr char RFC_KEY_BASE32[] = "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ";

    auth_totp_token_t sample_token()
    {
        auth_totp_token_t t{};
        snprintf(t.user, sizeof(t.user), "admin");
        memcpy(t.secret, "12345678901234567890", TOTP_SECRET_SIZE);
        for (size_t i = 0; i < TOTP_SALT_SIZE; ++i)
            t.salt[i] = static_cast<uint8_t>(0x10 + i);
        for (size_t c = 0; c < TOTP_RECOVERY_CODES; ++c)
            for (size_t i = 0; i < TOTP_RECOVERY_HASH; ++i)
                t.hashes[c][i] = c == 3 ? 0 : static_cast<uint8_t>(c * 16 + i); // code 4 used (all zero)
        t.created_s = 1798000000;
        t.last_used_s = 1798000123;
        t.last_step = 59933337;
        return t;
    }

    void test_tokens()
    {
        const auth_totp_token_t t = sample_token();
        cJSON *json = auth_totp_token_json(t);
        CHECK(json != nullptr);
        const std::string text = print(json);
        CHECK_STR(text.c_str(), "{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ\",\"created\":1798000000,"
                                "\"last_used\":1798000123,\"last_step\":59933337,\"recovery_salt\":\"1011121314151617\","
                                "\"recovery_codes\":[\"000102030405060708090a0b0c0d0e0f\",\"101112131415161718191a1b1c1d1e1f\","
                                "\"202122232425262728292a2b2c2d2e2f\",null,\"404142434445464748494a4b4c4d4e4f\","
                                "\"505152535455565758595a5b5c5d5e5f\",\"606162636465666768696a6b6c6d6e6f\","
                                "\"707172737475767778797a7b7c7d7e7f\",\"808182838485868788898a8b8c8d8e8f\","
                                "\"909192939495969798999a9b9c9d9e9f\"]}");

        // Read back: the same bytes
        cJSON *list = cJSON_CreateArray();
        cJSON_AddItemToArray(list, json);
        auth_totp_token_t second = t;
        snprintf(second.user, sizeof(second.user), "radius user \xc3\xa4 \"quoted\"");
        second.secret[0] ^= 0xFF;
        memset(second.hashes, 0, sizeof(second.hashes)); // every code used: ten null
        cJSON_AddItemToArray(list, auth_totp_token_json(second));
        const std::string all_used = print(cJSON_GetArrayItem(list, 1));
        CHECK(all_used.find("\"recovery_codes\":[null,null,null,null,null,null,null,null,null,null]") != std::string::npos);
        auth_totp_token_t back[AUTH_TOTP_TOKENS_MAX];
        size_t count = 99;
        g_err[0] = '\0';
        CHECK(auth_totp_tokens_from_json(list, back, AUTH_TOTP_TOKENS_MAX, count, g_err, sizeof(g_err)));
        CHECK(count == 2 && same_token(back[0], t) && same_token(back[1], second));
        cJSON_Delete(list);

        // The key gives the code of RFC 6238 (59 s: 287082)
        uint64_t step = 0;
        CHECK(totp_verify(back[0].secret, TOTP_SECRET_SIZE, 59, "287082", 0, step) && step == 1);

        // Written by hand: user and secret only (lower case, the grouped form the page shows, padding), no recovery codes
        CHECK(tokens_ok("[{\"user\":\"admin\",\"secret\":\"gezd gnbv gy3t qojq gezd gnbv gy3t qojq\"}]", back, count));
        CHECK(count == 1 && memcmp(back[0].secret, "12345678901234567890", 20) == 0 && back[0].created_s == 0 &&
              back[0].last_used_s == 0 && back[0].last_step == 0);
        static constexpr uint8_t NONE[TOTP_RECOVERY_CODES][TOTP_RECOVERY_HASH] = {};
        CHECK(memcmp(back[0].hashes, NONE, sizeof(NONE)) == 0); // every code "used": none works
        CHECK(tokens_ok("[{\"user\":\"admin\",\"secret\":\"GEZDG-NBVGY-3TQOJ-QGEZD-GNBVG-Y3TQO-JQ======\"}]", back, count) &&
              memcmp(back[0].secret, "12345678901234567890", 20) == 0);
        // Upper case hex and the largest numbers
        CHECK(tokens_ok((std::string("[{\"user\":\"a\",\"secret\":\"") + RFC_KEY_BASE32 +
                         "\",\"created\":4102444800,\"last_used\":4102444800,\"last_step\":136748160,\"recovery_salt\":\"ABCDEF0123456789\","
                         "\"recovery_codes\":[null,null,null,null,null,null,null,null,null,\"FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\"]}]")
                            .c_str(),
                        back, count));
        CHECK(back[0].created_s == 4102444800 && back[0].last_step == 136748160 && back[0].salt[0] == 0xAB && back[0].hashes[9][15] == 0xFF &&
              back[0].hashes[8][0] == 0);
        // An empty list: no tokens; the largest list
        CHECK(tokens_ok("[]", back, count) && count == 0);
        std::string nine = "[";
        for (int i = 0; i < 9; ++i)
            nine += std::string(i ? "," : "") + "{\"user\":\"u" + std::to_string(i) + "\",\"secret\":\"" + RFC_KEY_BASE32 + "\"}";
        CHECK(tokens_ok((nine + "]").c_str(), back, count) && count == 9 && strcmp(back[8].user, "u8") == 0);
        // A user name of 64 characters
        const std::string u64(64, 'x');
        CHECK(tokens_ok(("[{\"user\":\"" + u64 + "\",\"secret\":\"" + RFC_KEY_BASE32 + "\"}]").c_str(), back, count) && strlen(back[0].user) == 64);

        // Refused
        struct bad_t
        {
            std::string json;
            const char *message; // the start of the message
        };
        const std::string key = std::string("\"secret\":\"") + RFC_KEY_BASE32 + "\"";
        const std::string salt = "\"recovery_salt\":\"1011121314151617\"";
        const std::string ten = "[" + [] {
            std::string s;
            for (int i = 0; i < 10; ++i)
                s += std::string(i ? "," : "") + "\"" + std::string(32, 'a') + "\"";
            return s;
        }() + "]";
        const auto codes = [](const std::string &entries) { return "\"recovery_codes\":[" + entries + "]"; };
        const std::string nine_codes = "null,null,null,null,null,null,null,null,null";
        const bad_t bad[] = {
            {"{}", "Configuration file: totp_tokens: a list of at most 9 tokens expected"},
            {"null", "Configuration file: totp_tokens: a list of at most 9 tokens expected"},
            {nine + ",{\"user\":\"u9\"," + key + "}]", "Configuration file: totp_tokens: a list of at most 9 tokens expected"},
            {"[1]", "Configuration file: TOTP token 1: user"},
            {"[{" + key + "}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"\"," + key + "}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"" + std::string(65, 'x') + "\"," + key + "}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"a\\nb\"," + key + "}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":7," + key + "}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"admin\"}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJ\"}]", "Configuration file: TOTP token 1: user"},   // 31: 19 bytes
            {"[{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQA\"}]", "Configuration file: TOTP token 1: user"}, // 33: bits left over (review nit)
            {"[{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGE\"}]", "Configuration file: TOTP token 1: user"}, // 34: 21 bytes
            {"[{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJ1GEZDGNBVGY3TQOJQ\"}]", "Configuration file: TOTP token 1: user"},  // '1'
            {"[{\"user\":\"admin\",\"secret\":\"\"}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"admin\",\"secret\":12}]", "Configuration file: TOTP token 1: user"},
            {"[{\"user\":\"a\"," + key + "},{\"user\":\"a\"," + key + "}]", "Configuration file: TOTP tokens 1 and 2 have the same user"},
            {"[{\"user\":\"a\"," + key + "},{\"user\":\"b\"," + key + ",\"created\":-1}]", "Configuration file: TOTP token 2: created"},
            {"[{\"user\":\"a\"," + key + ",\"created\":4102444801}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_used\":4102444801}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_used\":1.5}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_step\":136748161}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_step\":\"1\"}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_step\":1e300}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + ",\"last_step\":null}]", "Configuration file: TOTP token 1: created"},
            {"[{\"user\":\"a\"," + key + "," + salt + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + ",\"recovery_codes\":" + ten + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + ",\"recovery_salt\":\"10111213141516\",\"recovery_codes\":" + ten + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + ",\"recovery_salt\":null,\"recovery_codes\":" + ten + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes) + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",null,null") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",\"" + std::string(31, 'a') + "\"") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",\"" + std::string(33, 'a') + "\"") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",\"" + std::string(31, 'a') + "x\"") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",0") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + "," + codes(nine_codes + ",false") + "}]", "Configuration file: TOTP token 1: recovery_salt"},
            {"[{\"user\":\"a\"," + key + "," + salt + ",\"recovery_codes\":\"" + std::string(320, 'a') + "\"}]", "Configuration file: TOTP token 1: recovery_salt"}, // the earlier form
            {"[{\"user\":\"a\"," + key + "," + salt + ",\"recovery_codes\":null}]", "Configuration file: TOTP token 1: recovery_salt"},
        };
        for (const bad_t &b : bad)
        {
            const bool ok = tokens_ok(b.json.c_str(), back, count);
            if (ok || strstr(g_err, b.message) != g_err)
                fprintf(stderr, "%s -> %s\n", b.json.c_str(), ok ? "accepted" : g_err);
            CHECK(!ok);
            CHECK(strstr(g_err, b.message) == g_err);
        }
        // With both recovery members it is accepted
        CHECK(tokens_ok(("[{\"user\":\"a\"," + key + "," + salt + ",\"recovery_codes\":" + ten + "}]").c_str(), back, count) &&
              back[0].hashes[9][15] == 0xAA);
        // A refused key leaves no key bytes behind in out
        CHECK(!tokens_ok("[{\"user\":\"admin\",\"secret\":\"GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQA\"}]", back, count));
        static constexpr uint8_t ZERO[TOTP_SECRET_SIZE] = {};
        CHECK(memcmp(back[0].secret, ZERO, sizeof(ZERO)) == 0);
    }

    void test_steps()
    {
        auth_totp_token_t t[3] = {sample_token(), sample_token(), sample_token()};
        const int64_t now = 1800000000; // step 60000000
        t[0].last_step = 0;
        t[1].last_step = 60000001; // one step ahead: a clock of the authenticator a little ahead (totp_verify() takes it)
        t[2].last_step = 59999999;
        size_t bad = 9;
        CHECK(auth_totp_steps_valid(t, 3, now, bad) && bad == 0);
        t[2].last_step = 60000002; // after that: every code of the token refused (review F8)
        CHECK(!auth_totp_steps_valid(t, 3, now, bad) && bad == 2);
        CHECK(auth_totp_steps_valid(t, 3, 0, bad)); // the clock is not set: nothing to compare with
        CHECK(auth_totp_steps_valid(t, 0, now, bad));
    }

    // The restore of an older backup of the same device (review F1): what was used since the export stays used
    void test_merge()
    {
        const auth_totp_token_t file = sample_token(); // code 4 used in the file
        auth_totp_token_t stored = file;
        stored.last_step = file.last_step + 100; // codes used since the export
        stored.last_used_s = file.last_used_s + 3000;
        memset(stored.hashes[6], 0, TOTP_RECOVERY_HASH); // recovery code 7 used since
        auth_totp_token_t merged = file;
        auth_totp_merge(stored, merged);
        CHECK(merged.last_step == stored.last_step && merged.last_used_s == stored.last_used_s);
        static constexpr uint8_t USED[TOTP_RECOVERY_HASH] = {};
        CHECK(memcmp(merged.hashes[6], USED, sizeof(USED)) == 0 && memcmp(merged.hashes[3], USED, sizeof(USED)) == 0);
        for (size_t c : {0, 1, 2, 4, 5, 7, 8, 9})
            CHECK(memcmp(merged.hashes[c], file.hashes[c], TOTP_RECOVERY_HASH) == 0);
        CHECK(merged.created_s == file.created_s && memcmp(merged.secret, file.secret, TOTP_SECRET_SIZE) == 0);
        // The recovery code 7 typed again after the merge is refused, code 1 still works (the hashes of totp.cpp)
        auth_totp_token_t real = sample_token();
        char codes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_TEXT_SIZE];
        for (size_t c = 0; c < TOTP_RECOVERY_CODES; ++c)
        {
            uint8_t random[7] = {1, 2, 3, 4, 5, 6, static_cast<uint8_t>(c)}; // the top 6 bits of the first byte are dropped
            totp_recovery_text(random, codes[c]);
            char normalised[11];
            CHECK(totp_recovery_normalise(codes[c], normalised) && totp_recovery_hash(real.salt, normalised, real.hashes[c]));
        }
        auth_totp_token_t device = real;
        memset(device.hashes[6], 0, TOTP_RECOVERY_HASH);
        auth_totp_token_t restored = real;
        auth_totp_merge(device, restored);
        CHECK(totp_recovery_find(restored.salt, restored.hashes, codes[6]) < 0);
        CHECK(totp_recovery_find(restored.salt, restored.hashes, codes[0]) == 0);
        CHECK(totp_recovery_find(real.salt, real.hashes, codes[6]) == 6); // without the merge: valid again
        // A later file keeps its own values
        auth_totp_token_t later = file;
        later.last_step = stored.last_step + 5;
        later.last_used_s = stored.last_used_s + 5;
        auth_totp_merge(stored, later);
        CHECK(later.last_step == stored.last_step + 5 && later.last_used_s == stored.last_used_s + 5);
        // Another recovery salt (other codes): the hashes of the file, the later step all the same
        auth_totp_token_t other_salt = file;
        other_salt.salt[0] ^= 1;
        auth_totp_merge(stored, other_salt);
        CHECK(other_salt.last_step == stored.last_step && memcmp(other_salt.hashes, file.hashes, sizeof(file.hashes)) == 0);
        // Another key or another user: nothing taken from the stored token
        auth_totp_token_t other_key = file;
        other_key.secret[0] ^= 1;
        auth_totp_merge(stored, other_key);
        CHECK(other_key.last_step == file.last_step && memcmp(other_key.hashes, file.hashes, sizeof(file.hashes)) == 0);
        auth_totp_token_t other_user = file;
        snprintf(other_user.user, sizeof(other_user.user), "bob");
        auth_totp_merge(stored, other_user);
        CHECK(other_user.last_step == file.last_step && other_user.last_used_s == file.last_used_s);
    }

    struct table_t
    {
        auth_totp_slot_t slot[AUTH_TOTP_TOKENS_MAX];
        std::string user[AUTH_TOTP_TOKENS_MAX];

        void set(size_t i, const char *name)
        {
            user[i] = name;
            slot[i] = {true, false, user[i].c_str()};
        }
        void lose(size_t i)
        {
            user[i].clear();
            slot[i] = {false, true, nullptr};
        }
    };

    void list_of(auth_totp_token_t *out, std::initializer_list<const char *> users)
    {
        size_t k = 0;
        for (const char *u : users)
        {
            out[k] = auth_totp_token_t{};
            snprintf(out[k].user, sizeof(out[k].user), "%s", u);
            ++k;
        }
    }

    void test_plan()
    {
        auth_totp_token_t list[AUTH_TOTP_TOKENS_MAX];
        bool user_lost[AUTH_TOTP_TOKENS_MAX] = {};
        auth_totp_plan_t plan{};

        // An empty table: the slots in order, all of them new
        table_t empty{};
        list_of(list, {"admin", "bob"});
        CHECK(auth_totp_plan(empty.slot, list, user_lost, nullptr, 2, false, plan) == auth_totp_plan_result_t::ok);
        CHECK(plan.slot_of[0] == 0 && plan.slot_of[1] == 1 && plan.into_empty == 2);

        // A user keeps the slot of its token; a new user takes an empty slot before the slot of a token the list deletes
        table_t t{};
        t.set(0, "carol"); // not in the list: deleted
        t.set(3, "admin");
        list_of(list, {"bob", "admin"});
        CHECK(auth_totp_plan(t.slot, list, user_lost, nullptr, 2, false, plan) == auth_totp_plan_result_t::ok);
        CHECK(plan.slot_of[1] == 3 && plan.slot_of[0] == 1 && plan.into_empty == 1);

        // A full table, the list with other users: the slots of the tokens it deletes, no new NVS room
        table_t full{};
        const char *const names[] = {"u0", "u1", "u2", "u3", "u4", "u5", "u6", "u7", "u8"};
        for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
            full.set(i, names[i]);
        list_of(list, {"admin", "u4", "x1", "x2", "x3", "x4", "x5", "x6", "x7"});
        CHECK(auth_totp_plan(full.slot, list, user_lost, nullptr, 9, false, plan) == auth_totp_plan_result_t::ok);
        CHECK(plan.into_empty == 0 && plan.slot_of[1] == 4);
        CHECK(!plan.after_save[1]); // its own slot: stored before the settings
        for (size_t k : {0, 2, 3, 4, 5, 6, 7, 8})
            CHECK(plan.after_save[k]); // the slots of deleted tokens: stored after the settings are saved
        // ... but admin while its code is required cannot wait for that (a failed deletion would lock it out): refused
        // (ConsoleServer's and WebTherm's rule, spec 4.4)
        bool now_only[AUTH_TOTP_TOKENS_MAX] = {};
        now_only[0] = true;
        CHECK(auth_totp_plan(full.slot, list, user_lost, now_only, 9, false, plan) == auth_totp_plan_result_t::no_slot_now && plan.bad == 0);
        // ... with one free slot admin gets it first, although it comes after the others in the list
        table_t one_free = full;
        one_free.slot[6] = {false, false, nullptr};
        list_of(list, {"x1", "x2", "admin"});
        now_only[0] = false;
        now_only[2] = true;
        CHECK(auth_totp_plan(one_free.slot, list, user_lost, now_only, 3, false, plan) == auth_totp_plan_result_t::ok && plan.slot_of[2] == 6 &&
              !plan.after_save[2] && plan.after_save[0] && plan.after_save[1] && plan.into_empty == 1);
        CHECK(auth_totp_plan(one_free.slot, list, user_lost, nullptr, 3, false, plan) == auth_totp_plan_result_t::ok && plan.slot_of[0] == 6 &&
              plan.after_save[2]); // without now_only: the list order
        // ... a user with its own slot is never "after the save"
        list_of(list, {"u3", "admin"});
        now_only[0] = true;
        now_only[1] = false;
        CHECK(auth_totp_plan(full.slot, list, user_lost, now_only, 2, false, plan) == auth_totp_plan_result_t::ok && plan.slot_of[0] == 3 &&
              !plan.after_save[0] && plan.after_save[1]);
        // ... and while the others are kept (network change) there is no such slot: no_slot, not no_slot_now
        list_of(list, {"admin"});
        CHECK(auth_totp_plan(full.slot, list, user_lost, now_only, 1, true, plan) == auth_totp_plan_result_t::no_slot);
        memset(now_only, 0, sizeof(now_only));
        list_of(list, {"admin", "u4", "x1", "x2", "x3", "x4", "x5", "x6", "x7"});
        CHECK(auth_totp_plan(full.slot, list, user_lost, nullptr, 9, false, plan) == auth_totp_plan_result_t::ok);
        bool used[AUTH_TOTP_TOKENS_MAX] = {};
        for (size_t k = 0; k < 9; ++k)
        {
            CHECK(plan.slot_of[k] >= 0 && plan.slot_of[k] < static_cast<int>(AUTH_TOTP_TOKENS_MAX) && !used[plan.slot_of[k]]);
            used[plan.slot_of[k]] = true;
        }
        // ... the same while a network change waits (the tokens of the others are kept): no slot for admin, refused
        // before anything is written (WebTherm's finding 1)
        CHECK(auth_totp_plan(full.slot, list, user_lost, nullptr, 9, true, plan) == auth_totp_plan_result_t::no_slot && plan.bad == 0);
        // ... with a free slot: admin gets it, the next new user does not
        table_t eight = full;
        eight.slot[8] = {false, false, nullptr};
        CHECK(auth_totp_plan(eight.slot, list, user_lost, nullptr, 9, true, plan) == auth_totp_plan_result_t::no_slot && plan.bad == 2);
        CHECK(plan.slot_of[0] == 8 && plan.slot_of[1] == 4);
        list_of(list, {"admin", "u0", "u1"});
        CHECK(auth_totp_plan(eight.slot, list, user_lost, nullptr, 3, true, plan) == auth_totp_plan_result_t::ok && plan.slot_of[0] == 8 &&
              plan.slot_of[1] == 0 && plan.slot_of[2] == 1 && plan.into_empty == 1);

        // A lost slot stays its own: 8 free slots and one lost, 9 new users do not fit
        table_t lost{};
        lost.lose(2);
        list_of(list, {"a", "b", "c", "d", "e", "f", "g", "h", "i"});
        CHECK(auth_totp_plan(lost.slot, list, user_lost, nullptr, 9, false, plan) == auth_totp_plan_result_t::no_slot && plan.bad == 8);
        CHECK(auth_totp_plan(lost.slot, list, user_lost, nullptr, 8, false, plan) == auth_totp_plan_result_t::ok && plan.into_empty == 8);
        for (size_t k = 0; k < 8; ++k)
            CHECK(plan.slot_of[k] != 2);
        // A user whose token was lost: refused with its index
        user_lost[5] = true;
        CHECK(auth_totp_plan(lost.slot, list, user_lost, nullptr, 8, false, plan) == auth_totp_plan_result_t::lost_user && plan.bad == 5);
        user_lost[5] = false;
        // An empty list: nothing to place
        CHECK(auth_totp_plan(full.slot, list, user_lost, nullptr, 0, true, plan) == auth_totp_plan_result_t::ok && plan.into_empty == 0);
        // More than the slots
        CHECK(auth_totp_plan(empty.slot, list, user_lost, nullptr, AUTH_TOTP_TOKENS_MAX + 1, false, plan) == auth_totp_plan_result_t::no_slot);

        // Tables of every kind of slot (free, a user of the list, a user not in it, lost; a sample of the 4^9 tables)
        // for lists of 0 to 6 tokens, against the counts: a plan is possible exactly when the tokens fit
        for (unsigned states = 0; states < 262144; states += 37)
        {
            table_t tab{};
            unsigned s = states;
            size_t k_users = 0;
            size_t free_slots = 0;
            for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i, s /= 4)
            {
                const std::string other = "o" + std::to_string(i);
                switch (s % 4)
                {
                case 0:
                    ++free_slots;
                    break;
                case 1:
                    tab.set(i, k_users < 3 ? ("k" + std::to_string(k_users++)).c_str() : other.c_str());
                    break;
                case 2:
                    tab.set(i, other.c_str());
                    break;
                default:
                    tab.lose(i);
                    break;
                }
            }
            list_of(list, {"k0", "k1", "k2", "n0", "n1", "n2"});
            for (size_t count = 0; count <= 6; ++count)
                for (const bool keep : {false, true})
                {
                    size_t own = 0;
                    size_t dropped = 0;
                    for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
                        if (tab.slot[i].used)
                            (auth_totp_list_has(list, count, tab.user[i].c_str()) ? own : dropped) += 1;
                    const bool fits = count - own <= free_slots + (keep ? 0 : dropped);
                    const auth_totp_plan_result_t r = auth_totp_plan(tab.slot, list, user_lost, nullptr, count, keep, plan);
                    CHECK((r == auth_totp_plan_result_t::ok) == fits);
                    // The first token (k0) needs a code: it takes its own slot or a free one, never one after the save
                    bool first_now[AUTH_TOTP_TOKENS_MAX] = {true};
                    auth_totp_plan_t plan_now{};
                    const auth_totp_plan_result_t rn = auth_totp_plan(tab.slot, list, user_lost, first_now, count, keep, plan_now);
                    bool k0_own = false;
                    for (size_t i = 0; i < AUTH_TOTP_TOKENS_MAX; ++i)
                        k0_own = k0_own || (tab.slot[i].used && tab.user[i] == "k0");
                    auth_totp_plan_result_t expected_now = fits ? auth_totp_plan_result_t::ok : auth_totp_plan_result_t::no_slot;
                    if (count > 0 && !k0_own && free_slots == 0)
                        expected_now = !keep && dropped > 0 ? auth_totp_plan_result_t::no_slot_now : auth_totp_plan_result_t::no_slot;
                    CHECK(rn == expected_now);
                    if (rn == auth_totp_plan_result_t::ok && count > 0)
                        CHECK(!plan_now.after_save[0] && (k0_own || !tab.slot[plan_now.slot_of[0]].used));
                    for (size_t k = 0; rn == auth_totp_plan_result_t::ok && k < count; ++k)
                    {
                        const int i = plan_now.slot_of[k];
                        CHECK(plan_now.after_save[k] == (tab.slot[i].used && tab.user[i] != list[k].user));
                    }
                    if (r != auth_totp_plan_result_t::ok)
                    {
                        CHECK(r == auth_totp_plan_result_t::no_slot && plan.bad < count);
                        continue;
                    }
                    bool taken[AUTH_TOTP_TOKENS_MAX] = {};
                    size_t into_empty = 0;
                    bool into_dropped = false;
                    for (size_t k = 0; k < count; ++k)
                    {
                        const int i = plan.slot_of[k];
                        CHECK(i >= 0 && i < static_cast<int>(AUTH_TOTP_TOKENS_MAX) && !taken[i] && !tab.slot[i].lost);
                        if (i < 0 || i >= static_cast<int>(AUTH_TOTP_TOKENS_MAX))
                            continue;
                        taken[i] = true;
                        into_empty += tab.slot[i].used ? 0 : 1;
                        // A user of the table keeps its slot; another token takes no slot of a user of the list, and with
                        // keep only a free one
                        bool has_own = false;
                        for (size_t j = 0; j < AUTH_TOTP_TOKENS_MAX; ++j)
                            has_own = has_own || (tab.slot[j].used && tab.user[j] == list[k].user);
                        if (has_own)
                            CHECK(tab.slot[i].used && tab.user[i] == list[k].user);
                        else if (tab.slot[i].used)
                        {
                            CHECK(!keep && !auth_totp_list_has(list, count, tab.user[i].c_str()));
                            into_dropped = true;
                        }
                    }
                    CHECK(into_empty == plan.into_empty);
                    CHECK(!into_dropped || into_empty == free_slots); // the free slots first
                }
        }
    }

    // Every combination of the facts against the rules written out
    void test_lockout()
    {
        size_t refused = 0;
        for (unsigned bits = 0; bits < (1u << 12); ++bits)
        {
            auth_import_facts_t f{};
            f.running_totp_local = bits & 1;
            f.running_totp_radius = bits & 2;
            f.candidate_totp_local = bits & 4;
            f.file_has_tokens = bits & 8;
            f.file_has_admin = (bits & 16) && f.file_has_tokens;
            f.device_has_admin = bits & 32;
            f.session_radius = bits & 64;
            f.file_has_session_user = (bits & 128) && f.file_has_tokens;
            f.device_has_session_user = bits & 256;
            f.saved_totp_local = bits & 512;
            f.saved_totp_radius = bits & 1024;
            f.candidate_totp_radius = bits & 2048;
            const auth_import_refusal_t r = auth_import_totp_check(f);
            // After the import admin has a token: the one of the file, or (without "totp_tokens") the one of the device
            const bool admin_after = f.file_has_tokens ? f.file_has_admin : f.device_has_admin;
            // The own login requires a code in the file's settings, the ones in use or the saved ones (spec 4.5)
            const bool own_required = f.session_radius ? f.running_totp_radius || f.saved_totp_radius || f.candidate_totp_radius
                                                       : f.running_totp_local || f.saved_totp_local || f.candidate_totp_local;
            CHECK(auth_import_own_code_required(f) == own_required);
            CHECK(auth_import_admin_code_required(f) == (f.running_totp_local || f.saved_totp_local || f.candidate_totp_local));
            auth_import_refusal_t expected = auth_import_refusal_t::none;
            if (f.candidate_totp_local && f.file_has_tokens && !f.file_has_admin)
                expected = auth_import_refusal_t::admin_token_missing;
            else if (f.candidate_totp_local && !f.file_has_tokens && !f.device_has_admin)
                expected = auth_import_refusal_t::admin_token_needed;
            else if (f.file_has_tokens && !f.file_has_admin && (f.running_totp_local || f.saved_totp_local))
                expected = auth_import_refusal_t::admin_token_in_use;
            else if (f.file_has_tokens && f.device_has_session_user && !f.file_has_session_user && own_required)
                expected = auth_import_refusal_t::own_token_in_use;
            CHECK(r == expected);
            // The point of the rules: an accepted import never leaves a code of admin required without its token, in the
            // file's settings, the settings in use or the saved ones (unless admin had none before either and the file
            // does not touch the tokens), and never deletes the own token while the own login requires it
            if (r == auth_import_refusal_t::none)
            {
                CHECK(!f.candidate_totp_local || admin_after);
                CHECK(!(f.running_totp_local || f.saved_totp_local) || admin_after || (!f.file_has_tokens && !f.device_has_admin));
                CHECK(!(own_required && f.device_has_session_user && f.file_has_tokens && !f.file_has_session_user));
            }
            else
                ++refused;
        }
        CHECK(refused > 0);
        // The cases of the page
        auth_import_facts_t f{};
        f.candidate_totp_local = true; // the file requires a code of admin and has a token of admin
        f.file_has_tokens = f.file_has_admin = true;
        CHECK(auth_import_totp_check(f) == auth_import_refusal_t::none);
        f.file_has_admin = false; // edited by hand: the token of admin taken out
        CHECK(auth_import_totp_check(f) == auth_import_refusal_t::admin_token_missing);
        f.file_has_tokens = false; // edited by hand: "totp_tokens" taken out, admin has no token on the device
        CHECK(auth_import_totp_check(f) == auth_import_refusal_t::admin_token_needed);
        f.running_totp_local = true; // ... also while it is required now (WebTherm's finding 1.3)
        CHECK(auth_import_totp_check(f) == auth_import_refusal_t::admin_token_needed);
        f.device_has_admin = true; // ... and with a token on the device: it stays and is used
        CHECK(auth_import_totp_check(f) == auth_import_refusal_t::none);
        // A file that switches the code of admin off and drops its token, while the saved settings still require it
        // (Apply without Save; a restart loads them)
        auth_import_facts_t g{};
        g.saved_totp_local = true;
        g.file_has_tokens = true;
        g.device_has_admin = true;
        CHECK(auth_import_totp_check(g) == auth_import_refusal_t::admin_token_in_use);
        g.saved_totp_local = false;
        CHECK(auth_import_totp_check(g) == auth_import_refusal_t::none);
        // A RADIUS session whose token the file lacks: refused when the file's, the running or the saved settings
        // require its code (409, device state), else taken
        auth_import_facts_t r{};
        r.session_radius = true;
        r.file_has_tokens = r.file_has_admin = true;
        r.device_has_session_user = true;
        CHECK(auth_import_totp_check(r) == auth_import_refusal_t::none);
        r.candidate_totp_radius = true;
        CHECK(auth_import_totp_check(r) == auth_import_refusal_t::own_token_in_use);
        r.candidate_totp_radius = false;
        r.saved_totp_radius = true;
        CHECK(auth_import_totp_check(r) == auth_import_refusal_t::own_token_in_use);
        r.saved_totp_radius = false;
        r.running_totp_local = true; // the code of the local user does not concern a RADIUS session
        CHECK(auth_import_totp_check(r) == auth_import_refusal_t::none);
    }

    // The two members of the largest file fit the limits of an import (AUTH_CONFIG_JSON_MAX, AUTH_CONFIG_SEPARATORS):
    // the password record and 9 tokens with user names of 64 characters that all need an escape, formatted as the
    // export prints them (cJSON_Print, at the depth of the file)
    void test_size()
    {
        cJSON *root = cJSON_CreateObject();
        auth_password_t p{};
        p.iterations = AUTH_PASSWORD_ITERATIONS_MAX;
        cJSON_AddItemToObject(root, AUTH_PASSWORD_MEMBER, auth_password_json(p));
        cJSON *list = cJSON_AddArrayToObject(root, AUTH_TOKENS_MEMBER);
        for (size_t k = 0; k < AUTH_TOTP_TOKENS_MAX; ++k)
        {
            auth_totp_token_t t = sample_token();
            memset(t.hashes, 0xEE, sizeof(t.hashes)); // no code used: the longest form
            memset(t.user, '"', 63);
            t.user[63] = static_cast<char>('0' + k);
            t.user[64] = '\0';
            t.created_s = t.last_used_s = static_cast<int64_t>(AUTH_TIME_MAX_S);
            t.last_step = AUTH_STEP_MAX;
            cJSON_AddItemToArray(list, auth_totp_token_json(t));
        }
        char *text = cJSON_Print(root);
        CHECK(text != nullptr);
        const std::string printed = text != nullptr ? text : "";
        cJSON_free(text);
        // The members without the braces of the object around them, plus the ",\n\t" before the first
        const size_t length = printed.size() - 4 + 3;
        const size_t seps = separators(printed) + 1;
        printf("auth_transfer_test: the largest web_password and totp_tokens: %u bytes, %u separators\n", static_cast<unsigned>(length),
               static_cast<unsigned>(seps));
        CHECK(length <= AUTH_CONFIG_JSON_MAX);
        CHECK(seps <= AUTH_CONFIG_SEPARATORS);
        // ... and read back
        auth_totp_token_t back[AUTH_TOTP_TOKENS_MAX];
        size_t count = 0;
        cJSON *again = cJSON_Parse(printed.c_str());
        CHECK(auth_totp_tokens_from_json(cJSON_GetObjectItemCaseSensitive(again, AUTH_TOKENS_MEMBER), back, AUTH_TOTP_TOKENS_MAX, count, g_err,
                                         sizeof(g_err)) &&
              count == AUTH_TOTP_TOKENS_MAX && strlen(back[8].user) == 64);
        cJSON_Delete(again);
        cJSON_Delete(root);
    }

    // The largest possible configuration file against the limits of an import (web/config_limits.h): the members of the
    // settings as an export of the board has them (2026-12-13, every list at its largest: 8 NTP and 4 PTP keys, 3 DNS
    // servers; renew it when the settings get new fields), every text at the size of its field in web_settings_t (free
    // texts and secrets with characters that all need an escape, the PEM texts with a line break every 64 characters),
    // an allow-list of 8 entries of 50 characters, the largest own certificate and key, the largest password record and
    // 9 tokens with user names of 64 characters that all need an escape; printed as the export prints it (cJSON_Print)
    constexpr char SETTINGS_FIXTURE[] = R"json({"fqdn":"","ip_mode":"dual","ipv4_dhcp":true,"ipv4_address":"","ipv4_prefix":24,"ipv4_gateway":"","ipv6_slaac":true,"ipv6_address":"","ipv6_prefix":64,"ipv6_gateway":"","dns":[],"mac_address":"","ntp_client_rate_limit":20,"gnss_protocol":"nmea","gnss_tx_pin":22,"gnss_rx_pin":21,"gnss_pps_pin":20,"gnss_baud":921600,"ptp_loopback_pin":23,"pps_holdover":2,"pps_lost_stratum":16,"pps_lost_serve":true,"pps_lost_serve_min":60,"pps_dispersion_ppm":15,"gnss_min_fix_age":0,"gnss_min_satellites":0,"lcd_enabled":false,"lcd_title":"","lcd_24_hour":true,"lcd_pad_hour":true,"lcd_show_time_zone":true,"button_enabled":false,"button_pin":3,"lcd_address":"both","time_zone":"","led_type":"none","led_brightness":70,"led_red_pin":6,"led_green_pin":5,"led_blue_pin":4,"led_ws2812_pin":4,"led_colors":{"startup":"#0000FF","normal":"#00FF00","sync":"#FFFFFF","warning":"#FFFF00","alert":"#FFA500","critical":"#FF0000","button":"#FFC0CB"},"mqtt_enabled":false,"mqtt_broker":"","mqtt_port":0,"mqtt_tls":false,"mqtt_ca_pem":"","mqtt_username":"","mqtt_password":"","mqtt_topic":"","mqtt_qos":0,"mqtt_retain":true,"mqtt_report_period":900,"mqtt_client_reporting":true,"mqtt_memory_reporting":true,"mqtt_historical_reporting":true,"mqtt_distinguish_auth":true,"mqtt_tf_client_limit":500,"tf_cmd_pin":44,"tf_clk_pin":43,"tf_d0_pin":39,"tf_d1_pin":40,"tf_d2_pin":41,"tf_d3_pin":42,"ntp_auth_enabled":false,"ntp_auth_required":false,"ntp_keys":[{"id":1,"key":""},{"id":2,"key":""},{"id":3,"key":""},{"id":4,"key":""},{"id":5,"key":""},{"id":6,"key":""},{"id":7,"key":""},{"id":8,"key":""}],"ote_enabled":true,"ptp_l2_enabled":false,"ptp_udp4_enabled":false,"ptp_udp6_enabled":false,"ptp_domain":0,"ptp_priority1":128,"ptp_priority2":128,"ptp_log_sync_interval":0,"ptp_log_announce_interval":1,"ptp_log_min_delay_req_interval":0,"ptp_master_selection":true,"ptp_clock_accuracy":34,"ptp_follower_timeout":30,"ptp_delay_req_rate_limit":16,"ptp_utc_offset":37,"ptp_ingress_latency_ns":0,"ptp_egress_latency_ns":0,"ptp_auth_enabled":false,"ptp_auth_required":false,"ptp_auth_mutable":false,"ptp_auth_spp":0,"ptp_auth_active_key_id":1,"ptp_keys":[{"id":1,"key":""},{"id":2,"key":""},{"id":3,"key":""},{"id":4,"key":""}],"radius":{"servers":[{"host":"","port":1812,"secret":""},{"host":"","port":1812,"secret":""}],"timeout_s":3,"retries":2,"dead_time_min":2,"nas_identifier":"","nas_ip":"","nas_ipv6":"","service_type":1,"nas_port_type":5,"min_privilege":15,"required":"","require_message_authenticator":true},"web_login":{"local":true,"radius":false,"local_fallback":true,"totp_local":false,"totp_radius":false,"totp_enroll":false}})json";

    std::string filled(size_t length, char c)
    {
        return std::string(length, c);
    }

    std::string pem(size_t length)
    {
        std::string s;
        while (s.size() < length)
            s += (s.size() % 65 == 64) ? '\n' : 'A';
        return s;
    }

    void set_text(cJSON *object, const char *name, const std::string &value)
    {
        CHECK(cJSON_GetObjectItemCaseSensitive(object, name) != nullptr); // a member of the fixture
        cJSON_ReplaceItemInObjectCaseSensitive(object, name, cJSON_CreateString(value.c_str()));
    }

#define FIELD_TEXT(field) (sizeof(web_settings_t::field) - 1)

    void test_whole_file()
    {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "timeserver_config", 1);
        cJSON *s = cJSON_Parse(SETTINGS_FIXTURE);
        CHECK(s != nullptr);
        set_text(s, "fqdn", filled(FIELD_TEXT(fqdn), 'h'));
        set_text(s, "ipv4_address", filled(FIELD_TEXT(ipv4_address), '1'));
        set_text(s, "ipv4_gateway", filled(FIELD_TEXT(ipv4_gateway), '1'));
        set_text(s, "ipv6_address", filled(FIELD_TEXT(ipv6_address), 'f'));
        set_text(s, "ipv6_gateway", filled(FIELD_TEXT(ipv6_gateway), 'f'));
        cJSON *dns = cJSON_CreateArray();
        for (size_t i = 0; i < WEB_DNS_SERVER_COUNT; ++i)
            cJSON_AddItemToArray(dns, cJSON_CreateString(filled(WEB_IPV6_TEXT_SIZE - 1, 'f').c_str()));
        cJSON_ReplaceItemInObjectCaseSensitive(s, "dns", dns);
        set_text(s, "mac_address", filled(FIELD_TEXT(mac_address), 'a'));
        set_text(s, "lcd_title", filled(FIELD_TEXT(lcd_title), '"'));
        set_text(s, "time_zone", filled(FIELD_TEXT(time_zone), '"'));
        set_text(s, "mqtt_broker", filled(FIELD_TEXT(mqtt_broker), 'm'));
        set_text(s, "mqtt_ca_pem", pem(FIELD_TEXT(mqtt_ca_pem)));
        set_text(s, "mqtt_username", filled(FIELD_TEXT(mqtt_username), '"'));
        set_text(s, "mqtt_password", filled(FIELD_TEXT(mqtt_password), '"'));
        set_text(s, "mqtt_topic", filled(FIELD_TEXT(mqtt_topic), '"'));
        for (const char *name : {"ntp_keys", "ptp_keys"})
        {
            cJSON *key = nullptr;
            int id = 65535;
            cJSON_ArrayForEach(key, cJSON_GetObjectItemCaseSensitive(s, name))
            {
                cJSON_ReplaceItemInObjectCaseSensitive(key, "id", cJSON_CreateNumber(id--));
                set_text(key, "key", filled(WEB_NTP_KEY_SIZE - 1, 'k'));
            }
        }
        CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(s, "ntp_keys")) == static_cast<int>(WEB_NTP_MAX_KEYS));
        CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(s, "ptp_keys")) == static_cast<int>(WEB_PTP_MAX_KEYS));
        cJSON *radius = cJSON_GetObjectItemCaseSensitive(s, "radius");
        cJSON *server = nullptr;
        cJSON_ArrayForEach(server, cJSON_GetObjectItemCaseSensitive(radius, "servers"))
        {
            set_text(server, "host", filled(AUTH_RADIUS_HOST_SIZE - 1, 'r'));
            set_text(server, "secret", filled(AUTH_RADIUS_SECRET_SIZE - 1, '"'));
        }
        set_text(radius, "nas_identifier", filled(AUTH_RADIUS_TEXT_SIZE - 1, '"'));
        set_text(radius, "nas_ip", filled(WEB_IPV4_TEXT_SIZE - 1, '1'));
        set_text(radius, "nas_ipv6", filled(WEB_IPV6_TEXT_SIZE - 1, 'f'));
        set_text(radius, "required", filled(AUTH_RADIUS_REQUIRED_SIZE - 1, '"'));
        cJSON_AddItemToObject(root, "settings", s);
        cJSON_AddStringToObject(root, "hostname", filled(63, 'h').c_str());
        cJSON_AddStringToObject(root, "firmware", "4.0.0-WebUI-longer-version");
        cJSON_AddStringToObject(root, "exported", "2026-12-13T12:00:00Z");
        cJSON *allow = cJSON_AddArrayToObject(root, "allow_list");
        for (size_t i = 0; i < 8; ++i)
            cJSON_AddItemToArray(allow, cJSON_CreateString(filled(50, 'f').c_str())); // at most 50 characters each
        cJSON *tls = cJSON_AddObjectToObject(root, "tls");
        cJSON_AddStringToObject(tls, "mode", "own");
        cJSON_AddStringToObject(tls, "certificate", pem(WEB_TLS_CERT_PEM_MAX).c_str());
        cJSON_AddStringToObject(tls, "key", pem(WEB_TLS_KEY_PEM_MAX).c_str());
        auth_password_t p{};
        p.iterations = AUTH_PASSWORD_ITERATIONS_MAX;
        cJSON_AddItemToObject(root, AUTH_PASSWORD_MEMBER, auth_password_json(p));
        cJSON *list = cJSON_AddArrayToObject(root, AUTH_TOKENS_MEMBER);
        for (size_t k = 0; k < AUTH_TOTP_TOKENS_MAX; ++k)
        {
            auth_totp_token_t t = sample_token();
            memset(t.hashes, 0xEE, sizeof(t.hashes));
            memset(t.user, '"', 63);
            t.user[63] = static_cast<char>('0' + k);
            t.user[64] = '\0';
            t.created_s = t.last_used_s = static_cast<int64_t>(AUTH_TIME_MAX_S);
            t.last_step = AUTH_STEP_MAX;
            cJSON_AddItemToArray(list, auth_totp_token_json(t));
        }
        // The page adds the current password to the request
        cJSON_AddStringToObject(root, AUTH_CURRENT_MEMBER, filled(AUTH_CURRENT_PASSWORD_MAX, '"').c_str());
        char *text = cJSON_Print(root);
        CHECK(text != nullptr);
        const std::string printed = text != nullptr ? text : "";
        cJSON_free(text);
        const size_t seps = separators(printed);
        printf("auth_transfer_test: the largest configuration file: %u bytes (limit %u), %u separators (limit %u)\n",
               static_cast<unsigned>(printed.size()), static_cast<unsigned>(WEB_CONFIG_BODY_MAX), static_cast<unsigned>(seps),
               static_cast<unsigned>(WEB_CONFIG_JSON_MAX_SEPARATORS));
        CHECK(printed.size() <= WEB_CONFIG_BODY_MAX);
        CHECK(seps <= WEB_CONFIG_JSON_MAX_SEPARATORS);
        // ... and the settings alone fit the body of Apply and Save
        cJSON *settings_only = cJSON_CreateObject();
        cJSON_AddItemReferenceToObject(settings_only, "settings", cJSON_GetObjectItemCaseSensitive(root, "settings"));
        char *settings_text = cJSON_Print(cJSON_GetObjectItemCaseSensitive(root, "settings"));
        CHECK(settings_text != nullptr && strlen(settings_text) <= WEB_SETTINGS_BODY_MAX);
        printf("auth_transfer_test: the largest settings: %u bytes (limit %u)\n", static_cast<unsigned>(settings_text ? strlen(settings_text) : 0),
               static_cast<unsigned>(WEB_SETTINGS_BODY_MAX));
        cJSON_free(settings_text);
        cJSON_Delete(settings_only);
        cJSON_Delete(root);
    }

    // The NVS room of an import: each write needs its new entries next to what the writes before it left, and
    // afterwards the reserve stays free
    void test_nvs_room()
    {
        CHECK(auth_import_nvs_needed(nullptr, 0, 240) == 240);
        const auth_nvs_write_t one[] = {{30, 0}};
        CHECK(auth_import_nvs_needed(one, 1, 240) == 270);
        // A replaced item frees its old entries: the reserve after it, or the write itself, whichever is larger
        const auth_nvs_write_t replaced[] = {{30, 28}};
        CHECK(auth_import_nvs_needed(replaced, 1, 240) == 242);
        const auth_nvs_write_t big[] = {{430, 420}};
        CHECK(auth_import_nvs_needed(big, 1, 5) == 430);
        // Writes in order: allow-list, TLS pair (replaced), password (new), 2 tokens into empty slots
        const auth_nvs_write_t all[] = {{10, 8}, {430, 420}, {5, 0}, {28, 0}};
        // at the pair: 2 + 430 = 432; afterwards 2 + 10 + 5 + 28 = 45, plus the reserve 240 = 285
        CHECK(auth_import_nvs_needed(all, 4, 240) == 432);
        CHECK(auth_import_nvs_needed(all, 4, 400) == 445);
        // An item that frees more than it writes (the default password: the record erased)
        const auth_nvs_write_t erase[] = {{0, 4}, {20, 0}};
        CHECK(auth_import_nvs_needed(erase, 2, 100) == 116);
    }
} // namespace

void run_tests()
{
    CHECK(psa_crypto_init() == PSA_SUCCESS); // HMAC-SHA1 of the code check, SHA-256 of the recovery codes
    test_password();
    test_current_password();
    test_tokens();
    test_steps();
    test_merge();
    test_plan();
    test_lockout();
    test_size();
    test_whole_file();
    test_nvs_room();
}

namespace
{
    void fuzz_value(const cJSON *value)
    {
        char err[256];
        auth_password_t p{};
        if (auth_password_from_json(value, p, err, sizeof(err)))
        {
            CHECK(p.is_default || (p.iterations >= AUTH_PASSWORD_ITERATIONS_MIN && p.iterations <= AUTH_PASSWORD_ITERATIONS_MAX));
            cJSON *again = auth_password_json(p);
            auth_password_t back{};
            CHECK(again != nullptr && auth_password_from_json(again, back, err, sizeof(err)) && auth_password_same(p, back));
            cJSON_Delete(again);
        }
        else
            CHECK(memchr(err, '\0', sizeof(err)) != nullptr && !p.is_default && p.iterations == 0);
        static auth_totp_token_t tokens[AUTH_TOTP_TOKENS_MAX];
        size_t count = 0;
        if (auth_totp_tokens_from_json(value, tokens, AUTH_TOTP_TOKENS_MAX, count, err, sizeof(err)))
        {
            CHECK(count <= AUTH_TOTP_TOKENS_MAX);
            cJSON *list = cJSON_CreateArray();
            for (size_t i = 0; i < count; ++i)
            {
                CHECK(memchr(tokens[i].user, '\0', sizeof(tokens[i].user)) != nullptr && tokens[i].user[0] != '\0');
                CHECK(tokens[i].last_step <= AUTH_STEP_MAX && tokens[i].created_s >= 0 && static_cast<uint64_t>(tokens[i].created_s) <= AUTH_TIME_MAX_S);
                cJSON_AddItemToArray(list, auth_totp_token_json(tokens[i]));
            }
            static auth_totp_token_t back[AUTH_TOTP_TOKENS_MAX];
            size_t back_count = 0;
            CHECK(auth_totp_tokens_from_json(list, back, AUTH_TOTP_TOKENS_MAX, back_count, err, sizeof(err)) && back_count == count);
            for (size_t i = 0; i < count; ++i)
                CHECK(same_token(tokens[i], back[i]));
            cJSON_Delete(list);
            // An empty table takes every list; each token into its own slot
            auth_totp_slot_t slots[AUTH_TOTP_TOKENS_MAX] = {};
            bool lost[AUTH_TOTP_TOKENS_MAX] = {};
            auth_totp_plan_t plan{};
            CHECK(auth_totp_plan(slots, tokens, lost, nullptr, count, true, plan) == auth_totp_plan_result_t::ok && plan.into_empty == count);
            // A merge with itself changes nothing
            for (size_t i = 0; i < count; ++i)
            {
                auth_totp_token_t m = tokens[i];
                auth_totp_merge(tokens[i], m);
                CHECK(same_token(m, tokens[i]));
            }
        }
        else
            CHECK(memchr(err, '\0', sizeof(err)) != nullptr);
    }
} // namespace

void fuzz_one(const uint8_t *data, size_t size)
{
    const std::string text(reinterpret_cast<const char *>(data), size);
    cJSON *root = cJSON_ParseWithLength(text.data(), text.size());
    if (root == nullptr)
        return;
    // The input as the value of a member, and as a configuration file (an import request)
    fuzz_value(root);
    fuzz_value(cJSON_GetObjectItemCaseSensitive(root, AUTH_PASSWORD_MEMBER));
    fuzz_value(cJSON_GetObjectItemCaseSensitive(root, AUTH_TOKENS_MEMBER));
    char current[AUTH_CURRENT_PASSWORD_MAX + 1];
    const auth_current_t c = auth_current_password_from_json(root, current, sizeof(current));
    CHECK(memchr(current, '\0', sizeof(current)) != nullptr);
    CHECK((c == auth_current_t::given) == (current[0] != '\0'));
    cJSON_Delete(root);
}
