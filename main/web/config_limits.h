// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// The size limits of the request bodies that carry settings and of a configuration file (web/web_server.cpp). Pure, so
// that the host test of the configuration file (testing/host/auth_transfer_test.cpp) checks its largest possible file
// against them.
#pragma once

#include <cstddef>

#include "auth/auth_transfer.h"
#include "web/web_tls.h"

// Apply and Save: every setting of the page, with an MQTT CA certificate of up to 4096 characters and the logins (two
// RADIUS servers with DNS names of up to 253 characters, about 1.3 kB)
constexpr size_t WEB_SETTINGS_BODY_MAX = 14336;
// /api/tls: the own certificate chain and key with JSON escapes and the other fields
constexpr size_t WEB_TLS_BODY_MAX = WEB_TLS_CERT_PEM_MAX + WEB_TLS_KEY_PEM_MAX + 1024;
// Configuration files (import): a complete settings set with the secrets, the allow-list and the information fields,
// formatted, plus the own TLS certificate and key, plus the password record and up to 9 TOTP tokens
// (AUTH_CONFIG_JSON_MAX of auth/auth_transfer.h). The host test builds the largest possible file: every list full,
// every text at its largest size (the free texts and secrets with characters that all need an escape), the largest own
// certificate and key, 9 tokens with user names of 64 characters that all need an escape.
constexpr size_t WEB_CONFIG_BODY_MAX = WEB_SETTINGS_BODY_MAX + WEB_TLS_BODY_MAX + AUTH_CONFIG_JSON_MAX;
// ',' and ':' outside strings of a request body (about one per value; each value is a cJSON node of about 64 bytes);
// an import (after the login) takes the separators of the password and the tokens more
constexpr size_t WEB_JSON_MAX_SEPARATORS = 512;
constexpr size_t WEB_CONFIG_JSON_MAX_SEPARATORS = WEB_JSON_MAX_SEPARATORS + AUTH_CONFIG_SEPARATORS;
