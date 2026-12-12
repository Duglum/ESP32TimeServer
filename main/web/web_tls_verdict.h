// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// When the stored self-signed identity (key, certificate) is made anew: only on a POSITIVE verdict that it is wrong,
// never because a parse or a check failed for another cause (memory, a lock, the hardware). A new identity is stored
// over the old one with a new fingerprint that every browser has to accept again; an identity that could not be read
// or checked is still the right one at the next start.
// No ESP-IDF dependencies: also built by the host tests (testing/host/web_tls_verdict_test.cpp).
#pragma once

#include <cstdint>

// PSA_ERROR_INVALID_SIGNATURE: what mbedtls_pk_verify() returns for an ECDSA signature that does not verify
// (MBEDTLS_ERR_ECP_VERIFY_FAILED is defined as it in TF-PSA-Crypto of ESP-IDF 6.1.1); web_tls.cpp checks the value
constexpr int WEB_TLS_SIGNATURE_INVALID = -149;
// PSA_ERROR_INSUFFICIENT_MEMORY (MBEDTLS_ERR_PK_ALLOC_FAILED and MBEDTLS_ERR_X509_ALLOC_FAILED are defined as it)
constexpr int WEB_TLS_NO_MEMORY = -141;

// A parse of the stored key or certificate (mbedtls_pk_parse_key(), mbedtls_x509_crt_parse_der()).
enum class web_tls_parse_t : uint8_t
{
    ok,      // parsed
    invalid, // the stored data is not a key / certificate: made anew
    not_read // not known: no identity made at this start (key), the certificate used unchecked
};

// ret: the result of the parse. failed_allocation: an allocation failed in any task while it ran (sys/alloc_failures.h,
// sys/mbedtls_mem.h). mbedtls_pk_parse_key() of a DER key returns MBEDTLS_ERR_PK_KEY_INVALID_FORMAT for every failure
// of its three DER parsers (tf-psa-crypto pkparse.c), whatever the cause: its error code cannot tell a lack of memory
// from a damaged key, so the count decides. A parse that succeeded is ok whatever the count says.
web_tls_parse_t web_tls_parse_verdict(int ret, bool failed_allocation);

// The check that the stored key belongs to the key of the stored certificate: a signature over a random hash is made
// with the private key, then verified with the private key's own public key and with the certificate's key.
enum class web_tls_pair_t : uint8_t
{
    belongs,     // the certificate's key verifies the signature
    other_key,   // positive: the signature is good (own key verifies it), the certificate's key says it is invalid
    not_checked  // anything else: no verdict, the certificate is used as stored
};

// buffer: the signature buffer was allocated. sign: mbedtls_pk_sign(). own: mbedtls_pk_verify() with the private key.
// cert: mbedtls_pk_verify() with the certificate's key (not called: pass a value other than 0 and
// WEB_TLS_SIGNATURE_INVALID). failed_allocation: as above, while the three ran.
web_tls_pair_t web_tls_pair_verdict(bool buffer, int sign, int own, int cert, bool failed_allocation);

// ESP_ERR_NVS_NOT_FOUND and ESP_ERR_NVS_INVALID_LENGTH of ESP-IDF 6.1.1 (web_tls.cpp checks the values)
constexpr int WEB_TLS_NVS_NOT_FOUND = 0x1102;
constexpr int WEB_TLS_NVS_INVALID_LENGTH = 0x110c;

// The name the stored certificate was issued for, against the FQDN of this start.
enum class web_tls_name_t : uint8_t
{
    same,   // read, and the FQDN of this start
    other,  // read and another name, missing, or longer than any FQDN: the certificate is issued again for the FQDN
    unknown // an NVS error: the name is not known, the stored certificate is used for whatever name it has (it is
            // still checked against the key)
};

// err: the result of nvs_get_str() of the name; stored: what it read (used only when err is 0).
web_tls_name_t web_tls_name_verdict(int err, const char *stored, const char *fqdn);
