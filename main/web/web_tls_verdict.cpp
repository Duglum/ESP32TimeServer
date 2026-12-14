// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// When the stored self-signed identity is made anew (web_tls_verdict.h)

#include "web_tls_verdict.h"

#include <cstring>

web_tls_parse_t web_tls_parse_verdict(int ret, bool failed_allocation)
{
    if (ret == 0)
        return web_tls_parse_t::ok;
    if (failed_allocation || ret == WEB_TLS_NO_MEMORY)
        return web_tls_parse_t::not_read;
    return web_tls_parse_t::invalid;
}

web_tls_pair_t web_tls_pair_verdict(bool same_kind, bool buffer, int sign, int own, int cert, bool failed_allocation)
{
    if (!same_kind)
        return web_tls_pair_t::other_key; // told by the parsed keys, before anything is allocated
    if (!buffer || sign != 0)
        return web_tls_pair_t::not_checked;
    if (cert == 0)
        return web_tls_pair_t::belongs;
    // Another key only when nothing else can explain it: the certificate's key refused a signature that the public key
    // computed from the private value accepts, and no allocation failed meanwhile
    if (cert == WEB_TLS_SIGNATURE_INVALID && own == 0 && !failed_allocation)
        return web_tls_pair_t::other_key;
    return web_tls_pair_t::not_checked;
}

web_tls_name_t web_tls_name_verdict(int err, const char *stored, const char *fqdn)
{
    if (err == 0)
        return strcmp(stored, fqdn) == 0 ? web_tls_name_t::same : web_tls_name_t::other;
    if (err == WEB_TLS_NVS_NOT_FOUND || err == WEB_TLS_NVS_INVALID_LENGTH)
        return web_tls_name_t::other;
    return web_tls_name_t::unknown;
}

web_tls_fit_t web_tls_fit_verdict(bool written, bool same, int stored, int computed, bool failed_allocation)
{
    if (!written || failed_allocation)
        return web_tls_fit_t::unchecked;
    if (same)
        return web_tls_fit_t::fits;
    // Different public keys alone may be one wrong computation: damaged only when a signature made with the key is
    // refused by the stored public key and accepted by the computed one
    return stored == WEB_TLS_SIGNATURE_INVALID && computed == 0 ? web_tls_fit_t::damaged : web_tls_fit_t::unchecked;
}
