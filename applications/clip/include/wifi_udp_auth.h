/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C helpers for the STA-mode UDP session token / peer authorization.
 * No Zephyr dependencies: the same code is compiled into the firmware and
 * into the host unit tests.
 *
 * Two tokens may authorize a new STA peer:
 *   - the interactive per-session token returned by AT+WSTA=on/<ssid>,<psk>;
 *   - the persistent sync token issued by AT+UDP=<ip>,<port>, accepted only
 *     when the datagram source IP matches the configured AT+UDP server IP.
 * Both are 16 hex characters compared in constant time.  Once a peer
 * authenticates, its exact (IP, port) pair is bound; a different source is
 * dropped until the peer is revoked/rebound by the firmware.
 */

#ifndef CLIP_WIFI_UDP_AUTH_H
#define CLIP_WIFI_UDP_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WIFI_UDP_TOKEN_LEN 16U
#define WIFI_UDP_TOKEN_BUF (WIFI_UDP_TOKEN_LEN + 1U)

/**
 * @brief Format a 16-character hex token from random bytes
 *
 * Uses random[i % random_len] for the 8 bytes (a zero-filled token when no
 * random bytes are supplied; callers always pass 8 bytes from sys_rand_get).
 */
void wifi_udp_token_format(const uint8_t *random, size_t random_len,
                           char out[WIFI_UDP_TOKEN_BUF]);

/**
 * @brief True when @p tok is exactly @p len (must be 16) hex characters
 */
bool wifi_udp_token_is_wellformed(const char *tok, size_t len);

/**
 * @brief Constant-time hex-token comparison (case-insensitive digits)
 *
 * Both inputs must be NUL-terminated 16-character hex tokens; anything else
 * compares unequal.  The loop always scans all 16 positions with an XOR
 * accumulator (no early exit, no strcmp/memcmp) so the comparison time does
 * not depend on which position differs.
 */
bool wifi_udp_token_equals(const char *a, const char *b);

/**
 * @brief Wipe a token buffer with a volatile write loop
 */
void wifi_udp_token_clear(char out[WIFI_UDP_TOKEN_BUF]);

/**
 * @brief Parse an "AT+AUTH=<16hex>" line (optional trailing CR/LF)
 *
 * @param out receives the 16-char token (zeroed on failure)
 * @return true only for the exact AT+AUTH=<token> form
 */
bool wifi_udp_parse_auth_line(const char *line, size_t len,
                              char out[WIFI_UDP_TOKEN_BUF]);

/**
 * @brief Per-UDP-session authorization state (guarded by the caller's lock)
 *
 * AP mode: require_auth = false -> every packet is accepted (legacy).
 * STA mode: require_auth = true -> the first peer must present a valid token
 * via AT+AUTH; that (IP,port) pair is then bound and only packets from the
 * exact same source are accepted until revoked/rebound.
 */
struct wifi_udp_auth_state {
    bool require_auth;
    bool peer_bound;
    uint32_t peer_ip;   /* sockaddr_in.sin_addr.s_addr (network order) */
    uint16_t peer_port; /* sockaddr_in.sin_port (network order) */
};

/**
 * @brief Tokens and sync-server context for one classify call
 *
 * Pointers are borrowed for the duration of the call only.  Either token may
 * be NULL/empty when not configured; an unset token never matches.
 */
struct wifi_udp_auth_tokens {
    const char *session_token; /* per-session AT+WSTA token */
    const char *sync_token;    /* persistent AT+UDP sync token */
    bool sync_server_valid;    /* AT+UDP host configured */
    uint32_t sync_server_ip;   /* sockaddr_in.sin_addr.s_addr (network order) */
};

enum wifi_udp_rx_decision {
    WIFI_UDP_RX_DROP = 0,
    WIFI_UDP_RX_ACCEPT,
    WIFI_UDP_RX_AUTHORIZE, /* valid AUTH from a new peer: bind then accept */
};

enum wifi_udp_auth_bind_result {
    WIFI_UDP_AUTH_BIND_OK = 0,     /* peer was unbound: bound to (ip,port) */
    WIFI_UDP_AUTH_BIND_SAME,       /* already bound to the same (ip,port) */
    WIFI_UDP_AUTH_BIND_CONFLICT,   /* bound to another peer: left untouched */
    WIFI_UDP_AUTH_BIND_INVALID,    /* NULL state */
};

void wifi_udp_auth_reset(struct wifi_udp_auth_state *s);
void wifi_udp_auth_set_required(struct wifi_udp_auth_state *s, bool required);
void wifi_udp_auth_revoke_peer(struct wifi_udp_auth_state *s);
void wifi_udp_auth_bind_peer(struct wifi_udp_auth_state *s, uint32_t ip,
                             uint16_t port);

/**
 * @brief Bind a peer without overriding an existing different binding
 */
enum wifi_udp_auth_bind_result wifi_udp_auth_bind_peer_checked(
    struct wifi_udp_auth_state *s, uint32_t ip, uint16_t port);

/**
 * @brief Explicitly move the binding to a new (ip,port) (token rotation)
 */
bool wifi_udp_auth_rebind_peer(struct wifi_udp_auth_state *s, uint32_t ip,
                               uint16_t port);

bool wifi_udp_auth_bound_to(const struct wifi_udp_auth_state *s, uint32_t ip,
                            uint16_t port);

/**
 * @brief True when the sync token may be used for a datagram from @p peer_ip
 */
bool wifi_udp_auth_sync_applicable(const struct wifi_udp_auth_tokens *tokens,
                                   uint32_t peer_ip);

/**
 * @brief Decide what to do with one received UDP datagram (session token only)
 *
 * @param peer_valid      true when the source sockaddr is a valid IPv4 peer
 * @param expected_token  current STA session token (NULL when none/unknown)
 */
enum wifi_udp_rx_decision wifi_udp_auth_classify(
    const struct wifi_udp_auth_state *s, bool peer_valid, uint32_t peer_ip,
    uint16_t peer_port, const char *packet, size_t len,
    const char *expected_token);

/**
 * @brief Extended classify with the persistent sync token for the AT+UDP host
 */
enum wifi_udp_rx_decision wifi_udp_auth_classify_ex(
    const struct wifi_udp_auth_state *s, bool peer_valid, uint32_t peer_ip,
    uint16_t peer_port, const char *packet, size_t len,
    const struct wifi_udp_auth_tokens *tokens);

#endif /* CLIP_WIFI_UDP_AUTH_H */