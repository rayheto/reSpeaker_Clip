/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "wifi_udp_auth.h"

#define AUTH_PREFIX     "AT+AUTH="
#define AUTH_PREFIX_LEN 8U

static bool is_hex_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static char hex_lower(char c)
{
    if (c >= 'A' && c <= 'F') {
        return (char)(c - 'A' + 'a');
    }
    return c;
}

void wifi_udp_token_format(const uint8_t *random, size_t random_len,
                           char out[WIFI_UDP_TOKEN_BUF])
{
    static const char hex[] = "0123456789abcdef";

    if (out == NULL) {
        return;
    }
    if (random == NULL || random_len == 0U) {
        memset(out, '0', WIFI_UDP_TOKEN_LEN);
        out[WIFI_UDP_TOKEN_LEN] = '\0';
        return;
    }
    for (size_t i = 0; i < WIFI_UDP_TOKEN_LEN / 2U; i++) {
        uint8_t b = random[i % random_len];

        out[i * 2U] = hex[b >> 4];
        out[(i * 2U) + 1U] = hex[b & 0x0FU];
    }
    out[WIFI_UDP_TOKEN_LEN] = '\0';
}

bool wifi_udp_token_is_wellformed(const char *tok, size_t len)
{
    if (tok == NULL || len != WIFI_UDP_TOKEN_LEN) {
        return false;
    }
    for (size_t i = 0; i < WIFI_UDP_TOKEN_LEN; i++) {
        if (!is_hex_char(tok[i])) {
            return false;
        }
    }
    return true;
}

static bool token_string_valid(const char *tok)
{
    size_t n = 0U;

    if (tok == NULL) {
        return false;
    }
    while (n <= WIFI_UDP_TOKEN_LEN && tok[n] != '\0') {
        n++;
    }
    return n == WIFI_UDP_TOKEN_LEN &&
           wifi_udp_token_is_wellformed(tok, WIFI_UDP_TOKEN_LEN);
}

bool wifi_udp_token_equals(const char *a, const char *b)
{
    uint8_t diff = 0U;

    if (!token_string_valid(a) || !token_string_valid(b)) {
        return false;
    }
    /* Fixed 16-position loop: no early exit, no string library compare. */
    for (size_t i = 0; i < WIFI_UDP_TOKEN_LEN; i++) {
        diff |= (uint8_t)(hex_lower(a[i]) ^ hex_lower(b[i]));
    }
    return diff == 0U;
}

void wifi_udp_token_clear(char out[WIFI_UDP_TOKEN_BUF])
{
    if (out == NULL) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)out;

    for (size_t i = 0; i < WIFI_UDP_TOKEN_BUF; i++) {
        p[i] = 0U;
    }
}

bool wifi_udp_parse_auth_line(const char *line, size_t len,
                              char out[WIFI_UDP_TOKEN_BUF])
{
    size_t stripped = 0U;
    const char *tok;

    if (out != NULL) {
        wifi_udp_token_clear(out);
    }
    if (line == NULL || out == NULL) {
        return false;
    }
    /* Allow an optional AT line terminator (CR/LF), at most two bytes. */
    while (stripped < 2U && len > 0U &&
           (line[len - 1U] == '\r' || line[len - 1U] == '\n')) {
        len--;
        stripped++;
    }
    if (len != AUTH_PREFIX_LEN + WIFI_UDP_TOKEN_LEN) {
        return false;
    }
    if (memcmp(line, AUTH_PREFIX, AUTH_PREFIX_LEN) != 0) {
        return false;
    }
    tok = line + AUTH_PREFIX_LEN;
    if (!wifi_udp_token_is_wellformed(tok, WIFI_UDP_TOKEN_LEN)) {
        return false;
    }
    memcpy(out, tok, WIFI_UDP_TOKEN_LEN);
    out[WIFI_UDP_TOKEN_LEN] = '\0';
    return true;
}

void wifi_udp_auth_reset(struct wifi_udp_auth_state *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof(*s));
}

void wifi_udp_auth_revoke_peer(struct wifi_udp_auth_state *s)
{
    if (s == NULL) {
        return;
    }
    s->peer_bound = false;
    s->peer_ip = 0U;
    s->peer_port = 0U;
}

void wifi_udp_auth_set_required(struct wifi_udp_auth_state *s, bool required)
{
    if (s == NULL) {
        return;
    }
    s->require_auth = required;
    if (!required) {
        wifi_udp_auth_revoke_peer(s);
    }
}

void wifi_udp_auth_bind_peer(struct wifi_udp_auth_state *s, uint32_t ip,
                             uint16_t port)
{
    if (s == NULL) {
        return;
    }
    s->peer_bound = true;
    s->peer_ip = ip;
    s->peer_port = port;
}

enum wifi_udp_auth_bind_result wifi_udp_auth_bind_peer_checked(
    struct wifi_udp_auth_state *s, uint32_t ip, uint16_t port)
{
    if (s == NULL) {
        return WIFI_UDP_AUTH_BIND_INVALID;
    }
    if (s->peer_bound) {
        if (s->peer_ip == ip && s->peer_port == port) {
            return WIFI_UDP_AUTH_BIND_SAME;
        }
        return WIFI_UDP_AUTH_BIND_CONFLICT;
    }
    wifi_udp_auth_bind_peer(s, ip, port);
    return WIFI_UDP_AUTH_BIND_OK;
}

bool wifi_udp_auth_rebind_peer(struct wifi_udp_auth_state *s, uint32_t ip,
                               uint16_t port)
{
    if (s == NULL) {
        return false;
    }
    /* Explicit token rotation / new session: replace any old binding. */
    wifi_udp_auth_bind_peer(s, ip, port);
    return true;
}

bool wifi_udp_auth_bound_to(const struct wifi_udp_auth_state *s, uint32_t ip,
                            uint16_t port)
{
    return s != NULL && s->peer_bound && s->peer_ip == ip &&
           s->peer_port == port;
}

bool wifi_udp_auth_sync_applicable(const struct wifi_udp_auth_tokens *tokens,
                                   uint32_t peer_ip)
{
    if (tokens == NULL || !tokens->sync_server_valid) {
        return false;
    }
    if (peer_ip != tokens->sync_server_ip) {
        return false;
    }
    return token_string_valid(tokens->sync_token);
}


/* True when the datagram names the AUTH command (any form, well-formed or
 * not). A bound peer repeating a wrong/malformed AUTH must be dropped
 * silently like any other failed authentication, not accepted by the
 * already-bound shortcut. */
static bool packet_is_auth_command(const char *packet, size_t len)
{
    static const char name[] = "AT+AUTH";
    size_t stripped = 0U;

    if (packet == NULL) {
        return false;
    }
    while (stripped < 2U && len > 0U &&
           (packet[len - 1U] == '\r' || packet[len - 1U] == '\n')) {
        len--;
        stripped++;
    }
    if (len < sizeof(name) - 1U) {
        return false;
    }
    for (size_t i = 0; i < sizeof(name) - 1U; i++) {
        char c = packet[i];

        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        if (c != name[i]) {
            return false;
        }
    }
    if (len == sizeof(name) - 1U) {
        return true;
    }
    return packet[sizeof(name) - 1U] == '=' ||
           packet[sizeof(name) - 1U] == '?' ||
           packet[sizeof(name) - 1U] == ' ';
}

static bool session_token_valid(const struct wifi_udp_auth_tokens *tokens)
{
    return tokens != NULL && token_string_valid(tokens->session_token);
}

enum wifi_udp_rx_decision wifi_udp_auth_classify_ex(
    const struct wifi_udp_auth_state *s, bool peer_valid, uint32_t peer_ip,
    uint16_t peer_port, const char *packet, size_t len,
    const struct wifi_udp_auth_tokens *tokens)
{
    char parsed[WIFI_UDP_TOKEN_BUF];
    bool session_ok = false;
    bool sync_ok = false;
    bool authorized;

    if (s == NULL) {
        return WIFI_UDP_RX_DROP;
    }
    if (!s->require_auth) {
        return WIFI_UDP_RX_ACCEPT;
    }
    if (s->peer_bound) {
        if (!(peer_valid && s->peer_ip == peer_ip &&
              s->peer_port == peer_port)) {
            return WIFI_UDP_RX_DROP;
        }
        if (packet != NULL && packet_is_auth_command(packet, len)) {
            bool bound_session_ok;
            bool bound_sync_ok;

            if (!wifi_udp_parse_auth_line(packet, len, parsed)) {
                return WIFI_UDP_RX_DROP;
            }
            bound_session_ok = session_token_valid(tokens) &&
                wifi_udp_token_equals(parsed, tokens->session_token);
            bound_sync_ok = wifi_udp_auth_sync_applicable(tokens, peer_ip) &&
                wifi_udp_token_equals(parsed, tokens->sync_token);
            wifi_udp_token_clear(parsed);
            return (bound_session_ok || bound_sync_ok) ?
                   WIFI_UDP_RX_ACCEPT : WIFI_UDP_RX_DROP;
        }
        return WIFI_UDP_RX_ACCEPT;
    }
    if (!peer_valid || packet == NULL) {
        return WIFI_UDP_RX_DROP;
    }
    if (!wifi_udp_parse_auth_line(packet, len, parsed)) {
        return WIFI_UDP_RX_DROP;
    }
    /* Evaluate both comparisons before branching on either result. */
    session_ok = session_token_valid(tokens) &&
                 wifi_udp_token_equals(parsed, tokens->session_token);
    sync_ok = wifi_udp_auth_sync_applicable(tokens, peer_ip) &&
              wifi_udp_token_equals(parsed, tokens->sync_token);
    authorized = session_ok || sync_ok;
    wifi_udp_token_clear(parsed);
    return authorized ? WIFI_UDP_RX_AUTHORIZE : WIFI_UDP_RX_DROP;
}

enum wifi_udp_rx_decision wifi_udp_auth_classify(
    const struct wifi_udp_auth_state *s, bool peer_valid, uint32_t peer_ip,
    uint16_t peer_port, const char *packet, size_t len,
    const char *expected_token)
{
    struct wifi_udp_auth_tokens tokens = {
        .session_token = expected_token,
        .sync_token = NULL,
        .sync_server_valid = false,
        .sync_server_ip = 0U,
    };

    return wifi_udp_auth_classify_ex(s, peer_valid, peer_ip, peer_port, packet,
                                     len, &tokens);
}