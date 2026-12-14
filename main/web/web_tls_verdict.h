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

// The check that a private key belongs to the key of a certificate (the stored self-signed pair, an own certificate):
// a signature over a random hash is made with the private key and verified with the certificate's key and, when that
// refuses it, with the public key computed from the private value (web_tls.cpp derived_public()). Not the public part
// that mbedtls_pk_parse_key() took from the key's DER: it is not compared with the private value (tf-psa-crypto
// pkparse.c), so a key with a changed private value is refused by it as well. Not the private-key context either:
// mbedtls_pk_verify() with an RSA private-key context answered MBEDTLS_ERR_PK_INVALID_ALG for a key in PKCS#8 form
// (both found by the independent check of ESP32-WebTherm, measured there; here on 2026-12-14: the same key in PKCS#1
// form verified).
enum class web_tls_pair_t : uint8_t
{
    belongs,     // the certificate's key verifies the signature
    other_key,   // positive: keys of another type or size, or the signature is good (the computed public key verifies
                 // it) and the certificate's key says it is invalid
    not_checked  // anything else: no verdict (the self-signed certificate is used as stored, an own one refused 503)
};

// same_kind: the two keys have the same type and size (told by the parsed keys). buffer: the signature buffer was
// allocated. sign: mbedtls_pk_sign(). own: computing the public key and mbedtls_pk_verify() with it. cert:
// mbedtls_pk_verify() with the certificate's key (not called: pass a value other than 0 and WEB_TLS_SIGNATURE_INVALID).
// failed_allocation: as above, while they ran.
web_tls_pair_t web_tls_pair_verdict(bool same_kind, bool buffer, int sign, int own, int cert, bool failed_allocation);

// Whether a stored key that parses fits its own public part (web_tls.cpp key_fit()). A key whose private value gives
// another public key than the one stored with it signs for a key that no certificate issued for the stored public key
// has: every TLS handshake fails, at every start (measured by the check of ESP32-WebTherm with one bit of the private
// value changed). Damaged only on a positive finding, while no allocation failed: both public keys written out (the
// stored one and the one computed from the private value) and different, AND a signature made with the key refused
// with WEB_TLS_SIGNATURE_INVALID by the stored public key and accepted by the computed one. Different public keys alone
// are no finding: the computation runs on the ECC hardware, and one wrong result would replace a good key (found by
// the check of ESP32-WebTherm 2709894, measured there with a stand-in).
enum class web_tls_fit_t : uint8_t
{
    fits,
    damaged,  // a new key is made
    unchecked // used as before
};

// written: both public keys were written out; same: byte for byte equal (not used when written is false); stored,
// computed: mbedtls_pk_verify() of the signature with the stored and with the computed public key (only used when the
// keys differ; not called: pass a value other than 0 and WEB_TLS_SIGNATURE_INVALID)
web_tls_fit_t web_tls_fit_verdict(bool written, bool same, int stored, int computed, bool failed_allocation);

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
