// ESP32 Time Server
// Copyright Rob Latour, 2026
// License: MIT
// Website: https://github.com/roblatour/ESP32TimeServer
//
// Web admin page: HTTPS server (TCP 443 only, IPv4 and IPv6) with session login, CSRF protection and the JSON API
// used by the page. The TLS transport is set up here on top of esp_http_server and esp-tls (instead of
// esp_https_server) so that the source address allow-list is checked before the TLS handshake.

#include "web_server.h"
#include "web_tls_pair.h" // web_tls_nvs_entries_max(): the NVS room of an import
#include "web/config_limits.h"
#include "auth/auth_transfer.h"
#include "auth/radius_task.h"
#include "auth/totp_store.h"
#include "core/json_reply.h"
#include "core/json_tree.h"
#include "custom/app_metadata.h"
#include "custom/crash_dump.h"
#include "custom/gnss_sky.h"
#include "custom/gnss_uart.h"
#include "custom/gnss_ubx.h"
#include "sys/big_alloc.h"
#include "sys/cjson_mem.h"
#include "sys/heap_new.h"
#include "sys/nvs_state.h"
#include "sys/secret.h"
#include "web_auth.h"
#include "web_net.h"
#include "web_ote.h"
#include "web_settings.h"
#include "web_tls.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>

extern "C"
{
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_ciphersuites.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"
#include "esp_random.h"
#include "third_party/qrcodegen/qrcodegen.h"
}

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char app_js_start[] asm("_binary_app_js_start");
extern const char app_js_end[] asm("_binary_app_js_end");
extern const char i18n_js_start[] asm("_binary_i18n_js_start");
extern const char i18n_js_end[] asm("_binary_i18n_js_end");
extern const char app_css_start[] asm("_binary_app_css_start");
extern const char app_css_end[] asm("_binary_app_css_end");
extern const char favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const char favicon_ico_end[] asm("_binary_favicon_ico_end");

namespace
{
    const char *TAG = "web_admin";

    // ---- Server configuration ----
    constexpr uint16_t HTTPS_PORT = 443;
    constexpr size_t MAX_SOCKETS = 3;
    constexpr size_t MAX_BODY = 4096;
    // The body limits of web/config_limits.h (Apply and Save, /api/tls, the import of a configuration file)
    constexpr size_t SETTINGS_BODY_MAX = WEB_SETTINGS_BODY_MAX;
    constexpr size_t TLS_BODY_MAX = WEB_TLS_BODY_MAX;
    constexpr size_t CONFIG_BODY_MAX = WEB_CONFIG_BODY_MAX;
    // The 507 of an import whose writes do not fit in NVS (checked before the first write; the same text in
    // ESP32-ConsoleServer and ESP32-WebTherm)
    constexpr char IMPORT_ROOM_MESSAGE[] = "The data of the file do not fit in NVS (with the room for writing the settings again): nothing was stored";
    // Marker and format version of a configuration file (export and import, /api/config)
    constexpr char CONFIG_MARKER[] = "timeserver_config";
    constexpr int CONFIG_FORMAT = 1;
    constexpr uint16_t IO_TIMEOUT_S = 5; // one socket wait: then httpd answers 408 or the handler counts a timeout
    // Time one connection may keep the server task waiting on its socket (the transport counts it, see bio_recv), so
    // that a client which trickles bytes cannot hold the only server task: the TLS handshake in total, then each
    // request (headers, body, the discarded rest of a refused body and the answer). The time between requests is
    // spent in httpd's select() and does not count, nor does the time a handler computes. A real client needs a few
    // round trips for the handshake and, on the local network, far less than a second for the largest request (a
    // configuration file of up to CONFIG_BODY_MAX = 34816 bytes) or answer (130 kB of i18n.js, a core dump of up to
    // 128 kB: a client that takes it in at less than about 9 kB/s is closed); 15 s is 3 socket waits, as read_json()
    // allows.
    constexpr int64_t HANDSHAKE_WAIT_US = 5LL * 1000000LL;
    constexpr int64_t HANDSHAKE_LIMIT_US = 2 * HANDSHAKE_WAIT_US; // guard: a handshake step that returns without waiting
    constexpr int64_t REQUEST_WAIT_US = 15LL * 1000000LL;
    // An authenticated firmware upload: web_ote.cpp ends it itself (300 s in total, 15 s without data; a receive that
    // starts just before the 300 s waits up to 5 s more); the answer then still has the rest
    constexpr int64_t OTE_WAIT_US = 330LL * 1000000LL;
    constexpr UBaseType_t TASK_PRIORITY = 3;   // below every timing task (PPS 14, GNSS 15, NTP 17/20, recovery 6, MQTT 5)
    constexpr BaseType_t TASK_CORE = 0;        // the hardware NTP task runs on core 1
    constexpr size_t TASK_STACK = 10240;       // TLS handshake, PBKDF2 and JSON run in this task
    constexpr size_t START_TASK_STACK = 8192;  // key generation and certificate
    constexpr int64_t NETWORK_CONFIRM_TIMEOUT_US = 120LL * 1000000LL;
    constexpr char SESSION_COOKIE[] = "__Host-sid";

    // TLS 1.3 only. With TLS 1.2 on as well, a TLS 1.2 handshake never completes on ESP-IDF 6.1: the TLS 1.3 server
    // keeps the ClientHello of a TLS 1.2 client to parse it again (keep_current_message), but the dynamic buffers
    // (CONFIG_MBEDTLS_DYNAMIC_BUFFER, esp_ssl_srv.c) free the receive buffer after that step, so the server waits for
    // a record that never comes until the handshake timeout. Browsers, Python and tools/ote_upload.py use TLS 1.3;
    // a TLS 1.2-only client (e.g. curl.exe of Windows 10, Schannel) gets a protocol_version alert at once.
    const int s_ciphersuites[] = {
        MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
        MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
        0};

    httpd_handle_t s_server = nullptr;
    void radius_use_settings(const web_settings_t &s, bool start);
    std::atomic<bool> s_running{false}; // the HTTPS server answers (web_admin_running)
    esp_tls_cfg_server_t s_tls_config{};
    web_tls_identity_t s_identity{};

    // ---- Network confirmation (confirm-or-rollback) ----
    struct network_pending_t
    {
        bool active;
        bool restart_on_timeout; // the change came with a one-shot boot: a restart returns to the saved settings
        int64_t deadline_us;
        web_settings_t previous; // settings to return to
        web_settings_t applied;
    };
    network_pending_t *s_pending = nullptr; // allocated once, only used in the server task
    esp_timer_handle_t s_confirm_timer = nullptr;

    // ---- TLS transport ----
    // The socket I/O of each TLS session goes through bio_send / bio_recv (instead of esp-tls's mbedtls_net_send /
    // mbedtls_net_recv), which count the time spent waiting on the socket against the budget of the connection's
    // current account (HANDSHAKE_WAIT_US, REQUEST_WAIT_US). Per socket call alone a client could hold the task for
    // as long as it likes: mbedTLS loops until a whole record is in or out (mbedtls_ssl_fetch_input,
    // mbedtls_ssl_flush_output) and httpd's header parser and body purge loop until the request is complete, each
    // receive waiting up to the socket timeout. Only the server task uses the transports.
    struct transport_t
    {
        esp_tls_t *tls;
        int fd;
        int64_t budget_us; // waiting allowed in the current account
        int64_t waited_us; // waited in the current account
        bool sent;         // httpd sent on the connection: its next receive starts a new account
        bool expired;      // the budget was used up: every later read and write fails, httpd closes the connection
    };

    void account_start(transport_t &transport, int64_t budget_us)
    {
        transport.budget_us = budget_us;
        transport.waited_us = 0;
        transport.sent = false;
    }

    // Waits until the socket can be read (or written) for at most one socket timeout and the rest of the budget.
    // 1: ready, 0: the wait ended (the caller returns WANT_READ / WANT_WRITE, httpd sees a timeout as before),
    // -1: the budget is used up (expired) or select() failed.
    int wait_socket(transport_t &transport, bool write)
    {
        const int64_t rest_us = transport.budget_us - transport.waited_us;
        if (rest_us <= 0)
        {
            transport.expired = true;
            return -1;
        }
        const int64_t wait_us = std::min<int64_t>(rest_us, IO_TIMEOUT_S * 1000000LL);
        fd_set set;
        FD_ZERO(&set);
        FD_SET(transport.fd, &set);
        struct timeval timeout{};
        timeout.tv_sec = static_cast<time_t>(wait_us / 1000000);
        timeout.tv_usec = static_cast<suseconds_t>(wait_us % 1000000);
        const int64_t start_us = esp_timer_get_time();
        const int ready = select(transport.fd + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr, &timeout);
        transport.waited_us += esp_timer_get_time() - start_us;
        if (ready > 0)
            return 1;
        if (ready < 0 && errno != EINTR)
            return -1;
        if (transport.waited_us >= transport.budget_us)
        {
            transport.expired = true;
            return -1;
        }
        return 0;
    }

    int bio_send(void *context, const unsigned char *data, size_t length)
    {
        transport_t &transport = *static_cast<transport_t *>(context);
        while (!transport.expired)
        {
            const int sent = send(transport.fd, data, length, MSG_DONTWAIT);
            if (sent >= 0)
                return sent;
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                return errno == EPIPE || errno == ECONNRESET ? MBEDTLS_ERR_NET_CONN_RESET : MBEDTLS_ERR_NET_SEND_FAILED;
            const int ready = wait_socket(transport, true);
            if (ready == 0)
                return MBEDTLS_ERR_SSL_WANT_WRITE;
            if (ready < 0 && !transport.expired)
                return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        return MBEDTLS_ERR_SSL_TIMEOUT; // fatal for mbedTLS: its loops end
    }

    int bio_recv(void *context, unsigned char *data, size_t length)
    {
        transport_t &transport = *static_cast<transport_t *>(context);
        while (!transport.expired)
        {
            const int received = recv(transport.fd, data, length, MSG_DONTWAIT);
            if (received >= 0)
                return received; // 0: the client closed the connection
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                return errno == EPIPE || errno == ECONNRESET ? MBEDTLS_ERR_NET_CONN_RESET : MBEDTLS_ERR_NET_RECV_FAILED;
            const int ready = wait_socket(transport, false);
            if (ready == 0)
                return MBEDTLS_ERR_SSL_WANT_READ;
            if (ready < 0 && !transport.expired)
                return MBEDTLS_ERR_NET_RECV_FAILED;
        }
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }

    void transport_close(void *context)
    {
        transport_t *transport = static_cast<transport_t *>(context);
        if (transport != nullptr)
        {
            esp_tls_server_session_delete(transport->tls);
            free(transport);
        }
    }

    int transport_send(httpd_handle_t server, int sockfd, const char *buf, size_t length, int flags)
    {
        (void)flags;
        transport_t *transport = static_cast<transport_t *>(httpd_sess_get_transport_ctx(server, sockfd));
        if (transport == nullptr)
            return HTTPD_SOCK_ERR_FAIL;
        transport->sent = true;
        const ssize_t ret = esp_tls_conn_write(transport->tls, buf, length);
        if (ret == ESP_TLS_ERR_SSL_WANT_WRITE || ret == ESP_TLS_ERR_SSL_WANT_READ)
            return HTTPD_SOCK_ERR_TIMEOUT;
        return ret < 0 ? HTTPD_SOCK_ERR_FAIL : static_cast<int>(ret);
    }

    int transport_recv(httpd_handle_t server, int sockfd, char *buf, size_t length, int flags)
    {
        (void)flags;
        transport_t *transport = static_cast<transport_t *>(httpd_sess_get_transport_ctx(server, sockfd));
        if (transport == nullptr)
            return HTTPD_SOCK_ERR_FAIL;
        // A receive after a send is the next request, or the rest of a refused request's body that httpd reads and
        // throws away after the answer (httpd_req_delete()): a new account. So a refused request gets two budgets
        // at most. An answer sent later from a work item (RADIUS) belongs to the account of its request.
        if (transport->sent)
            account_start(*transport, REQUEST_WAIT_US);
        const ssize_t ret = esp_tls_conn_read(transport->tls, buf, length);
        if (ret == ESP_TLS_ERR_SSL_WANT_READ || ret == ESP_TLS_ERR_SSL_WANT_WRITE)
            return HTTPD_SOCK_ERR_TIMEOUT;
        return ret < 0 ? HTTPD_SOCK_ERR_FAIL : static_cast<int>(ret);
    }

    int transport_pending(httpd_handle_t server, int sockfd)
    {
        transport_t *transport = static_cast<transport_t *>(httpd_sess_get_transport_ctx(server, sockfd));
        if (transport == nullptr)
            return 0;
        const ssize_t ret = esp_tls_get_bytes_avail(transport->tls);
        return ret < 0 ? 0 : static_cast<int>(ret);
    }

    // The current request of req may keep the server task waiting for up to budget_us in total (an authenticated
    // firmware upload); the next request on the connection gets REQUEST_WAIT_US again
    void transport_set_request_budget(httpd_req_t *req, int64_t budget_us)
    {
        transport_t *transport = static_cast<transport_t *>(httpd_sess_get_transport_ctx(req->handle, httpd_req_to_sockfd(req)));
        if (transport != nullptr && !transport->expired)
            transport->budget_us = budget_us;
    }

    // Connections that end before a request: esp-tls and httpd logged three lines for each (a browser that does not
    // trust the certificate ends some of its connections with an alert, also scans and floods), and the console output
    // holds up the server task, which also serves the web admin. Their logs are off after the start; one line at most
    // every minute instead. Only the server task uses this.
    constexpr int64_t CONNECTION_REPORT_US = 60LL * 1000000LL;
    struct connection_report_t
    {
        uint32_t handshakes_failed;
        uint32_t refused;   // by the allow-list
        int last_tls_error; // mbedTLS code of the last failed handshake, 0 for a timeout or a closed connection
        int64_t reported_us;
        bool reported;
    };
    connection_report_t s_connection_report{};

    void report_connections()
    {
        connection_report_t &r = s_connection_report;
        const int64_t now_us = esp_timer_get_time();
        if (r.reported && now_us - r.reported_us < CONNECTION_REPORT_US)
            return;
        if (r.handshakes_failed > 0)
            ESP_LOGW(TAG, "Web admin: TLS handshake failed on %u connections since the last report, the last with -0x%04X (0: timed out or "
                          "closed; a browser that does not trust the certificate ends some connections like this)",
                     static_cast<unsigned>(r.handshakes_failed), static_cast<unsigned>(r.last_tls_error));
        if (r.refused > 0)
            ESP_LOGW(TAG, "Web admin: %u connections refused by the allow-list since the last report", static_cast<unsigned>(r.refused));
        r = connection_report_t{};
        r.reported_us = now_us;
        r.reported = true;
    }

    // New TCP connection: allow-list first (no TLS work for rejected sources), then the TLS handshake
    esp_err_t transport_open(httpd_handle_t server, int sockfd)
    {
        struct sockaddr_storage peer{};
        socklen_t peer_length = sizeof(peer);
        if (getpeername(sockfd, reinterpret_cast<struct sockaddr *>(&peer), &peer_length) != 0 || !web_auth_source_allowed(peer))
        {
            ++s_connection_report.refused;
            report_connections();
            return ESP_FAIL;
        }

        transport_t *transport = static_cast<transport_t *>(calloc(1, sizeof(transport_t)));
        if (transport == nullptr)
            return ESP_ERR_NO_MEM;
        transport->tls = esp_tls_init();
        if (transport->tls == nullptr)
        {
            free(transport);
            return ESP_ERR_NO_MEM;
        }
        transport->fd = sockfd;
        account_start(*transport, HANDSHAKE_WAIT_US);
        // The handshake steps of esp_tls_server_session_create() with the own BIO set in between (the session's ssl
        // context reads and writes only through it; the dynamic buffers too) and without its timeout, which is only
        // checked between steps and so never while mbedTLS waits for the rest of a record
        int ret = esp_tls_server_session_init(&s_tls_config, sockfd, transport->tls);
        if (ret == ESP_OK)
        {
            mbedtls_ssl_set_bio(static_cast<mbedtls_ssl_context *>(esp_tls_get_ssl_context(transport->tls)), transport, bio_send, bio_recv, nullptr);
            const int64_t start_us = esp_timer_get_time();
            do
                ret = esp_tls_server_session_continue_async(transport->tls);
            while ((ret == ESP_TLS_ERR_SSL_WANT_READ || ret == ESP_TLS_ERR_SSL_WANT_WRITE) &&
                   esp_timer_get_time() - start_us < HANDSHAKE_LIMIT_US);
        }
        if (ret != 0)
        {
            int tls_code = 0;
            int tls_flags = 0;
            esp_tls_error_handle_t error_handle = nullptr;
            if (!transport->expired && esp_tls_get_error_handle(transport->tls, &error_handle) == ESP_OK && error_handle != nullptr)
                esp_tls_get_and_clear_last_error(error_handle, &tls_code, &tls_flags);
            transport_close(transport);
            ++s_connection_report.handshakes_failed;
            s_connection_report.last_tls_error = tls_code; // 0 for a timeout, as the report says
            report_connections();
            return ESP_FAIL;
        }
        esp_tls_set_conn_state(transport->tls, ESP_TLS_DONE); // as esp_tls_server_session_create() does
        account_start(*transport, REQUEST_WAIT_US);
        // httpd ignores httpd_sess_trigger_close() for a session with LRU counter 0 (httpd_sess_close() in
        // httpd_sess.c), which a connection opened while no other is open keeps until its first request: without
        // this, close_sessions_work() could not close it after a certificate change (httpd's own LRU purge marks its
        // victim and is not affected)
        httpd_sess_update_lru_counter(server, sockfd);
        httpd_sess_set_transport_ctx(server, sockfd, transport, transport_close);
        httpd_sess_set_send_override(server, sockfd, transport_send);
        httpd_sess_set_recv_override(server, sockfd, transport_recv);
        httpd_sess_set_pending_override(server, sockfd, transport_pending);
        return ESP_OK;
    }

    // ---- Response helpers ----
    void set_security_headers(httpd_req_t *req, const char *cache_control)
    {
        httpd_resp_set_hdr(req, "Content-Security-Policy",
                           "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; "
                           "form-action 'self'; frame-ancestors 'none'; base-uri 'none'");
        httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
        httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
        httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
        httpd_resp_set_hdr(req, "Cross-Origin-Opener-Policy", "same-origin");
        httpd_resp_set_hdr(req, "Cross-Origin-Resource-Policy", "same-origin");
        httpd_resp_set_hdr(req, "Cache-Control", cache_control);
    }

    esp_err_t send_text(httpd_req_t *req, const char *status, const char *text)
    {
        set_security_headers(req, "no-store");
        httpd_resp_set_status(req, status);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    }

    // The answer when an answer could not be built completely for lack of memory: constant, nothing to allocate
    esp_err_t send_out_of_memory(httpd_req_t *req)
    {
        return send_text(req, "503 Service Unavailable", "{\"error\":\"Out of memory\"}");
    }

    // The text of an answer (root is deleted; free the text with cJSON_free()). nullptr when it is not complete: the
    // print failed, or an allocation of cJSON failed in this task since the request began (sys/cjson_mem.h), so a
    // member that the handler added may be missing (cJSON_Add...ToObject() drops a member it cannot allocate).
    char *print_reply(cJSON *root)
    {
        char *text = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (text != nullptr && !cjson_mem_failed())
            return text;
        cJSON_free(text);
        return nullptr;
    }

    // An answer that could not be built completely is never sent with the status of the caller: 503 instead
    esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
    {
        char *text = print_reply(root);
        if (text == nullptr)
            return send_out_of_memory(req);
        const esp_err_t err = send_text(req, status, text);
        cJSON_free(text);
        return err;
    }

    // {"ok":true} with an optional "message", or {"error":message}: written without allocation (core/json_reply.h),
    // so that the answer of a request that has already acted does not depend on free memory; 503 when an allocation
    // of cJSON failed in this request (what it did may have lacked memory)
    esp_err_t send_message(httpd_req_t *req, const char *status, bool ok, const char *message)
    {
        if (cjson_mem_failed())
            return send_out_of_memory(req);
        char text[320]; // every message of the firmware fits (the longest about 200 characters)
        if (json_reply_message(text, sizeof(text), ok, message))
            return send_text(req, status, text);
        // Longer, or with a backspace or form feed: with cJSON as before
        cJSON *root = cJSON_CreateObject();
        if (ok)
        {
            cJSON_AddBoolToObject(root, "ok", true);
            if (message != nullptr)
                cJSON_AddStringToObject(root, "message", message);
        }
        else
            cJSON_AddStringToObject(root, "error", message);
        return send_json(req, status, root);
    }

    esp_err_t send_error(httpd_req_t *req, const char *status, const char *message) { return send_message(req, status, false, message); }

    esp_err_t send_ok(httpd_req_t *req, const char *message) { return send_message(req, "200 OK", true, message); }

    esp_err_t send_static(httpd_req_t *req, const char *type, const char *start, const char *end)
    {
        set_security_headers(req, "no-cache");
        httpd_resp_set_type(req, type);
        // EMBED_TXTFILES appends a NUL that is not part of the file
        return httpd_resp_send(req, start, end - start - 1);
    }

    bool peer_address(httpd_req_t *req, struct sockaddr_storage &address, bool local)
    {
        socklen_t length = sizeof(address);
        address = sockaddr_storage{};
        const int fd = httpd_req_to_sockfd(req);
        return fd >= 0 && (local ? getsockname(fd, reinterpret_cast<struct sockaddr *>(&address), &length)
                                 : getpeername(fd, reinterpret_cast<struct sockaddr *>(&address), &length)) == 0;
    }

    void format_address(const struct sockaddr_storage &address, char *out, size_t size)
    {
        out[0] = '\0';
        if (address.ss_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in *>(&address)->sin_addr, out, size);
        else if (address.ss_family == AF_INET6)
        {
            const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&reinterpret_cast<const sockaddr_in6 *>(&address)->sin6_addr);
            static constexpr uint8_t v4_mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
            if (memcmp(bytes, v4_mapped, 12) == 0)
                inet_ntop(AF_INET, bytes + 12, out, size);
            else
                inet_ntop(AF_INET6, bytes, out, size);
        }
    }

    // Reads the session cookie. Returns false if there is none.
    bool session_cookie(httpd_req_t *req, char (&token)[WEB_SESSION_TOKEN_HEX_LEN + 1])
    {
        size_t length = sizeof(token);
        if (httpd_req_get_cookie_val(req, SESSION_COOKIE, token, &length) != ESP_OK)
            return false;
        return strlen(token) == WEB_SESSION_TOKEN_HEX_LEN;
    }

    bool header(httpd_req_t *req, const char *name, char *out, size_t size)
    {
        const size_t length = httpd_req_get_hdr_value_len(req, name);
        if (length == 0 || length >= size)
            return false;
        return httpd_req_get_hdr_value_str(req, name, out, size) == ESP_OK;
    }

    // Cross-site protection of state changing requests: the Origin must be this server (as named in the Host
    // header) and a Sec-Fetch-Site header (if sent) must say same-origin
    bool origin_is_this_server(httpd_req_t *req)
    {
        char host[300];
        char origin[310];
        char expected[310];
        if (!header(req, "Host", host, sizeof(host)) || !header(req, "Origin", origin, sizeof(origin)))
            return false;
        snprintf(expected, sizeof(expected), "https://%s", host);
        if (strcmp(origin, expected) != 0)
            return false;
        char fetch_site[32];
        return !header(req, "Sec-Fetch-Site", fetch_site, sizeof(fetch_site)) || strcmp(fetch_site, "same-origin") == 0;
    }

    // ... and the body must be JSON
    bool same_origin(httpd_req_t *req)
    {
        char content_type[64];
        return origin_is_this_server(req) && header(req, "Content-Type", content_type, sizeof(content_type)) &&
               strncmp(content_type, "application/json", 16) == 0;
    }

    // Shape of a request body, checked before cJSON parses it. cJSON recurses once per nesting level (96 bytes of
    // stack in parse_value; CONFIG_CJSON_NESTING_LIMIT is 1000 by default, far more than the server task stack holds)
    // and allocates a node of about 64 bytes per value. Without this check a small body such as "[[[[..." would
    // overflow the stack of the server task (before any login), and "[0,0,0,..." of 8 kB would take about 250 kB of
    // heap. The requests of the page nest at most 3 levels deep; a complete configuration file has about 260 separators
    // without its password and TOTP tokens, which add up to AUTH_CONFIG_SEPARATORS (217 with 9 tokens: 23 per token);
    // an import (after the login) takes that many more.
    constexpr int JSON_MAX_DEPTH = 8;
    constexpr size_t JSON_MAX_SEPARATORS = WEB_JSON_MAX_SEPARATORS; // ',' and ':' outside strings: about one per value
    constexpr size_t CONFIG_JSON_MAX_SEPARATORS = WEB_CONFIG_JSON_MAX_SEPARATORS;

    bool json_shape_ok(const char *text, size_t length, size_t max_separators)
    {
        int depth = 0;
        size_t separators = 0;
        bool in_string = false;
        for (size_t i = 0; i < length; ++i)
        {
            const char c = text[i];
            if (in_string)
            {
                if (c == '\\')
                    ++i; // the escaped character cannot end the string
                else if (c == '"')
                    in_string = false;
                continue;
            }
            switch (c)
            {
            case '"':
                in_string = true;
                break;
            case '[':
            case '{':
                if (++depth > JSON_MAX_DEPTH)
                    return false;
                break;
            case ']':
            case '}':
                --depth;
                break;
            case ',':
            case ':':
                if (++separators > max_separators)
                    return false;
                break;
            default:
                break;
            }
        }
        return true;
    }

    // Reads the JSON body (at most max bytes). Returns nullptr and sends the error response on failure. The body may
    // hold passwords, keys or a whole settings set: its block is zeroed at every exit (sys/secret.h), and so is every
    // block of the tree when it is deleted (the free function of cJSON, sys/cjson_mem.cpp).
    cJSON *read_json(httpd_req_t *req, size_t max = MAX_BODY, size_t max_separators = JSON_MAX_SEPARATORS)
    {
        if (req->content_len == 0 || req->content_len > max)
        {
            send_error(req, req->content_len > max ? "413 Payload Too Large" : "400 Bad Request", "Request body missing or too large");
            return nullptr;
        }
        char *body = static_cast<char *>(malloc(req->content_len + 1));
        if (body == nullptr)
        {
            send_error(req, "503 Service Unavailable", "Out of memory");
            return nullptr;
        }
        size_t received = 0;
        int timeouts = 0;
        while (received < req->content_len)
        {
            const int ret = httpd_req_recv(req, body + received, req->content_len - received);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3)
                continue;
            if (ret <= 0)
            {
                secret_free(body);
                return nullptr; // the connection is closed by httpd
            }
            received += static_cast<size_t>(ret);
        }
        body[received] = '\0';
        if (!json_shape_ok(body, received, max_separators))
        {
            secret_free(body);
            send_error(req, "400 Bad Request", "Request body nested too deeply or with too many values");
            return nullptr;
        }
        cJSON *root = cJSON_ParseWithLength(body, received);
        secret_free(body);
        if (root == nullptr || !cJSON_IsObject(root))
        {
            cJSON_Delete(root);
            send_error(req, "400 Bad Request", "Invalid JSON");
            return nullptr;
        }
        return root;
    }

    enum class gate_t
    {
        passed,
        rejected, // the response was sent
    };

    // Authentication gate of the API: session cookie; for POST also same origin and the CSRF header
    gate_t check_session(httpd_req_t *req, bool state_changing, char (&token)[WEB_SESSION_TOKEN_HEX_LEN + 1])
    {
        if (!session_cookie(req, token) || !web_auth_session_valid(token, nullptr))
        {
            send_error(req, "401 Unauthorized", "Not logged in");
            return gate_t::rejected;
        }
        if (state_changing)
        {
            char csrf[WEB_CSRF_TOKEN_HEX_LEN + 2];
            if (!same_origin(req) || !header(req, "X-CSRF-Token", csrf, sizeof(csrf)) || !web_auth_csrf_valid(token, csrf))
            {
                send_error(req, "403 Forbidden", "Request rejected (origin or CSRF token)");
                return gate_t::rejected;
            }
        }
        return gate_t::passed;
    }

    // ---- JSON <-> settings ----
    // Names of the LED states in the JSON (order of web_led_state_t)
    const char *const s_led_state_names[WEB_LED_STATE_COUNT] = {"startup", "normal", "sync", "warning", "alert", "critical", "button"};
    // Names of the LCD address lines in the JSON (order of web_lcd_address_t)
    const char *const s_lcd_address_names[] = {"both", "ipv4", "ipv6", "status", "none"};
    static_assert(sizeof(s_lcd_address_names) / sizeof(s_lcd_address_names[0]) == static_cast<size_t>(web_lcd_address_t::none) + 1,
                  "one name per LCD address line");

    // A key list of the settings ("ntp_keys" / "ptp_keys": list of {id, key}, may be empty) replaces the keys; not sent:
    // unchanged (*present false). label names them in the errors ("NTP" / "PTP")
    bool json_keys(cJSON *root, const char *name, const char *label, web_ntp_key_t *out, size_t max, uint8_t &count,
                   bool &present, char *err, size_t err_size)
    {
        present = false;
        cJSON *keys = cJSON_GetObjectItemCaseSensitive(root, name);
        if (keys == nullptr)
            return true;
        if (!cJSON_IsArray(keys) || cJSON_GetArraySize(keys) > static_cast<int>(max))
        {
            snprintf(err, err_size, "At most %u %s keys", static_cast<unsigned>(max), label);
            return false;
        }
        web_ntp_key_t list[WEB_NTP_MAX_KEYS] = {};
        const secret_wipe_t wipe_list(list, sizeof(list)); // the keys, at every exit
        size_t n = 0;
        cJSON *item = nullptr;
        cJSON_ArrayForEach(item, keys)
        {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
            cJSON *value = cJSON_GetObjectItemCaseSensitive(item, "key");
            if (n >= max || !cJSON_IsObject(item) || !cJSON_IsNumber(id) || !cJSON_IsString(value) || id->valuedouble < 1 ||
                id->valuedouble > 65535 || id->valuedouble != static_cast<double>(static_cast<long>(id->valuedouble)) ||
                strlen(value->valuestring) >= WEB_NTP_KEY_SIZE)
            {
                snprintf(err, err_size, "%s key %u: key ID 1 to 65535 and 32 letters or digits expected", label, static_cast<unsigned>(n + 1));
                return false;
            }
            list[n].id = static_cast<uint32_t>(id->valuedouble);
            snprintf(list[n].key, sizeof(list[n].key), "%s", value->valuestring);
            ++n;
        }
        count = static_cast<uint8_t>(n);
        memcpy(out, list, max * sizeof(web_ntp_key_t));
        present = true;
        return true;
    }
    static_assert(WEB_PTP_MAX_KEYS <= WEB_NTP_MAX_KEYS, "json_keys() uses a list of WEB_NTP_MAX_KEYS");

    void add_ntp_keys(cJSON *array, const web_ntp_key_t *keys, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", keys[i].id);
            cJSON_AddStringToObject(item, "key", keys[i].key);
            json_array_add(array, item);
        }
    }

    // with_secrets: the stored form of a configuration file (the MQTT password in clear text instead of whether it is
    // set)
    void settings_to_json(cJSON *object, const web_settings_t &s, bool with_secrets = false)
    {
        cJSON_AddStringToObject(object, "fqdn", s.fqdn);
        cJSON_AddStringToObject(object, "ip_mode", s.ip_mode == web_ip_mode_t::ipv4 ? "ipv4" : s.ip_mode == web_ip_mode_t::ipv6 ? "ipv6" : "dual");
        cJSON_AddBoolToObject(object, "ipv4_dhcp", s.ipv4_dhcp);
        cJSON_AddStringToObject(object, "ipv4_address", s.ipv4_address);
        cJSON_AddNumberToObject(object, "ipv4_prefix", s.ipv4_prefix);
        cJSON_AddStringToObject(object, "ipv4_gateway", s.ipv4_gateway);
        cJSON_AddBoolToObject(object, "ipv6_slaac", s.ipv6_slaac);
        cJSON_AddStringToObject(object, "ipv6_address", s.ipv6_address);
        cJSON_AddNumberToObject(object, "ipv6_prefix", s.ipv6_prefix);
        cJSON_AddStringToObject(object, "ipv6_gateway", s.ipv6_gateway);
        cJSON *dns = cJSON_AddArrayToObject(object, "dns");
        for (size_t i = 0; i < WEB_DNS_SERVER_COUNT; ++i)
            if (s.dns[i][0] != '\0')
                json_array_add(dns, cJSON_CreateString(s.dns[i]));
        cJSON_AddStringToObject(object, "mac_address", s.mac_address);
        cJSON_AddNumberToObject(object, "ntp_client_rate_limit", s.ntp_client_rate_limit);
        cJSON_AddStringToObject(object, "gnss_protocol", s.gnss_ublox ? "ubx" : "nmea");
        cJSON_AddNumberToObject(object, "gnss_tx_pin", s.gnss_tx_pin);
        cJSON_AddNumberToObject(object, "gnss_rx_pin", s.gnss_rx_pin);
        cJSON_AddNumberToObject(object, "gnss_pps_pin", s.gnss_pps_pin);
        cJSON_AddNumberToObject(object, "gnss_baud", s.gnss_baud);
        cJSON_AddNumberToObject(object, "ptp_loopback_pin", s.ptp_loopback_pin);
        cJSON_AddNumberToObject(object, "pps_holdover", s.pps_holdover_s);
        cJSON_AddNumberToObject(object, "pps_lost_stratum", s.pps_lost_stratum);
        cJSON_AddBoolToObject(object, "pps_lost_serve", s.pps_lost_serve);
        cJSON_AddNumberToObject(object, "pps_lost_serve_min", s.pps_lost_serve_min);
        cJSON_AddNumberToObject(object, "pps_dispersion_ppm", s.pps_dispersion_ppm);
        cJSON_AddNumberToObject(object, "gnss_min_fix_age", s.gnss_min_fix_age_s);
        cJSON_AddNumberToObject(object, "gnss_min_satellites", s.gnss_min_satellites);
        cJSON_AddBoolToObject(object, "lcd_enabled", s.lcd_enabled);
        cJSON_AddStringToObject(object, "lcd_title", s.lcd_title);
        cJSON_AddBoolToObject(object, "lcd_24_hour", s.lcd_24_hour);
        cJSON_AddBoolToObject(object, "lcd_pad_hour", s.lcd_pad_hour);
        cJSON_AddBoolToObject(object, "lcd_show_time_zone", s.lcd_show_time_zone);
        cJSON_AddBoolToObject(object, "button_enabled", s.button_enabled);
        cJSON_AddNumberToObject(object, "button_pin", s.button_pin);
        cJSON_AddStringToObject(object, "lcd_address", s_lcd_address_names[static_cast<size_t>(s.lcd_address)]);
        cJSON_AddStringToObject(object, "time_zone", s.time_zone);
        cJSON_AddStringToObject(object, "led_type", s.led_type == web_led_type_t::ky016 ? "ky016" : s.led_type == web_led_type_t::ws2812 ? "ws2812" : "none");
        cJSON_AddNumberToObject(object, "led_brightness", s.led_brightness_percent);
        cJSON_AddNumberToObject(object, "led_red_pin", s.led_red_pin);
        cJSON_AddNumberToObject(object, "led_green_pin", s.led_green_pin);
        cJSON_AddNumberToObject(object, "led_blue_pin", s.led_blue_pin);
        cJSON_AddNumberToObject(object, "led_ws2812_pin", s.led_ws2812_pin);
        cJSON *colours = cJSON_AddObjectToObject(object, "led_colors");
        for (size_t i = 0; i < WEB_LED_STATE_COUNT; ++i)
        {
            char hex[8];
            snprintf(hex, sizeof(hex), "#%06lX", static_cast<unsigned long>(s.led_rgb[i] & 0xFFFFFFu));
            cJSON_AddStringToObject(colours, s_led_state_names[i], hex);
        }
        cJSON_AddBoolToObject(object, "mqtt_enabled", s.mqtt_enabled);
        cJSON_AddStringToObject(object, "mqtt_broker", s.mqtt_broker);
        cJSON_AddNumberToObject(object, "mqtt_port", s.mqtt_port);
        cJSON_AddBoolToObject(object, "mqtt_tls", s.mqtt_tls);
        cJSON_AddStringToObject(object, "mqtt_ca_pem", s.mqtt_ca_pem);
        cJSON_AddStringToObject(object, "mqtt_username", s.mqtt_username);
        // Secrets are never sent to the page: only whether they are set (a configuration file has them)
        if (with_secrets)
            cJSON_AddStringToObject(object, "mqtt_password", s.mqtt_password);
        else
            cJSON_AddBoolToObject(object, "mqtt_password_set", s.mqtt_password[0] != '\0');
        cJSON_AddStringToObject(object, "mqtt_topic", s.mqtt_topic);
        cJSON_AddNumberToObject(object, "mqtt_qos", s.mqtt_qos);
        cJSON_AddBoolToObject(object, "mqtt_retain", s.mqtt_retain);
        cJSON_AddNumberToObject(object, "mqtt_report_period", s.mqtt_report_period_s);
        cJSON_AddBoolToObject(object, "mqtt_client_reporting", s.mqtt_client_reporting);
        cJSON_AddBoolToObject(object, "mqtt_memory_reporting", s.mqtt_memory_reporting);
        cJSON_AddBoolToObject(object, "mqtt_historical_reporting", s.mqtt_historical_reporting);
        cJSON_AddBoolToObject(object, "mqtt_distinguish_auth", s.mqtt_distinguish_auth);
        cJSON_AddNumberToObject(object, "mqtt_tf_client_limit", s.mqtt_tf_client_limit);
        cJSON_AddNumberToObject(object, "tf_cmd_pin", s.tf_cmd_pin);
        cJSON_AddNumberToObject(object, "tf_clk_pin", s.tf_clk_pin);
        cJSON_AddNumberToObject(object, "tf_d0_pin", s.tf_d0_pin);
        cJSON_AddNumberToObject(object, "tf_d1_pin", s.tf_d1_pin);
        cJSON_AddNumberToObject(object, "tf_d2_pin", s.tf_d2_pin);
        cJSON_AddNumberToObject(object, "tf_d3_pin", s.tf_d3_pin);
        cJSON_AddBoolToObject(object, "ntp_auth_enabled", s.ntp_auth_enabled);
        cJSON_AddBoolToObject(object, "ntp_auth_required", s.ntp_auth_required);
        // The NTP keys are shown on the page (they have to be entered on the clients); the other secrets are not
        add_ntp_keys(cJSON_AddArrayToObject(object, "ntp_keys"), s.ntp_keys, s.ntp_key_count);
        cJSON_AddBoolToObject(object, "ote_enabled", s.ote_enabled);
        cJSON_AddBoolToObject(object, "ptp_l2_enabled", s.ptp_l2_enabled);
        cJSON_AddBoolToObject(object, "ptp_udp4_enabled", s.ptp_udp4_enabled);
        cJSON_AddBoolToObject(object, "ptp_udp6_enabled", s.ptp_udp6_enabled);
        cJSON_AddNumberToObject(object, "ptp_domain", s.ptp_domain);
        cJSON_AddNumberToObject(object, "ptp_priority1", s.ptp_priority1);
        cJSON_AddNumberToObject(object, "ptp_priority2", s.ptp_priority2);
        cJSON_AddNumberToObject(object, "ptp_log_sync_interval", s.ptp_log_sync_interval);
        cJSON_AddNumberToObject(object, "ptp_log_announce_interval", s.ptp_log_announce_interval);
        cJSON_AddNumberToObject(object, "ptp_log_min_delay_req_interval", s.ptp_log_min_delay_req_interval);
        cJSON_AddBoolToObject(object, "ptp_master_selection", s.ptp_master_selection);
        cJSON_AddNumberToObject(object, "ptp_clock_accuracy", s.ptp_clock_accuracy);
        cJSON_AddNumberToObject(object, "ptp_follower_timeout", s.ptp_follower_timeout_s);
        cJSON_AddNumberToObject(object, "ptp_delay_req_rate_limit", s.ptp_delay_req_rate_limit);
        cJSON_AddNumberToObject(object, "ptp_utc_offset", s.ptp_utc_offset_s);
        cJSON_AddNumberToObject(object, "ptp_ingress_latency_ns", s.ptp_ingress_latency_ns);
        cJSON_AddNumberToObject(object, "ptp_egress_latency_ns", s.ptp_egress_latency_ns);
        cJSON_AddBoolToObject(object, "ptp_auth_enabled", s.ptp_auth_enabled);
        cJSON_AddBoolToObject(object, "ptp_auth_required", s.ptp_auth_required);
        cJSON_AddBoolToObject(object, "ptp_auth_mutable", s.ptp_auth_mutable);
        cJSON_AddNumberToObject(object, "ptp_auth_spp", s.ptp_auth_spp);
        cJSON_AddNumberToObject(object, "ptp_auth_active_key_id", s.ptp_auth_active_key_id);
        // Shown on the page like the NTP keys: the followers need them
        add_ntp_keys(cJSON_AddArrayToObject(object, "ptp_keys"), s.ptp_keys, s.ptp_key_count);
        // "radius" and "web_login" (objects); the shared secrets only with_secrets, else "secret_set"
        auth_settings_to_json(object, s.radius, s.web_login, with_secrets);
    }

    bool json_string(cJSON *root, const char *name, char *out, size_t size, char *err, size_t err_size)
    {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
        if (item == nullptr)
            return true; // not sent: keep
        if (!cJSON_IsString(item) || item->valuestring == nullptr || strlen(item->valuestring) >= size)
        {
            snprintf(err, err_size, "Field %s: text of at most %u characters expected", name, static_cast<unsigned>(size - 1));
            return false;
        }
        snprintf(out, size, "%s", item->valuestring);
        return true;
    }

    bool json_bool(cJSON *root, const char *name, bool &out, char *err, size_t err_size)
    {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
        if (item == nullptr)
            return true;
        if (!cJSON_IsBool(item))
        {
            snprintf(err, err_size, "Field %s: true or false expected", name);
            return false;
        }
        out = cJSON_IsTrue(item);
        return true;
    }

    template <typename T>
    bool json_int(cJSON *root, const char *name, T &out, long min_value, long max_value, char *err, size_t err_size)
    {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
        if (item == nullptr)
            return true;
        const double value = cJSON_IsNumber(item) ? item->valuedouble : -1e30;
        // The range first: converting a double outside the range of long (1e300, or inf from 1e999) is undefined
        if (!cJSON_IsNumber(item) || !(value >= min_value && value <= max_value) || value != static_cast<double>(static_cast<long>(value)))
        {
            snprintf(err, err_size, "Field %s: whole number from %ld to %ld expected", name, min_value, max_value);
            return false;
        }
        out = static_cast<T>(static_cast<long>(value));
        return true;
    }

    // Builds a candidate from the running settings and the fields of the request
    // "mqtt_uri" of firmware up to blob version 12 (mqtt:// or mqtts://, host and port): into broker, port and TLS.
    // Fields "mqtt_broker", "mqtt_port" and "mqtt_tls" that are sent as well replace these values.
    bool json_mqtt_uri(cJSON *root, web_settings_t &s, char *err, size_t err_size)
    {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "mqtt_uri");
        if (item == nullptr)
            return true;
        if (!cJSON_IsString(item) || strlen(item->valuestring) >= WEB_MQTT_URI_SIZE)
        {
            snprintf(err, err_size, "Field mqtt_uri: text of at most %u characters expected", static_cast<unsigned>(WEB_MQTT_URI_SIZE - 1));
            return false;
        }
        if (item->valuestring[0] == '\0')
        {
            memset(s.mqtt_broker, 0, sizeof(s.mqtt_broker));
            s.mqtt_port = 0;
            s.mqtt_tls = false;
            return true;
        }
        if (!web_mqtt_split_uri(item->valuestring, s))
        {
            snprintf(err, err_size, "Field mqtt_uri: mqtt://host[:port] or mqtts://host[:port] expected (or use mqtt_broker)");
            return false;
        }
        return true;
    }

    // Field checks of a complete set and, with a CA certificate of the broker, whether mbedTLS reads it
    bool settings_valid(const web_settings_t &s, char *err, size_t err_size)
    {
        if (!web_settings_validate(s, err, err_size))
            return false;
        if (s.mqtt_ca_pem[0] == '\0')
            return true;
        mbedtls_x509_crt crt;
        mbedtls_x509_crt_init(&crt);
        const int result = mbedtls_x509_crt_parse(&crt, reinterpret_cast<const unsigned char *>(s.mqtt_ca_pem), strlen(s.mqtt_ca_pem) + 1);
        mbedtls_x509_crt_free(&crt);
        if (result != 0)
        {
            snprintf(err, err_size, "MQTT CA certificate: not a valid X.509 certificate in PEM (mbedTLS -0x%04x)",
                     static_cast<unsigned>(result < 0 ? -result : result));
            return false;
        }
        return true;
    }

    bool settings_from_json(cJSON *root, const web_settings_t &base, web_settings_t &s, char *err, size_t err_size)
    {
        s = base;
        bool ok = json_string(root, "fqdn", s.fqdn, sizeof(s.fqdn), err, err_size) &&
                  json_bool(root, "ipv4_dhcp", s.ipv4_dhcp, err, err_size) &&
                  json_string(root, "ipv4_address", s.ipv4_address, sizeof(s.ipv4_address), err, err_size) &&
                  json_int(root, "ipv4_prefix", s.ipv4_prefix, 0, 32, err, err_size) &&
                  json_string(root, "ipv4_gateway", s.ipv4_gateway, sizeof(s.ipv4_gateway), err, err_size) &&
                  json_bool(root, "ipv6_slaac", s.ipv6_slaac, err, err_size) &&
                  json_string(root, "ipv6_address", s.ipv6_address, sizeof(s.ipv6_address), err, err_size) &&
                  json_int(root, "ipv6_prefix", s.ipv6_prefix, 0, 128, err, err_size) &&
                  json_string(root, "ipv6_gateway", s.ipv6_gateway, sizeof(s.ipv6_gateway), err, err_size) &&
                  json_int(root, "ntp_client_rate_limit", s.ntp_client_rate_limit, 0, WEB_NTP_RATE_LIMIT_MAX, err, err_size) &&
                  json_int(root, "gnss_tx_pin", s.gnss_tx_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "gnss_rx_pin", s.gnss_rx_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "gnss_pps_pin", s.gnss_pps_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "gnss_baud", s.gnss_baud, 0, 921600, err, err_size) &&
                  json_int(root, "ptp_loopback_pin", s.ptp_loopback_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "pps_holdover", s.pps_holdover_s, 0, WEB_PPS_HOLDOVER_MAX_S, err, err_size) &&
                  json_int(root, "pps_lost_stratum", s.pps_lost_stratum, 2, 16, err, err_size) &&
                  json_bool(root, "pps_lost_serve", s.pps_lost_serve, err, err_size) &&
                  json_int(root, "pps_lost_serve_min", s.pps_lost_serve_min, 0, WEB_PPS_LOST_SERVE_MAX_MIN, err, err_size) &&
                  json_int(root, "pps_dispersion_ppm", s.pps_dispersion_ppm, 1, WEB_PPS_DISPERSION_MAX_PPM, err, err_size) &&
                  json_int(root, "gnss_min_fix_age", s.gnss_min_fix_age_s, 0, WEB_GNSS_MIN_FIX_AGE_MAX_S, err, err_size) &&
                  json_int(root, "gnss_min_satellites", s.gnss_min_satellites, 0, WEB_GNSS_MIN_SATELLITES_MAX, err, err_size) &&
                  json_bool(root, "lcd_enabled", s.lcd_enabled, err, err_size) &&
                  json_string(root, "lcd_title", s.lcd_title, sizeof(s.lcd_title), err, err_size) &&
                  json_bool(root, "lcd_24_hour", s.lcd_24_hour, err, err_size) &&
                  json_bool(root, "lcd_pad_hour", s.lcd_pad_hour, err, err_size) &&
                  json_bool(root, "lcd_show_time_zone", s.lcd_show_time_zone, err, err_size) &&
                  json_bool(root, "button_enabled", s.button_enabled, err, err_size) &&
                  json_int(root, "button_pin", s.button_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_string(root, "time_zone", s.time_zone, sizeof(s.time_zone), err, err_size) &&
                  json_int(root, "led_brightness", s.led_brightness_percent, 0, 100, err, err_size) &&
                  json_int(root, "led_red_pin", s.led_red_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "led_green_pin", s.led_green_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "led_blue_pin", s.led_blue_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "led_ws2812_pin", s.led_ws2812_pin, -1, WEB_GPIO_MAX, err, err_size) &&
                  json_bool(root, "mqtt_enabled", s.mqtt_enabled, err, err_size) &&
                  json_mqtt_uri(root, s, err, err_size) &&
                  json_string(root, "mqtt_broker", s.mqtt_broker, sizeof(s.mqtt_broker), err, err_size) &&
                  json_int(root, "mqtt_port", s.mqtt_port, 0, 65535, err, err_size) &&
                  json_bool(root, "mqtt_tls", s.mqtt_tls, err, err_size) &&
                  json_string(root, "mqtt_ca_pem", s.mqtt_ca_pem, sizeof(s.mqtt_ca_pem), err, err_size) &&
                  json_string(root, "mqtt_username", s.mqtt_username, sizeof(s.mqtt_username), err, err_size) &&
                  json_string(root, "mqtt_topic", s.mqtt_topic, sizeof(s.mqtt_topic), err, err_size) &&
                  json_int(root, "mqtt_qos", s.mqtt_qos, 0, 2, err, err_size) &&
                  json_bool(root, "mqtt_retain", s.mqtt_retain, err, err_size) &&
                  json_int(root, "mqtt_report_period", s.mqtt_report_period_s, 30, 86400, err, err_size) &&
                  json_bool(root, "mqtt_client_reporting", s.mqtt_client_reporting, err, err_size) &&
                  json_bool(root, "mqtt_memory_reporting", s.mqtt_memory_reporting, err, err_size) &&
                  json_bool(root, "mqtt_historical_reporting", s.mqtt_historical_reporting, err, err_size) &&
                  json_bool(root, "mqtt_distinguish_auth", s.mqtt_distinguish_auth, err, err_size) &&
                  json_int(root, "mqtt_tf_client_limit", s.mqtt_tf_client_limit, WEB_MQTT_TF_CLIENT_LIMIT_MIN, WEB_MQTT_TF_CLIENT_LIMIT_MAX, err, err_size) &&
                  json_int(root, "tf_cmd_pin", s.tf_cmd_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "tf_clk_pin", s.tf_clk_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "tf_d0_pin", s.tf_d0_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "tf_d1_pin", s.tf_d1_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "tf_d2_pin", s.tf_d2_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_int(root, "tf_d3_pin", s.tf_d3_pin, 0, WEB_GPIO_MAX, err, err_size) &&
                  json_bool(root, "ntp_auth_enabled", s.ntp_auth_enabled, err, err_size) &&
                  json_bool(root, "ntp_auth_required", s.ntp_auth_required, err, err_size) &&
                  json_bool(root, "ote_enabled", s.ote_enabled, err, err_size) &&
                  json_bool(root, "ptp_l2_enabled", s.ptp_l2_enabled, err, err_size) &&
                  json_bool(root, "ptp_udp4_enabled", s.ptp_udp4_enabled, err, err_size) &&
                  json_bool(root, "ptp_udp6_enabled", s.ptp_udp6_enabled, err, err_size) &&
                  json_int(root, "ptp_domain", s.ptp_domain, 0, WEB_PTP_DOMAIN_MAX, err, err_size) &&
                  json_int(root, "ptp_priority1", s.ptp_priority1, 0, 255, err, err_size) &&
                  json_int(root, "ptp_priority2", s.ptp_priority2, 0, 255, err, err_size) &&
                  json_int(root, "ptp_log_sync_interval", s.ptp_log_sync_interval, WEB_PTP_LOG_SYNC_MIN, WEB_PTP_LOG_SYNC_MAX, err, err_size) &&
                  json_int(root, "ptp_log_announce_interval", s.ptp_log_announce_interval, WEB_PTP_LOG_ANNOUNCE_MIN, WEB_PTP_LOG_ANNOUNCE_MAX, err, err_size) &&
                  json_int(root, "ptp_log_min_delay_req_interval", s.ptp_log_min_delay_req_interval, WEB_PTP_LOG_DELAY_REQ_MIN,
                           WEB_PTP_LOG_DELAY_REQ_MAX, err, err_size) &&
                  json_bool(root, "ptp_master_selection", s.ptp_master_selection, err, err_size) &&
                  json_int(root, "ptp_clock_accuracy", s.ptp_clock_accuracy, 0x20, 0xFE, err, err_size) &&
                  json_int(root, "ptp_follower_timeout", s.ptp_follower_timeout_s, WEB_PTP_FOLLOWER_TIMEOUT_MIN_S, WEB_PTP_FOLLOWER_TIMEOUT_MAX_S, err, err_size) &&
                  json_int(root, "ptp_delay_req_rate_limit", s.ptp_delay_req_rate_limit, 0, WEB_PTP_DELAY_REQ_RATE_MAX, err, err_size) &&
                  json_int(root, "ptp_utc_offset", s.ptp_utc_offset_s, 0, WEB_PTP_UTC_OFFSET_MAX_S, err, err_size) &&
                  json_int(root, "ptp_ingress_latency_ns", s.ptp_ingress_latency_ns, -WEB_PTP_LATENCY_MAX_NS, WEB_PTP_LATENCY_MAX_NS, err, err_size) &&
                  json_int(root, "ptp_egress_latency_ns", s.ptp_egress_latency_ns, -WEB_PTP_LATENCY_MAX_NS, WEB_PTP_LATENCY_MAX_NS, err, err_size) &&
                  json_bool(root, "ptp_auth_enabled", s.ptp_auth_enabled, err, err_size) &&
                  json_bool(root, "ptp_auth_required", s.ptp_auth_required, err, err_size) &&
                  json_bool(root, "ptp_auth_mutable", s.ptp_auth_mutable, err, err_size) &&
                  json_int(root, "ptp_auth_spp", s.ptp_auth_spp, 0, 255, err, err_size) &&
                  json_int(root, "ptp_auth_active_key_id", s.ptp_auth_active_key_id, 1, 65535, err, err_size);
        if (!ok)
            return false;

        // MAC: "" or the hardware MAC = the hardware MAC (stored as ""), otherwise normalised to lower case with ':'
        char mac[WEB_MAC_TEXT_SIZE * 2] = "";
        bool mac_sent = cJSON_GetObjectItemCaseSensitive(root, "mac_address") != nullptr;
        if (!json_string(root, "mac_address", mac, sizeof(mac), err, err_size))
            return false;
        if (mac_sent)
        {
            char hardware[WEB_MAC_TEXT_SIZE];
            char normalised[WEB_MAC_TEXT_SIZE];
            if (mac[0] == '\0')
                s.mac_address[0] = '\0';
            else if (!web_normalise_mac(mac, normalised))
            {
                snprintf(err, err_size, "MAC address: xx:xx:xx:xx:xx:xx (hexadecimal) expected");
                return false;
            }
            else if (web_hardware_mac(hardware) && strcmp(hardware, normalised) == 0)
                s.mac_address[0] = '\0';
            else
                snprintf(s.mac_address, sizeof(s.mac_address), "%s", normalised);
        }

        cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "ip_mode");
        if (mode != nullptr)
        {
            const char *text = cJSON_IsString(mode) ? mode->valuestring : nullptr;
            if (text != nullptr && strcmp(text, "dual") == 0)
                s.ip_mode = web_ip_mode_t::dual;
            else if (text != nullptr && strcmp(text, "ipv4") == 0)
                s.ip_mode = web_ip_mode_t::ipv4;
            else if (text != nullptr && strcmp(text, "ipv6") == 0)
                s.ip_mode = web_ip_mode_t::ipv6;
            else
            {
                snprintf(err, err_size, "Field ip_mode: dual, ipv4 or ipv6 expected");
                return false;
            }
        }

        cJSON *lcd_address = cJSON_GetObjectItemCaseSensitive(root, "lcd_address");
        if (lcd_address != nullptr)
        {
            const char *text = cJSON_IsString(lcd_address) ? lcd_address->valuestring : nullptr;
            size_t index = 0;
            while (index < sizeof(s_lcd_address_names) / sizeof(s_lcd_address_names[0]) &&
                   (text == nullptr || strcmp(text, s_lcd_address_names[index]) != 0))
                ++index;
            if (index == sizeof(s_lcd_address_names) / sizeof(s_lcd_address_names[0]))
            {
                snprintf(err, err_size, "Field lcd_address: both, ipv4, ipv6, status or none expected");
                return false;
            }
            s.lcd_address = static_cast<web_lcd_address_t>(index);
        }

        cJSON *protocol = cJSON_GetObjectItemCaseSensitive(root, "gnss_protocol");
        if (protocol != nullptr)
        {
            if (cJSON_IsString(protocol) && strcmp(protocol->valuestring, "ubx") == 0)
                s.gnss_ublox = true;
            else if (cJSON_IsString(protocol) && strcmp(protocol->valuestring, "nmea") == 0)
                s.gnss_ublox = false;
            else
            {
                snprintf(err, err_size, "Field gnss_protocol: ubx or nmea expected");
                return false;
            }
        }

        cJSON *colours = cJSON_GetObjectItemCaseSensitive(root, "led_colors");
        if (colours != nullptr)
        {
            if (!cJSON_IsObject(colours))
            {
                snprintf(err, err_size, "Field led_colors: object expected");
                return false;
            }
            for (size_t i = 0; i < WEB_LED_STATE_COUNT; ++i)
            {
                cJSON *colour = cJSON_GetObjectItemCaseSensitive(colours, s_led_state_names[i]);
                if (colour == nullptr)
                    continue;
                const char *text = cJSON_IsString(colour) ? colour->valuestring : nullptr;
                bool valid = text != nullptr && text[0] == '#' && strlen(text) == 7;
                for (size_t k = 1; valid && k < 7; ++k)
                    valid = isxdigit(static_cast<unsigned char>(text[k])) != 0;
                if (!valid)
                {
                    snprintf(err, err_size, "LED colour %s: #RRGGBB expected", s_led_state_names[i]);
                    return false;
                }
                s.led_rgb[i] = static_cast<uint32_t>(strtoul(text + 1, nullptr, 16));
            }
        }

        cJSON *led = cJSON_GetObjectItemCaseSensitive(root, "led_type");
        if (led != nullptr)
        {
            if (cJSON_IsString(led) && strcmp(led->valuestring, "none") == 0)
                s.led_type = web_led_type_t::none;
            else if (cJSON_IsString(led) && strcmp(led->valuestring, "ky016") == 0)
                s.led_type = web_led_type_t::ky016;
            else if (cJSON_IsString(led) && strcmp(led->valuestring, "ws2812") == 0)
                s.led_type = web_led_type_t::ws2812;
            else
            {
                snprintf(err, err_size, "Field led_type: none, ky016 or ws2812 expected");
                return false;
            }
        }

        cJSON *dns = cJSON_GetObjectItemCaseSensitive(root, "dns");
        if (dns != nullptr)
        {
            if (!cJSON_IsArray(dns) || cJSON_GetArraySize(dns) > static_cast<int>(WEB_DNS_SERVER_COUNT))
            {
                snprintf(err, err_size, "At most %u DNS servers", static_cast<unsigned>(WEB_DNS_SERVER_COUNT));
                return false;
            }
            memset(s.dns, 0, sizeof(s.dns));
            size_t index = 0;
            cJSON *item = nullptr;
            cJSON_ArrayForEach(item, dns)
            {
                if (!cJSON_IsString(item) || strlen(item->valuestring) >= WEB_IPV6_TEXT_SIZE)
                {
                    snprintf(err, err_size, "DNS server %u is not valid", static_cast<unsigned>(index + 1));
                    return false;
                }
                snprintf(s.dns[index++], WEB_IPV6_TEXT_SIZE, "%s", item->valuestring);
            }
        }

        // Secrets: an empty field keeps the current value, a separate flag clears it
        char secret[WEB_MQTT_CREDENTIAL_SIZE] = "";
        const secret_wipe_t wipe_secret(secret, sizeof(secret));
        bool clear = false;
        if (!json_string(root, "mqtt_password", secret, sizeof(secret), err, err_size) ||
            !json_bool(root, "mqtt_password_clear", clear, err, err_size))
            return false;
        if (clear)
            memset(s.mqtt_password, 0, sizeof(s.mqtt_password));
        else if (secret[0] != '\0')
            snprintf(s.mqtt_password, sizeof(s.mqtt_password), "%s", secret);

        // NTP and PTP keys
        bool present = false;
        if (!json_keys(root, "ntp_keys", "NTP", s.ntp_keys, WEB_NTP_MAX_KEYS, s.ntp_key_count, present, err, err_size))
            return false;
        if (present)
            s.ntp_key_override = true;
        if (!json_keys(root, "ptp_keys", "PTP", s.ptp_keys, WEB_PTP_MAX_KEYS, s.ptp_key_count, present, err, err_size))
            return false;
        // The logins: an empty or missing shared secret keeps the one of base (the page never gets it; a configuration
        // file without it is read onto the defaults, so the secret is then empty)
        return auth_settings_from_json(root, s.radius, s.web_login, true, err, err_size);
    }

    // ---- Restart and network confirmation ----
    void restart_task(void *parameter)
    {
        vTaskDelay(pdMS_TO_TICKS(1500)); // let the response reach the browser
        app_controlled_restart(static_cast<const char *>(parameter));
        vTaskDelete(nullptr);
    }

    void schedule_restart(const char *reason)
    {
        if (xTaskCreatePinnedToCore(restart_task, "web_restart", 4096, const_cast<char *>(reason), TASK_PRIORITY, nullptr, TASK_CORE) != pdPASS)
            app_controlled_restart(reason);
    }

    // Server task: the confirmation time is over
    void network_timeout_work(void *)
    {
        if (s_pending == nullptr || !s_pending->active || esp_timer_get_time() < s_pending->deadline_us)
            return;
        s_pending->active = false;
        if (s_pending->restart_on_timeout)
        {
            ESP_LOGW(TAG, "Network settings were not confirmed within 120 s: restarting with the saved settings");
            schedule_restart("web_admin_network_not_confirmed");
            return;
        }
        ESP_LOGW(TAG, "Network settings were not confirmed within 120 s: the previous settings are restored");
        // About 5.5 kB each: on the heap, not on the server task stack
        struct sets_t
        {
            web_settings_t running, restored;
        };
        sets_t *sets = big_new<sets_t>();
        if (sets == nullptr)
        {
            ESP_LOGE(TAG, "Network settings could not be restored (out of memory): restarting with the saved settings");
            schedule_restart("web_admin_network_not_confirmed");
            return;
        }
        web_settings_t &running = sets->running;
        web_settings_t &restored = sets->restored;
        web_settings_get_running(running);
        restored = running;
        // only the network part returns to the previous values
        restored.ipv4_dhcp = s_pending->previous.ipv4_dhcp;
        memcpy(restored.ipv4_address, s_pending->previous.ipv4_address, sizeof(restored.ipv4_address));
        restored.ipv4_prefix = s_pending->previous.ipv4_prefix;
        memcpy(restored.ipv4_gateway, s_pending->previous.ipv4_gateway, sizeof(restored.ipv4_gateway));
        restored.ipv6_slaac = s_pending->previous.ipv6_slaac;
        memcpy(restored.ipv6_address, s_pending->previous.ipv6_address, sizeof(restored.ipv6_address));
        restored.ipv6_prefix = s_pending->previous.ipv6_prefix;
        memcpy(restored.ipv6_gateway, s_pending->previous.ipv6_gateway, sizeof(restored.ipv6_gateway));
        memcpy(restored.dns, s_pending->previous.dns, sizeof(restored.dns));
        web_net_apply(app_eth_netif(), restored, &running);
        web_settings_set_running(restored);
        radius_use_settings(restored, false);
        big_delete(sets); // zeroed: no secrets left on the heap
        app_network_settings_changed();
    }

    void confirm_timer_callback(void *)
    {
        if (s_server != nullptr)
            httpd_queue_work(s_server, network_timeout_work, nullptr);
    }

    void start_network_confirmation(const web_settings_t &previous, const web_settings_t &applied, bool restart_on_timeout)
    {
        s_pending->active = true;
        s_pending->restart_on_timeout = restart_on_timeout;
        s_pending->deadline_us = esp_timer_get_time() + NETWORK_CONFIRM_TIMEOUT_US;
        s_pending->previous = previous;
        s_pending->applied = applied;
        esp_timer_stop(s_confirm_timer);
        esp_timer_start_once(s_confirm_timer, NETWORK_CONFIRM_TIMEOUT_US + 100000LL);
    }

    void add_confirm_info(cJSON *object)
    {
        cJSON *pending = cJSON_AddObjectToObject(object, "network_pending");
        const bool active = s_pending != nullptr && s_pending->active;
        cJSON_AddBoolToObject(pending, "active", active);
        if (!active)
            return;
        const int64_t left_us = s_pending->deadline_us - esp_timer_get_time();
        cJSON_AddNumberToObject(pending, "seconds_left", left_us > 0 ? static_cast<double>(left_us / 1000000LL) : 0.0);
        cJSON *urls = cJSON_AddArrayToObject(pending, "urls");
        char url[80];
        if (s_pending->applied.ip_mode != web_ip_mode_t::ipv6 && !s_pending->applied.ipv4_dhcp)
        {
            snprintf(url, sizeof(url), "https://%s/", s_pending->applied.ipv4_address);
            json_array_add(urls, cJSON_CreateString(url));
        }
        if (s_pending->applied.ip_mode != web_ip_mode_t::ipv4 && s_pending->applied.ipv6_address[0] != '\0')
        {
            snprintf(url, sizeof(url), "https://[%s]/", s_pending->applied.ipv6_address);
            json_array_add(urls, cJSON_CreateString(url));
        }
    }

    // ---- Handlers ----
    esp_err_t handle_index(httpd_req_t *req) { return send_static(req, "text/html; charset=utf-8", index_html_start, index_html_end); }
    esp_err_t handle_js(httpd_req_t *req) { return send_static(req, "text/javascript; charset=utf-8", app_js_start, app_js_end); }
    esp_err_t handle_css(httpd_req_t *req) { return send_static(req, "text/css; charset=utf-8", app_css_start, app_css_end); }
    // German texts of the page (English is the source text in index.html and app.js)
    esp_err_t handle_i18n(httpd_req_t *req) { return send_static(req, "text/javascript; charset=utf-8", i18n_js_start, i18n_js_end); }

    // Binary file (EMBED_FILES, no NUL appended), may be cached by the browser for a day
    esp_err_t handle_favicon(httpd_req_t *req)
    {
        set_security_headers(req, "max-age=86400");
        httpd_resp_set_type(req, "image/x-icon");
        return httpd_resp_send(req, favicon_ico_start, favicon_ico_end - favicon_ico_start);
    }

    esp_err_t handle_not_found(httpd_req_t *req, httpd_err_code_t)
    {
        cjson_mem_watch_begin(); // as dispatch() does for the routes
        return send_error(req, "404 Not Found", "Not found");
    }

    // ---- RADIUS: requests that wait for the radius task (auth/radius_task.h) ----
    // The handler hands the request over to the async API of esp_http_server and returns at once, so the server task
    // goes on with the other connections (a request that waits keeps its socket: the LRU purge passes it over); the
    // outcome comes back to the server task with httpd_queue_work, where the answer is sent (web_auth is only used in
    // the server task).
    struct radius_wait_t
    {
        enum class kind_t : uint8_t
        {
            test,
            login,
        };
        kind_t kind = kind_t::test;
        httpd_req_t *req = nullptr; // the async copy of the request
        radius_outcome_t outcome{};
        // A login: what it needs after the answer
        struct sockaddr_storage peer{};
        char user[RADIUS_USER_MAX + 1] = "";
        char password[RADIUS_PASSWORD_MAX + 1] = ""; // for the local password when no RADIUS server answers
        bool local_fallback = false; // the user is the local one and the local password may be checked without an answer
    };

    void radius_login_finish(radius_wait_t &w);

    // The sockets of the requests that wait for RADIUS. close_sessions_work() must not close them: esp_http_server would
    // free the session (its slot and TLS context) while the async copy of the request still points to it, and the late
    // answer would go to freed memory or to the next connection in that slot. Such a socket is closed after its answer.
    struct async_socket_t
    {
        std::atomic<int> fd{-1};
        std::atomic<bool> close_after{false};
    };
    async_socket_t s_async_sockets[MAX_SOCKETS];

    void async_socket_add(int fd)
    {
        for (async_socket_t &slot : s_async_sockets)
        {
            int expected = -1;
            if (slot.fd.compare_exchange_strong(expected, fd))
            {
                slot.close_after = false;
                return;
            }
        }
    }

    // Returns whether the socket was to be closed meanwhile
    bool async_socket_remove(int fd)
    {
        for (async_socket_t &slot : s_async_sockets)
            if (slot.fd.load() == fd)
            {
                const bool close = slot.close_after.exchange(false);
                slot.fd = -1;
                return close;
            }
        return false;
    }

    // In the server task: marks the socket to be closed after its answer; false if no request waits on it
    bool async_socket_close_later(int fd)
    {
        for (async_socket_t &slot : s_async_sockets)
            if (slot.fd.load() == fd)
            {
                slot.close_after = true;
                return true;
            }
        return false;
    }

    // Ends the async request (any task) and closes its socket if close_sessions_work() passed it over
    void radius_complete(httpd_req_t *req)
    {
        const int fd = httpd_req_to_sockfd(req);
        const bool close = async_socket_remove(fd);
        httpd_req_async_handler_complete(req);
        if (close && s_server != nullptr)
            httpd_sess_trigger_close(s_server, fd);
    }

    // The settings in use for the radius task: started once a login method uses RADIUS (or start: the test of the
    // page), then every change is handed to it
    void radius_use_settings(const web_settings_t &s, bool start)
    {
        char host[WEB_HOSTNAME_MAX_LEN + 1];
        web_settings_hostname(s, host, sizeof(host));
        if ((start || s.web_login.radius) && !radius_task_running() && !radius_task_start(s.radius, host))
            ESP_LOGE(TAG, "RADIUS: the client task could not be started (no memory)");
        radius_task_apply(s.radius, host);
    }

    void radius_test_finish(radius_wait_t &w)
    {
        const radius_outcome_t &o = w.outcome;
        cJSON *root = cJSON_CreateObject();
        static const char *const NAMES[] = {"accept", "reject", "low_privilege", "missing_attribute", "no_answer", "busy"};
        cJSON_AddStringToObject(root, "result", NAMES[static_cast<size_t>(o.result)]);
        cJSON_AddStringToObject(root, "text", radius_result_text(o.result));
        if (o.result != radius_result_t::no_answer && o.result != radius_result_t::busy)
        {
            cJSON_AddNumberToObject(root, "server", o.server + 1);
            cJSON_AddNumberToObject(root, "rtt_ms", o.rtt_ms);
            cJSON_AddBoolToObject(root, "challenge", o.challenge);
            cJSON_AddStringToObject(root, "summary", o.summary);
            if (o.result != radius_result_t::reject)
                cJSON_AddNumberToObject(root, "privilege", o.privilege);
        }
        send_json(w.req, "200 OK", root);
    }

    // In the server task
    void radius_finish(void *argument)
    {
        cjson_mem_watch_begin(); // its answer is built here, not in the request that began the wait (dispatch())
        radius_wait_t *w = static_cast<radius_wait_t *>(argument);
        switch (w->kind)
        {
        case radius_wait_t::kind_t::test:
            radius_test_finish(*w);
            break;
        case radius_wait_t::kind_t::login:
            radius_login_finish(*w);
            break;
        }
        radius_complete(w->req);
        big_delete(w); // zeroed: the password of a login
    }

    // In the radius task
    void radius_done(void *context, uint32_t, const radius_outcome_t &outcome)
    {
        radius_wait_t *w = static_cast<radius_wait_t *>(context);
        w->outcome = outcome;
        if (s_server == nullptr || httpd_queue_work(s_server, radius_finish, w) != ESP_OK)
        {
            ESP_LOGW(TAG, "RADIUS: the answer could not be handed to the web server");
            radius_complete(w->req);
            big_delete(w); // zeroed: the password of a login
        }
    }

    // Submits a RADIUS login for the request; the answer is sent by radius_finish. On ESP_OK the request belongs to the
    // async API (the handler returns ESP_OK and sends nothing); otherwise an error was sent.
    esp_err_t radius_begin(httpd_req_t *req, radius_wait_t *w, radius_login_t &login)
    {
        httpd_req_t *copy = nullptr;
        if (httpd_req_async_handler_begin(req, &copy) != ESP_OK)
        {
            mbedtls_platform_zeroize(login.password, sizeof(login.password));
            big_delete(w); // zeroed: the password of a login
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        w->req = copy;
        async_socket_add(httpd_req_to_sockfd(copy));
        if (radius_submit(login, radius_done, w) == 0)
        {
            send_error(copy, "503 Service Unavailable", "A login from your address is still being checked, or too many at once: try again");
            radius_complete(copy);
            big_delete(w); // zeroed: the password of a login
        }
        return ESP_OK;
    }

    void to_mapped(const struct sockaddr_storage &peer, uint8_t out[16])
    {
        memset(out, 0, 16);
        if (peer.ss_family == AF_INET)
        {
            out[10] = 0xFF;
            out[11] = 0xFF;
            memcpy(out + 12, &reinterpret_cast<const sockaddr_in *>(&peer)->sin_addr, 4);
        }
        else if (peer.ss_family == AF_INET6)
            memcpy(out, &reinterpret_cast<const sockaddr_in6 *>(&peer)->sin6_addr, 16);
    }

    // The test of Security: a login with the RADIUS settings of the form (also before Apply; an empty secret keeps the
    // one in use). Not counted for the login throttling (the page is logged in). Starts the radius task if needed.
    esp_err_t handle_radius_test(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        struct sockaddr_storage peer{};
        if (!peer_address(req, peer, false))
            return send_error(req, "400 Bad Request", "No peer address");
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        struct parts_t
        {
            web_settings_t running;
            radius_settings_t radius;
            web_login_settings_t web_login;
            radius_login_t login;
        };
        parts_t *p = big_new<parts_t>(); // about 7 kB: not on the server task stack
        if (p == nullptr)
        {
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(p->running);
        p->radius = p->running.radius;
        char err[160] = "";
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
        const cJSON *password = cJSON_GetObjectItemCaseSensitive(root, "password");
        bool ok = auth_settings_from_json(root, p->radius, p->web_login, true, err, sizeof(err)) &&
                  radius_settings_validate(p->radius, true, err, sizeof(err));
        if (ok && (!cJSON_IsString(user) || !radius_user_valid(user->valuestring, strlen(user->valuestring))))
        {
            snprintf(err, sizeof(err), "User name: 1 to %u characters, no control characters", static_cast<unsigned>(RADIUS_USER_MAX));
            ok = false;
        }
        if (ok && (!cJSON_IsString(password) || !radius_password_valid(password->valuestring, strlen(password->valuestring))))
        {
            snprintf(err, sizeof(err), "Password: 1 to %u characters", static_cast<unsigned>(RADIUS_PASSWORD_MAX));
            ok = false;
        }
        if (ok)
        {
            snprintf(p->login.user, sizeof(p->login.user), "%s", user->valuestring);
            snprintf(p->login.password, sizeof(p->login.password), "%s", password->valuestring);
        }
        cJSON_Delete(root);
        radius_wait_t *w = ok ? big_new<radius_wait_t>() : nullptr;
        if (!ok || w == nullptr)
        {
            big_delete(p); // zeroed: the secrets of the form
            return ok ? send_error(req, "503 Service Unavailable", "Out of memory") : send_error(req, "400 Bad Request", err);
        }
        radius_use_settings(p->running, true);
        to_mapped(peer, p->login.source);
        snprintf(p->login.nas_port_id, sizeof(p->login.nas_port_id), "https");
        p->login.test = true;
        p->login.settings = &p->radius; // copied by radius_submit
        w->kind = radius_wait_t::kind_t::test;
        const esp_err_t result = radius_begin(req, w, p->login);
        big_delete(p); // zeroed: the secrets of the form
        return result;
    }

    // "radius_status" of /api/state
    void add_radius(cJSON *object)
    {
        radius_status_t st{};
        radius_task_status(st);
        cJSON_AddBoolToObject(object, "running", st.running);
        cJSON *servers = cJSON_AddArrayToObject(object, "servers");
        for (const radius_server_status_t &s : st.server)
        {
            cJSON *row = cJSON_CreateObject();
            cJSON_AddBoolToObject(row, "used", s.used);
            cJSON_AddStringToObject(row, "host", s.host);
            cJSON_AddStringToObject(row, "address", s.address);
            cJSON_AddNumberToObject(row, "port", s.port);
            cJSON_AddBoolToObject(row, "dead", s.dead);
            cJSON_AddNumberToObject(row, "dead_for_s", s.dead_for_s);
            cJSON_AddNumberToObject(row, "last_answer_s", static_cast<double>(s.last_answer_ago_s));
            cJSON_AddNumberToObject(row, "rtt_ms", s.last_rtt_ms);
            cJSON_AddNumberToObject(row, "requests", s.requests);
            cJSON_AddNumberToObject(row, "accepts", s.accepts);
            cJSON_AddNumberToObject(row, "rejects", s.rejects);
            cJSON_AddNumberToObject(row, "timeouts", s.timeouts);
            cJSON_AddNumberToObject(row, "dropped", s.dropped);
            json_array_add(servers, row);
        }
        cJSON_AddNumberToObject(object, "accepted", st.accepted);
        cJSON_AddNumberToObject(object, "rejected", st.rejected);
        cJSON_AddNumberToObject(object, "refused", st.low_privilege);
        cJSON_AddNumberToObject(object, "no_answer", st.no_answer);
        cJSON_AddNumberToObject(object, "busy", st.busy);
        cJSON_AddNumberToObject(object, "active", st.active);
    }

    // The local password of the page can only be switched off in a session that RADIUS logged in: a wrong RADIUS
    // setting cannot lock the administrator out (Apply without Save is undone by a restart as well)
    // check_totp false: the import, which checks the TOTP tokens with those of its file (auth_import_totp_check())
    bool login_change_allowed(const char *token, const web_settings_t &running, const web_settings_t &candidate, char *err, size_t err_size,
                              bool check_totp = true)
    {
        bool radius = false;
        bool totp = false;
        if (running.web_login.local && !candidate.web_login.local && !(web_auth_session_login(token, nullptr, 0, radius, totp) && radius))
        {
            snprintf(err, err_size, "The local password can only be switched off in a session that was logged in by RADIUS.");
            return false;
        }
        // Whatever the settings in use say: the second factor of admin is never required without its token (a token
        // that was lost, or a state an earlier import or Apply without Save left)
        if (check_totp && candidate.web_login.totp_local && !totp_store_has(AUTH_WEB_LOCAL_USER))
        {
            snprintf(err, err_size, "Set up a TOTP token for admin first: the local login would be impossible without it.");
            return false;
        }
        return true;
    }

    // ---- TOTP: the second step of a login and new tokens (auth/totp_store.h) ----
    constexpr int64_t TOTP_PENDING_US = 120LL * 1000000LL; // the code within 2 minutes of the password
    constexpr int64_t TOTP_ENROLL_US = 600LL * 1000000LL;  // a new token is confirmed within 10 minutes
    constexpr unsigned TOTP_TRIES = 3;                     // wrong codes per password: then the password again
    constexpr size_t TOTP_PENDING_MAX = 4;
    constexpr size_t TOTP_PENDING_ID_HEX = 32;

    // A login whose password was right and that waits for its code (or for a new token: totp_enroll)
    struct totp_pending_t
    {
        bool used = false;
        char id[TOTP_PENDING_ID_HEX + 1] = "";
        uint8_t source[16] = {};
        char user[TOTP_USER_SIZE] = "";
        bool radius = false;
        bool enroll = false; // a new token: secret is its key, stored with the first right code
        uint8_t secret[TOTP_SECRET_SIZE] = {};
        unsigned tries = 0;
        int64_t expires_us = 0;
        char codes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_TEXT_SIZE] = {}; // of a new token, for the answer
    };
    totp_pending_t *s_totp_pending = nullptr; // TOTP_PENDING_MAX entries, allocated at the start (server task only)

    // A token being set up on the page (one per web session)
    struct totp_enroll_t
    {
        bool used = false;
        uint32_t session = 0;
        char user[TOTP_USER_SIZE] = "";
        uint8_t secret[TOTP_SECRET_SIZE] = {};
        int64_t expires_us = 0;
    };
    totp_enroll_t s_totp_enroll[4];

    void wipe(totp_pending_t &p)
    {
        mbedtls_platform_zeroize(&p, sizeof(p));
        p = totp_pending_t{};
    }

    totp_pending_t *pending_new(const uint8_t source[16])
    {
        if (s_totp_pending == nullptr)
            return nullptr;
        const int64_t now = esp_timer_get_time();
        totp_pending_t *slot = nullptr;
        for (size_t i = 0; i < TOTP_PENDING_MAX; ++i)
        {
            totp_pending_t &p = s_totp_pending[i];
            if (p.used && (now > p.expires_us || memcmp(p.source, source, 16) == 0))
                wipe(p); // expired, or an earlier login of the same source
            if (!p.used && slot == nullptr)
                slot = &p;
        }
        if (slot == nullptr) // all in use: the one that expires first
        {
            slot = &s_totp_pending[0];
            for (size_t i = 1; i < TOTP_PENDING_MAX; ++i)
                if (s_totp_pending[i].expires_us < slot->expires_us)
                    slot = &s_totp_pending[i];
            wipe(*slot);
        }
        slot->used = true;
        web_random_hex(slot->id, TOTP_PENDING_ID_HEX / 2);
        memcpy(slot->source, source, 16);
        slot->expires_us = now + TOTP_PENDING_US;
        return slot;
    }

    totp_pending_t *pending_find(const char *id, const uint8_t source[16])
    {
        if (s_totp_pending == nullptr || id == nullptr || strlen(id) != TOTP_PENDING_ID_HEX)
            return nullptr;
        const int64_t now = esp_timer_get_time();
        totp_pending_t *found = nullptr;
        for (size_t i = 0; i < TOTP_PENDING_MAX; ++i)
        {
            totp_pending_t &p = s_totp_pending[i];
            if (p.used && now > p.expires_us)
                wipe(p);
            if (p.used && web_constant_time_equal(reinterpret_cast<const uint8_t *>(p.id), reinterpret_cast<const uint8_t *>(id), TOTP_PENDING_ID_HEX) &&
                memcmp(p.source, source, 16) == 0 && found == nullptr)
                found = &p;
        }
        return found;
    }

    // The QR code of an otpauth URI: {"size": n, "rows": ["<hex>", ...]} (one row per line, the left module the
    // highest bit of the first hex digit, a dark module 1); error correction M, version 15 at most
    bool add_qr(cJSON *object, const char *uri)
    {
        constexpr size_t SIZE = qrcodegen_BUFFER_LEN_FOR_VERSION(15);
        struct buffers_t
        {
            uint8_t qr[SIZE];
            uint8_t temp[SIZE];
        };
        buffers_t *b = big_new<buffers_t>();
        const bool ok = b != nullptr && qrcodegen_encodeText(uri, b->temp, b->qr, qrcodegen_Ecc_MEDIUM, 1, 15, qrcodegen_Mask_AUTO, true);
        if (ok)
        {
            const int size = qrcodegen_getSize(b->qr);
            cJSON *code = cJSON_AddObjectToObject(object, "qr");
            cJSON_AddNumberToObject(code, "size", size);
            cJSON *rows = cJSON_AddArrayToObject(code, "rows");
            char row[(21 + 4 * 14 + 3) / 4 + 1];
            static constexpr char HEX[] = "0123456789abcdef";
            for (int y = 0; y < size; ++y)
            {
                int at = 0;
                for (int x = 0; x < size; x += 4)
                {
                    unsigned nibble = 0;
                    for (int bit = 0; bit < 4; ++bit)
                        nibble = (nibble << 1) | (x + bit < size && qrcodegen_getModule(b->qr, x + bit, y) ? 1u : 0u);
                    row[at++] = HEX[nibble];
                }
                row[at] = '\0';
                json_array_add(rows, cJSON_CreateString(row));
            }
        }
        big_delete(b); // zeroed: the key is in the code
        return ok;
    }

    // The key of a new token for the page: base32 (in groups of 4), the otpauth URI and its QR code
    bool add_new_token(cJSON *object, const char *user, const uint8_t secret[TOTP_SECRET_SIZE])
    {
        char host[WEB_HOSTNAME_MAX_LEN + 1];
        web_settings_hostname(web_settings_boot(), host, sizeof(host));
        char key[TOTP_BASE32_SIZE];
        char uri[TOTP_URI_SIZE];
        if (totp_base32_encode(secret, TOTP_SECRET_SIZE, key, sizeof(key)) == 0 || !totp_uri(host, user, secret, TOTP_SECRET_SIZE, uri, sizeof(uri)))
            return false;
        char grouped[TOTP_BASE32_SIZE + TOTP_BASE32_SIZE / 4];
        size_t at = 0;
        for (size_t i = 0; key[i] != '\0'; ++i)
        {
            if (i > 0 && i % 4 == 0)
                grouped[at++] = ' ';
            grouped[at++] = key[i];
        }
        grouped[at] = '\0';
        cJSON_AddStringToObject(object, "user", user);
        cJSON_AddStringToObject(object, "secret", grouped);
        cJSON_AddStringToObject(object, "uri", uri);
        const bool ok = add_qr(object, uri);
        mbedtls_platform_zeroize(key, sizeof(key));
        mbedtls_platform_zeroize(grouped, sizeof(grouped));
        mbedtls_platform_zeroize(uri, sizeof(uri));
        return ok;
    }

    // The token of the first login of a RADIUS user, stored by login_open_session()
    struct new_token_t
    {
        const char *user = nullptr;
        const uint8_t *secret = nullptr;
        uint64_t step = 0;
        const char (*codes)[TOTP_RECOVERY_TEXT_SIZE] = nullptr;
    };

    // The login is complete: the session (the throttling forgets the failures of the source), and its answer. The
    // answer is built first, with a placeholder for the CSRF token (its first member, written into the text once the
    // session exists): without memory for it no session is opened that nobody would get, the token of a first login
    // (store) is not stored, and so its recovery codes, shown only in this answer, cannot be lost (*no_memory is set:
    // the same login step can be tried again). Only then the token, the session, the cookie.
    esp_err_t login_open_session(httpd_req_t *req, const struct sockaddr_storage &peer, const char *user, bool radius, bool totp,
                                 const new_token_t *store = nullptr, bool *no_memory = nullptr)
    {
        static constexpr char CSRF_START[] = "{\"csrf\":\"";
        static constexpr size_t CSRF_AT = sizeof(CSRF_START) - 1;
        char csrf[WEB_CSRF_TOKEN_HEX_LEN + 1];
        memset(csrf, '0', WEB_CSRF_TOKEN_HEX_LEN);
        csrf[WEB_CSRF_TOKEN_HEX_LEN] = '\0';
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "csrf", csrf);
        cJSON_AddStringToObject(reply, "user", user);
        cJSON_AddBoolToObject(reply, "radius", radius);
        if (store != nullptr)
        {
            cJSON *list = cJSON_AddArrayToObject(reply, "recovery_codes");
            for (size_t i = 0; i < TOTP_RECOVERY_CODES; ++i)
                json_array_add(list, cJSON_CreateString(store->codes[i]));
        }
        char *text = print_reply(reply);
        if (text == nullptr)
        {
            if (no_memory != nullptr)
                *no_memory = true;
            return send_out_of_memory(req);
        }
        if (strncmp(text, CSRF_START, CSRF_AT) != 0 || strlen(text) < CSRF_AT + WEB_CSRF_TOKEN_HEX_LEN)
        {
            cJSON_free(text);
            return send_error(req, "500 Internal Server Error", "Session could not be created");
        }
        if (store != nullptr)
        {
            const esp_err_t err = totp_store_add(store->user, store->secret, store->step, store->codes);
            if (err != ESP_OK)
            {
                cJSON_free(text); // zeroed (sys/cjson_mem.cpp): the recovery codes
                return send_error(req, "507 Insufficient Storage",
                                  err == ESP_ERR_NO_MEM ? "All TOTP tokens are in use" : "The TOTP token could not be stored (NVS full?)");
            }
        }
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (!web_auth_create_session(token, csrf, user, radius, totp))
        {
            cJSON_free(text);
            return send_error(req, "500 Internal Server Error", "Session could not be created");
        }
        memcpy(text + CSRF_AT, csrf, WEB_CSRF_TOKEN_HEX_LEN);
        web_auth_record_success(peer);
        char cookie[WEB_SESSION_TOKEN_HEX_LEN + 80];
        snprintf(cookie, sizeof(cookie), "%s=%s; Path=/; Secure; HttpOnly; SameSite=Strict", SESSION_COOKIE, token);
        httpd_resp_set_hdr(req, "Set-Cookie", cookie);
        const esp_err_t err = send_text(req, "200 OK", text);
        cJSON_free(text); // zeroed (sys/cjson_mem.cpp): the CSRF token and the recovery codes
        mbedtls_platform_zeroize(token, sizeof(token));
        mbedtls_platform_zeroize(cookie, sizeof(cookie));
        mbedtls_platform_zeroize(csrf, sizeof(csrf));
        return err;
    }

    // Stored security data lost (NVS, see sys/record_mark.h): the answer of a refused login, the same for every case.
    // Not counted by the throttling (no secret is checked).
    constexpr char LOST_DATA_MESSAGE[] = "Stored security data of the device was lost: logins are refused. Recovery: erase NVS over the USB port (see the README)";
    // Only the saved settings, and they are not lost but could not be read at this start (web_settings_saved_unreadable):
    // erasing NVS would lose them, a restart reads them again
    constexpr char UNREAD_DATA_MESSAGE[] = "The saved settings could not be read at this start (NVS): logins are refused. Restart the device; if this stays, see the README (Lost stored security data)";

    bool settings_unread_only()
    {
        return web_settings_saved_unreadable() && !web_auth_password_lost() && !web_auth_allow_list_lost() && totp_store_lost_count() == 0;
    }

    const char *lost_message()
    {
        return settings_unread_only() ? UNREAD_DATA_MESSAGE : LOST_DATA_MESSAGE;
    }

    // NVS cannot be used at this start (sys/nvs_state.h): nothing stored can be read, so every login is refused as with
    // lost data, before any password check. Not counted by the throttling.
    constexpr char STORE_UNUSABLE_MESSAGE[] = "Stored data of the device cannot be read (NVS): logins are refused. Recovery: erase NVS over the USB port (see the README)";

    // Some stored security record was lost, or none can be read (shown without a login in /api/info)
    bool security_data_lost()
    {
        return !nvs_state_usable() || web_settings_saved_lost() || web_auth_password_lost() || web_auth_allow_list_lost() ||
               totp_store_lost_count() > 0;
    }

    esp_err_t login_lost(httpd_req_t *req, const struct sockaddr_storage &peer, const char *user, const char *what)
    {
        char address[INET6_ADDRSTRLEN];
        format_address(peer, address, sizeof(address));
        if (settings_unread_only())
            ESP_LOGW(TAG, "Web admin: login from %s (user '%s') refused: the saved settings could not be read at this start (NVS)", address, user);
        else
            ESP_LOGW(TAG, "Web admin: login from %s (user '%s') refused: %s was lost (NVS)", address, user, what);
        return send_error(req, "403 Forbidden", lost_message());
    }

    esp_err_t login_nvs_unusable(httpd_req_t *req, const struct sockaddr_storage &peer, const char *user)
    {
        char address[INET6_ADDRSTRLEN];
        format_address(peer, address, sizeof(address));
        ESP_LOGW(TAG, "Web admin: login from %s (user '%s') refused: NVS cannot be used (%s)", address, user, esp_err_to_name(nvs_state_error()));
        return send_error(req, "403 Forbidden", STORE_UNUSABLE_MESSAGE);
    }

    // A login that passed its first check (the password): the second factor when the settings ask for one, else the
    // session. The throttling forgets the failures of the source only when the whole login is done.
    esp_err_t login_succeeded(httpd_req_t *req, const struct sockaddr_storage &peer, const char *user, bool radius)
    {
        web_settings_t *running = big_new<web_settings_t>();
        if (running == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        web_settings_get_running(*running);
        const web_login_settings_t methods = running->web_login;
        big_delete(running);
        // Asked after the first factor: whose token was lost is not told to whoever tries a name
        if (totp_store_lost(user))
            return login_lost(req, peer, user, "the TOTP token of this user");
        const bool required = radius ? methods.totp_radius : methods.totp_local;
        if (!required)
            return login_open_session(req, peer, user, radius, false);
        const bool has_token = totp_store_has(user);
        if (!has_token && !(radius && methods.totp_enroll))
        {
            web_auth_record_failed_check(peer);
            char address[INET6_ADDRSTRLEN];
            format_address(peer, address, sizeof(address));
            ESP_LOGW(TAG, "Web admin: login of '%s' from %s refused: no TOTP token for this user", user, address);
            return send_error(req, "401 Unauthorized", "No TOTP token is set up for this user: ask an administrator");
        }
        uint8_t source[16];
        to_mapped(peer, source);
        totp_pending_t *p = pending_new(source);
        if (p == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        snprintf(p->user, sizeof(p->user), "%s", user);
        p->radius = radius;
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "pending", p->id);
        cJSON_AddStringToObject(reply, "user", user);
        if (has_token)
            cJSON_AddBoolToObject(reply, "totp", true);
        else
        {
            // The first login of a RADIUS user without a token: a new one, stored with its first right code
            p->enroll = true;
            p->expires_us = esp_timer_get_time() + TOTP_ENROLL_US;
            esp_fill_random(p->secret, sizeof(p->secret));
            cJSON_AddBoolToObject(reply, "totp_enroll", true);
            if (!add_new_token(reply, user, p->secret))
            {
                wipe(*p);
                cJSON_Delete(reply);
                return send_error(req, "500 Internal Server Error", "The new TOTP token could not be made");
            }
        }
        char *text = print_reply(reply);
        if (text == nullptr)
        {
            wipe(*p); // nobody got its id: the login starts again
            return send_out_of_memory(req);
        }
        const esp_err_t err = send_text(req, "200 OK", text);
        cJSON_free(text); // zeroed (sys/cjson_mem.cpp): the key of a new token
        return err;
    }

    // A refused login (the throttling has counted it): the same answer for a wrong user name and a wrong password
    esp_err_t login_refused(httpd_req_t *req, const struct sockaddr_storage &peer, const char *user, const char *why, const char *message)
    {
        char address[INET6_ADDRSTRLEN];
        format_address(peer, address, sizeof(address));
        ESP_LOGW(TAG, "Web admin: failed login from %s (user '%s': %s)", address, user, why);
        return send_error(req, "401 Unauthorized", message);
    }

    // The answer of RADIUS for a login (server task)
    void radius_login_finish(radius_wait_t &w)
    {
        const radius_outcome_t &o = w.outcome;
        if (o.result == radius_result_t::accept)
        {
            login_succeeded(w.req, w.peer, w.user, true);
            return;
        }
        if (o.result == radius_result_t::no_answer && w.local_fallback)
        {
            // No server answered: the local password of the local user (as "group radius local" of a Cisco switch);
            // the failures of the source are forgotten only when the session is opened (after a second factor)
            const bool ok = !web_auth_password_lost() && web_auth_verify_current_password(w.peer, w.password, strlen(w.password));
            if (web_auth_password_lost())
                login_lost(w.req, w.peer, w.user, "the local password");
            else if (ok)
                login_succeeded(w.req, w.peer, AUTH_WEB_LOCAL_USER, false);
            else
                login_refused(w.req, w.peer, w.user, "no RADIUS answer, wrong local password", "Wrong user name or password");
            return;
        }
        web_auth_record_failed_check(w.peer);
        if (o.result == radius_result_t::no_answer)
            login_refused(w.req, w.peer, w.user, "no RADIUS server answered", "No RADIUS server answered");
        else
            login_refused(w.req, w.peer, w.user, radius_result_text(o.result), "Wrong user name or password");
    }

    // The login of the page (as in ESP32-ConsoleServer, owner decision 2026-11-09, like a Cisco switch):
    //  - the local user "admin" (also an empty user name) with the password of the page; any other name with RADIUS;
    //  - with both and "local_fallback" (the default, "aaa authentication login default group radius local"): every
    //    name is asked from RADIUS first, the local password of admin only when no RADIUS server answers; without
    //    it ("local group radius"): admin is checked with the local password only;
    //  - every refusal counts for the throttling of the source, also "no RADIUS server answered"; a user name that
    //    no method takes fails like a wrong password, after the same PBKDF2 check.
    esp_err_t handle_login(httpd_req_t *req)
    {
        struct sockaddr_storage peer{};
        if (!peer_address(req, peer, false))
            return send_error(req, "400 Bad Request", "No peer address");
        if (!same_origin(req))
            return send_error(req, "403 Forbidden", "Request rejected (origin)");
        const uint32_t wait_s = web_auth_login_wait_seconds(peer);
        if (wait_s > 0)
        {
            char retry[16];
            snprintf(retry, sizeof(retry), "%lu", static_cast<unsigned long>(wait_s));
            httpd_resp_set_hdr(req, "Retry-After", retry);
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "error", "Too many failed logins, please wait");
            cJSON_AddNumberToObject(root, "retry_after", wait_s);
            return send_json(req, "429 Too Many Requests", root);
        }
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        radius_wait_t *w = big_new<radius_wait_t>();
        web_settings_t *running = big_new<web_settings_t>(); // about 7 kB: not on the server task stack
        if (w == nullptr || running == nullptr)
        {
            big_delete(w);
            big_delete(running);
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(*running);
        const web_login_settings_t methods = running->web_login;
        const bool radius_on = methods.radius && radius_any_server(running->radius) && radius_task_running();
        big_delete(running);

        const cJSON *password = cJSON_GetObjectItemCaseSensitive(root, "password");
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
        const bool valid_type = cJSON_IsString(password) && password->valuestring != nullptr;
        const size_t length = valid_type ? strlen(password->valuestring) : 0;
        const char *name = cJSON_IsString(user) && user->valuestring != nullptr && user->valuestring[0] != '\0' ? user->valuestring
                                                                                                                   : AUTH_WEB_LOCAL_USER;
        const bool name_ok = user == nullptr || cJSON_IsString(user) ? radius_user_valid(name, strlen(name)) : false;
        snprintf(w->user, sizeof(w->user), "%s", name_ok ? name : "?");
        w->peer = peer;
        if (valid_type && length <= WEB_PASSWORD_MAX_LEN)
            snprintf(w->password, sizeof(w->password), "%s", password->valuestring);
        cJSON_Delete(root);

        const bool local_user = name_ok && strcmp(w->user, AUTH_WEB_LOCAL_USER) == 0;
        const bool password_ok = valid_type && length > 0 && length <= WEB_PASSWORD_MAX_LEN;
        esp_err_t result = ESP_OK;
        if (!nvs_state_usable())
            // Nothing stored can be read (the password, the login methods): no login at all, also no RADIUS one
            result = login_nvs_unusable(req, peer, w->user);
        else if (web_settings_saved_lost())
            // The defaults are in use instead of the saved login methods (a second factor, RADIUS only): no login at all
            result = login_lost(req, peer, w->user, "the saved settings");
        else if (password_ok && local_user && methods.local && (!radius_on || !methods.local_fallback))
        {
            // The local password decides (the failures of the source are forgotten only when the session is opened)
            if (web_auth_password_lost())
                result = login_lost(req, peer, w->user, "the local password");
            else if (web_auth_verify_current_password(peer, w->password, strlen(w->password)))
                result = login_succeeded(req, peer, AUTH_WEB_LOCAL_USER, false);
            else
                result = login_refused(req, peer, w->user, "wrong password", "Wrong user name or password");
        }
        else if (password_ok && name_ok && radius_on)
        {
            radius_login_t login{};
            snprintf(login.user, sizeof(login.user), "%s", w->user);
            snprintf(login.password, sizeof(login.password), "%s", w->password);
            to_mapped(peer, login.source);
            snprintf(login.nas_port_id, sizeof(login.nas_port_id), "https");
            w->kind = radius_wait_t::kind_t::login;
            w->local_fallback = local_user && methods.local && methods.local_fallback;
            if (!w->local_fallback)
                mbedtls_platform_zeroize(w->password, sizeof(w->password));
            return radius_begin(req, w, login); // owns w now
        }
        else
        {
            // No method takes this name (or the password is malformed): the same PBKDF2 check as a wrong password,
            // and a refusal whatever its result
            if (web_auth_verify_current_password(peer, w->password, strlen(w->password)))
                web_auth_record_failed_check(peer);
            result = login_refused(req, peer, w->user, name_ok ? "no login method for this user" : "user name not valid",
                                   "Wrong user name or password");
        }
        big_delete(w); // zeroed: the password of a login
        return result;
    }

    // The second step of a login: {"pending": "...", "code": "123456" or a recovery code}
    esp_err_t handle_login_totp(httpd_req_t *req)
    {
        struct sockaddr_storage peer{};
        if (!peer_address(req, peer, false))
            return send_error(req, "400 Bad Request", "No peer address");
        if (!same_origin(req))
            return send_error(req, "403 Forbidden", "Request rejected (origin)");
        const uint32_t wait_s = web_auth_login_wait_seconds(peer);
        if (wait_s > 0)
        {
            char retry[16];
            snprintf(retry, sizeof(retry), "%lu", static_cast<unsigned long>(wait_s));
            httpd_resp_set_hdr(req, "Retry-After", retry);
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "error", "Too many failed logins, please wait");
            cJSON_AddNumberToObject(root, "retry_after", wait_s);
            return send_json(req, "429 Too Many Requests", root);
        }
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        uint8_t source[16];
        to_mapped(peer, source);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "pending");
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        totp_pending_t *p = pending_find(cJSON_IsString(id) ? id->valuestring : nullptr, source);
        char typed[24] = "";
        if (cJSON_IsString(code) && strlen(code->valuestring) < sizeof(typed))
            snprintf(typed, sizeof(typed), "%s", code->valuestring);
        cJSON_Delete(root);
        if (p == nullptr)
            return send_error(req, "401 Unauthorized", "The login has expired: log in again");
        if (!nvs_state_usable())
        {
            const esp_err_t unusable_err = login_nvs_unusable(req, peer, p->user);
            wipe(*p);
            return unusable_err;
        }
        if (web_settings_saved_lost() || totp_store_lost(p->user))
        {
            const esp_err_t lost_err = login_lost(req, peer, p->user, "stored security data");
            wipe(*p);
            return lost_err;
        }
        bool right = false;
        new_token_t store{};
        if (p->enroll)
        {
            const time_t now = time(nullptr);
            right = totp_store_time_ok() && totp_verify(p->secret, sizeof(p->secret), static_cast<int64_t>(now), typed, 0, store.step);
            if (right)
            {
                // Stored by login_open_session() once its answer with the recovery codes is built
                totp_store_new_codes(p->codes);
                store.user = p->user;
                store.secret = p->secret;
                store.codes = p->codes;
            }
        }
        else
            right = totp_store_check(p->user, typed) != totp_check_t::wrong && totp_store_has(p->user);
        mbedtls_platform_zeroize(typed, sizeof(typed));
        if (!right)
        {
            web_auth_record_failed_check(peer);
            char address[INET6_ADDRSTRLEN];
            format_address(peer, address, sizeof(address));
            ESP_LOGW(TAG, "Web admin: failed login from %s (user '%s': wrong TOTP code)", address, p->user);
            if (++p->tries >= TOTP_TRIES)
            {
                wipe(*p);
                return send_error(req, "401 Unauthorized", "Wrong code: log in again");
            }
            return send_error(req, "401 Unauthorized", "Wrong code");
        }
        bool no_memory = false;
        const esp_err_t err = login_open_session(req, peer, p->user, p->radius, true, p->enroll ? &store : nullptr, &no_memory);
        if (!no_memory)
            wipe(*p); // else kept: nothing was stored, a code can be typed again (one checked against a stored token
                      // is used up; the code of a new token is not, the token was not stored)
        return err;
    }

    // ---- The tokens on the page (Security): set up, confirm, delete ----
    esp_err_t handle_totp_enroll(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
        char name[TOTP_USER_SIZE] = "";
        const bool valid = cJSON_IsString(user) && radius_user_valid(user->valuestring, strlen(user->valuestring));
        if (valid)
            snprintf(name, sizeof(name), "%s", user->valuestring);
        cJSON_Delete(root);
        if (!valid)
            return send_error(req, "400 Bad Request", "User name: 1 to 64 characters, no control characters");
        if (totp_store_lost(name))
            return send_error(req, "409 Conflict", "The stored TOTP token of this user was lost: a new one needs an erase of NVS over the USB port");
        if (!totp_store_has(name) && totp_store_count() >= TOTP_TOKENS_MAX)
            return send_error(req, "409 Conflict", "All TOTP tokens are in use: delete one first");
        const uint32_t session = web_auth_session_id(token);
        totp_enroll_t *slot = &s_totp_enroll[0];
        for (totp_enroll_t &e : s_totp_enroll)
        {
            if (e.used && e.session == session)
            {
                slot = &e;
                break;
            }
            if (!e.used || e.expires_us < slot->expires_us)
                slot = &e;
        }
        mbedtls_platform_zeroize(slot, sizeof(*slot));
        *slot = totp_enroll_t{};
        slot->used = true;
        slot->session = session;
        snprintf(slot->user, sizeof(slot->user), "%s", name);
        esp_fill_random(slot->secret, sizeof(slot->secret));
        slot->expires_us = esp_timer_get_time() + TOTP_ENROLL_US;
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "replaces", totp_store_has(name));
        if (!add_new_token(reply, name, slot->secret))
        {
            cJSON_Delete(reply);
            return send_error(req, "500 Internal Server Error", "The new TOTP token could not be made");
        }
        return send_json(req, "200 OK", reply);
    }

    esp_err_t handle_totp_confirm(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        const uint32_t session = web_auth_session_id(token);
        const int64_t now_us = esp_timer_get_time();
        totp_enroll_t *slot = nullptr;
        for (totp_enroll_t &e : s_totp_enroll)
            if (e.used && e.session == session && now_us < e.expires_us && cJSON_IsString(user) && strcmp(e.user, user->valuestring) == 0)
                slot = &e;
        uint64_t step = 0;
        const bool right = slot != nullptr && cJSON_IsString(code) && totp_store_time_ok() &&
                           totp_verify(slot->secret, sizeof(slot->secret), static_cast<int64_t>(time(nullptr)), code->valuestring, 0, step);
        cJSON_Delete(root);
        if (slot == nullptr)
            return send_error(req, "409 Conflict", "Set up the token again (it has expired)");
        if (!totp_store_time_ok())
            return send_error(req, "409 Conflict", "The clock of the device is not set (no GNSS time yet): TOTP codes cannot be checked yet");
        if (!right)
            return send_error(req, "400 Bad Request", "Wrong code: check the time of the phone and try the next code");
        struct codes_t
        {
            char codes[TOTP_RECOVERY_CODES][TOTP_RECOVERY_TEXT_SIZE];
        };
        codes_t *c = big_new<codes_t>();
        if (c == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        // The answer with the recovery codes, shown only in it, before the token is stored: without memory for it
        // nothing is stored, and the set-up stays open for the next code
        totp_store_new_codes(c->codes);
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddStringToObject(reply, "user", slot->user);
        cJSON *list = cJSON_AddArrayToObject(reply, "recovery_codes");
        for (size_t i = 0; i < TOTP_RECOVERY_CODES; ++i)
            json_array_add(list, cJSON_CreateString(c->codes[i]));
        char *text = print_reply(reply);
        if (text == nullptr)
        {
            big_delete(c);
            return send_out_of_memory(req);
        }
        const esp_err_t err = totp_store_add(slot->user, slot->secret, step, c->codes);
        big_delete(c);
        mbedtls_platform_zeroize(slot, sizeof(*slot));
        *slot = totp_enroll_t{};
        if (err != ESP_OK)
        {
            cJSON_free(text); // zeroed (sys/cjson_mem.cpp): the recovery codes
            return send_error(req, "507 Insufficient Storage",
                              err == ESP_ERR_NO_MEM ? "All TOTP tokens are in use" : "The TOTP token could not be stored (NVS full?)");
        }
        const esp_err_t send_err = send_text(req, "200 OK", text);
        cJSON_free(text);
        return send_err;
    }

    esp_err_t handle_totp_delete(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
        char name[TOTP_USER_SIZE] = "";
        if (cJSON_IsString(user) && strlen(user->valuestring) < sizeof(name))
            snprintf(name, sizeof(name), "%s", user->valuestring);
        cJSON_Delete(root);
        // The settings in use and the saved ones: a restart (also after Apply without Save) loads the saved ones
        struct both_t
        {
            web_settings_t running, saved;
        };
        both_t *both = big_new<both_t>();
        if (both == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        web_settings_get_running(both->running);
        bool saved_no_memory = false;
        bool saved_unreadable = false;
        const bool saved = web_settings_get_saved(both->saved, &saved_no_memory, &saved_unreadable); // nothing saved: the defaults (off)
        const bool local_required = both->running.web_login.totp_local || (saved && both->saved.web_login.totp_local);
        const bool radius_required = both->running.web_login.totp_radius || (saved && both->saved.web_login.totp_radius);
        big_delete(both);
        if (saved_no_memory || saved_unreadable)
            return send_error(req, "503 Service Unavailable", saved_no_memory ? "Out of memory" : "The saved settings cannot be read");
        char own[WEB_SESSION_USER_SIZE] = "";
        bool radius = false;
        bool totp = false;
        web_auth_session_login(token, own, sizeof(own), radius, totp);
        // No lock-out: the token of the local user while the second factor is required for it, and the own token
        // while it is required for the own login, in the settings in use or the saved ones
        if (strcmp(name, AUTH_WEB_LOCAL_USER) == 0 && local_required)
            return send_error(req, "409 Conflict", "Switch off \"Required for the local user\" first (in use and saved): admin could not log in without the token");
        if (strcmp(name, own) == 0 && (radius ? radius_required : local_required))
            return send_error(req, "409 Conflict", "Your own token cannot be deleted while the second factor is required for your login");
        if (!totp_store_remove(name))
            return send_error(req, "404 Not Found", "No token for this user");
        return send_ok(req, "Token deleted.");
    }

    // "totp" of /api/state; false when there is no memory for the list (an empty list would read as "no tokens")
    bool add_totp(cJSON *object)
    {
        totp_token_info_t *tokens = big_new_array<totp_token_info_t>(TOTP_TOKENS_MAX);
        if (tokens == nullptr)
            return false;
        cJSON_AddBoolToObject(object, "time_ok", totp_store_time_ok());
        cJSON_AddNumberToObject(object, "max", TOTP_TOKENS_MAX);
        cJSON *list = cJSON_AddArrayToObject(object, "tokens");
        const size_t n = totp_store_list(tokens, TOTP_TOKENS_MAX);
        for (size_t i = 0; i < n; ++i)
        {
            cJSON *row = cJSON_CreateObject();
            cJSON_AddStringToObject(row, "user", tokens[i].user);
            cJSON_AddNumberToObject(row, "created", static_cast<double>(tokens[i].created_s));
            cJSON_AddNumberToObject(row, "last_used", static_cast<double>(tokens[i].last_used_s));
            cJSON_AddNumberToObject(row, "recovery_left", tokens[i].recovery_left);
            json_array_add(list, row);
        }
        big_delete_array(tokens, TOTP_TOKENS_MAX);
        return true;
    }

    esp_err_t handle_logout(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1] = "";
        if (session_cookie(req, token))
        {
            char csrf[WEB_CSRF_TOKEN_HEX_LEN + 2];
            if (same_origin(req) && header(req, "X-CSRF-Token", csrf, sizeof(csrf)) && web_auth_csrf_valid(token, csrf))
                web_auth_end_session(token);
        }
        httpd_resp_set_hdr(req, "Set-Cookie", "__Host-sid=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
        return send_ok(req, nullptr);
    }

    // "tls": the certificate in use and the stored own one (no key). false, with nothing added, when there is no memory
    // for it ("own": null would read as "no own certificate")
    bool add_tls_json(cJSON *parent)
    {
        web_tls_info_t *info = big_new<web_tls_info_t>(); // about 1 kB: not on the server task stack
        if (info == nullptr)
            return false;
        cJSON *tls = cJSON_AddObjectToObject(parent, "tls");
        cJSON_AddStringToObject(tls, "mode", s_identity.own ? "own" : "self");
        cJSON_AddStringToObject(tls, "fingerprint", s_identity.fingerprint);
        if (!web_tls_own_info(*info))
        {
            cJSON_AddNullToObject(tls, "own");
            big_delete(info);
            return true;
        }
        const auto add_utc = [](cJSON *object, const char *name, int64_t when) {
            const time_t t = static_cast<time_t>(when);
            struct tm utc{};
            gmtime_r(&t, &utc);
            char text[32] = "";
            strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
            cJSON_AddStringToObject(object, name, text);
        };
        cJSON *own = cJSON_AddObjectToObject(tls, "own");
        cJSON_AddStringToObject(own, "subject", info->subject);
        cJSON_AddStringToObject(own, "issuer", info->issuer);
        cJSON *san = cJSON_AddArrayToObject(own, "san");
        for (size_t i = 0; i < info->san_count; ++i)
            json_array_add(san, cJSON_CreateString(info->san[i]));
        add_utc(own, "not_before", info->not_before);
        add_utc(own, "not_after", info->not_after);
        const time_t now = time(nullptr);
        if (now > 1767225600) // after 2026-01-01: the clock is set
            cJSON_AddNumberToObject(own, "days_left", static_cast<double>((info->not_after - now) / 86400));
        else
            cJSON_AddNullToObject(own, "days_left");
        cJSON_AddBoolToObject(own, "valid_now", now <= 1767225600 || (now >= info->not_before && now <= info->not_after));
        cJSON_AddStringToObject(own, "key_type", info->key_type);
        cJSON_AddNumberToObject(own, "chain_length", static_cast<double>(info->chain_length));
        cJSON_AddStringToObject(own, "fingerprint", info->fingerprint);
        big_delete(info);
        return true;
    }

    esp_err_t handle_state(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        char csrf[WEB_CSRF_TOKEN_HEX_LEN + 1] = "";
        web_auth_session_valid(token, csrf);

        // web_settings_t is about 5.5 kB: on the heap, not on the server task stack
        struct sets_t
        {
            web_settings_t running, defaults, saved;
            web_net_status_t net;
            web_app_status_t app;
        };
        sets_t *sets = big_new<sets_t>();
        if (sets == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        web_settings_get_running(sets->running);
        web_settings_defaults(sets->defaults);
        bool saved_no_memory = false;
        const bool saved = web_settings_get_saved(sets->saved, &saved_no_memory);
        if (saved_no_memory) // not "nothing saved": no "saved": null, no unsaved changes made up
        {
            big_delete(sets);
            return send_out_of_memory(req);
        }
        web_net_status(app_eth_netif(), sets->running, sets->net);
        app_get_status(sets->app);

        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "csrf", csrf);
        cJSON_AddBoolToObject(root, "default_password", web_auth_default_password_active());
        cJSON_AddStringToObject(root, "fingerprint", s_identity.fingerprint);
        const auto out_of_memory = [&]() {
            cJSON_Delete(root);
            big_delete(sets);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        };
        if (!add_tls_json(root))
            return out_of_memory();
        settings_to_json(cJSON_AddObjectToObject(root, "settings"), sets->running);
        settings_to_json(cJSON_AddObjectToObject(root, "defaults"), sets->defaults);
        if (saved)
            settings_to_json(cJSON_AddObjectToObject(root, "saved"), sets->saved);
        else
            cJSON_AddNullToObject(root, "saved");
        bool network_confirm = false;
        cJSON_AddBoolToObject(root, "oneshot_boot", web_settings_boot_was_oneshot(&network_confirm));
        // Settings in use differ from what the next start would load (saved settings, else the defaults)
        cJSON_AddBoolToObject(root, "unsaved_changes", !web_settings_equal(sets->running, saved ? sets->saved : sets->defaults));
        add_confirm_info(root);
        add_radius(cJSON_AddObjectToObject(root, "radius_status"));
        if (!add_totp(cJSON_AddObjectToObject(root, "totp")))
            return out_of_memory();
        {
            char user[WEB_SESSION_USER_SIZE] = "";
            bool radius = false;
            bool totp = false;
            web_auth_session_login(token, user, sizeof(user), radius, totp);
            cJSON *session = cJSON_AddObjectToObject(root, "session");
            cJSON_AddStringToObject(session, "user", user);
            cJSON_AddBoolToObject(session, "radius", radius);
            cJSON_AddBoolToObject(session, "totp", totp);
        }

        cJSON *allow = cJSON_AddArrayToObject(root, "allow_list");
        web_allow_entry_t entries[WEB_ALLOW_LIST_MAX];
        const size_t count = web_auth_allow_list(entries, WEB_ALLOW_LIST_MAX);
        for (size_t i = 0; i < count; ++i)
        {
            char text[64];
            web_auth_format_cidr(entries[i], text, sizeof(text));
            json_array_add(allow, cJSON_CreateString(text));
        }

        cJSON *status = cJSON_AddObjectToObject(root, "status");
        struct sockaddr_storage peer{};
        char address[INET6_ADDRSTRLEN] = "";
        if (peer_address(req, peer, false))
            format_address(peer, address, sizeof(address));
        cJSON_AddStringToObject(status, "client", address);
        cJSON_AddBoolToObject(status, "ipv4_dhcp_running", sets->net.ipv4_dhcp_running);
        cJSON_AddStringToObject(status, "ipv4_address", sets->net.ipv4_address);
        cJSON_AddNumberToObject(status, "ipv4_prefix", sets->net.ipv4_prefix);
        cJSON_AddStringToObject(status, "ipv4_gateway", sets->net.ipv4_gateway);
        cJSON *ipv6 = cJSON_AddArrayToObject(status, "ipv6");
        for (size_t i = 0; i < sets->net.ipv6_count; ++i)
            json_array_add(ipv6, cJSON_CreateString(sets->net.ipv6[i]));
        cJSON *dns = cJSON_AddArrayToObject(status, "dns");
        for (size_t i = 0; i < WEB_DNS_SERVER_COUNT; ++i)
            if (sets->net.dns[i][0] != '\0')
                json_array_add(dns, cJSON_CreateString(sets->net.dns[i]));
        cJSON *dns_v4 = cJSON_AddArrayToObject(status, "dns_received_v4");
        for (size_t i = 0; i < sets->net.dns_received_v4_count; ++i)
            json_array_add(dns_v4, cJSON_CreateString(sets->net.dns_received_v4[i]));
        cJSON *dns_v6 = cJSON_AddArrayToObject(status, "dns_received_v6");
        for (size_t i = 0; i < sets->net.dns_received_v6_count; ++i)
            json_array_add(dns_v6, cJSON_CreateString(sets->net.dns_received_v6[i]));
        cJSON_AddStringToObject(status, "firmware", sets->app.firmware_version);
        cJSON_AddStringToObject(status, "build", sets->app.build);
        cJSON_AddBoolToObject(status, "firmware_check_pending", sets->app.firmware_check_pending);
        cJSON_AddStringToObject(status, "chip_revision", sets->app.chip_revision);
        cJSON_AddStringToObject(status, "chip_model", sets->app.chip_model != nullptr ? sets->app.chip_model : "");
        cJSON_AddNumberToObject(status, "gpio_max", sets->app.gpio_max);
        cJSON_AddBoolToObject(status, "ptp_loopback_supported", sets->app.ptp_loopback_supported);
        cJSON_AddNumberToObject(status, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
        char now_text[32] = "";
        const time_t now = time(nullptr);
        if (sets->app.time_set)
        {
            struct tm utc{};
            gmtime_r(&now, &utc);
            strftime(now_text, sizeof(now_text), "%Y-%m-%dT%H:%M:%SZ", &utc);
        }
        cJSON_AddStringToObject(status, "utc", now_text);
        cJSON_AddBoolToObject(status, "time_set", sets->app.time_set);
        cJSON_AddBoolToObject(status, "pps_active", sets->app.pps_active);
        cJSON_AddBoolToObject(status, "gnss_locked", sets->app.gnss_locked);
        cJSON_AddBoolToObject(status, "stratum_one", sets->app.stratum_one);
        cJSON_AddBoolToObject(status, "pps_holdover", sets->app.pps_holdover);
        cJSON_AddBoolToObject(status, "gnss_fix_waiting", sets->app.gnss_fix_waiting);
        cJSON_AddNumberToObject(status, "gnss_fix_age_s", sets->app.gnss_fix_age_s);
        cJSON_AddBoolToObject(status, "ublox_receiver", sets->app.ublox_receiver);
        cJSON_AddNumberToObject(status, "gnss_baud_in_use", sets->app.gnss_baud_in_use);
        cJSON_AddStringToObject(status, "gnss_dynamic_model", sets->app.gnss_dynamic_model);
        cJSON_AddNumberToObject(status, "gnss_satellites_used", sets->app.gnss_satellites_used);
        cJSON_AddNumberToObject(status, "gnss_fix_quality", sets->app.gnss_fix_quality);
        cJSON_AddNumberToObject(status, "gnss_rmc_after_pps_ms", sets->app.gnss_rmc_after_pps_ms);
        cJSON_AddNumberToObject(status, "gnss_rmc_after_pps_min_ms", sets->app.gnss_rmc_after_pps_min_ms);
        cJSON_AddNumberToObject(status, "gnss_rmc_after_pps_max_ms", sets->app.gnss_rmc_after_pps_max_ms);
        cJSON_AddNumberToObject(status, "gnss_pvt_satellites", sets->app.gnss_pvt_satellites);
        cJSON_AddNumberToObject(status, "gnss_qerr_state", sets->app.gnss_qerr_state);
        cJSON_AddNumberToObject(status, "gnss_qerr_slope", sets->app.gnss_qerr_slope_milli / 1000.0);
        cJSON_AddBoolToObject(status, "gnss_rf_known", sets->app.gnss_rf_known);
        cJSON_AddNumberToObject(status, "gnss_antenna_status", sets->app.gnss_antenna_status);
        cJSON_AddNumberToObject(status, "gnss_jamming_state", sets->app.gnss_jamming_state);
        cJSON_AddBoolToObject(status, "lcd_present", sets->app.lcd_present);
        cJSON_AddBoolToObject(status, "led_active", sets->app.led_active);
        cJSON_AddBoolToObject(status, "mqtt_connected", sets->app.mqtt_connected);
        cJSON_AddBoolToObject(status, "mqtt_tf_queue", sets->app.mqtt_tf_queue);
        cJSON_AddBoolToObject(status, "mqtt_active", sets->app.mqtt_active);
        cJSON_AddStringToObject(status, "mqtt_broker", sets->app.mqtt_broker);
        cJSON_AddNumberToObject(status, "mqtt_port", sets->app.mqtt_port);
        cJSON_AddBoolToObject(status, "mqtt_tls", sets->app.mqtt_tls);
        cJSON_AddStringToObject(status, "mqtt_error", sets->app.mqtt_error);
        cJSON_AddNumberToObject(status, "mqtt_error_age_s", sets->app.mqtt_error_age_s);
        cJSON_AddNumberToObject(status, "mqtt_connected_s", sets->app.mqtt_connected_s);
        cJSON_AddNumberToObject(status, "mqtt_published", sets->app.mqtt_published);
        cJSON_AddNumberToObject(status, "mqtt_publish_age_s", sets->app.mqtt_publish_age_s);
        char hardware_mac[WEB_MAC_TEXT_SIZE] = "";
        web_hardware_mac(hardware_mac);
        cJSON_AddStringToObject(status, "mac_hardware", hardware_mac);
        cJSON_AddStringToObject(status, "mac_address", sets->app.mac_address);
        cJSON_AddBoolToObject(status, "link_up", sets->app.link_up);
        cJSON_AddNumberToObject(status, "link_speed_mbps", sets->app.link_speed_mbps);
        cJSON_AddBoolToObject(status, "link_full_duplex", sets->app.link_full_duplex);
        cJSON_AddNumberToObject(status, "eth_recoveries", sets->app.eth_recoveries);
        cJSON_AddBoolToObject(status, "ntp_auth_available", sets->app.ntp_auth_available);
        cJSON_AddNumberToObject(status, "ntp_auth_keys_in_use", sets->app.ntp_auth_keys_in_use);
        cJSON_AddNumberToObject(status, "ntp_rate_limited", sets->app.ntp_rate_limited_requests);
        cJSON_AddNumberToObject(status, "ntp_unsigned_refused", sets->app.ntp_unsigned_refused);
        cJSON_AddNumberToObject(status, "free_heap", sets->app.free_heap);
        big_delete(sets);
        return send_json(req, "200 OK", root);
    }

    // Apply: live settings take effect now (network changes have to be confirmed within 120 s), settings that need
    // a restart are written as a one-shot set and the device restarts
    esp_err_t handle_apply(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (s_pending->active)
            return send_error(req, "409 Conflict", "Confirm or wait for the pending network change first");
        cJSON *root = read_json(req, SETTINGS_BODY_MAX);
        if (root == nullptr)
            return ESP_OK;

        struct sets_t
        {
            web_settings_t running, candidate;
        };
        sets_t *sets = big_new<sets_t>();
        if (sets == nullptr)
        {
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(sets->running);
        char err[160] = "";
        const bool parsed = settings_from_json(root, sets->running, sets->candidate, err, sizeof(err));
        cJSON_Delete(root);
        if (!parsed || !settings_valid(sets->candidate, err, sizeof(err)) ||
            !login_change_allowed(token, sets->running, sets->candidate, err, sizeof(err)))
        {
            big_delete(sets);
            return send_error(req, "400 Bad Request", err);
        }

        const bool network_changed = web_settings_network_differs(sets->candidate, sets->running);
        cJSON *reply = cJSON_CreateObject();
        if (web_settings_restart_fields_differ(sets->candidate, sets->running))
        {
            const esp_err_t write_err = web_settings_save_oneshot(sets->candidate, network_changed);
            big_delete(sets);
            cJSON_Delete(reply);
            if (write_err != ESP_OK)
                return send_error(req, "500 Internal Server Error", "One-shot settings could not be written");
            ESP_LOGI(TAG, "Web admin: settings applied, restarting with them once");
            cJSON *restart = cJSON_CreateObject();
            cJSON_AddBoolToObject(restart, "ok", true);
            cJSON_AddBoolToObject(restart, "restart", true);
            cJSON_AddBoolToObject(restart, "network_changed", network_changed);
            const esp_err_t send_err = send_json(req, "200 OK", restart);
            schedule_restart("web_admin_apply");
            return send_err;
        }

        if (network_changed)
        {
            if (!web_net_apply(app_eth_netif(), sets->candidate, &sets->running))
                ESP_LOGW(TAG, "Web admin: some network settings could not be applied");
            start_network_confirmation(sets->running, sets->candidate, false);
        }
        web_settings_set_running(sets->candidate);
        app_apply_live_settings(sets->candidate);
        radius_use_settings(sets->candidate, false);
        if (network_changed)
            app_network_settings_changed();
        ESP_LOGI(TAG, "Web admin: settings applied%s", network_changed ? " (network: waiting for the confirmation)" : "");
        big_delete(sets);

        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddBoolToObject(reply, "restart", false);
        cJSON_AddBoolToObject(reply, "network_changed", network_changed);
        add_confirm_info(reply);
        return send_json(req, "200 OK", reply);
    }

    esp_err_t handle_confirm(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (!s_pending->active)
            return send_error(req, "409 Conflict", "No network change to confirm");
        // With a new static address the confirmation has to come over that address
        struct sockaddr_storage local{};
        const web_settings_t &applied = s_pending->applied;
        const bool has_new_static = (applied.ip_mode != web_ip_mode_t::ipv6 && !applied.ipv4_dhcp) ||
                                    (applied.ip_mode != web_ip_mode_t::ipv4 && applied.ipv6_address[0] != '\0');
        if (has_new_static && (!peer_address(req, local, true) || !web_net_is_static_address(applied, local)))
            return send_error(req, "409 Conflict", "Open the page over the new static address and confirm there");
        s_pending->active = false;
        esp_timer_stop(s_confirm_timer);
        ESP_LOGI(TAG, "Web admin: network settings confirmed");
        return send_ok(req, "Network settings confirmed. Use Save to keep them after a restart.");
    }

    esp_err_t handle_save(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (s_pending->active)
            return send_error(req, "409 Conflict", "Confirm the pending network change first");
        cJSON *root = read_json(req, SETTINGS_BODY_MAX);
        if (root == nullptr)
            return ESP_OK;
        struct sets_t
        {
            web_settings_t running, candidate;
        };
        sets_t *sets = big_new<sets_t>();
        if (sets == nullptr)
        {
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(sets->running);
        char err[160] = "";
        const bool parsed = settings_from_json(root, sets->running, sets->candidate, err, sizeof(err));
        cJSON_Delete(root);
        if (!parsed || !settings_valid(sets->candidate, err, sizeof(err)) ||
            !login_change_allowed(token, sets->running, sets->candidate, err, sizeof(err)))
        {
            big_delete(sets);
            return send_error(req, "400 Bad Request", err);
        }
        // Network settings are only saved once they work: apply and confirm them first (a lock-out would need
        // the reset to defaults otherwise)
        if (web_settings_network_differs(sets->candidate, sets->running))
        {
            big_delete(sets);
            return send_error(req, "409 Conflict", "Apply and confirm the network settings before saving them");
        }
        const esp_err_t save_err = web_settings_save(sets->candidate);
        const bool equal = web_settings_equal(sets->candidate, sets->running);
        big_delete(sets);
        if (save_err != ESP_OK)
            return send_error(req, "500 Internal Server Error", "Settings could not be written to NVS");
        ESP_LOGI(TAG, "Web admin: settings saved to NVS");
        // The next restart loads exactly the settings in use: a one-shot start (Apply with a restart field, or Restart
        // with updates enabled) is over
        if (equal)
            web_settings_end_oneshot();
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddStringToObject(reply, "message",
                                equal ? "Settings saved. They are loaded at every start."
                                      : "Settings saved. Some saved values differ from the values in use: they take effect after Apply or a restart.");
        // The banners of the page at once, without waiting for the next /api/state
        cJSON_AddBoolToObject(reply, "oneshot_boot", web_settings_boot_was_oneshot(nullptr));
        cJSON_AddBoolToObject(reply, "unsaved_changes", !equal);
        return send_json(req, "200 OK", reply);
    }

    esp_err_t handle_factory_reset(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        struct sockaddr_storage peer{};
        peer_address(req, peer, false);
        if (web_auth_login_wait_seconds(peer) > 0)
            return send_error(req, "429 Too Many Requests", "Too many failed password checks, please wait");
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *password = cJSON_GetObjectItemCaseSensitive(root, "password");
        const bool ok = cJSON_IsString(password) && strlen(password->valuestring) <= WEB_PASSWORD_MAX_LEN &&
                        web_auth_verify_current_password(peer, password->valuestring, strlen(password->valuestring));
        cJSON_Delete(root);
        if (!ok)
            return send_error(req, "403 Forbidden", "Wrong password");
        if (web_settings_factory_reset() != ESP_OK)
            return send_error(req, "500 Internal Server Error", "NVS could not be erased");
        web_tls_clear_own();
        web_auth_end_all_sessions();
        ESP_LOGW(TAG, "Web admin: reset to defaults (settings, password, allow-list, own certificate and TOTP tokens erased), restarting");
        const esp_err_t err = send_ok(req, "Reset to defaults done. The device restarts with the default settings.");
        schedule_restart("web_admin_factory_reset");
        return err;
    }

    esp_err_t handle_password(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        struct sockaddr_storage peer{};
        peer_address(req, peer, false);
        if (web_auth_login_wait_seconds(peer) > 0)
            return send_error(req, "429 Too Many Requests", "Too many failed password checks, please wait");
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *current = cJSON_GetObjectItemCaseSensitive(root, "current");
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(root, "new");
        esp_err_t result = ESP_FAIL;
        const char *message = "Wrong current password";
        const char *status = "403 Forbidden";
        if (cJSON_IsString(current) && cJSON_IsString(next) && strlen(current->valuestring) <= WEB_PASSWORD_MAX_LEN &&
            web_auth_verify_current_password(peer, current->valuestring, strlen(current->valuestring)))
        {
            const size_t length = strlen(next->valuestring);
            if (strcmp(next->valuestring, current->valuestring) == 0)
            {
                message = "The new password must differ from the current one";
                status = "400 Bad Request";
            }
            else
            {
                result = web_auth_set_password(next->valuestring, length, token);
                if (result == ESP_ERR_INVALID_ARG)
                {
                    message = "New password: 12 to 128 characters, no control characters";
                    status = "400 Bad Request";
                }
                else if (result != ESP_OK)
                {
                    message = "Password could not be stored";
                    status = "500 Internal Server Error";
                }
            }
        }
        cJSON_Delete(root);
        if (result != ESP_OK)
            return send_error(req, status, message);
        return send_ok(req, "Password changed and stored. All other sessions were closed.");
    }

    esp_err_t handle_reboot(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        ESP_LOGW(TAG, "Web admin: restart requested");
        const esp_err_t err = send_ok(req, "The device restarts now. Applied settings that were not saved are discarded.");
        schedule_restart("web_admin_reboot");
        return err;
    }

    // Restart once with Over The Ethernet updates on: the settings in use with ote_enabled = true are written as a
    // one-shot set. The restart after that start (e.g. the one after an upload) returns to the saved settings.
    esp_err_t handle_ote_once(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (s_pending->active)
            return send_error(req, "409 Conflict", "Confirm or wait for the pending network change first");
        web_settings_t *settings = big_new<web_settings_t>(); // about 5.5 kB: not on the server task stack
        if (settings == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        web_settings_get_running(*settings);
        settings->ote_enabled = true;
        char err[128] = "";
        if (!web_settings_validate(*settings, err, sizeof(err)))
        {
            big_delete(settings);
            return send_error(req, "400 Bad Request", err);
        }
        const esp_err_t write_err = web_settings_save_oneshot(*settings, false);
        big_delete(settings);
        if (write_err != ESP_OK)
            return send_error(req, "500 Internal Server Error", "One-shot settings could not be written");
        ESP_LOGW(TAG, "Web admin: restart with Over The Ethernet updates on until the next restart");
        const esp_err_t send_err = send_ok(req, "The device restarts now and accepts firmware updates until its next restart.");
        schedule_restart("web_admin_ote_once");
        return send_err;
    }

    // Firmware upload (Over The Ethernet update, see web_ote.h). Two ways to authenticate:
    //  - the page: session cookie, same origin and the CSRF header, as every other state changing request
    //  - scripts (tools/ote_upload.py): HTTP Basic authentication with the web admin password (any user name),
    //    inside the TLS connection. Refused while the default password is in use; wrong passwords count for the
    //    login throttling like failed logins. Refused like a login of the local user while stored security data it
    //    depends on is lost: the saved settings, the password, the TOTP token of admin (after the password).
    // The body is the raw application image (Content-Type application/octet-stream).
    esp_err_t handle_ote(httpd_req_t *req)
    {
        if (!nvs_state_usable())
        {
            // Before the check of the setting: OTE is off in this state (web_settings_load_boot()), the reason is NVS
            send_error(req, "403 Forbidden", STORE_UNUSABLE_MESSAGE);
            return ESP_FAIL; // closes the connection (the body is not read)
        }
        if (!app_ote_enabled())
            return send_error(req, "403 Forbidden", "Over The Ethernet updates are switched off in the settings");

        if (httpd_req_get_hdr_value_len(req, "Authorization") > 0)
        {
            struct sockaddr_storage peer{};
            if (!peer_address(req, peer, false))
                return send_error(req, "400 Bad Request", "No peer address");
            if (web_auth_default_password_active())
            {
                send_error(req, "403 Forbidden", "Scripted uploads are refused while the web admin password is the default");
                return ESP_FAIL; // closes the connection (the body is not read)
            }
            web_login_settings_t methods{};
            {
                web_settings_t *running = big_new<web_settings_t>();
                if (running == nullptr) // not "the local password is switched off"
                {
                    send_error(req, "503 Service Unavailable", "Out of memory");
                    return ESP_FAIL; // closes the connection (the body is not read)
                }
                web_settings_get_running(*running);
                methods = running->web_login;
                big_delete(running);
                if (!methods.local)
                {
                    send_error(req, "403 Forbidden", "Scripted uploads use the local password, which is switched off: use the page");
                    return ESP_FAIL;
                }
            }
            if (web_settings_saved_lost() || web_auth_password_lost())
            {
                // Logins are refused (the saved login methods or the password were lost): a scripted upload too
                send_error(req, "403 Forbidden", lost_message());
                return ESP_FAIL;
            }
            const uint32_t wait_s = web_auth_login_wait_seconds(peer);
            if (wait_s > 0)
            {
                char retry[16];
                snprintf(retry, sizeof(retry), "%lu", static_cast<unsigned long>(wait_s));
                httpd_resp_set_hdr(req, "Retry-After", retry);
                return send_error(req, "429 Too Many Requests", "Too many failed password checks, please wait");
            }
            // "Basic " and base64("<user name>:<password>"); the buffers are zeroed at every exit of this branch
            constexpr size_t CREDENTIALS_MAX = 64 + 1 + WEB_PASSWORD_MAX_LEN; // user name, ':', password
            char authorization[6 + 4 * ((CREDENTIALS_MAX + 2) / 3) + 8] = "";
            unsigned char credentials[CREDENTIALS_MAX] = {};
            const secret_wipe_t wipe_authorization(authorization, sizeof(authorization));
            const secret_wipe_t wipe_credentials(credentials, sizeof(credentials));
            const bool read = header(req, "Authorization", authorization, sizeof(authorization));
            if (read && strncasecmp(authorization, "Basic ", 6) != 0)
            {
                // Another scheme (e.g. "Bearer <OTE password>" of an older tools/ote_upload.py): no password checked
                httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32 Time Server\", charset=\"UTF-8\"");
                send_error(req, "401 Unauthorized", "Use HTTP Basic authentication with the web admin password");
                return ESP_FAIL;
            }
            const char *encoded = authorization + 6;
            while (*encoded == ' ')
                ++encoded;
            size_t encoded_length = read ? strlen(encoded) : 0;
            while (encoded_length > 0 && encoded[encoded_length - 1] == ' ')
                --encoded_length;
            size_t credentials_length = 0;
            const bool decoded = read && encoded_length > 0 &&
                                 mbedtls_base64_decode(credentials, sizeof(credentials), &credentials_length,
                                                       reinterpret_cast<const unsigned char *>(encoded), encoded_length) == 0;
            const unsigned char *colon = decoded ? static_cast<const unsigned char *>(memchr(credentials, ':', credentials_length)) : nullptr;
            bool ok = false;
            if (colon != nullptr)
                ok = web_auth_verify_current_password(peer, reinterpret_cast<const char *>(colon + 1),
                                                      credentials_length - static_cast<size_t>(colon + 1 - credentials));
            else
                web_auth_record_failed_check(peer); // header too long or not decodable
            // As the page (login_succeeded()): a lost token of the local user is told only after the right password,
            // whether a code is required or not, and that refusal is not counted (no code is checked)
            if (ok && totp_store_lost(AUTH_WEB_LOCAL_USER))
            {
                char address[INET6_ADDRSTRLEN];
                format_address(peer, address, sizeof(address));
                ESP_LOGW(TAG, "Web admin: firmware upload from %s refused: the TOTP token of '%s' was lost (NVS)", address, AUTH_WEB_LOCAL_USER);
                send_error(req, "403 Forbidden", LOST_DATA_MESSAGE);
                return ESP_FAIL; // closes the connection (the body is not read)
            }
            // The second factor of the local user: the code in X-TOTP-Code (tools/ote_upload.py --totp)
            if (ok && methods.totp_local)
            {
                char code[24] = "";
                ok = header(req, "X-TOTP-Code", code, sizeof(code)) && totp_store_check(AUTH_WEB_LOCAL_USER, code) != totp_check_t::wrong &&
                     totp_store_has(AUTH_WEB_LOCAL_USER);
                mbedtls_platform_zeroize(code, sizeof(code));
                if (!ok)
                    web_auth_record_failed_check(peer);
            }
            if (ok)
                web_auth_record_success(peer); // the password and, when required, the code
            if (!ok)
            {
                char address[INET6_ADDRSTRLEN];
                format_address(peer, address, sizeof(address));
                ESP_LOGW(TAG, "Web admin: firmware upload with a wrong password from %s", address);
                httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32 Time Server\", charset=\"UTF-8\"");
                send_error(req, "401 Unauthorized", "Wrong password");
                return ESP_FAIL; // closes the connection (the body is not read)
            }
        }
        else
        {
            char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
            char csrf[WEB_CSRF_TOKEN_HEX_LEN + 2];
            if (!session_cookie(req, token) || !web_auth_session_valid(token, nullptr))
            {
                send_error(req, "401 Unauthorized", "Not logged in");
                return ESP_FAIL;
            }
            if (!origin_is_this_server(req) || !header(req, "X-CSRF-Token", csrf, sizeof(csrf)) || !web_auth_csrf_valid(token, csrf))
            {
                send_error(req, "403 Forbidden", "Request rejected (origin or CSRF token)");
                return ESP_FAIL;
            }
        }

        char content_type[48];
        if (!header(req, "Content-Type", content_type, sizeof(content_type)) || strcmp(content_type, "application/octet-stream") != 0)
        {
            send_error(req, "415 Unsupported Media Type", "Send the application image (.bin) as application/octet-stream");
            return ESP_FAIL;
        }

        transport_set_request_budget(req, OTE_WAIT_US); // authenticated: web_ote.cpp's limits apply (a slow link)
        const web_ote_result_t result = web_ote_receive(req);
        if (result.accepted)
            return send_ok(req, result.message);
        httpd_resp_set_hdr(req, "Connection", "close");
        send_error(req, result.status, result.message);
        // An unread rest of the image would otherwise be read (and thrown away) by the server
        return result.body_consumed ? ESP_OK : ESP_FAIL;
    }

    // PTP panel: state of the master, counters and followers; only while the panel is open
    esp_err_t handle_ptp(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        web_ptp_status_t *p = big_new<web_ptp_status_t>();
        if (p == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        app_get_ptp_status(*p);
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "started", p->started);
        char identity[24];
        snprintf(identity, sizeof(identity), "%02x%02x%02x.%02x%02x.%02x%02x%02x", p->identity[0], p->identity[1], p->identity[2],
                 p->identity[3], p->identity[4], p->identity[5], p->identity[6], p->identity[7]);
        cJSON_AddStringToObject(root, "clock_identity", identity);
        cJSON_AddNumberToObject(root, "utc_offset", p->utc_offset);
        cJSON_AddStringToObject(root, "utc_offset_source", p->utc_offset_from_gnss ? "gnss" : "setting");
        cJSON *authentication = cJSON_AddObjectToObject(root, "authentication");
        cJSON_AddBoolToObject(authentication, "signing", p->auth_signing);
        cJSON_AddBoolToObject(authentication, "required", p->auth_required);
        static const char *const transport_names[WEB_PTP_TRANSPORTS] = {"l2", "udp4", "udp6"};
        cJSON *ports = cJSON_AddArrayToObject(root, "ports");
        for (size_t t = 0; t < WEB_PTP_TRANSPORTS; ++t)
        {
            const web_ptp_port_t &port = p->ports[t];
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "transport", transport_names[t]);
            cJSON_AddBoolToObject(item, "enabled", port.enabled);
            cJSON_AddStringToObject(item, "state", port.state);
            cJSON_AddNumberToObject(item, "followers", port.followers);
            cJSON_AddNumberToObject(item, "sync", port.sync_sent);
            cJSON_AddNumberToObject(item, "follow_up", port.follow_up_sent);
            cJSON_AddNumberToObject(item, "announce", port.announce_sent);
            cJSON_AddNumberToObject(item, "delay_req", port.delay_req_received);
            cJSON_AddNumberToObject(item, "delay_resp", port.delay_resp_sent);
            cJSON_AddNumberToObject(item, "rate_limited", port.rate_limited);
            cJSON_AddNumberToObject(item, "drops", port.queue_drops);
            cJSON_AddNumberToObject(item, "invalid", port.invalid);
            cJSON_AddNumberToObject(item, "ignored", port.ignored);
            cJSON_AddNumberToObject(item, "rx_timestamp_misses", port.rx_timestamp_misses);
            cJSON_AddNumberToObject(item, "tx_timestamp_misses", port.tx_timestamp_misses);
            cJSON_AddNumberToObject(item, "transmit_failures", port.transmit_failures);
            if (port.transmit_failures > 0)
            {
                static const char *const causes[WEB_PTP_SEND_FAILURES] = {"sign", "encapsulation", "busy", "not_ready", "emac"};
                cJSON *by_cause = cJSON_AddObjectToObject(item, "transmit_failure_causes");
                for (size_t i = 0; i < WEB_PTP_SEND_FAILURES; ++i)
                    cJSON_AddNumberToObject(by_cause, causes[i], port.send_failures[i]);
                cJSON *last = cJSON_AddObjectToObject(item, "last_transmit_failure");
                cJSON_AddStringToObject(last, "cause", port.last_failure < WEB_PTP_SEND_FAILURES ? causes[port.last_failure] : "?");
                cJSON_AddNumberToObject(last, "error", port.last_failure_error);
                cJSON_AddNumberToObject(last, "uptime_s", port.last_failure_s);
            }
            cJSON_AddNumberToObject(item, "foreign_announces", port.foreign_announces);
            cJSON_AddNumberToObject(item, "auth_rejected", port.auth_rejected);
            cJSON_AddNumberToObject(item, "unsigned_refused", port.unsigned_refused);
            json_array_add(ports, item);
        }
        cJSON *followers = cJSON_AddArrayToObject(root, "followers");
        for (size_t i = 0; i < p->follower_count; ++i)
        {
            const web_ptp_follower_t &follower = p->followers[i];
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "transport", transport_names[follower.transport < WEB_PTP_TRANSPORTS ? follower.transport : 0]);
            char mac[WEB_MAC_TEXT_SIZE];
            snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", follower.mac[0], follower.mac[1], follower.mac[2],
                     follower.mac[3], follower.mac[4], follower.mac[5]);
            cJSON_AddStringToObject(item, "mac", mac);
            char port_identity[32];
            const uint8_t *pi = follower.port_identity;
            snprintf(port_identity, sizeof(port_identity), "%02x%02x%02x.%02x%02x.%02x%02x%02x-%u", pi[0], pi[1], pi[2], pi[3], pi[4],
                     pi[5], pi[6], pi[7], static_cast<unsigned>((pi[8] << 8) | pi[9]));
            cJSON_AddStringToObject(item, "port_identity", port_identity);
            cJSON_AddNumberToObject(item, "last_seen_s", follower.last_seen_s);
            json_array_add(followers, item);
        }
        big_delete(p);
        return send_json(req, "200 OK", root);
    }

    // Without login: only the names, for the header of the login page (the FQDN is also in the certificate, which
    // every client gets before the login)
    // Diagnostics panel (review 4.5): only while the panel is open; the stability takes some 10 ms
    esp_err_t handle_diag(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        web_diag_t *d = big_new<web_diag_t>();
        if (d == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        app_get_diag(*d);
        if (d->task_count < WEB_DIAG_TASKS) // this task: the web admin (TLS, JSON)
            d->tasks[d->task_count++] = {"httpd", static_cast<uint32_t>(TASK_STACK), static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr))};
        uint32_t radius_size = 0;
        uint32_t radius_free = 0;
        if (d->task_count < WEB_DIAG_TASKS && radius_task_stack(radius_size, radius_free)) // only once it was started
            d->tasks[d->task_count++] = {"radius", radius_size, radius_free};

        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "servo", d->servo);
        cJSON_AddBoolToObject(root, "servo_valid", d->servo_valid);
        cJSON_AddBoolToObject(root, "loopback_active", d->loopback_active);
        cJSON_AddBoolToObject(root, "from_loopback", d->from_loopback);
        cJSON_AddNumberToObject(root, "offset_ns", d->offset_ns);
        cJSON_AddNumberToObject(root, "noise_ns", d->noise_ns);
        cJSON_AddNumberToObject(root, "free_ppb", d->free_ppb);
        cJSON_AddNumberToObject(root, "cmd_ppb", d->cmd_ppb);
        cJSON_AddNumberToObject(root, "sw_bias_ns", d->sw_bias_ns);
        cJSON_AddNumberToObject(root, "sw_bias_samples", d->sw_bias_samples);
        cJSON_AddNumberToObject(root, "relock_residual_ns", d->relock_residual_ns);
        cJSON_AddNumberToObject(root, "loopback_used", d->loopback_used);
        cJSON_AddNumberToObject(root, "loopback_missing", d->loopback_missing);
        cJSON_AddNumberToObject(root, "loopback_rejected", d->loopback_rejected);
        cJSON_AddNumberToObject(root, "outliers", d->outliers);
        cJSON_AddNumberToObject(root, "steps", d->steps);
        cJSON_AddNumberToObject(root, "command_failures", d->command_failures);
        cJSON_AddNumberToObject(root, "edge_s", static_cast<double>(d->edge_sec));
        cJSON_AddNumberToObject(root, "measurement_ns", d->measurement_ns);
        cJSON_AddNumberToObject(root, "innovation_ns", d->innovation_ns);
        cJSON_AddNumberToObject(root, "clock_ppb", d->clock_ppb);
        if (d->ptp_regs)
        {
            cJSON *regs = cJSON_AddObjectToObject(root, "ptp_regs");
            cJSON_AddNumberToObject(regs, "addend", d->ptp_addend);
            cJSON_AddNumberToObject(regs, "base_addend", d->ptp_base_addend);
            cJSON_AddNumberToObject(regs, "expected_addend", d->ptp_expected_addend);
            cJSON_AddNumberToObject(regs, "sub_second_increment", d->ptp_sub_second_increment);
            cJSON_AddNumberToObject(regs, "timestamp_ctrl", d->ptp_timestamp_ctrl);
            cJSON_AddNumberToObject(regs, "clock_ctrl", d->ptp_clock_ctrl);
        }
        cJSON_AddNumberToObject(root, "holdover_running_s", d->holdover_running_s);
        cJSON_AddNumberToObject(root, "holdovers", d->holdovers);
        cJSON_AddNumberToObject(root, "last_holdover_end_s", static_cast<double>(d->last_holdover_end_s));
        cJSON_AddNumberToObject(root, "last_holdover_s", d->last_holdover_s);
        cJSON_AddNumberToObject(root, "last_holdover_error_ns", d->last_holdover_error_ns);
        cJSON_AddBoolToObject(root, "last_holdover_stepped", d->last_holdover_stepped);
        cJSON *edges = cJSON_AddObjectToObject(root, "pps_edges");
        cJSON_AddNumberToObject(edges, "interval", d->pps_edges_interval);
        cJSON_AddNumberToObject(edges, "phase", d->pps_edges_phase);
        cJSON_AddNumberToObject(edges, "reacquire", d->pps_edges_reacquire);
        cJSON_AddNumberToObject(edges, "no_gnss", d->pps_edges_no_gnss);
        cJSON_AddNumberToObject(edges, "last_s", static_cast<double>(d->pps_last_unused_s));
        cJSON_AddNumberToObject(edges, "reacquired", d->pps_reacquired);
        cJSON_AddNumberToObject(root, "rms_minute_ns", d->rms_minute_ns);
        cJSON_AddNumberToObject(root, "rms_minute_samples", d->rms_minute_samples);
        cJSON_AddNumberToObject(root, "rms_hour_ns", d->rms_hour_ns);
        cJSON_AddNumberToObject(root, "rms_hour_samples", d->rms_hour_samples);
        cJSON_AddNumberToObject(root, "rms_age_s", d->rms_age_s == UINT32_MAX ? -1.0 : static_cast<double>(d->rms_age_s));
        cJSON_AddNumberToObject(root, "stability_samples", d->stability_samples);
        cJSON_AddNumberToObject(root, "stability_source", d->stability_source);
        cJSON *stability = cJSON_AddArrayToObject(root, "stability");
        for (size_t i = 0; i < d->stability_count && i < WEB_DIAG_TAUS; ++i)
        {
            cJSON *row = cJSON_CreateObject();
            cJSON_AddNumberToObject(row, "tau", d->tau_s[i]);
            cJSON_AddNumberToObject(row, "adev", d->adev[i]);
            cJSON_AddNumberToObject(row, "tdev_ns", d->tdev_ns[i]);
            json_array_add(stability, row);
        }
        cJSON_AddNumberToObject(root, "isr_latency_us", d->isr_latency_us);
        json_object_add(root, "isr_bins", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->isr_bins), WEB_DIAG_ISR_BINS));
        cJSON_AddNumberToObject(root, "isr_total", d->isr_total);
        cJSON_AddNumberToObject(root, "isr_max_ns", d->isr_max_ns);
        cJSON_AddBoolToObject(root, "ublox", d->ublox);
        cJSON_AddNumberToObject(root, "qerr_sign", d->qerr_sign);
        cJSON_AddNumberToObject(root, "qerr_samples", d->qerr_samples);
        cJSON_AddNumberToObject(root, "qerr_sd_ns", d->qerr_sd_ns);
        cJSON_AddNumberToObject(root, "qerr_matched", d->qerr_matched);
        cJSON_AddNumberToObject(root, "qerr_unmatched", d->qerr_unmatched);
        cJSON_AddNumberToObject(root, "qerr_invalid", d->qerr_invalid);
        cJSON_AddNumberToObject(root, "tp_messages", d->tp_messages);
        cJSON_AddNumberToObject(root, "tp_last_qerr_ps", d->tp_last_qerr_ps);
        cJSON_AddNumberToObject(root, "tp_last_flags", d->tp_last_flags);
        cJSON_AddNumberToObject(root, "hw_replies", d->hw_replies);
        cJSON_AddNumberToObject(root, "hw_interleaved", d->hw_interleaved);
        cJSON_AddNumberToObject(root, "hw_no_tx_stamp", d->hw_no_tx_stamp);
        cJSON_AddNumberToObject(root, "sw_replies", d->sw_replies);
        cJSON_AddNumberToObject(root, "sw_interleaved", d->sw_interleaved);
        cJSON_AddNumberToObject(root, "shed", d->shed);
        cJSON_AddNumberToObject(root, "receive_rests", d->receive_rests);
        cJSON_AddNumberToObject(root, "eth_receive_rests", d->eth_receive_rests);
        cJSON_AddNumberToObject(root, "lookup_record_hits", d->lookup_record_hits);
        cJSON_AddNumberToObject(root, "lookup_map_hits", d->lookup_map_hits);
        cJSON_AddNumberToObject(root, "lookup_misses", d->lookup_misses);
        cJSON_AddBoolToObject(root, "tx_delay", d->tx_delay);
        cJSON_AddNumberToObject(root, "tx_delay_v4_ns", d->tx_delay_v4_ns);
        cJSON_AddNumberToObject(root, "tx_delay_v4_samples", d->tx_delay_v4_samples);
        cJSON_AddNumberToObject(root, "tx_delay_v6_ns", d->tx_delay_v6_ns);
        cJSON_AddNumberToObject(root, "tx_delay_v6_samples", d->tx_delay_v6_samples);
        json_object_add(root, "tx_delay_min_ns", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->tx_delay_min_ns), 2));
        json_object_add(root, "tx_delay_max_ns", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->tx_delay_max_ns), 2));
        cJSON *tasks = cJSON_AddArrayToObject(root, "tasks");
        for (size_t i = 0; i < d->task_count; ++i)
        {
            cJSON *row = cJSON_CreateObject();
            cJSON_AddStringToObject(row, "name", d->tasks[i].name);
            cJSON_AddNumberToObject(row, "size", d->tasks[i].stack_size);
            cJSON_AddNumberToObject(row, "free", d->tasks[i].least_free);
            json_array_add(tasks, row);
        }
        cJSON_AddNumberToObject(root, "heap_free", d->heap_free);
        cJSON_AddNumberToObject(root, "heap_min_free", d->heap_min_free);
        cJSON_AddNumberToObject(root, "heap_largest_block", d->heap_largest_block);
        // NVS (256 kB, or 24 kB with the partition table before 2026-11; entries of 32 bytes): the settings, the password,
        // the certificates, the TOTP tokens
        nvs_stats_t nvs{};
        if (nvs_get_stats(nullptr, &nvs) == ESP_OK)
        {
            cJSON *n = cJSON_AddObjectToObject(root, "nvs");
            cJSON_AddNumberToObject(n, "used", nvs.used_entries);
            cJSON_AddNumberToObject(n, "available", nvs.available_entries);
            cJSON_AddNumberToObject(n, "total", nvs.total_entries);
            cJSON_AddNumberToObject(n, "settings", (web_settings_stored_size() + 31) / 32);
        }
        cJSON *phase = cJSON_AddArrayToObject(root, "tx_delay_phase");
        for (size_t family = 0; family < 2; ++family)
        {
            cJSON *row = cJSON_CreateObject();
            json_object_add(row, "ns", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->tx_delay_phase_ns[family]), WEB_DIAG_TX_PHASE_BINS));
            json_object_add(row, "n", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->tx_delay_phase_samples[family]), WEB_DIAG_TX_PHASE_BINS));
            json_array_add(phase, row);
        }
        cJSON_AddNumberToObject(root, "uart_overflows", d->uart_overflows);
        cJSON_AddNumberToObject(root, "nmea_sentences", d->nmea_sentences);
        cJSON_AddNumberToObject(root, "nmea_checksum_errors", d->nmea_checksum_errors);
        json_object_add(root, "rmc_phase_bins", cJSON_CreateIntArray(reinterpret_cast<const int *>(d->rmc_phase_bins), WEB_DIAG_RMC_BINS));
        cJSON_AddNumberToObject(root, "ubx_frames", d->ubx_frames);
        cJSON_AddNumberToObject(root, "ubx_naks", d->ubx_naks);
        cJSON_AddNumberToObject(root, "first_resolved_s", static_cast<double>(d->first_resolved_s));
        cJSON_AddNumberToObject(root, "resolved_losses", d->resolved_losses);
        cJSON_AddNumberToObject(root, "first_valid_utc_s", static_cast<double>(d->first_valid_utc_s));
        cJSON_AddNumberToObject(root, "valid_utc_losses", d->valid_utc_losses);
        cJSON_AddBoolToObject(root, "tp_known", d->tp_known);
        cJSON_AddBoolToObject(root, "tp_enabled", d->tp_enabled);
        cJSON_AddBoolToObject(root, "tp_frequency_mode", d->tp_frequency_mode);
        cJSON_AddBoolToObject(root, "tp_length_mode", d->tp_length_mode);
        cJSON_AddNumberToObject(root, "tp_period", d->tp_period);
        cJSON_AddNumberToObject(root, "tp_period_lock", d->tp_period_lock);
        cJSON_AddNumberToObject(root, "tp_length_us", d->tp_length_us);
        cJSON_AddNumberToObject(root, "tp_length_lock_us", d->tp_length_lock_us);
        cJSON_AddBoolToObject(root, "tp_rising", d->tp_rising);
        cJSON_AddBoolToObject(root, "tp_aligned", d->tp_aligned);
        cJSON_AddNumberToObject(root, "tp_time_grid", d->tp_time_grid);
        cJSON_AddNumberToObject(root, "tp_cable_delay_ns", d->tp_cable_delay_ns);
        cJSON_AddNumberToObject(root, "tp_user_delay_ns", d->tp_user_delay_ns);
        cJSON_AddBoolToObject(root, "rf_known", d->rf_known);
        cJSON_AddNumberToObject(root, "rf_noise_per_ms", d->rf_noise_per_ms);
        cJSON_AddNumberToObject(root, "rf_agc_count", d->rf_agc_count);
        cJSON_AddNumberToObject(root, "rf_jam_indicator", d->rf_jam_indicator);
        cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
        big_delete(d);
        crash_dump_info_t crash{};
        crash_dump_get(&crash);
        cJSON *dump = cJSON_AddObjectToObject(root, "crash");
        cJSON_AddBoolToObject(dump, "present", crash.present);
        cJSON_AddStringToObject(dump, "task", crash.task);
        char pc[12];
        snprintf(pc, sizeof(pc), "0x%08lx", static_cast<unsigned long>(crash.pc));
        cJSON_AddStringToObject(dump, "pc", pc);
        cJSON_AddStringToObject(dump, "reason", crash.reason);
        cJSON_AddNumberToObject(dump, "size", crash.size);
        return send_json(req, "200 OK", root);
    }

    // Core dump of the last crash (review E-07): the raw content of the partition (header, ELF core file, checksum),
    // for "idf.py coredump-info --core coredump.bin" (the format is detected). Reading the flash stops the cache for a
    // moment per block, so it is only read on request.
    esp_err_t handle_coredump(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        crash_dump_info_t crash{};
        crash_dump_get(&crash);
        if (!crash.present)
            return send_error(req, "404 Not Found", "No core dump stored");
        static constexpr size_t BLOCK = 2048;
        uint8_t *block = static_cast<uint8_t *>(malloc(BLOCK));
        if (block == nullptr)
            return send_error(req, "503 Service Unavailable", "Out of memory");
        set_security_headers(req, "no-store");
        httpd_resp_set_type(req, "application/octet-stream");
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
        esp_err_t err = ESP_OK;
        for (size_t offset = 0; offset < crash.size && err == ESP_OK; offset += BLOCK)
        {
            const size_t length = std::min<size_t>(BLOCK, crash.size - offset);
            if (!crash_dump_read(offset, block, length))
            {
                err = ESP_FAIL;
                break;
            }
            err = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(block), static_cast<ssize_t>(length));
        }
        secret_free(block); // the core dump holds RAM of the crashed firmware (stacks), secrets among it
        if (err != ESP_OK)
        {
            httpd_resp_send_chunk(req, nullptr, 0);
            return ESP_FAIL; // the connection is closed: the download is visibly incomplete
        }
        return httpd_resp_send_chunk(req, nullptr, 0);
    }

    esp_err_t handle_coredump_erase(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (!crash_dump_erase())
            return send_error(req, "500 Internal Server Error", "The core dump could not be erased");
        return send_ok(req, "Core dump erased.");
    }

    // ---- GNSS console (sub-panel of GNSS and PPS) ----
    // A command typed by the user goes to the receiver as text or as a UBX frame; the reader of the UART records the
    // answers while the page asks for them (custom/gnss_console.h). The firmware itself sends nothing here.
    constexpr int64_t GNSS_COMMAND_INTERVAL_US = 250000; // at most 4 commands per second
    int64_t s_last_gnss_command_us = 0;                  // only the server task

    esp_err_t handle_gnss_command(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
        const cJSON *command = cJSON_GetObjectItemCaseSensitive(root, "command");
        const bool ubx = cJSON_IsString(mode) && strcmp(mode->valuestring, "ubx") == 0;
        const bool text = cJSON_IsString(mode) && strcmp(mode->valuestring, "text") == 0;
        const bool checksum = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "checksum"));
        const bool crlf = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "crlf"));
        char typed[GNSS_CONSOLE_COMMAND_MAX * 2 + 2] = "";
        const bool valid = (ubx || text) && cJSON_IsString(command) && strlen(command->valuestring) < sizeof(typed);
        if (valid)
            strlcpy(typed, command->valuestring, sizeof(typed));
        cJSON_Delete(root);
        if (!valid)
            return send_error(req, "400 Bad Request", "Fields mode (text or ubx) and command expected");
        if (!gnss_uart_running())
            return send_error(req, "409 Conflict", "The UART of the GNSS receiver is not running");
        if (ubx && !web_settings_boot().gnss_ublox)
            return send_error(req, "409 Conflict", "UBX commands need the protocol U-Blox UBX");
        const int64_t now_us = esp_timer_get_time();
        if (s_last_gnss_command_us != 0 && now_us - s_last_gnss_command_us < GNSS_COMMAND_INTERVAL_US)
            return send_error(req, "429 Too Many Requests", "Too many commands, please wait a moment");
        if (!gnss_uart_console_open())
            return send_error(req, "503 Service Unavailable", "Out of memory");

        // Checked and built first, then recorded and sent (the answer comes after the entry of the command)
        char shown[GNSS_CONSOLE_TEXT_SIZE];
        const char *error = nullptr;
        uint8_t bytes[GNSS_CONSOLE_COMMAND_MAX + 5];
        size_t length = 0;
        uint8_t cls = 0;
        uint8_t id = 0;
        uint16_t payload_length = 0;
        if (ubx)
        {
            if (!gnss_console_parse_ubx(typed, &cls, &id, bytes, &payload_length, &error))
                return send_error(req, "400 Bad Request", error);
            gnss_console_describe_ubx(cls, id, bytes, payload_length, shown, sizeof(shown));
        }
        else
        {
            if (!gnss_console_build_text(typed, checksum, crlf, bytes, sizeof(bytes), &length, &error))
                return send_error(req, "400 Bad Request", error);
            snprintf(shown, sizeof(shown), "%.*s%s", static_cast<int>(crlf ? length - 2 : length),
                     reinterpret_cast<const char *>(bytes), crlf ? " <CR><LF>" : "");
        }
        s_last_gnss_command_us = now_us;
        gnss_uart_console_add(GNSS_CONSOLE_SENT, false, shown);
        const bool sent = ubx ? gnss_ubx_send_raw(cls, id, bytes, payload_length, 2000) : gnss_uart_write(bytes, length);
        struct sockaddr_storage peer{};
        char address[INET6_ADDRSTRLEN] = "?";
        if (peer_address(req, peer, false))
            format_address(peer, address, sizeof(address));
        if (!sent)
        {
            gnss_uart_console_add(GNSS_CONSOLE_SENT, false, "(not sent: the receiver was busy)");
            return send_error(req, "503 Service Unavailable", "Not sent: the receiver was busy, please try again");
        }
        ESP_LOGI(TAG, "Web admin: GNSS console command from %s: %s", address, shown);
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddStringToObject(reply, "sent", shown);
        return send_json(req, "200 OK", reply);
    }

    // Entries of the console after the sequence number "after" (query); keeps the recording on for 10 s
    esp_err_t handle_gnss_console(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        uint32_t after = 0;
        char query[48];
        char value[16];
        if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
            httpd_query_key_value(query, "after", value, sizeof(value)) == ESP_OK)
            after = static_cast<uint32_t>(strtoul(value, nullptr, 10));
        if (!gnss_uart_console_open())
            return send_error(req, "503 Service Unavailable", "Out of memory");

        // A number from before a restart of the device: from the start of the ring
        const uint32_t last = gnss_uart_console_last_seq();
        const bool reset = after > last;
        if (reset)
            after = 0;
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "running", gnss_uart_running());
        cJSON_AddBoolToObject(root, "ublox", web_settings_boot().gnss_ublox);
        cJSON_AddBoolToObject(root, "reset", reset);
        cJSON *list = cJSON_AddArrayToObject(root, "entries");
        static const char *const kinds[] = {"sent", "text", "ubx"};
        bool skipped = false;
        gnss_console_entry_t entry{};
        for (size_t count = 0; count < GNSS_CONSOLE_ENTRIES && gnss_uart_console_next(after, &entry); ++count)
        {
            if (count == 0 && after > 0 && entry.seq > after + 1)
                skipped = true; // the page was too slow: older entries were overwritten
            cJSON *item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "seq", entry.seq);
            cJSON_AddStringToObject(item, "kind", entry.kind < 3 ? kinds[entry.kind] : "text");
            cJSON_AddBoolToObject(item, "periodic", entry.periodic);
            cJSON_AddStringToObject(item, "text", entry.text);
            json_array_add(list, item);
            after = entry.seq;
        }
        cJSON_AddBoolToObject(root, "skipped", skipped);
        cJSON_AddNumberToObject(root, "last", after);
        return send_json(req, "200 OK", root);
    }

    // Sky view panel: satellites in view with position, C/N0 per signal and, if the receiver reports it, whether they
    // are used in the fix. The GNSS reader task only copies the GSV and GSA sentences while this is asked for
    // (custom/gnss_sky.h); the parsing and the text are made here. Nothing is sent to the receiver.
    esp_err_t handle_sky(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        const auto now_ms = []() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); };
        // Small blocks only (the PTP signatures and the TLS connections need the heap too): the satellites, about 2 kB,
        // and then the text with the room that they need, 2 to 5 kB
        gnss_sky_t *sky = gnss_sky_open(now_ms()) ? static_cast<gnss_sky_t *>(malloc(sizeof(gnss_sky_t))) : nullptr;
        const uint32_t built_ms = now_ms();
        if (sky == nullptr || !gnss_sky_build(built_ms, sky))
        {
            free(sky);
            return send_out_of_memory(req);
        }
        gnss_sky_judge(built_ms, sky);
        const size_t text_size = gnss_sky_json_size(*sky);
        char *text = static_cast<char *>(malloc(text_size));
        const bool complete = text != nullptr && gnss_sky_json(*sky, text, text_size);
        free(sky);
        esp_err_t err = ESP_OK;
        if (complete)
            err = send_text(req, "200 OK", text);
        else if (text == nullptr)
            err = send_out_of_memory(req);
        else
            err = send_error(req, "500 Internal Server Error", "The answer is too long");
        free(text);
        return err;
    }

    esp_err_t handle_info(httpd_req_t *req)
    {
        char hostname[WEB_HOSTNAME_MAX_LEN + 1];
        const web_settings_t &boot = web_settings_boot();
        web_settings_hostname(boot, hostname, sizeof(hostname));
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "hostname", hostname);
        cJSON_AddStringToObject(root, "fqdn", boot.fqdn);
        // The login page asks for a user name while RADIUS logins are on (the settings in use)
        web_settings_t *running = big_new<web_settings_t>();
        if (running == nullptr) // not "login_user": false while RADIUS logins are on
        {
            cJSON_Delete(root);
            return send_out_of_memory(req);
        }
        web_settings_get_running(*running);
        cJSON_AddBoolToObject(root, "login_user", running->web_login.radius);
        big_delete(running);
        // Only in that state (the answer is as before otherwise): stored security data was lost, logins are refused
        if (security_data_lost())
            cJSON_AddBoolToObject(root, "security_data_lost", true);
        if (nvs_state_usable() && settings_unread_only())
            cJSON_AddBoolToObject(root, "settings_unread", true);
        if (!nvs_state_usable())
            cJSON_AddStringToObject(root, "nvs_error", esp_err_to_name(nvs_state_error()));
        return send_json(req, "200 OK", root);
    }

    esp_err_t handle_allow_list(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req);
        if (root == nullptr)
            return ESP_OK;
        cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "entries");
        web_allow_entry_t entries[WEB_ALLOW_LIST_MAX]{};
        size_t count = 0;
        char err[96] = "";
        if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) > static_cast<int>(WEB_ALLOW_LIST_MAX))
            snprintf(err, sizeof(err), "At most %u entries", static_cast<unsigned>(WEB_ALLOW_LIST_MAX));
        else
        {
            cJSON *item = nullptr;
            cJSON_ArrayForEach(item, list)
            {
                if (!cJSON_IsString(item) || strlen(item->valuestring) > 50 || !web_auth_parse_cidr(item->valuestring, entries[count]))
                {
                    snprintf(err, sizeof(err), "Entry %u is not an address or CIDR network", static_cast<unsigned>(count + 1));
                    break;
                }
                ++count;
            }
        }
        cJSON_Delete(root);
        if (err[0] != '\0')
            return send_error(req, "400 Bad Request", err);
        struct sockaddr_storage peer{};
        peer_address(req, peer, false);
        const esp_err_t result = web_auth_set_allow_list(entries, count, peer);
        if (result == ESP_ERR_INVALID_STATE)
            return send_error(req, "409 Conflict", "Refused: your own address would not be allowed any more");
        if (result != ESP_OK)
            return send_error(req, "500 Internal Server Error", "Allow-list could not be stored");
        return send_ok(req, count == 0 ? "Allow-list cleared: every source address may connect." : "Allow-list stored and active.");
    }

    // ---- TLS certificate of the web admin ----
    // Closes every connection, so that the browser connects again with the certificate in use now. Runs in the
    // server task after the handler that changed it has sent its answer.
    void close_sessions_work(void *)
    {
        size_t count = MAX_SOCKETS;
        int fds[MAX_SOCKETS];
        if (httpd_get_client_list(s_server, &count, fds) != ESP_OK)
            return;
        for (size_t i = 0; i < count; ++i)
            if (!async_socket_close_later(fds[i])) // a request waiting for RADIUS: closed after its answer
                httpd_sess_trigger_close(s_server, fds[i]);
    }

    // New connections use identity: a TLS session copies the certificate and key when it starts, and starts in this
    // same task (transport_open), so no lock is needed
    void use_identity(const web_tls_identity_t &identity)
    {
        s_identity = identity;
        s_tls_config.servercert_buf = s_identity.certificate;
        s_tls_config.servercert_bytes = s_identity.certificate_length;
        s_tls_config.serverkey_buf = s_identity.key;
        s_tls_config.serverkey_bytes = s_identity.key_length;
    }

    esp_err_t handle_tls_get(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = cJSON_CreateObject();
        if (!add_tls_json(root))
        {
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        return send_json(req, "200 OK", root);
    }

    // {"mode":"own","certificate":"<PEM chain>","key":"<PEM>"} (certificate or key empty or missing: the stored one)
    // or {"mode":"self"}
    esp_err_t handle_tls_post(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        cJSON *root = read_json(req, TLS_BODY_MAX);
        if (root == nullptr)
            return ESP_OK;
        const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
        const cJSON *certificate = cJSON_GetObjectItemCaseSensitive(root, "certificate");
        const cJSON *key = cJSON_GetObjectItemCaseSensitive(root, "key");
        char err[192] = "";
        bool ok = false;
        bool own = false;
        bool device_side = false; // a refusal for a cause on the device (a lack of memory, a check that could not be made)
        web_tls_identity_t identity{};
        if (!cJSON_IsString(mode) || (strcmp(mode->valuestring, "own") != 0 && strcmp(mode->valuestring, "self") != 0))
            snprintf(err, sizeof(err), "mode: own or self");
        else if ((own = strcmp(mode->valuestring, "own") == 0) && ((certificate != nullptr && !cJSON_IsString(certificate)) || (key != nullptr && !cJSON_IsString(key))))
            snprintf(err, sizeof(err), "certificate and key: text (PEM) expected");
        else
            ok = web_tls_set(own, own && certificate != nullptr ? certificate->valuestring : nullptr, own && key != nullptr ? key->valuestring : nullptr,
                             identity, err, sizeof(err), &device_side);
        cJSON_Delete(root);
        // A refusal for a cause on the device is 503, as every refusal without memory (Web-API-Documentation.md)
        if (!ok)
            return send_error(req, device_side ? "503 Service Unavailable" : "400 Bad Request", err);
        use_identity(identity);
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddStringToObject(reply, "message", own ? "Own certificate stored and in use. The page connects again with it."
                                                      : "The self-signed certificate is in use again. The page connects again with it.");
        // Without memory for the information on the certificate (add_tls_json() false: its copy, not an allocation of
        // cJSON) or for a part of the answer (send_json()): 503, not a success without "tls", although the change is
        // made; the connections are closed all the same
        esp_err_t send_err = ESP_OK;
        if (add_tls_json(reply))
            send_err = send_json(req, "200 OK", reply);
        else
        {
            cJSON_Delete(reply);
            send_err = send_out_of_memory(req);
        }
        httpd_queue_work(s_server, close_sessions_work, nullptr);
        return send_err;
    }

    // ---- Configuration file ----
    // The TOTP tokens of a configuration file (auth/auth_transfer.h)
    struct config_tokens_t
    {
        auth_totp_token_t token[TOTP_TOKENS_MAX];
    };

    // Export: the settings in use (secrets included) and the allow-list as a JSON file. A read that carries secrets:
    // besides the session it needs the CSRF header, which a page of another site cannot set, and a browser that sends
    // Sec-Fetch-Site must say same-origin.
    esp_err_t handle_config_export(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, false, token) != gate_t::passed)
            return ESP_OK;
        char csrf[WEB_CSRF_TOKEN_HEX_LEN + 2];
        char fetch_site[32];
        if (!header(req, "X-CSRF-Token", csrf, sizeof(csrf)) || !web_auth_csrf_valid(token, csrf) ||
            (header(req, "Sec-Fetch-Site", fetch_site, sizeof(fetch_site)) && strcmp(fetch_site, "same-origin") != 0))
            return send_error(req, "403 Forbidden", "Request rejected (origin or CSRF token)");
        web_settings_t *running = big_new<web_settings_t>(); // about 5.5 kB: not on the server task stack
        cJSON *root = cJSON_CreateObject();
        if (running == nullptr || root == nullptr)
        {
            big_delete(running);
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(*running);
        cJSON_AddNumberToObject(root, CONFIG_MARKER, CONFIG_FORMAT);
        settings_to_json(cJSON_AddObjectToObject(root, "settings"), *running, true);
        char host[WEB_HOSTNAME_MAX_LEN + 1];
        web_settings_hostname(*running, host, sizeof(host));
        big_delete(running); // zeroed: no secrets left on the heap
        cJSON_AddStringToObject(root, "hostname", host);
        cJSON_AddStringToObject(root, "firmware", get_app_metadata()->version);
        const time_t now = time(nullptr);
        if (now > 1767225600) // after 2026-01-01: the clock is set
        {
            struct tm utc{};
            gmtime_r(&now, &utc);
            char text[32];
            strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
            cJSON_AddStringToObject(root, "exported", text);
        }
        cJSON *allow = cJSON_AddArrayToObject(root, "allow_list");
        web_allow_entry_t entries[WEB_ALLOW_LIST_MAX];
        const size_t count = web_auth_allow_list(entries, WEB_ALLOW_LIST_MAX);
        for (size_t i = 0; i < count; ++i)
        {
            char text[64];
            web_auth_format_cidr(entries[i], text, sizeof(text));
            json_array_add(allow, cJSON_CreateString(text));
        }
        cJSON *tls = cJSON_AddObjectToObject(root, "tls");
        cJSON_AddStringToObject(tls, "mode", s_identity.own ? "own" : "self");
        if (web_tls_own_certificate_pem() != nullptr && web_tls_own_key_pem() != nullptr)
        {
            cJSON_AddStringToObject(tls, "certificate", web_tls_own_certificate_pem());
            cJSON_AddStringToObject(tls, "key", web_tls_own_key_pem());
        }
        // The local password as stored (its PBKDF2 record, or the default) and the TOTP tokens with their keys
        // (auth/auth_transfer.h). A lost password is left out: an import of the file keeps the password then.
        auth_password_t password{};
        const secret_wipe_t wipe_password(&password, sizeof(password));
        if (web_auth_password_export(password))
            json_object_add(root, AUTH_PASSWORD_MEMBER, auth_password_json(password));
        config_tokens_t *tokens = big_new<config_tokens_t>(); // about 2.6 kB: not on the server task stack
        if (tokens == nullptr)
        {
            cJSON_Delete(root);
            return send_out_of_memory(req);
        }
        cJSON *totp = cJSON_AddArrayToObject(root, AUTH_TOKENS_MEMBER);
        const size_t token_count = totp_store_export(tokens->token, TOTP_TOKENS_MAX);
        for (size_t i = 0; i < token_count; ++i)
            json_array_add(totp, auth_totp_token_json(tokens->token[i]));
        big_delete(tokens); // zeroed: the keys of the tokens
        char *text = cJSON_Print(root);
        cJSON_Delete(root);
        if (text == nullptr || cjson_mem_failed()) // not a file with a setting missing
        {
            cJSON_free(text);
            return send_out_of_memory(req);
        }
        char disposition[96];
        snprintf(disposition, sizeof(disposition), "attachment; filename=\"timeserver-config-%s.json\"", host);
        set_security_headers(req, "no-store");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Content-Disposition", disposition);
        const size_t length = strlen(text);
        const esp_err_t err = httpd_resp_send(req, text, static_cast<ssize_t>(length));
        cJSON_free(text); // zeroed (sys/cjson_mem.cpp): it contains the secrets
        ESP_LOGI(TAG, "Web admin: configuration exported");
        return err;
    }

    // Import: every setting and the allow-list from a configuration file, checked like Apply and Save. A field the
    // file lacks gets its default. Without a change of the network settings the set is saved and takes effect (with
    // a restart if a restart field changed); with one it is applied like Apply (confirmation within 120 s) and saved
    // by the user afterwards.
    esp_err_t handle_config_import(httpd_req_t *req)
    {
        char token[WEB_SESSION_TOKEN_HEX_LEN + 1];
        if (check_session(req, true, token) != gate_t::passed)
            return ESP_OK;
        if (s_pending->active)
            return send_error(req, "409 Conflict", "Confirm or wait for the pending network change first");
        cJSON *root = read_json(req, CONFIG_BODY_MAX, CONFIG_JSON_MAX_SEPARATORS);
        if (root == nullptr)
            return ESP_OK;

        struct sets_t
        {
            web_settings_t running, defaults, candidate;
            web_allow_entry_t entries[WEB_ALLOW_LIST_MAX];
            web_settings_t saved;     // the saved settings (web_login.totp_local: the lock-out rules)
            auth_password_t password; // "web_password" of the file
            config_tokens_t tokens;   // "totp_tokens" of the file
            size_t token_count;
            bool now_only[TOTP_TOKENS_MAX]; // tokens stored before the settings in any case (auth_totp_plan())
            char current[WEB_PASSWORD_MAX_LEN + 1]; // "current_password" of the request (not of the file)
        };
        sets_t *sets = big_new<sets_t>();
        if (sets == nullptr)
        {
            cJSON_Delete(root);
            return send_error(req, "503 Service Unavailable", "Out of memory");
        }
        web_settings_get_running(sets->running);
        web_settings_defaults(sets->defaults);
        char err[192] = ""; // the longest message of web_tls has 129 characters
        bool ok = true;
        bool no_memory = false; // a 503, not a 400, when the import lacked memory
        const cJSON *format = cJSON_GetObjectItemCaseSensitive(root, CONFIG_MARKER);
        cJSON *settings = cJSON_GetObjectItemCaseSensitive(root, "settings");
        const cJSON *allow = cJSON_GetObjectItemCaseSensitive(root, "allow_list");
        const bool has_allow = allow != nullptr; // the file has an allow-list (allow is gone with root below)
        size_t allow_count = 0;
        if (!cJSON_IsNumber(format))
        {
            snprintf(err, sizeof(err), "This is no configuration file of ESP32 Time Server");
            ok = false;
        }
        else if (format->valuedouble != CONFIG_FORMAT)
        {
            snprintf(err, sizeof(err), "Configuration file: format %d is not supported", format->valueint); // valueint is clamped by cJSON
            ok = false;
        }
        else if (!cJSON_IsObject(settings))
        {
            snprintf(err, sizeof(err), "Configuration file: the settings are missing");
            ok = false;
        }
        else if (allow != nullptr && (!cJSON_IsArray(allow) || cJSON_GetArraySize(allow) > static_cast<int>(WEB_ALLOW_LIST_MAX)))
        {
            snprintf(err, sizeof(err), "Configuration file: allow-list of at most %u entries expected", static_cast<unsigned>(WEB_ALLOW_LIST_MAX));
            ok = false;
        }
        else
        {
            const cJSON *item = nullptr;
            cJSON_ArrayForEach(item, allow)
            {
                if (!cJSON_IsString(item) || strlen(item->valuestring) > 50 || !web_auth_parse_cidr(item->valuestring, sets->entries[allow_count]))
                {
                    snprintf(err, sizeof(err), "Configuration file: allow-list entry %u is not an address or CIDR network",
                             static_cast<unsigned>(allow_count + 1));
                    ok = false;
                    break;
                }
                ++allow_count;
            }
        }
        // The settings onto the defaults: every field of the file replaces its value, a missing one keeps the default
        ok = ok && settings_from_json(settings, sets->defaults, sets->candidate, err, sizeof(err));
        // "tls" (optional; files of older firmware have none): {"mode":"self"} or {"mode":"own","certificate","key"}
        cJSON *tls = ok ? cJSON_GetObjectItemCaseSensitive(root, "tls") : nullptr;
        const bool has_tls = tls != nullptr;
        bool tls_own = false;
        char *tls_cert = nullptr;
        char *tls_key = nullptr;
        if (has_tls)
        {
            const cJSON *mode = cJSON_GetObjectItemCaseSensitive(tls, "mode");
            const cJSON *certificate = cJSON_GetObjectItemCaseSensitive(tls, "certificate");
            const cJSON *key = cJSON_GetObjectItemCaseSensitive(tls, "key");
            if (!cJSON_IsObject(tls) || !cJSON_IsString(mode) || (strcmp(mode->valuestring, "own") != 0 && strcmp(mode->valuestring, "self") != 0))
            {
                snprintf(err, sizeof(err), "Configuration file: tls.mode must be own or self");
                ok = false;
            }
            else if ((tls_own = strcmp(mode->valuestring, "own") == 0) && (!cJSON_IsString(certificate) || !cJSON_IsString(key)))
            {
                snprintf(err, sizeof(err), "Configuration file: tls needs the certificate and the key with mode own");
                ok = false;
            }
            else if (tls_own)
            {
                tls_cert = strdup(certificate->valuestring);
                tls_key = strdup(key->valuestring);
                if (tls_cert == nullptr || tls_key == nullptr)
                {
                    snprintf(err, sizeof(err), "Out of memory");
                    ok = false;
                    no_memory = true;
                }
            }
        }
        const auto free_tls = [&]() {
            if (tls_key != nullptr)
                mbedtls_platform_zeroize(tls_key, strlen(tls_key));
            free(tls_cert);
            free(tls_key);
            tls_cert = tls_key = nullptr;
        };
        // "web_password", "totp_tokens" (optional: a file without them keeps the password or the tokens) and
        // "current_password", which the page adds when it is typed (as /api/password needs the current one). That one is
        // only looked at when the file changes the password (below): copied here as it is, refused nowhere else.
        const cJSON *password_item = ok ? cJSON_GetObjectItemCaseSensitive(root, AUTH_PASSWORD_MEMBER) : nullptr;
        const cJSON *tokens_item = ok ? cJSON_GetObjectItemCaseSensitive(root, AUTH_TOKENS_MEMBER) : nullptr;
        const bool has_password = password_item != nullptr;
        const bool has_tokens = tokens_item != nullptr;
        if (ok && has_password)
            ok = auth_password_from_json(password_item, sets->password, err, sizeof(err));
        if (ok && has_tokens)
            ok = auth_totp_tokens_from_json(tokens_item, sets->tokens.token, TOTP_TOKENS_MAX, sets->token_count, err, sizeof(err));
        // A last_step after the time step of now refuses every code of the token (only while the clock is set)
        size_t late = 0;
        if (ok && has_tokens && !auth_totp_steps_valid(sets->tokens.token, sets->token_count, totp_store_time_ok() ? time(nullptr) : 0, late))
        {
            snprintf(err, sizeof(err), "Configuration file: TOTP token %u: last_step is later than the time step of now (every code would be refused)",
                     static_cast<unsigned>(late + 1));
            ok = false;
        }
        const auth_current_t current = auth_current_password_from_json(root, sets->current, sizeof(sets->current));
        cJSON_Delete(root);
        web_tls_info_t *tls_info = ok && tls_own ? big_new<web_tls_info_t>() : nullptr;
        if (ok && tls_own && tls_info == nullptr)
        {
            snprintf(err, sizeof(err), "Out of memory");
            ok = false;
            no_memory = true;
        }
        // The certificate is checked with the rest, before anything is applied
        bool tls_device_side = false;
        if (!ok || !settings_valid(sets->candidate, err, sizeof(err)) ||
            !login_change_allowed(token, sets->running, sets->candidate, err, sizeof(err), false) ||
            (tls_own && !web_tls_check_own(tls_cert, tls_key, *tls_info, err, sizeof(err), &tls_device_side)))
        {
            big_delete(tls_info);
            free_tls();
            big_delete(sets);
            // The own certificate refused for a cause on the device: 503 with its text, as /api/tls
            return send_error(req, no_memory || tls_device_side ? "503 Service Unavailable" : "400 Bad Request", err);
        }
        big_delete(tls_info);
        // The password and the TOTP tokens: checked before anything is stored. A change of the network settings is
        // applied, not saved, until it is confirmed: the tokens of users not in the file are kept until then.
        const bool network_changed = web_settings_network_differs(sets->candidate, sets->running);
        const char *refused_status = nullptr;
        bool saved_no_memory = false;
        bool saved_unreadable = false;
        const bool saved = web_settings_get_saved(sets->saved, &saved_no_memory, &saved_unreadable);
        if (saved_no_memory || saved_unreadable) // not "nothing saved": its web_login is not known
        {
            free_tls();
            big_delete(sets);
            return send_error(req, "503 Service Unavailable", saved_no_memory ? "Out of memory" : "The saved settings cannot be read");
        }
        {
            char own[WEB_SESSION_USER_SIZE] = "";
            bool session_radius = false;
            bool session_totp = false;
            web_auth_session_login(token, own, sizeof(own), session_radius, session_totp);
            auth_import_facts_t facts{};
            facts.running_totp_local = sets->running.web_login.totp_local;
            facts.running_totp_radius = sets->running.web_login.totp_radius;
            facts.saved_totp_local = saved && sets->saved.web_login.totp_local; // nothing saved: the defaults (off)
            facts.saved_totp_radius = saved && sets->saved.web_login.totp_radius;
            facts.candidate_totp_local = sets->candidate.web_login.totp_local;
            facts.candidate_totp_radius = sets->candidate.web_login.totp_radius;
            facts.file_has_tokens = has_tokens;
            facts.file_has_admin = has_tokens && auth_totp_list_has(sets->tokens.token, sets->token_count, AUTH_WEB_LOCAL_USER);
            facts.device_has_admin = totp_store_has(AUTH_WEB_LOCAL_USER);
            facts.session_radius = session_radius;
            facts.file_has_session_user = has_tokens && auth_totp_list_has(sets->tokens.token, sets->token_count, own);
            facts.device_has_session_user = own[0] != '\0' && totp_store_has(own);
            // The tokens of admin and of the own user while their code is required: stored before the settings, never in
            // the slot of a token that is deleted after the settings are saved
            for (size_t k = 0; k < sets->token_count; ++k)
                sets->now_only[k] = (strcmp(sets->tokens.token[k].user, AUTH_WEB_LOCAL_USER) == 0 && auth_import_admin_code_required(facts)) ||
                                    (own[0] != '\0' && strcmp(sets->tokens.token[k].user, own) == 0 && auth_import_own_code_required(facts));
            switch (auth_import_totp_check(facts))
            {
            case auth_import_refusal_t::none:
                break;
            case auth_import_refusal_t::admin_token_needed:
                refused_status = "400 Bad Request";
                snprintf(err, sizeof(err), "Set up a TOTP token for admin first: the local login would be impossible without it.");
                break;
            case auth_import_refusal_t::admin_token_missing:
                refused_status = "400 Bad Request";
                snprintf(err, sizeof(err), "Configuration file: web_login.totp_local requires a TOTP code for admin, but the list totp_tokens has no token for admin");
                break;
            case auth_import_refusal_t::admin_token_in_use:
                refused_status = "409 Conflict";
                snprintf(err, sizeof(err), "The file has no TOTP token for admin: switch off \"Required for the local user\" first (in use and saved), admin could not log in without the token");
                break;
            case auth_import_refusal_t::own_token_in_use:
                refused_status = "409 Conflict";
                snprintf(err, sizeof(err), "The file has no TOTP token for your user: your own token cannot be deleted while the second factor is required for your login");
                break;
            }
        }
        if (refused_status == nullptr && has_tokens)
        {
            size_t bad = 0;
            auth_totp_plan_result_t why = auth_totp_plan_result_t::ok;
            const esp_err_t check = totp_store_replace_check(sets->tokens.token, sets->now_only, sets->token_count, network_changed, &bad, &why);
            if (check == ESP_ERR_INVALID_STATE)
            {
                refused_status = "409 Conflict";
                snprintf(err, sizeof(err), "Configuration file: TOTP token %u: the stored token of this user was lost, a new one needs an erase of NVS over the USB port",
                         static_cast<unsigned>(bad + 1));
            }
            else if (check == ESP_ERR_NVS_NOT_ENOUGH_SPACE)
            {
                refused_status = "507 Insufficient Storage";
                snprintf(err, sizeof(err), "%s", IMPORT_ROOM_MESSAGE); // the room check of the tokens alone
            }
            else if (check != ESP_OK && why == auth_totp_plan_result_t::no_slot_now)
            {
                refused_status = "507 Insufficient Storage";
                snprintf(err, sizeof(err), "Configuration file: TOTP token %u: no free slot before the settings are saved, and a TOTP code is required for its user: first delete the TOTP token of a user who is not in the file",
                         static_cast<unsigned>(bad + 1));
            }
            else if (check != ESP_OK)
            {
                refused_status = "507 Insufficient Storage";
                snprintf(err, sizeof(err), network_changed ? "Configuration file: TOTP token %u: no free slot while the tokens of users not in the file are kept (the network settings change: import the file again once they are saved)"
                                                           : "Configuration file: TOTP token %u: no free slot (the slots of lost tokens stay theirs)",
                         static_cast<unsigned>(bad + 1));
            }
        }
        // A record of the default password is the default password (its warning stays right); then the same record as the
        // one in use changes nothing and needs no current password
        if (refused_status == nullptr && has_password && !web_auth_password_default_hash(sets->password))
        {
            refused_status = "500 Internal Server Error"; // nothing written
            snprintf(err, sizeof(err), "The password of the file could not be checked");
        }
        const bool password_changes = has_password && !web_auth_password_same(sets->password);
        if (refused_status == nullptr && has_password && web_auth_password_lost())
        {
            refused_status = "409 Conflict";
            snprintf(err, sizeof(err), "The stored password was lost: an import cannot replace it (erase NVS over the USB port, see the README)");
        }
        struct sockaddr_storage peer{};
        peer_address(req, peer, false);
        // The allow-list of the file must allow this request's address (web_auth_set_allow_list() checks it again)
        if (refused_status == nullptr && has_allow && !web_auth_allow_list_allows(sets->entries, allow_count, peer))
        {
            refused_status = "409 Conflict";
            snprintf(err, sizeof(err), "Refused: the allow-list of the file does not allow your own address");
        }
        // NVS has room for every write of the import (allow-list, own TLS pair, password, the TOTP tokens stored before
        // the settings) and afterwards for writing the settings: checked before the first write
        if (refused_status == nullptr)
        {
            auth_nvs_write_t writes[4] = {};
            size_t n = 0;
            if (has_allow)
                web_auth_allow_list_nvs(writes[n].new_entries, writes[n].old_entries), ++n;
            if (has_tls)
                web_tls_set_nvs(tls_own, tls_cert, tls_key, writes[n].new_entries, writes[n].old_entries), ++n;
            if (password_changes)
                web_auth_password_nvs(sets->password, writes[n].new_entries, writes[n].old_entries), ++n;
            if (has_tokens)
                totp_store_replace_nvs(sets->tokens.token, sets->now_only, sets->token_count, network_changed, writes[n].new_entries,
                                       writes[n].old_entries),
                    ++n;
            nvs_stats_t stats{};
            const size_t needed = auth_import_nvs_needed(writes, n, web_tls_nvs_entries_max(web_settings_stored_size()));
            if (nvs_get_stats(nullptr, &stats) == ESP_OK && stats.available_entries < needed)
            {
                refused_status = "507 Insufficient Storage";
                ESP_LOGW(TAG, "Web admin: the import needs %u free NVS entries, %u are free", static_cast<unsigned>(needed),
                         static_cast<unsigned>(stats.available_entries));
                snprintf(err, sizeof(err), "%s", IMPORT_ROOM_MESSAGE);
            }
        }
        // Last, so that a wrong current password is counted only for an import that would be done otherwise
        if (refused_status == nullptr && password_changes)
        {
            if (web_auth_login_wait_seconds(peer) > 0)
            {
                refused_status = "429 Too Many Requests";
                snprintf(err, sizeof(err), "Too many failed password checks, please wait");
            }
            else if (current == auth_current_t::invalid)
            {
                refused_status = "400 Bad Request"; // not counted
                snprintf(err, sizeof(err), "current_password: a text of at most 128 characters expected");
            }
            else if (current == auth_current_t::missing)
            {
                refused_status = "403 Forbidden"; // not counted
                snprintf(err, sizeof(err), "The file changes the password of this page: type the current password");
            }
            else if (!web_auth_verify_current_password(peer, sets->current, strlen(sets->current)))
            {
                refused_status = "403 Forbidden"; // counted
                snprintf(err, sizeof(err), "Wrong current password");
            }
        }
        if (refused_status != nullptr)
        {
            free_tls();
            big_delete(sets);
            return send_error(req, refused_status, err);
        }
        // The allow-list first (its refusal of this request's address was decided above)
        if (has_allow)
        {
            const esp_err_t result = web_auth_set_allow_list(sets->entries, allow_count, peer);
            if (result != ESP_OK)
            {
                free_tls();
                big_delete(sets);
                return result == ESP_ERR_INVALID_STATE
                           ? send_error(req, "409 Conflict", "Refused: the allow-list of the file does not allow your own address")
                           : send_error(req, "500 Internal Server Error", "Allow-list could not be stored");
            }
        }
        // The certificate: stored now, new connections use it (the import closes them below when it changed)
        bool tls_changed = false;
        if (has_tls)
        {
            web_tls_identity_t identity{};
            bool device_side = false;
            const bool stored = web_tls_set(tls_own, tls_cert, tls_key, identity, err, sizeof(err), &device_side);
            free_tls();
            if (!stored)
            {
                big_delete(sets);
                return send_error(req, device_side ? "503 Service Unavailable" : "500 Internal Server Error", err);
            }
            tls_changed = strcmp(identity.fingerprint, s_identity.fingerprint) != 0;
            use_identity(identity);
        }
        // A failure from here on: the answer says whether the password and the TOTP tokens of the file are in use
        // already. After a change of the certificate the connections are closed as well: they would keep the old
        // certificate while the page reloads over new ones (seen in ESP32-ConsoleServer).
        bool password_changed = false;
        bool tokens_changed = false;
        // Tokens of users not in the file that a change of the network settings keeps for now (the warning of the answer)
        const bool others_kept = has_tokens && network_changed && totp_store_has_others(sets->tokens.token, sets->token_count);
        const auto fail_stored = [&](const char *message, esp_err_t cause) {
            big_delete(sets);
            const bool no_memory = cause == ESP_ERR_NO_MEM; // 503, as every answer that lacked memory
            cJSON *reply = cJSON_CreateObject();
            cJSON_AddStringToObject(reply, "error", no_memory ? "Out of memory" : message);
            cJSON_AddBoolToObject(reply, "password_changed", password_changed);
            cJSON_AddBoolToObject(reply, "totp_tokens_changed", tokens_changed);
            const esp_err_t send_err = send_json(req, no_memory ? "503 Service Unavailable" : "500 Internal Server Error", reply);
            if (tls_changed)
                httpd_queue_work(s_server, close_sessions_work, nullptr);
            return send_err;
        };
        // The password, then the tokens of the file: both before the settings, which may require them (the checks
        // above). The other sessions end when the password changes (as /api/password). The tokens of users not in the
        // file are deleted only once the settings are saved (below).
        if (password_changes)
        {
            const esp_err_t result = web_auth_import_password(sets->password, token);
            if (result != ESP_OK)
            {
                ESP_LOGW(TAG, "Web admin: the imported password could not be stored (%s)", esp_err_to_name(result));
                return fail_stored("The password could not be stored", result);
            }
            password_changed = true;
        }
        if (has_tokens)
        {
            const esp_err_t result = totp_store_replace(sets->tokens.token, sets->now_only, sets->token_count, network_changed, &tokens_changed);
            if (result != ESP_OK)
            {
                snprintf(err, sizeof(err), "The TOTP tokens could not be stored (%s)", esp_err_to_name(result));
                return fail_stored(err, result);
            }
        }
        const bool restart = web_settings_restart_fields_differ(sets->candidate, sets->running);
        esp_err_t write_err = ESP_OK;
        const char *message = nullptr;
        if (network_changed)
        {
            // Network settings are only saved once they work: as with Apply
            if (restart)
            {
                write_err = web_settings_save_oneshot(sets->candidate, true);
                message = "Configuration imported. The device restarts once with it: confirm the network settings within 120 s, then save them.";
            }
            else
            {
                if (!web_net_apply(app_eth_netif(), sets->candidate, &sets->running))
                    ESP_LOGW(TAG, "Web admin: some network settings could not be applied");
                start_network_confirmation(sets->running, sets->candidate, false);
                message = "Configuration imported, not saved yet: confirm the network settings within 120 s, then save them.";
            }
        }
        else
        {
            write_err = web_settings_save(sets->candidate);
            message = restart ? "Configuration imported and saved. The device restarts with it." : "Configuration imported and saved.";
        }
        if (write_err != ESP_OK)
            return fail_stored("Settings could not be written to NVS", write_err); // the certificate, password and tokens are stored
        // The tokens of users not in the file: deleted now that the settings of the file are saved, and the tokens of the
        // file that wait for their slots stored. Not while a change of the network settings waits: a restart before they
        // are saved (also the one when they are not confirmed) loads the saved settings, which may require a token the
        // file would delete (the plan used no such slot then).
        bool tokens_complete = true;
        const bool tokens_kept = has_tokens && network_changed && others_kept; // a stored user is missing from the file
        if (has_tokens && !network_changed)
        {
            bool deleted = false;
            tokens_complete = totp_store_finish_replace(sets->tokens.token, sets->token_count, &deleted) == ESP_OK;
            tokens_changed = tokens_changed || deleted;
        }
        if (!restart)
        {
            web_settings_set_running(sets->candidate);
            app_apply_live_settings(sets->candidate);
            radius_use_settings(sets->candidate, false);
            if (network_changed)
                app_network_settings_changed();
            else
                web_settings_end_oneshot(); // saved and in use: the next restart loads the same values
        }
        big_delete(sets); // zeroed: no secrets left on the heap
        ESP_LOGI(TAG, "Web admin: configuration imported%s%s%s%s", network_changed ? " (network: waiting for the confirmation)" : "",
                 restart ? ", restarting" : "", password_changed ? ", password changed" : "", tokens_changed ? ", TOTP tokens changed" : "");

        cJSON *reply = cJSON_CreateObject();
        cJSON_AddBoolToObject(reply, "ok", true);
        cJSON_AddStringToObject(reply, "message", message);
        cJSON_AddBoolToObject(reply, "restart", restart);
        cJSON_AddBoolToObject(reply, "network_changed", network_changed);
        cJSON_AddBoolToObject(reply, "saved", !network_changed);
        cJSON_AddBoolToObject(reply, "password_changed", password_changed);
        cJSON_AddBoolToObject(reply, "totp_tokens_changed", tokens_changed);
        if (!tokens_complete)
            cJSON_AddStringToObject(reply, "warning", "The TOTP tokens could not all be replaced: check them under Security");
        else if (tokens_kept)
            cJSON_AddStringToObject(reply, "warning", "The TOTP tokens of users not in the file were kept: import the file again once the network settings are saved");
        if (!restart)
            add_confirm_info(reply);
        const esp_err_t send_err = send_json(req, "200 OK", reply);
        if (restart)
            schedule_restart("web_admin_configuration_imported");
        else if (tls_changed)
            httpd_queue_work(s_server, close_sessions_work, nullptr);
        return send_err;
    }

    struct route_t
    {
        const char *uri = nullptr;
        httpd_method_t method = HTTP_GET;
        esp_err_t (*handler)(httpd_req_t *) = nullptr;
    };

    // Every request starts with no failed allocation of cJSON: send_json() and send_message() answer 503 when one
    // fails while the request is served (sys/cjson_mem.h)
    esp_err_t dispatch(httpd_req_t *req)
    {
        cjson_mem_watch_begin();
        return static_cast<const route_t *>(req->user_ctx)->handler(req);
    }

    bool register_handlers(httpd_handle_t server)
    {
        static const route_t routes[] = {
            {"/", HTTP_GET, handle_index},
            {"/app.js", HTTP_GET, handle_js},
            {"/app.css", HTTP_GET, handle_css},
            {"/i18n.js", HTTP_GET, handle_i18n},
            {"/favicon.ico", HTTP_GET, handle_favicon},
            {"/api/login", HTTP_POST, handle_login},
            {"/api/logout", HTTP_POST, handle_logout},
            {"/api/state", HTTP_GET, handle_state},
            {"/api/apply", HTTP_POST, handle_apply},
            {"/api/save", HTTP_POST, handle_save},
            {"/api/config", HTTP_GET, handle_config_export},
            {"/api/config", HTTP_POST, handle_config_import},
            {"/api/network/confirm", HTTP_POST, handle_confirm},
            {"/api/factory-reset", HTTP_POST, handle_factory_reset},
            {"/api/password", HTTP_POST, handle_password},
            {"/api/allow-list", HTTP_POST, handle_allow_list},
            {"/api/tls", HTTP_GET, handle_tls_get},
            {"/api/tls", HTTP_POST, handle_tls_post},
            {"/api/reboot", HTTP_POST, handle_reboot},
            {"/api/ote", HTTP_POST, handle_ote},
            {"/api/ote/once", HTTP_POST, handle_ote_once},
            {"/api/info", HTTP_GET, handle_info},
            {"/api/diag", HTTP_GET, handle_diag},
            {"/api/ptp", HTTP_GET, handle_ptp},
            {"/api/sky", HTTP_GET, handle_sky},
            {"/api/coredump", HTTP_GET, handle_coredump},
            {"/api/coredump/erase", HTTP_POST, handle_coredump_erase},
            {"/api/gnss/command", HTTP_POST, handle_gnss_command},
            {"/api/gnss/console", HTTP_GET, handle_gnss_console},
            {"/api/radius/test", HTTP_POST, handle_radius_test},
            {"/api/login/totp", HTTP_POST, handle_login_totp},
            {"/api/totp/enroll", HTTP_POST, handle_totp_enroll},
            {"/api/totp/confirm", HTTP_POST, handle_totp_confirm},
            {"/api/totp/delete", HTTP_POST, handle_totp_delete},
        };
        for (const route_t &route : routes)
        {
            httpd_uri_t uri{};
            uri.uri = route.uri;
            uri.method = route.method;
            uri.handler = dispatch;
            uri.user_ctx = const_cast<route_t *>(&route);
            if (httpd_register_uri_handler(server, &uri) != ESP_OK)
                return false;
        }
        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handle_not_found);
        return true;
    }

    void web_admin_start_task(void *)
    {
        const web_settings_t &boot = web_settings_boot();
        web_auth_init();
        // The TOTP tokens; NVS keeps room for one more settings set besides them (Save writes the new set before the
        // old one is erased, and so does the one-shot set of an Apply with a restart; the device restarts with it)
        totp_store_init(web_settings_stored_size());
        s_totp_pending = big_new_array<totp_pending_t>(TOTP_PENDING_MAX);
        if (s_totp_pending == nullptr) // the page works; a login that needs the second factor is answered 503
            ESP_LOGE(TAG, "Web admin: out of memory for the pending TOTP logins: a login with a TOTP token is refused until the next start");

        if (!web_tls_load_or_create(boot.fqdn, s_identity))
        {
            ESP_LOGE(TAG, "Web admin: no TLS identity, the settings page is not available");
            vTaskDelete(nullptr);
            return;
        }
        // Always printed: compare it with the fingerprint shown by the browser before trusting the certificate
        ESP_LOGI(TAG, "Web admin certificate SHA-256 fingerprint (%s): %s", s_identity.own ? "own" : "self-signed", s_identity.fingerprint);

        s_tls_config = esp_tls_cfg_server_t{};
        use_identity(s_identity);
        s_tls_config.tls_version = ESP_TLS_VER_TLS_1_3; // see s_ciphersuites
        // esp-tls logs "Setting server TLS version" at info level for every TLS 1.3 connection, and every failed
        // handshake as an error: report_connections() instead
        esp_log_level_set("esp-tls-mbedtls", ESP_LOG_NONE);
        s_tls_config.ciphersuites_list = s_ciphersuites;

        s_pending = big_new<network_pending_t>();
        esp_timer_create_args_t timer_args{};
        timer_args.callback = confirm_timer_callback;
        timer_args.name = "web_net_confirm";
        if (s_pending == nullptr || esp_timer_create(&timer_args, &s_confirm_timer) != ESP_OK)
        {
            ESP_LOGE(TAG, "Web admin: out of memory");
            vTaskDelete(nullptr);
            return;
        }

        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = HTTPS_PORT;
        config.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 1; // loopback only (httpd control socket)
        config.task_priority = TASK_PRIORITY;
        config.core_id = TASK_CORE;
        config.stack_size = TASK_STACK;
        config.max_open_sockets = MAX_SOCKETS;
        config.lru_purge_enable = true;
        config.backlog_conn = 3;
        config.recv_wait_timeout = IO_TIMEOUT_S;
        config.send_wait_timeout = IO_TIMEOUT_S;
        config.max_uri_handlers = 35; // 34 routes in use
        config.max_resp_headers = 12;
        config.open_fn = transport_open;
        config.uri_match_fn = nullptr; // exact match

        const esp_err_t err = httpd_start(&s_server, &config);
        if (err != ESP_OK || !register_handlers(s_server))
        {
            ESP_LOGE(TAG, "Web admin: HTTPS server could not be started (%s)", esp_err_to_name(err));
            if (s_server != nullptr)
                httpd_stop(s_server);
            s_server = nullptr;
            vTaskDelete(nullptr);
            return;
        }

        // httpd logs every connection that transport_open() refuses with two lines: report_connections() instead (the
        // errors of the start above stay visible)
        esp_log_level_set("httpd", ESP_LOG_NONE);
        ESP_LOGI(TAG, "Web admin: https://%s/ (TCP %u, IPv4 and IPv6)", boot.fqdn, static_cast<unsigned int>(HTTPS_PORT));
        s_running.store(true, std::memory_order_release);
        radius_use_settings(boot, false); // the radius task only while a login method uses RADIUS

        bool network_confirm = false;
        if (web_settings_boot_was_oneshot(&network_confirm) && network_confirm)
        {
            web_settings_t *saved = big_new<web_settings_t>(); // about 5.5 kB: not on the start task stack
            if (saved == nullptr)
                start_network_confirmation(boot, boot, true); // no rollback copy: the timeout restarts anyway
            else
            {
                if (!web_settings_get_saved(*saved))
                    web_settings_defaults(*saved);
                start_network_confirmation(*saved, boot, true);
                big_delete(saved);
            }
            ESP_LOGW(TAG, "Web admin: this start uses changed network settings; confirm them on the page within 120 s or the device restarts with the saved settings");
        }
        vTaskDelete(nullptr);
    }
} // namespace

bool web_admin_running()
{
    return s_running.load(std::memory_order_acquire);
}

void web_admin_start()
{
    if (xTaskCreatePinnedToCore(web_admin_start_task, "web_admin_init", START_TASK_STACK, nullptr, TASK_PRIORITY, nullptr, TASK_CORE) != pdPASS)
        ESP_LOGE(TAG, "Web admin: start task could not be created");
}
