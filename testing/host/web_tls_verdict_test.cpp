// ESP32 Time Server host tests: when the stored self-signed identity is made anew (main/web/web_tls_verdict.cpp): only
// on a positive verdict, never because a parse or a check failed for another cause
#define TEST_NAME "web_tls_verdict_test"
#include "check.h"

#include "web/web_tls_verdict.h"

namespace
{
    // Codes of TF-PSA-Crypto / mbedTLS of ESP-IDF 6.1.1
    constexpr int GENERIC_ERROR = -0x84;      // PSA_ERROR_GENERIC_ERROR (a mutex that could not be created)
    constexpr int BAD_STATE = -137;           // PSA_ERROR_BAD_STATE
    constexpr int INVALID_ARGUMENT = -135;    // PSA_ERROR_INVALID_ARGUMENT
    constexpr int KEY_INVALID_FORMAT = -0x3D00; // MBEDTLS_ERR_PK_KEY_INVALID_FORMAT
    constexpr int X509_INVALID_FORMAT = -0x2180;

    void test_constants()
    {
        CHECK(WEB_TLS_SIGNATURE_INVALID == -149);
        CHECK(WEB_TLS_NO_MEMORY == -141);
        CHECK(-0x8d == WEB_TLS_NO_MEMORY);
        CHECK(WEB_TLS_NVS_NOT_FOUND == 0x1100 + 0x02);
        CHECK(WEB_TLS_NVS_INVALID_LENGTH == 0x1100 + 0x0c);
    }

    void test_name()
    {
        constexpr int ESP_FAIL_CODE = -1;
        constexpr int NVS_INVALID_HANDLE = 0x1100 + 0x07; // ESP_ERR_NVS_INVALID_HANDLE
        constexpr int NO_MEM = 0x101;                     // ESP_ERR_NO_MEM
        // Read: the same name or another one
        CHECK(web_tls_name_verdict(0, "esp32timeserver.test", "esp32timeserver.test") == web_tls_name_t::same);
        CHECK(web_tls_name_verdict(0, "esp32timeserver.test", "ESP32TimeServer") == web_tls_name_t::other);
        CHECK(web_tls_name_verdict(0, "", "esp32timeserver.test") == web_tls_name_t::other);
        // Missing, or longer than any FQDN: another name (issued again)
        CHECK(web_tls_name_verdict(WEB_TLS_NVS_NOT_FOUND, "", "esp32timeserver.test") == web_tls_name_t::other);
        CHECK(web_tls_name_verdict(WEB_TLS_NVS_INVALID_LENGTH, "", "esp32timeserver.test") == web_tls_name_t::other);
        // F1 of the check of 2fc2e99: an NVS error leaves the buffer empty; the name is unknown, never "another name"
        // (before, the empty buffer was compared and the certificate issued again and stored)
        for (int code : {ESP_FAIL_CODE, NVS_INVALID_HANDLE, NO_MEM})
        {
            CHECK(web_tls_name_verdict(code, "", "esp32timeserver.test") == web_tls_name_t::unknown);
            CHECK(web_tls_name_verdict(code, "esp32timeserver.test", "esp32timeserver.test") == web_tls_name_t::unknown);
        }
    }

    void test_parse()
    {
        // Parsed: ok, whatever failed meanwhile in another task
        CHECK(web_tls_parse_verdict(0, false) == web_tls_parse_t::ok);
        CHECK(web_tls_parse_verdict(0, true) == web_tls_parse_t::ok);
        // A lack of memory said by the code or by the count: not read
        CHECK(web_tls_parse_verdict(WEB_TLS_NO_MEMORY, false) == web_tls_parse_t::not_read);
        CHECK(web_tls_parse_verdict(WEB_TLS_NO_MEMORY, true) == web_tls_parse_t::not_read);
        // The key parse returns this one code for every failure: the count decides
        CHECK(web_tls_parse_verdict(KEY_INVALID_FORMAT, true) == web_tls_parse_t::not_read);
        CHECK(web_tls_parse_verdict(KEY_INVALID_FORMAT, false) == web_tls_parse_t::invalid);
        CHECK(web_tls_parse_verdict(X509_INVALID_FORMAT, true) == web_tls_parse_t::not_read);
        CHECK(web_tls_parse_verdict(X509_INVALID_FORMAT, false) == web_tls_parse_t::invalid);
        CHECK(web_tls_parse_verdict(GENERIC_ERROR, true) == web_tls_parse_t::not_read);
        CHECK(web_tls_parse_verdict(-1, false) == web_tls_parse_t::invalid);
    }

    void test_pair()
    {
        // The certificate's key verifies the signature: belongs (also with failures meanwhile, own not verified)
        CHECK(web_tls_pair_verdict(true, true, 0, GENERIC_ERROR, 0, false) == web_tls_pair_t::belongs);
        CHECK(web_tls_pair_verdict(true, true, 0, GENERIC_ERROR, 0, true) == web_tls_pair_t::belongs);
        // The positive verdict: signature good for the own key, invalid for the certificate's, nothing failed
        CHECK(web_tls_pair_verdict(true, true, 0, 0, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::other_key);
        // The same with a failed allocation meanwhile: no verdict
        CHECK(web_tls_pair_verdict(true, true, 0, 0, WEB_TLS_SIGNATURE_INVALID, true) == web_tls_pair_t::not_checked);
        // The own key does not verify its own signature either: the signature is not good, no verdict
        CHECK(web_tls_pair_verdict(true, true, 0, WEB_TLS_SIGNATURE_INVALID, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        CHECK(web_tls_pair_verdict(true, true, 0, GENERIC_ERROR, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        CHECK(web_tls_pair_verdict(true, true, 0, WEB_TLS_NO_MEMORY, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        // D1 of the check of 5a63ad3: the signature fails with PSA_ERROR_GENERIC_ERROR (a mutex of mbedTLS could not be
        // created, outside mbedTLS's allocator), with and without the count
        CHECK(web_tls_pair_verdict(true, true, GENERIC_ERROR, GENERIC_ERROR, GENERIC_ERROR, false) == web_tls_pair_t::not_checked);
        CHECK(web_tls_pair_verdict(true, true, GENERIC_ERROR, GENERIC_ERROR, GENERIC_ERROR, true) == web_tls_pair_t::not_checked);
        // Any other failure of the signature or of the certificate's verification: no verdict
        for (int code : {WEB_TLS_NO_MEMORY, BAD_STATE, INVALID_ARGUMENT, -1, WEB_TLS_SIGNATURE_INVALID})
        {
            CHECK(web_tls_pair_verdict(true, true, code, 0, 0, false) == web_tls_pair_t::not_checked);
            if (code != WEB_TLS_SIGNATURE_INVALID)
                CHECK(web_tls_pair_verdict(true, true, 0, 0, code, false) == web_tls_pair_t::not_checked);
        }
        // No signature buffer: no verdict
        CHECK(web_tls_pair_verdict(true, false, 0, 0, 0, false) == web_tls_pair_t::not_checked);
        CHECK(web_tls_pair_verdict(true, false, 0, 0, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        // Keys of another type or size: another key, told by the parsed keys before anything is allocated
        for (bool failed : {false, true})
            for (bool buffer : {false, true})
                CHECK(web_tls_pair_verdict(false, buffer, GENERIC_ERROR, GENERIC_ERROR, GENERIC_ERROR, failed) == web_tls_pair_t::other_key);
    }

    // The cases the independent check of ESP32-WebTherm measured (2026-12-14), with the codes TimeServer gets
    void test_pair_webtherm_cases()
    {
        // MBEDTLS_ERR_PK_INVALID_ALG: mbedtls_pk_verify() with an RSA private-key context, for a key in PKCS#8 form
        // (measured on the board on 2026-12-14; the same key in PKCS#1 form verified its own signature)
        constexpr int PK_INVALID_ALG = -0x3A80;
        // S1, before: an RSA key in PKCS#8 form of another RSA certificate, the second verification with the
        // private-key context: no verdict (an own certificate refused 503 instead of 400)
        CHECK(web_tls_pair_verdict(true, true, 0, PK_INVALID_ALG, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        // S1, now: verified with the public key computed from the private value, which accepts its own signature
        CHECK(web_tls_pair_verdict(true, true, 0, 0, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::other_key);
        // S2, the pair check alone: a key with a changed private value, second verification with the public point of
        // its DER, refused as well: no verdict, the certificate was used unchecked and every handshake failed. The fit
        // check of the key (test_fit) finds it before the pair is checked.
        CHECK(web_tls_pair_verdict(true, true, 0, WEB_TLS_SIGNATURE_INVALID, WEB_TLS_SIGNATURE_INVALID, false) == web_tls_pair_t::not_checked);
        CHECK(web_tls_fit_verdict(true, false, WEB_TLS_SIGNATURE_INVALID, 0, false) == web_tls_fit_t::damaged);
    }

    void test_fit()
    {
        constexpr int NOT_CALLED = -1;
        const int answers[] = {0, WEB_TLS_SIGNATURE_INVALID, GENERIC_ERROR, WEB_TLS_NO_MEMORY, NOT_CALLED};
        // The one positive finding: different public keys, the stored one refuses the signature, the computed one
        // accepts it, nothing failed
        CHECK(web_tls_fit_verdict(true, false, WEB_TLS_SIGNATURE_INVALID, 0, false) == web_tls_fit_t::damaged);
        CHECK(web_tls_fit_verdict(true, false, WEB_TLS_SIGNATURE_INVALID, 0, true) == web_tls_fit_t::unchecked);
        for (int stored : answers)
            for (int computed : answers)
            {
                // The same public keys fit, whatever was verified; with a failed allocation: unchecked
                CHECK(web_tls_fit_verdict(true, true, stored, computed, false) == web_tls_fit_t::fits);
                CHECK(web_tls_fit_verdict(true, true, stored, computed, true) == web_tls_fit_t::unchecked);
                for (bool same : {false, true})
                    for (bool failed : {false, true})
                        CHECK(web_tls_fit_verdict(false, same, stored, computed, failed) == web_tls_fit_t::unchecked);
                // Different public keys alone are no finding (P2 of the check of ESP32-WebTherm 2709894: one wrong
                // computation of the public key, the stored key accepts the signature)
                if (!(stored == WEB_TLS_SIGNATURE_INVALID && computed == 0))
                {
                    CHECK(web_tls_fit_verdict(true, false, stored, computed, false) == web_tls_fit_t::unchecked);
                    CHECK(web_tls_fit_verdict(true, false, stored, computed, true) == web_tls_fit_t::unchecked);
                }
            }
    }
} // namespace

void run_tests()
{
    test_constants();
    test_parse();
    test_pair();
    test_pair_webtherm_cases();
    test_fit();
    test_name();
}

void fuzz_one(const uint8_t *data, size_t size)
{
    // Any codes: other_key only on the one positive combination, belongs only when the certificate's key verified
    if (size < 13)
        return;
    int v[3];
    memcpy(v, data, sizeof(v));
    const bool buffer = (data[12] & 1) != 0;
    const bool failed = (data[12] & 2) != 0;
    const bool same_kind = (data[12] & 4) != 0;
    const web_tls_pair_t pair = web_tls_pair_verdict(same_kind, buffer, v[0], v[1], v[2], failed);
    if (pair == web_tls_pair_t::other_key)
        CHECK(!same_kind || (buffer && v[0] == 0 && v[1] == 0 && v[2] == WEB_TLS_SIGNATURE_INVALID && !failed));
    if (pair == web_tls_pair_t::belongs)
        CHECK(same_kind && buffer && v[0] == 0 && v[2] == 0);
    // The fit: damaged only on the one positive finding
    const web_tls_fit_t fit = web_tls_fit_verdict(buffer, (data[12] & 8) != 0, v[1], v[2], failed);
    if (fit == web_tls_fit_t::damaged)
        CHECK(buffer && (data[12] & 8) == 0 && v[1] == WEB_TLS_SIGNATURE_INVALID && v[2] == 0 && !failed);
    if (fit == web_tls_fit_t::fits)
        CHECK(buffer && (data[12] & 8) != 0 && !failed);
    const web_tls_parse_t parse = web_tls_parse_verdict(v[0], failed);
    if (parse == web_tls_parse_t::invalid)
        CHECK(v[0] != 0 && !failed && v[0] != WEB_TLS_NO_MEMORY);
    // The name: another name only when read and different, or missing / too long; never on another error
    const char stored[] = {static_cast<char>(data[12] & 0x7f), 0};
    const web_tls_name_t name = web_tls_name_verdict(v[1], stored, "a");
    if (name == web_tls_name_t::other)
        CHECK((v[1] == 0 && stored[0] != 'a') || v[1] == WEB_TLS_NVS_NOT_FOUND || v[1] == WEB_TLS_NVS_INVALID_LENGTH);
    if (name == web_tls_name_t::unknown)
        CHECK(v[1] != 0 && v[1] != WEB_TLS_NVS_NOT_FOUND && v[1] != WEB_TLS_NVS_INVALID_LENGTH);
}
