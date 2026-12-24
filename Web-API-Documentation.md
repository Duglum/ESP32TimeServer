# Web admin API

The web admin page of the ESP32 Time Server talks to the device through a small JSON API under `https://<FQDN or IP address>/api/`. This file lists every endpoint, how to call it and how the authentication works. Source: `main/web/web_server.cpp` (route table in `register_handlers()`), `main/web/web_auth.cpp` and `main/web/web_auth.h`.

## Authentication

1. **Allow-list.** Each new TCP connection is checked against the allow-list first. A source that is not allowed is closed before the TLS handshake. The allow-list applies to every path, the static files included.
2. **TLS.** Everything runs over HTTPS with the device's own certificate, TLS 1.3 only: a client that only knows TLS 1.2 (e.g. `curl.exe` of Windows 10, which uses Schannel) is refused; use a browser, Python or a curl built with OpenSSL. By default it is self-signed and created at the first start (issued again for the stored key when the name changes, or at a start where the stored certificate does not belong to the stored key); an own certificate (e.g. of a public or company CA) can be set with `/api/tls`. Compare the SHA-256 fingerprint of the certificate in use with the one in the *Status* section or on the serial console.
3. **Login.** `POST /api/login` with `{"user": "...", "password": "..."}` returns:
   - a session cookie `__Host-sid` (a 256-bit token, `Secure; HttpOnly; SameSite=Strict`);
   - in the body the CSRF token, the user name and the method: `{"csrf": "...", "user": "admin", "radius": false}`. `GET /api/state` returns the CSRF token again (field `csrf`), so the page has it after a reload.

   `user` `""` or missing = the local user `admin` (the password of the page). Other user names are checked by the RADIUS servers while `settings.web_login.radius` is on, see *Logins with RADIUS* below.

   Session limits:
   - at most 4 sessions;
   - a session ends after 15 min without use, and after 12 h at the latest.
4. **Read requests (GET)** need a valid session cookie.
5. **State-changing requests (POST)** need the session cookie and all of the following. Otherwise the device answers 403.
   - `Origin: https://<Host>`, exactly matching the `Host` header;
   - `Sec-Fetch-Site: same-origin`, if the client sends this header;
   - `Content-Type: application/json`;
   - `X-CSRF-Token: <csrf>`.
6. **Throttling.** One counter per source address covers failed logins, failed password checks and failed scripted uploads. After 5 failures:
   - the device answers `429 Too Many Requests` with `Retry-After`;
   - the lock-out starts at 30 s and doubles with every further failure up to 1 h (30 s, 1, 2, 4, 8, 16, 32 min, then 1 h per failure: at most one guess per hour);
   - the failures of a source are forgotten after 24 h without a failure (the counter lives in RAM: a restart clears it);
   - a success forgets them only when the whole check passed: a login when its session is opened (after the TOTP code, if one is needed), a scripted upload after its password and, if needed, its code. A right password alone does not reset the counter, so wrong codes after it keep counting.

   More than 20 failures per minute from all sources together block every login for 1 min (doubling up to 1 h, forgotten after 24 h without such a block).
7. **Password storage.** The password is stored as a salted PBKDF2 hash (10000 iterations) in NVS; the configuration file carries that hash, never the password (see *Configuration file* below). The default password `password` is used until one is set on the page (there is no settings file: every setting is made on the page). While the default password is in use:
   - the page shows a red warning;
   - scripted uploads are refused.

Request bodies are limited to 4096 bytes; `/api/apply` and `/api/save` take up to 14336 bytes (the MQTT CA certificate may have 4096 characters, the RADIUS servers DNS names of 253), `/api/tls` up to 13312 bytes, `/api/config` (import) up to 34816 bytes (a complete settings set with the own TLS certificate and its key, the password record and 9 TOTP tokens), the firmware upload more. A JSON body may nest at most 8 levels deep and have at most 512 separators (`,` and `:` outside strings; the import 768: the password record and 9 tokens have up to 217); otherwise, or when it is no JSON object, the answer is `400`. Errors come back as `{"error": "..."}` with a matching HTTP status.

Time limits: the web server has one task and 3 connections. It waits for a client for at most 5 s in total during the TLS handshake and 15 s per request (headers, body, a refused body that it reads and throws away, and the answer); then it closes the connection. The time between requests on a kept connection does not count, nor does the wait for a RADIUS answer. A single wait of 5 s without any data still ends a request with `408` (headers) or a timeout of the handler. An authenticated firmware upload may take up to 300 s (15 s without data at most).

## Endpoints

| Endpoint | Method | Authentication | What it does |
|---|---|---|---|
| `/api/info` | GET | **none** | Host name and FQDN, `login_user` (RADIUS logins are on: the login page asks for a user name); `"security_data_lost": true` only while a stored security record was lost (README *Lost stored security data*: saved settings, password, allow-list or a TOTP token; logins are refused then) or NVS cannot be used at all, the field is missing otherwise; `"settings_unread": true` (with `security_data_lost`) only while the saved settings are the only such record and are not lost but could not be read at this start (an NVS error: README *Lost stored security data*; a restart reads them again, erasing NVS would lose them); `"nvs_error"` (the name of the error of `nvs_flash_init()`, e.g. `"ESP_ERR_NVS_NO_FREE_PAGES"`) only while NVS cannot be used (README *NVS that cannot be used*). The login page shows the text of the matching `403` answer (with the error name for `nvs_error`) while either field is there |
| `/api/login` | POST | same origin, user name and password in the body | `{"user": "...", "password": "..."}`. Starts a session: cookie and the reply `{"csrf", "user", "radius"}`. `401` wrong user name or password (the same for both) or `No RADIUS server answered`, `403` "Stored security data of the device was lost: logins are refused. Recovery: erase NVS over the USB port (see the README)" while the saved settings, the password (local password) or the user's TOTP token were lost (also from `/api/login/totp`); `403` "Stored data of the device cannot be read (NVS): logins are refused. Recovery: erase NVS over the USB port (see the README)" for every login (also RADIUS and `/api/login/totp`) while NVS cannot be used (README *NVS that cannot be used*), before any password check and not counted for the lock-out; `429` with `Retry-After` while locked out (the body has the seconds as `retry_after`), `503` a login from the same address is still being checked by RADIUS |
| `/api/login/totp` | POST | same origin, the pending login | The second step of a login that needs a TOTP code: `{"pending": "...", "code": "123456"}` (`code`: the 6 digits of the authenticator app or a recovery code `abcde-fghij`). Answers as `/api/login` (session, `429`); a token set up at the first login adds `recovery_codes` (10, shown once). `401` `Wrong code` (counts for the lock-out; after 3 the password again: `Wrong code: log in again`) or `The login has expired: log in again` (2 minutes; 10 for a new token) |
| `/api/totp/enroll` | POST | cookie + CSRF | *Set up a token* for `{"user": "..."}` (1 to 64 characters; `admin` or any RADIUS user): a new key made on the device, kept for 10 minutes until it is confirmed: `{"user", "secret": "ABCD EFGH ...", "uri": "otpauth://totp/...", "qr": {"size": n, "rows": ["<hex>", ...]}, "replaces": bool}` (`rows`: one per line of the QR code, the left module the highest bit of the first hex digit, 1 = dark). `409` all 9 tokens in use, or "The stored TOTP token of this user was lost: a new one needs an erase of NVS over the USB port" |
| `/api/totp/confirm` | POST | cookie + CSRF | `{"user": "...", "code": "123456"}`: stores the token set up in this session with its first right code and answers `{"ok", "user", "recovery_codes": [10 codes]}` (shown only now). `400` wrong code, `409` expired or the clock not set (GNSS), `507` all tokens in use or NVS full |
| `/api/totp/delete` | POST | cookie + CSRF | `{"user": "..."}`: deletes the token. `409` for `admin` while `web_login.totp_local` is on in the settings in use or the saved ones (a restart, also after *Apply* without *Save*, loads the saved ones), and for the own token while the second factor is required for the own login in either; `503` "The saved settings cannot be read" when a saved set is there but NVS cannot read it; `404` no token |
| `/api/logout` | POST | cookie + CSRF (without them only the cookie is cleared) | Ends the session |
| `/api/state` | GET | cookie | Settings in use (`settings`), `defaults`, `saved`, allow-list, `status` (chip: `chip_model` (`ESP32-P4` or `ESP32-S31`), `chip_revision`, `gpio_max` (highest GPIO number: 54 or 61; the pin fields of the settings accept -1 or 0 to this value, ESP32-S31: GPIO 29 and 41 are refused), `ptp_loopback_supported`; network: link state, speed (10, 100 or, ESP32-S31, 1000), duplex and driver restarts in `link_up`, `link_speed_mbps`, `link_full_duplex`, `eth_recoveries`; MQTT: `mqtt_active`, `mqtt_connected`, `mqtt_broker`, `mqtt_port`, `mqtt_tls`, `mqtt_error` with `mqtt_error_age_s`, `mqtt_connected_s`, `mqtt_published`, `mqtt_publish_age_s`, `mqtt_tf_queue`; NTP: `ntp_auth_available`, `ntp_auth_keys_in_use`, `ntp_rate_limited` (requests dropped by the per-client rate limit since the start), `ntp_unsigned_refused` (unsigned requests dropped while `ntp_auth_required` is on, since the start); time, GNSS, PPS, ...), certificate fingerprint, `tls` (see *TLS certificate* below), `radius_status` (see *RADIUS* below), `session` (the login of this session: `user`, `radius`, `totp`), `totp` (`time_ok`: the clock is set from GNSS, TOTP codes can be checked; `max` 9; `tokens`: `[{"user", "created", "last_used", "recovery_left"}]`, unix times, 0 = unknown / never), CSRF token. Secrets (passwords, keys, the shared secrets of the RADIUS servers) are not sent back |
| `/api/diag` | GET | cookie | Diagnostics: servo (with the last update: `edge_s` the PPS edge in Unix seconds, `measurement_ns` raw PTP - true time, `innovation_ns`; `clock_ppb` the crystal against the PPS from the PPS task, > 0 = fast; on the ESP32-P4 `ptp_regs` with the EMAC PTP registers read back: `addend`, `base_addend` before any frequency command, `expected_addend` of the current `cmd_ppb`, `sub_second_increment`, `timestamp_ctrl`, `clock_ctrl` = `HP_SYS_CLKRST.peri_clk_ctrl01`; missing until the PTP clock is ready), `pps_edges` (PPS edges the clock discipline did not use since the start, by reason: `interval` not at a whole second after the last used edge, `phase` too far off the clock, `reacquire` after a loss before 3 consistent edges in a row, `no_gnss` without valid GNSS time; `last_s` the uptime of the last one in seconds, -1 = none; `reacquired` how often the PPS was followed again after a loss; all 0 in normal operation), ADEV/TDEV, ISR histogram, NTP paths, basic mode TX delay, load shedding, receive rests of the NTP tasks under a flood (`receive_rests`) and of the Ethernet receive task (`eth_receive_rests`: rests of 1 ms after 10 ms of frames without a gap), RMC phase, UBX details, task stacks (`radius` once it was started), heap, `nvs` (entries of 32 bytes: `used`, `available` for new data, `total`, and `settings`, the entries of one stored settings set) |
| `/api/ptp` | GET | cookie | PTP master: state per transport, counters since the start and the current followers. See *PTP* below |
| `/api/sky` | GET | cookie | Satellites in view from the GSV sentences of the receiver, for the sky chart. See *Satellites* below |
| `/api/coredump` | GET | cookie | Downloads the stored core dump (`404` if there is none) |
| `/api/apply` | POST | cookie + CSRF | Applies settings now, without storing them. The body is a settings object with the field names of `settings` in `/api/state`; missing fields keep their current value. See the notes below the table. Errors: `400` invalid value, `409` while a network change waits for its confirmation |
| `/api/network/confirm` | POST | cookie + CSRF | Confirms the pending network change (body `{}`). A new static address must be confirmed over that address (`409` otherwise) |
| `/api/save` | POST | cookie + CSRF | Stores the settings (same body as `/api/apply`) in NVS; they are loaded at every start. Answer `{"ok": true, "message": "...", "oneshot_boot": ..., "unsaved_changes": ...}` with the values `/api/state` reports from now on: when the stored set equals the settings in use, a one-shot start (from `/api/apply` with a restart field or `/api/ote/once`) is over and `oneshot_boot` is `false` until the next one. `409` while network changes are not applied and confirmed yet. A set equal to the stored one is not written again (same answer; NVS stays unchanged, so this works even when NVS has no room for a second copy). `500` "Settings could not be written to NVS" when a changed set does not fit (the stored set stays as it was) |
| `/api/config` | GET | cookie + CSRF header | *Export configuration*: the configuration file (JSON, `Content-Disposition: attachment; filename="timeserver-config-<host name>.json"`), see *Configuration file* below. Contains secrets (also the hash of the password and the keys of the TOTP tokens), so besides the cookie it needs the `X-CSRF-Token` header, and a `Sec-Fetch-Site` header (sent by browsers) must be `same-origin` (`403` otherwise) |
| `/api/config` | POST | cookie + CSRF (+ current password when the file changes the password) | *Import configuration*: the body is a configuration file, with `current_password` added when its stored password record differs from the one in use. Replaces every setting, the allow-list, the password and the TOTP tokens, see *Configuration file* below. Errors: `400` not a configuration file or an invalid value (also `web_login.totp_local` on without a token of `admin`, and a needed `current_password` that is not a text of at most 128 characters), `403` "The file changes the password of this page: type the current password" or "Wrong current password", `409` while a network change waits for its confirmation, when the allow-list of the file does not allow your own address, when the import would leave `admin` without a TOTP token while a code is required for it (in use or saved) or delete your own while it is required, or when a stored token or the password it would replace was lost, `429` while the source is locked out (password checks), `503` the saved settings cannot be read, `507` a token of the file has no slot or NVS lacks the room for what the import writes; `500` a write failed (with `password_changed` and `totp_tokens_changed`, see below) |
| `/api/reboot` | POST | cookie + CSRF | Restarts with the saved settings; applied but unsaved settings are discarded |
| `/api/password` | POST | cookie + CSRF + current password | `{"current": "...", "new": "..."}`; the new password has 12 to 128 characters |
| `/api/allow-list` | POST | cookie + CSRF | `{"entries": ["192.168.8.0/24", "2001:db8::/64", ...]}`: source addresses or networks (CIDR) allowed to connect. `409` if your own address would no longer be allowed |
| `/api/tls` | GET | cookie | The certificate in use and the stored own one: `{"tls": {...}}`, see *TLS certificate* below |
| `/api/tls` | POST | cookie + CSRF | `{"mode": "own", "certificate": "<PEM chain>", "key": "<PEM>"}` or `{"mode": "self"}`: see *TLS certificate* below. `400` with the reason if the certificate or key is refused or NVS lacks the room for them; `503` when the cause is on the device (see *Out of memory* below) |
| `/api/factory-reset` | POST | cookie + CSRF + current password | *Reset to defaults* (`{"password": "..."}`): erases the saved settings, the password, the allow-list, the own TLS certificate with its key and the TOTP tokens, then restarts. The self-signed key is kept; its certificate is issued again at the next start because the default host name differs (and again when the host name is set back), so its fingerprint changes and browsers ask again. The button held at the start does the same. What it erases is also zeroed in the flash, as every replaced or erased item (README *Replaced and erased data in the flash*) |
| `/api/ote/once` | POST | cookie + CSRF | Restarts once with firmware updates (OTE) switched on, until the next restart: writes the settings in use with OTE on as a one-shot set (the same set again, e.g. a second call before the restart, is not written again), which the next start reads and erases. `500` "One-shot settings could not be written" when it does not fit in NVS |
| `/api/ote` | POST | cookie + CSRF (page) **or** HTTP Basic (script) | Firmware upload. The body is the raw application image (`ESP32TimeServer.bin`, `application/octet-stream`). `403` while OTE updates are switched off, with the text of a lost record (as `/api/login`) while the saved settings or the password were lost, and to a script after the right password while the TOTP token of `admin` was lost, and with the NVS text (as `/api/login`) while NVS cannot be used, before anything else is checked. `200` "Firmware accepted. The device restarts in 5 seconds.": the image is written and selected for the next boot, and the device restarts 5 s later, also when the upload comes before the start is over (firmware before 2026-11-26 did not restart then and refused further uploads with `409` until a restart); while it waits for that restart a second upload is refused (`409` "A firmware image was already accepted; wait for the restart"). See below |
| `/api/coredump/erase` | POST | cookie + CSRF | Erases the stored core dump |
| `/api/gnss/command` | POST | cookie + CSRF | GNSS console: sends one command to the GNSS receiver. See below |
| `/api/gnss/console` | GET | cookie | GNSS console: the recorded traffic after `?after=<seq>`. See below |
| `/api/radius/test` | POST | cookie + CSRF | *Test login* of *Security*: `{"user": "...", "password": "...", "radius": {...}}` with the RADIUS fields of the form (as in `settings.radius`; an empty `secret` keeps the one in use; missing fields: the settings in use). Asks the servers like a login and answers when it is done (up to servers × (1 + retries) × timeout): `{"result": "accept" \| "reject" \| "low_privilege" \| "missing_attribute" \| "no_answer" \| "busy", "text": "...", "server": 1, "rtt_ms": 14, "challenge": false, "privilege": 15, "summary": "Service-Type = Administrative-User, Cisco-AVPair = \"shell:priv-lvl=15\""}` (`server`, `rtt_ms`, `challenge`, `summary` with an answer, `privilege` with an Access-Accept). Not counted for the login throttling, does not mark a server dead. `400` invalid fields, `503` too many RADIUS logins at once |

Out of memory: an answer that cannot be built completely is never sent as a success. When the heap has no room for a part of a JSON answer (a value of it, its text, or a copy it is built from: the settings, the diagnostics, the PTP state, the list of TOTP tokens, the information on the own certificate), the answer is `503` `{"error": "Out of memory"}` instead, also for the configuration file of the export; the device keeps running, gives back (zeroed) what it allocated for that answer, and a later request is answered as usual. The short answers (`{"ok": true}` with or without `message`, and `{"error": "..."}`) need no memory; they are `503` too when the request lacked memory before (e.g. for its body). A request that acts before its answer is built can get this `503` although the change is made: `/api/apply`, `/api/save`, the import (`POST /api/config`), `POST /api/tls`, `POST /api/gnss/command`; the page shows the message, and its next refresh (or a reload) shows the state. After a `503` of `POST /api/tls` or an answer of `500` or `503` to the import the page asks `GET /api/tls` which certificate is in use: when it changed, or when that request gets no answer (the device closes its connections after a change, and a browser that does not trust the new certificate cannot connect again from the page), it loads the page again, as after a `200`; otherwise the form stays as it was. A login (`/api/login`, `/api/login/totp`) and the confirmation of a TOTP token (`/api/totp/confirm`) build their answer before they act: their `503` means that no session was opened (no cookie) and no token was stored, so the recovery codes, which only that answer shows, are not lost; the same step can be tried again (a TOTP or recovery code that `/api/login/totp` has checked against a stored token is used up: type the next code; the code of a token set up at the first RADIUS login is not, as that token was not stored). The login page shows a `503` of `/api/info` in its notice. `/api/info` answers `503` when it has no memory for its copy of the settings in use (not `"login_user": false` while RADIUS logins are on), `/api/state` when the saved settings cannot be read for lack of memory (not `"saved": null` with unsaved changes made up), a scripted firmware upload when it cannot read the login methods (not the `403` of a switched-off local password), and the import when it has no memory for the certificate it carries (not `400`). Since 2026-12-14 the same holds for an own certificate (`POST /api/tls`, the import) whose chain or key did not parse while a heap allocation failed, whose key could not be checked against the certificate while one failed, whose copies or buffer for storing could not be allocated, for which NVS could not be opened for lack of memory, or whose write NVS refused for lack of memory (`ESP_ERR_NO_MEM` from NVS's own allocations, or any error of NVS while a heap allocation failed): `503` "Out of memory", nothing changed (before: `400`, for the copies, the buffer and the write "The certificate could not be stored (NVS: ESP_ERR_NO_MEM)", `500` when the import stores it; measured on the device on 2026-12-14 with one allocation failing in turn, among them the buffer of the pair and an allocation of NVS's hash list during the write). When the new pair was stored and only the mode that follows it was not, a lack of memory is `503` with "The certificate could not be stored (NVS: ...)": the next start uses the mode stored before, so the new pair when the own certificate was in use, and the self-signed certificate (the new pair stored, not in use) when it was not (measured by the independent check on 2026-12-14). A check of the key that fails for another cause on the device (the signature or its verification answers another error than "invalid signature", or the public key computed from the private key refuses the signature as well), or a fingerprint that cannot be computed, is `503` with its own text ("The private key could not be checked against the certificate (an error of the signature check, such as a lack of memory)", "The fingerprint of the certificate could not be computed"). A key of another certificate, also of another type or size, stays `400` "The private key does not belong to the first certificate of the chain"; before 2026-12-14 every one of these refusals was that `400`.

Notes on `/api/apply`:
- A network change must be confirmed within 120 s, otherwise the previous network settings are restored.
- A change of a restart field (FQDN, pins, LED module, OTE, ...) writes a one-shot set and restarts once with it (a one-shot set equal to the stored one is not written again). The MQTT settings (except the TF card pins) take effect at once: the client stops and connects again with the new settings.
- MQTT broker: `mqtt_broker` (IPv4 or IPv6 address or DNS name, no `.local`), `mqtt_port` (0 = 8883 with TLS, 1883 without), `mqtt_tls`, `mqtt_ca_pem` (CA certificate of the broker in PEM, at most 4096 characters, required with TLS; parsed with mbedTLS, `400` if it cannot be read). With TLS the broker certificate is checked against this CA and the broker name or IP address (SAN). The former field `mqtt_uri` (`mqtt://host[:port]` or `mqtts://host[:port]`) is still accepted and sets broker, port and TLS; fields sent with it replace these values.

- NTP authentication (takes effect at once): `ntp_auth_enabled`, `ntp_keys` (up to 8 `{"id": 1 to 65535, "key": "<32 letters or digits>"}`), `ntp_auth_required` (default false = mixed: unsigned NTPv3 and NTPv4 requests are answered; true: only requests with a valid MAC are answered, unsigned ones, including every NTPv3 request, are dropped without an answer and counted in `ntp_unsigned_refused`). Requests with an unknown key ID, a wrong MAC or a malformed trailer are always dropped (no crypto-NAK). `ntp_auth_required` needs `ntp_auth_enabled` and at least one key (`400` otherwise).

- PTP master (all fields take effect at once): `ptp_l2_enabled`, `ptp_udp4_enabled`, `ptp_udp6_enabled` (UDP/IPv4 224.0.1.129 and UDP/IPv6 ff02::181, ports 319 and 320; the IP version must be in use, see `ip_mode`), `ptp_domain` (0 to 127), `ptp_priority1`, `ptp_priority2` (0 to 255), `ptp_log_sync_interval` (-3 to 4, 2^n s), `ptp_log_announce_interval` (0 to 4), `ptp_log_min_delay_req_interval` (-3 to 6), `ptp_master_selection` (true: stand aside for a better master; false: always master), `ptp_clock_accuracy` (clockAccuracy of the Announce: 32 to 49 = 0x20 to 0x31, or 254 = unknown), `ptp_follower_timeout` (5 to 3600 s), `ptp_delay_req_rate_limit` (0 = no limit, up to 1000 per follower and second), `ptp_utc_offset` (TAI - UTC, 0 to 100 s; used while the GNSS receiver does not tell it), `ptp_ingress_latency_ns`, `ptp_egress_latency_ns` (-100000 to 100000).

- PTP authentication (takes effect at once; AUTHENTICATION TLV of IEEE 1588-2019 16.14 with HMAC-SHA256-128, as linuxptp `SHA256-128`, on every PTP transport): `ptp_auth_enabled` (sign every sent message, check signed Delay_Req / Announce), `ptp_auth_required` (also drop unsigned Delay_Req / Announce; needs `ptp_auth_enabled`), `ptp_auth_mutable` (the correctionField is not covered by the ICV, linuxptp `allow_mutable 1`), `ptp_auth_spp` (0 to 255), `ptp_auth_active_key_id` (1 to 65535, must be one of the keys while authentication is on), `ptp_keys` (up to 4 `{"id": 1 to 65535, "key": "<32 letters or digits>"}`, sent like `ntp_keys`: the list replaces the keys, a missing list keeps them; the key is used as it is as the HMAC key, linuxptp `ASCII:<key>`). `400` when authentication is on without a key or with an active key ID that is not one of the keys.

- Logins of the web page (take effect at once; *Security*): the objects `radius` and `web_login` (a missing field keeps its value).

Fields of `radius` (defaults in brackets). The API never returns a shared secret: a server has `secret_set` (bool) instead, and an empty or missing `secret` keeps the stored one. The configuration file (export) carries the secrets:

| Field | Type | Meaning |
|---|---|---|
| `servers` | list of up to 2 objects | `host` (an IPv4 or IPv6 address or a DNS name, looked up for every request, a name ending in `.local` with mDNS; `""` = not used; a server without a host loses its secret), `port` (1 to 65535, 1812), `secret` (the shared secret, 1 to 64 printable ASCII characters; required with a host). Server 2 is asked when server 1 does not answer. A login method with RADIUS needs at least one server |
| `timeout_s` | 1 to 30 | Seconds per try (3) |
| `retries` | 0 to 5 | More tries per server (2) |
| `dead_time_min` | 0 to 60 | A server that did not answer is skipped this long; 0 = never skipped (2) |
| `nas_identifier` | text, at most 64 characters | NAS-Identifier of the requests, `""` = the host name (`""`) |
| `nas_ip`, `nas_ipv6` | text | NAS-IP-Address / NAS-IPv6-Address, `""` = the address the request is sent from (`""`) |
| `service_type` | 0, 1, 6, 7 | Service-Type of the requests: Login, Administrative, NAS-Prompt; 0 = not sent (1) |
| `nas_port_type` | -1, 0, 5 | NAS-Port-Type: Async, Virtual; -1 = not sent (5) |
| `min_privilege` | 1 to 15 | An Access-Accept is accepted from this privilege level: `Cisco-AVPair` `shell:priv-lvl=N`, without it Service-Type Administrative-User = 15, anything else = 1 (15) |
| `required` | text | `""` or an attribute the Access-Accept must also carry, compared exactly: `Cisco-AVPair=<value>`, `Class=<value>` or `Filter-Id=<value>` (`""`) |
| `require_message_authenticator` | bool | An answer without a valid Message-Authenticator is dropped (BlastRADIUS, CVE-2024-3596); requests always carry one (true) |

Fields of `web_login` (defaults in brackets):

| Field | Type | Meaning |
|---|---|---|
| `local` | bool | Login of the user `admin` with the password of the page (true) |
| `radius` | bool | Login with user name and password, checked by the RADIUS servers (false). At least one of `local` and `radius` stays on |
| `local_fallback` | bool | With both: every user name is checked by RADIUS first, the local password of `admin` only when no RADIUS server answers. false: `admin` is checked with the local password only, other names by RADIUS (true) |
| `totp_local`, `totp_radius` | bool | A TOTP code is required after the password of the local user / of a RADIUS user (false) |
| `totp_enroll` | bool | A RADIUS user without a TOTP token sets one up at the first login; false: a user without a token is refused while `totp_radius` is on (false) |

- `web_login.local` can only be switched off (also by `/api/save` and the import) in a session that RADIUS logged in (`400` otherwise): a wrong RADIUS setting cannot lock you out.
- `web_login.totp_local` can only be switched on while `admin` has a TOTP token (`400` otherwise).

## Logins with RADIUS

The local user `admin` logs in with the password of the page while `settings.web_login.local` is on; any other user name (and `admin` too while the local password is off or `local_fallback` is on) is checked by the RADIUS servers while `web_login.radius` is on. With both and `local_fallback` (default) every name is asked from RADIUS first and the local password of `admin` is checked only when no RADIUS server answers (like `aaa authentication login default group radius local` of a Cisco switch); without it `admin` is checked with the local password only. An Access-Accept below `radius.min_privilege` (default 15) or without `radius.required` is refused. Every refusal counts for the lock-out of the source, also "No RADIUS server answered"; a user name that no method takes is refused after the same PBKDF2 check as a wrong password. A login waiting for RADIUS (up to servers × (1 + retries) × timeout) does not hold up the other requests; one per source address at a time (`503` for a second one). The requests carry User-Name, User-Password (PAP), Message-Authenticator (first), NAS-Identifier, NAS-IP-Address or NAS-IPv6-Address, NAS-Port 0, NAS-Port-Id `https`, NAS-Port-Type, Service-Type and Calling-Station-Id (the address of the client).

Second factor: while `web_login.totp_local` (the local user) or `web_login.totp_radius` (RADIUS users) is on, a right password is answered with `{"pending": "...", "user": "...", "totp": true}` (no session yet): the page asks for the code and sends it to `/api/login/totp`. A user without a token is refused (`401` `No TOTP token is set up for this user`), unless `web_login.totp_enroll` is on and it is a RADIUS user: then the answer is `{"pending", "user", "totp_enroll": true, "secret", "uri", "qr"}` (as `/api/totp/enroll`) and the first right code stores the token and logs in. The lock-out forgets the failures of the source only after the whole login. TOTP codes need the clock of the device (GNSS); while it is not set only recovery codes work.

TOTP tokens (`/api/totp/*`): one per user name, at most 9, stored in NVS (namespace `totp`, about 300 bytes each), carried by the configuration file with their keys (`totp_tokens`, see *Configuration file*), erased by *Reset to defaults*. A new token is only stored while NVS keeps room for one more settings set (`507` otherwise; `nvs` in `/api/diag` shows the room): a token and one settings set need 237 entries of 32 bytes. With the 256 kB `nvs` partition of the current partition table all 9 fit; a board that still has the old table (24 kB, 630 usable entries; README, *Partition table and NVS*) has much less room.

**Static files** need no login; only the allow-list applies: `/`, `/app.js`, `/app.css`, `/i18n.js`, `/favicon.ico`.

## RADIUS (`radius_status` in `/api/state`)

`running` (the RADIUS client task runs: it is started once a login method uses RADIUS or a test is made, then it stays), `servers`: per server 1 and 2 `used` (an address is set), `host`, `address` (the address last used, `""` before the first login), `port`, `dead` (skipped because it did not answer) with `dead_for_s`, `last_answer_s` (-1 = none), `rtt_ms` (of the last answer), and the counters since the start or the last change of its address: `requests` (packets sent, retransmissions included), `accepts`, `rejects` (Access-Reject and Access-Challenge), `timeouts` (logins it did not answer), `dropped` (invalid answers: wrong authenticator, Message-Authenticator, identifier or length). Counters of all logins: `accepted`, `rejected`, `refused` (an Access-Accept below the privilege level or without the required attribute), `no_answer`, `busy` (refused because too many logins were asked at once or one from the same address was still asked), `active` (logins being asked now). The test of *Security* is not counted in the servers' rows.

## Configuration file (`/api/config`)

```json
{
  "timeserver_config": 1,
  "settings": { "fqdn": "ESP32TimeServer", "...": "every field of settings in /api/state, with the secrets" },
  "hostname": "ESP32TimeServer",
  "firmware": "4.0.0-WebUI",
  "exported": "2026-11-01T10:15:00Z",
  "allow_list": ["192.168.8.0/24"],
  "tls": { "mode": "own", "certificate": "-----BEGIN CERTIFICATE-----\n...", "key": "-----BEGIN PRIVATE KEY-----\n..." },
  "web_password": { "algorithm": "pbkdf2-sha256", "iterations": 10000, "salt": "<32 hex digits>", "hash": "<64 hex digits>" },
  "totp_tokens": [
    { "user": "admin", "secret": "<32 base32 characters>", "created": 1797000000, "last_used": 1797100000,
      "last_step": 59903333, "recovery_salt": "<16 hex digits>",
      "recovery_codes": ["<32 hex digits>", null, "<32 hex digits>", "<32 hex digits>", "<32 hex digits>",
                         "<32 hex digits>", "<32 hex digits>", "<32 hex digits>", "<32 hex digits>", "<32 hex digits>"] }
  ]
}
```

- `timeserver_config`: the format (1). A file without it, or of another format, is refused.
- `settings`: the settings in use, with the field names of `settings` in `/api/state`, but with the MQTT password in clear text (`mqtt_password`) in place of `mqtt_password_set` and the shared secrets of the RADIUS servers (`secret`) in place of `secret_set`; the NTP and PTP keys (`ntp_keys`, `ptp_keys`) are there as on the page. On import a field the file lacks gets its default. A file of an earlier firmware with `mqtt_uri` instead of `mqtt_broker`, `mqtt_port` and `mqtt_tls` is read as with `/api/apply`; with `mqtts://` and MQTT on it needs `mqtt_ca_pem` as well.
- `hostname`, `firmware`, `exported` (UTC, only when the clock is set): for information, ignored on import.
- `allow_list`: at most 8 entries as for `/api/allow-list`. On import a file without it leaves the allow-list unchanged; `[]` clears it.
- `tls`: `mode` (`own` or `self`) and, when an own certificate is stored, `certificate` (PEM chain) and `key` (PEM, in clear text). On import a file without it leaves the certificate unchanged; `{"mode": "self"}` switches to the self-signed one (a stored own one is kept; a certificate and key in the file are not stored with `self`, so after *Reset to defaults* import a file with `"mode": "own"` to store it again, then switch back with `/api/tls`); `own` needs `certificate` and `key` and is checked as for `/api/tls`.
The two members `web_password` and `totp_tokens` have the same form in ESP32-ConsoleServer, ESP32TimeServer_Duglum_fork and ESP32-WebTherm:
- `web_password`: the stored record of the local password (user `admin`) as it is: `algorithm` `pbkdf2-sha256` (PBKDF2-HMAC-SHA256, one 32-byte block), `iterations` (export: as stored, 10000; import: whole numbers 1000 to 10000), `salt` (16 bytes, 32 hex digits) and `hash` (32 bytes, 64 hex digits; export lower case, import either case); other members of the object are ignored. Exactly `{"default": true}` while the default password `password` is in use (it is not stored); `{"default": false}` is refused (`400`). The password itself is never in the file. Left out while the stored password was lost (README *Lost stored security data*). On import:
  - a file without it keeps the password;
  - a record that is the PBKDF2 of the default password counts as `{"default": true}` (the default-password warning stays right);
  - the same record as the one in use (iterations, salt and hash; or both the default) writes nothing and needs no current password. The device never has the password itself, so "unchanged" can only mean "the same stored record": the same password set again has a new salt, and that counts as a change;
  - one that differs needs the current password in `current_password` of the request (not of the file), checked last, after every other refusal and before anything is written: the source locked out `429`; missing or empty `403` "The file changes the password of this page: type the current password" (not counted); wrong `403` "Wrong current password" (counted for the lock-out); a value that is not a text or has more than 128 characters `400` "current_password: a text of at most 128 characters expected" (not counted). `current_password` is only looked at when it is needed: a request without a password change ignores it, whatever its value. The record is then stored as it is (or the stored one is erased for `default`), and all other sessions are closed;
  - refused (`409`) while the stored password was lost.
- `totp_tokens`: every TOTP token (export: always, `[]` without tokens), at most 9, each user once:
  - `user`: 1 to 64 bytes, no control characters (required);
  - `secret`: the key (20 bytes) in RFC 4648 base32, as an authenticator app takes it (a code is computed from it, so it cannot be a hash); export 32 upper-case characters without padding; import either case, spaces, `-` and `=` ignored, exactly 32 characters (20 bytes, no characters or bits left over; required);
  - `created`, `last_used`: Unix time, 0 = unknown / never (import: whole numbers 0 to 4102444800, missing 0);
  - `last_step`: the time step (Unix time / 30) of the last code used, earlier codes stay refused (import: whole number 0 to 136748160, missing 0; refused (`400`) when the clock is set and it is later than the step of now + 1, as that would refuse every code);
  - `recovery_salt` (8 bytes, 16 hex digits) and `recovery_codes`: exactly 10 entries in order, each the first 16 bytes of SHA-256(salt, the code as its 10 lower-case characters without `-`) in 32 hex digits, or `null` for a used code. Import: both or neither (neither: the token has no recovery codes left), hex in either case.

  On import a file without `totp_tokens` keeps the tokens; with it the list replaces all tokens (`[]` deletes them all):
  - before anything is written the device decides where each token of the file goes: the slot of its user, else a free slot, else (without a change of the network settings) the slot of a token the list deletes; never the slot of a lost token. The token of `admin` while its code is required (in the file's settings, the ones in use or the saved ones), and the token of your own user while your login requires a code, only take their own slot or a free one: they never wait for a deletion after the settings are saved (a failed deletion would leave that login without its token), and they get the free slots first. A token that has no place refuses the whole import (`507` "Configuration file: TOTP token n: no free slot ...", "... no free slot before the settings are saved, and a TOTP code is required for its user: first delete the TOTP token of a user who is not in the file", or `507` when NVS lacks the room for the new tokens with the room for writing the settings again);
  - the tokens of the file are written before the settings (an unchanged one is not written again), except those that take the slot of a token the file deletes: the tokens of users not in the file are deleted after the settings are saved, and then those tokens are stored in their slots; none of this happens while a change of the network settings waits for its confirmation: when the device has a token of a user who is not in the file, the answer then has the `warning` "The TOTP tokens of users not in the file were kept: import the file again once the network settings are saved";
  - a token with the user and key of the stored one (a backup of the same device put back) keeps the later `last_step` and `last_used`, and, with the same `recovery_salt`, a recovery code used on the device stays used: a code or recovery code used after the export stays refused;
  - refused: `web_login.totp_local` on in the file and no token of `admin` in its list (`400`; without `totp_tokens` in the file: `400` "Set up a TOTP token for admin first: ..." when `admin` has no token on the device), a list without the token of `admin` while `totp_local` is on in the settings in use or the saved ones, or without your own token while the second factor is required for your login in the file's settings, the ones in use or the saved ones (`409`, as `/api/totp/delete`), a user whose stored token was lost (`409`).
- Not in the file: the self-signed key and certificate (they never leave the device).

Import (`POST /api/config`): nothing is written before every check has passed, in this order:
- the settings like `/api/apply` and `/api/save`, the own TLS certificate as for `/api/tls`, the password and the TOTP tokens as above (format `400`, lock-out `400`/`409`, a token without a slot `507`, a lost password or token `409`; `500` "The password of the file could not be checked" when the check whether a record is the hash of the default password cannot run, e.g. for lack of memory);
- the saved settings must be readable (`503` "The saved settings cannot be read" when a saved set is there but NVS cannot read it; `503` "Out of memory" for lack of memory): the lock-out rules use them;
- the allow-list of the file must allow your own address (`409` "Refused: the allow-list of the file does not allow your own address");
- NVS must have room for everything the import writes (the allow-list, the own certificate and key, the password record, the TOTP tokens stored before the settings) and afterwards for writing the settings again (`507` "The data of the file do not fit in NVS (with the room for writing the settings again): nothing was stored"; `nvs` in `/api/diag` shows the room);
- last the current password, when the file changes the password (`429`, `400`, `403` as above), so a wrong one is only counted for an import that would be done otherwise.

Then the allow-list is stored, then the TLS certificate (when it changed and the device does not restart, it closes its connections after the answer, so that the browser connects again with it, also when the settings cannot be written afterwards: `500` "Settings could not be written to NVS" with the new certificate in use; a failed write of the certificate is `500` with the text of `/api/tls`, the allow-list is then already stored and the settings are not), then the password (`500` "The password could not be stored") and the TOTP tokens of the file (`500` "The TOTP tokens could not be stored (...)"; the tokens written before the failure stay), both before the settings, which may require them. A failure from here on is `500` (for lack of memory `503` "Out of memory") with `{"error": "...", "password_changed": ..., "totp_tokens_changed": ...}`: when one of them is `true`, the password (it is in use, the other sessions are closed) or some or all TOTP tokens of the file are in use already, although the import failed; the page says so. Then:
- without a change of the network settings the set is saved in NVS and takes effect; if a restart field changed, the device restarts with it (`"restart": true`);
- with a change of the network settings the set is applied like `/api/apply` and not saved: confirm within 120 s (`network_pending`), then save it with `/api/save`; with a restart field it is written as a one-shot set and the device restarts once.
- after the settings are saved (without a change of the network settings), the tokens of users not in the file are deleted and the tokens of the file that wait for their slots are stored; every remaining deletion and store is tried also after one failed. A failure there leaves the answer `200` (the settings are saved) with the `warning` "The TOTP tokens could not all be replaced: check them under Security", `password_changed` and `totp_tokens_changed`.

Answer: `{"ok": true, "message": "...", "restart": ..., "network_changed": ..., "saved": ..., "password_changed": ..., "totp_tokens_changed": ..., "warning": "...", "network_pending": {...}}` (`password_changed`: the password of the file differed and is now in use, the other sessions were closed; `totp_tokens_changed`: a TOTP token was written or deleted; `warning` only when tokens were not all replaced, or when a change of the network settings kept the token of a user who is not in the file).

The page asks before an import (nothing is sent before the answer OK), with what the file replaces (the TOTP tokens it deletes, which are kept while changed network settings wait for their confirmation) and a warning when a secret that a login needs is missing (the file may have been edited by hand): no `web_password` while the local login is on, no `totp_tokens` while the file requires TOTP codes; and, with "The device refuses this import" where the device does refuse it (from the file and the settings in use, tokens and session the page has): no token or secret of `admin` while `web_login.totp_local` is on in the file or now, no token of your own user while your login requires a code, a token without a secret. The saved settings are checked by the device only. *Current password* next to the file is sent as `current_password` only when it is filled, and it is cleared after every attempt.

## TLS certificate (`/api/tls`, `tls` in `/api/state`)

The web admin uses the self-signed certificate of the device (default) or an own one. The own certificate is checked before it is stored:
- `certificate`: one or more PEM blocks `CERTIFICATE`, at most 8192 characters: the server certificate first, then its intermediates (the root may be left out). TLS 1.3 sends the whole chain in one handshake message, which has to fit the TLS send buffer of the firmware (`CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN`, 4096 bytes): 13 bytes plus, per certificate, its DER length plus 5. A larger chain is refused (`400`, "the chain needs ... bytes in the TLS handshake, at most ... fit"), also at the start when it was stored by a firmware with a larger buffer;
- `key`: one PEM block `PRIVATE KEY` (PKCS#8), `EC PRIVATE KEY` (optionally after `EC PARAMETERS`) or `RSA PRIVATE KEY`, at most 4096 characters, not encrypted; ECDSA P-256 or P-384, or RSA with 2048 to 4096 bits; it has to belong to the first certificate (proven by a signature made with the key and verified with the certificate).

Not checked (the page shows warnings instead): the validity dates and whether the names fit the address the page is opened with. `certificate` or `key` missing or empty keeps the stored one, so `{"mode": "own"}` switches back to a stored own certificate. `{"mode": "self"}` uses the self-signed certificate; the own one stays stored. The certificate is stored in NVS at once and used for new connections. Chain and key are one NVS item (`opair2` in namespace `webtls`, with a marker in `okey`; the layouts of older firmware, `ocrt`/`okey` up to `2102115` and `opair` of `478c2ff` to `d77f972`, are still read, see README *Own certificate and older firmware*), so a store that fails or is cut off by a power loss leaves the old pair or the new one, never a chain with another key; the same chain and key again are not written (unless a store failed after its pair was stored: then the next one writes). A firmware from before this layout shows no own certificate stored with it; what it stores or erases counts after the update back. Before anything is written the room is checked against `nvs` of `/api/diag`: the pair needs at most 395 entries of 32 bytes (8192 and 4096 characters), and when it takes more than the stored one, NVS must still have room for writing the settings again afterwards (225 entries). Otherwise `400` "The certificate could not be stored: NVS has ... free entries, ... are needed (the certificate and key, and room for writing the settings again)" and nothing is changed. After the answer the device closes its connections, so that browsers connect again with it (and ask about it if it is not trusted). At every start the stored own certificate is checked again; one that does not pass is not used (a warning on the console) and the self-signed one serves. The key is never sent back. Answer: `{"ok": true, "message": "...", "tls": {...}}`.

`tls` (in `/api/state`, `/api/tls` and the answer of `POST /api/tls`): `mode` (`own` or `self`, the one in use), `fingerprint` (SHA-256 of the certificate in use), `own` (`null` when none is stored): `subject`, `issuer`, `san` (DNS names and IP addresses, at most 8), `not_before`, `not_after` (UTC), `days_left` (`null` while the clock is not set; negative when expired), `valid_now`, `key_type` (`"ECDSA P-256"`, `"RSA 2048"`, ...), `chain_length`, `fingerprint`.

Example of renewing it from a script (e.g. a certbot deploy hook), with the session of *Example with curl* below:

```sh
python3 -c 'import json,sys; print(json.dumps({"mode": "own", "certificate": open(sys.argv[1]).read(), "key": open(sys.argv[2]).read()}))' \
    fullchain.pem privkey.pem > tls.json
curl -k -b jar -H "Origin: https://HOST" -H "Content-Type: application/json" -H "X-CSRF-Token: <csrf>" \
     --data-binary @tls.json https://HOST/api/tls
```

`tools/ote_upload.py --fingerprint` takes the fingerprint of the certificate in use, the own one included.

## GNSS console (`/api/gnss/command`, `/api/gnss/console`)

The *GNSS console* sub-panel of *GNSS and PPS* sends commands typed by the user to the GNSS receiver. The firmware itself sends nothing through it.

**`POST /api/gnss/command`**, body `{"mode": "text" | "ubx", "command": "...", "checksum": true, "crlf": true}`:
- `text` sends the command as typed (1 to 200 printable ASCII characters). The two options are independent:
  - `checksum` appends `*hh`: the XOR of the characters after a leading `$` or `!`, or of all characters without one. A command that already contains `*` is refused while this is on.
  - `crlf` appends CR LF.
- `ubx` takes hexadecimal bytes. Spaces, commas, colons, dashes and `0x` are allowed.
  - `<class> <ID> <payload>`: the sync bytes, the length and the checksum are added. The payload has at most 100 bytes.
  - Or a whole frame starting with `B5 62`: it is sent only if its length and checksum are right.
  - It is sent between the firmware's own UBX commands. It is only allowed with the protocol U-Blox UBX (`409` otherwise).
- The answer is `{"ok": true, "sent": "<the command as recorded>"}`.
- Errors:
  - `400` an invalid command (the reason in `error`);
  - `409` UART not running, or UBX without the u-blox protocol;
  - `429` more than 4 commands per second;
  - `503` receiver busy for 2 s, or out of memory.
- Every command is logged on the serial console with the source address.

**`GET /api/gnss/console?after=<seq>`** returns the entries after the sequence number `seq`. Each call keeps the recording on for 10 s; without calls the reader records nothing. The answer:
- `entries`: a list of `{"seq", "kind", "periodic", "text"}`.
  - `kind` is `sent` (a command), `text` (a received text line, any printable line) or `ubx` (a received UBX frame: class-ID, ACK/NAK, the MON-VER strings or the payload in hex).
  - `periodic` marks the per-second messages: the standard NMEA sentences (RMC, GGA, GSV, ...), UBX NAV and TIM-TP.
- `last`: the sequence number for the next call.
- `skipped`: older entries were overwritten (the ring keeps 48).
- `reset`: the number was from before a restart, so the list starts again.
- `running`: the GNSS UART runs.
- `ublox`: the protocol is U-Blox UBX.

## Satellites (`/api/sky`)

Read by the page every 10 s while the *Satellites* panel is open and its tab visible. The data come from the GSV sentences of the receiver, and GSA if it sends them, with the NMEA protocol as well as from the NMEA output of a u-blox receiver. Nothing is sent to the receiver. Each call keeps the recording of these sentences on for 15 s; without calls the device records nothing. So the first call answers `waiting`: ask again after 1.5 s.

```json
{"state": "ok", "age_ms": 420, "used_reported": false, "truncated": false,
 "groups": [{"talker": "GP", "signal": "L1 C/A", "in_view": 9}, {"talker": "GQ", "signal": "L5-Q", "in_view": 0}],
 "satellites": [{"sys": "G", "nr": 5, "el": 41, "az": 122, "cn0": [["L1 C/A", 39], ["L5-Q", 43]]},
                {"sys": "E", "nr": 31, "cn0": [["E1", 30]]}]}
```

- `state`, always with status `200`; the other fields are only there with `ok`:
  - `ok`: at least one complete group within the last 10 s. `satellites` can be empty (the receiver sees none).
  - `waiting`: the recording has just begun (the first 2.5 s; up to 15 s while nothing complete has arrived), or the device started less than 15 s ago.
  - `no_gsv`: no GSV sentence within the last 10 s. GSV output has to be enabled in the receiver.
  - `incomplete`: GSV sentences arrive, but no complete group (lost or broken sentences).
- `age_ms`: age of the newest complete group.
- `groups`: the groups (talker and signal) with the number of satellites in view as the receiver says it. A group counts only when all its sentences arrived one after the other with a correct checksum; one that is no longer sent expires after 10 s.
- `satellites`: each satellite once, by system and number.
  - `sys`: the RINEX letter `G` GPS, `R` GLONASS, `E` Galileo, `C` BeiDou, `J` QZSS, `I` NavIC, `S` SBAS. `nr`: the number within the system (GLONASS: the slot, 1 for NMEA 65; SBAS: the PRN, 120 for NMEA 33; QZSS: 1 for NMEA 193). A satellite the receiver has not identified yet is left out.
  - `el` (degrees, -90 to 90) and `az` (0 to 359 from north over east) are missing when the receiver does not know them.
  - `cn0`: name of the signal and C/N0 in dB-Hz for each signal received; empty without a signal. The name is empty when the receiver sends no signal ID (before NMEA 4.10) and `?` for an unknown one.
  - `used`: used in the fix, `true` or `false`, only where the receiver says it (GSA). It is missing without GSA, for a system without a GSA sentence, for the satellites not named by a full list (12, the receiver may have cut it), and when a GSA sentence from talker `GN` without a system ID leaves open which system a number belongs to.
- `used_reported`: GSA sentences arrive.
- `truncated`: the receiver reports more than there is room for (24 groups, 96 satellites, 6 signals per satellite).
- The answer is at most 16 kB, usually 2 to 4 kB. `503` `{"error": "Out of memory"}` when the device has no memory for it (about 2 kB and then the size of the answer).

## PTP (`/api/ptp`)

Read by the page every 10 s while the PTP panel is open. The PTP master serves only while the server is at stratum 1 with GNSS and PPS (no holdover).

```json
{"started": true, "clock_identity": "80f1b2.fffe.d6581d", "utc_offset": 37, "utc_offset_source": "setting",
 "authentication": {"signing": true, "required": false},
 "ports": [{"transport": "l2", "enabled": true, "state": "serving", "followers": 2, "sync": 3600, "follow_up": 3598,
            "announce": 1800, "delay_req": 7200, "delay_resp": 7190, "rate_limited": 3, "drops": 0, "invalid": 1,
            "ignored": 12, "rx_timestamp_misses": 0, "tx_timestamp_misses": 2, "transmit_failures": 0, "foreign_announces": 0,
            "auth_rejected": 0, "unsigned_refused": 0},
           {"transport": "udp4", "enabled": false, "state": "disabled", ...},
           {"transport": "udp6", "enabled": false, "state": "disabled", ...}],
 "followers": [{"transport": "l2", "mac": "00:11:22:33:44:55", "port_identity": "001122.fffe.334455-1", "last_seen_s": 1}]}
```

- `started`: the PTP task runs (it needs the hardware time stamps of the Ethernet MAC). `clock_identity`: EUI-64 of the Ethernet MAC address. `utc_offset`: currentUtcOffset in use, from the u-blox receiver (`gnss`) or the setting (`setting`).
- `authentication`: `signing` (sent messages carry the AUTHENTICATION TLV), `required` (unsigned Delay_Req / Announce are dropped). Required without a usable key: no port serves (state `authentication required but no usable key`).
- `state`: `serving`, `disabled`, `authentication required but no usable key`, `no Ethernet link`, `no address for this IP version` (UDP), `PTP clock not mapped to true time`, `not synchronized (stratum 1 needs GNSS and PPS)`, `PPS holdover`, `listening for other masters`, `a better master is present`.
- Counters since the start: Sync, Follow_Up, Announce and Delay_Resp sent; Delay_Req received; `rate_limited` (over the per-follower limit, not answered), `drops` (queue full or over the limit of 1000 PTP frames per second), `invalid`, `ignored` (other message types and domains), `rx_timestamp_misses` (Delay_Req without a usable receive time stamp), `tx_timestamp_misses` (Sync without a usable transmit time stamp: no Follow_Up), `transmit_failures` (messages not sent, for any cause; also one that could not be signed: it is not sent unsigned), `foreign_announces` (Announces of other masters in the domain), `auth_rejected` (Delay_Req / Announce whose AUTHENTICATION TLV did not verify: unknown key, wrong ICV, other spp, malformed TLV, or authentication off), `unsigned_refused` (unsigned Delay_Req / Announce while authentication is required).
- Only with `transmit_failures` above 0: `transmit_failure_causes`, the same number by cause: `{"sign": 2, "encapsulation": 0, "busy": 0, "not_ready": 0, "emac": 0}` (`sign`: the AUTHENTICATION TLV could not be made; `encapsulation`: no UDP frame could be made; `busy`: the transmitter was not free within 5 ms; `not_ready`: the PTP clock was not ready or an Ethernet recovery had just begun; `emac`: the Ethernet MAC did not take the frame), and `last_transmit_failure`, the last one: `{"cause": "sign", "error": -141, "uptime_s": 38460}`. `error` is the PSA status for `sign` (-141 = no memory; 0 = no usable key), the `esp_err_t` number for `emac` (257 = `ESP_ERR_NO_MEM`, the transmit ring is full), otherwise 0.
- `followers`: followers that sent a Delay_Req within the follower timeout (at most 96), with the seconds since their last one.

## Firmware upload from a script (`/api/ote`)

`tools/ote_upload.py` uses this path. The request carries `Authorization: Basic base64(<any user name>:<web admin password>)` inside the TLS connection. It needs no cookie, CSRF token or `Origin`.

- The upload is refused with `403` while the default password is in use, and while the local password is switched off (`web_login.local`): use the page then.
- While `web_login.totp_local` is on, a scripted upload also needs the TOTP code (or a recovery code) of `admin` in the header `X-TOTP-Code` (`tools/ote_upload.py --totp` asks for it); a wrong or missing code is a wrong password (`401`, counted). While `web_login.local` is off, scripted uploads are refused (`403`): use the page.
- A wrong password counts for the throttling like a failed login: `401`, and later `429`.
- While stored security data is lost the upload is refused like a login of `admin` (README, *Lost stored security data*): `403` with the same text, before the password is checked when the saved settings or the password are lost, after the right password when the TOTP token of `admin` is lost (with or without a code; that refusal is not counted, a wrong password still gets `401`).
- On a refusal the device answers as soon as it has the headers and the first byte of the body. It then closes the connection without reading the image. The script therefore sends the headers with the first byte and waits up to 2 s for an answer before it sends the rest. Otherwise Windows can lose the answer to a connection reset.

## Example with curl

The certificate is self-signed: `-k` skips the check, so compare the fingerprint yourself. Replace `HOST` with the FQDN or IP address.

```bash
# Log in: stores the session cookie in "jar" and prints the CSRF token
curl -k -c jar -H "Origin: https://HOST" -H "Content-Type: application/json" \
     -d '{"password":"<password>"}' https://HOST/api/login

# Read the state
curl -k -b jar https://HOST/api/state

# Export the configuration (contains secrets)
curl -k -b jar -H "X-CSRF-Token: <csrf>" -o timeserver-config.json https://HOST/api/config

# Import it again (a file whose password record differs from the one in use also needs "current_password": "..." in it)
curl -k -b jar -H "Origin: https://HOST" -H "Content-Type: application/json" \
     -H "X-CSRF-Token: <csrf>" --data-binary @timeserver-config.json https://HOST/api/config

# State-changing request, e.g. a restart
curl -k -b jar -H "Origin: https://HOST" -H "Content-Type: application/json" \
     -H "X-CSRF-Token: <csrf>" -d '{}' https://HOST/api/reboot
```

Keep this file up to date when an endpoint, its authentication or its behaviour changes.
