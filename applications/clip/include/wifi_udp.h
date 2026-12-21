/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CLIP_WIFI_UDP_H
#define CLIP_WIFI_UDP_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Initialize UDP server (called once at startup)
 *
 * @return 0 on success, negative error code on failure
 */
int wifi_udp_init(void);

/**
 * @brief Start UDP server on WIFI_AP_UDP_PORT
 *
 * Call after wifi_on() succeeds.
 * AT commands and file data are received over UDP.
 *
 * @param sta_auth_required true in STA mode (requires AT+AUTH=<token> and
 *                          binds the authorized peer address); false in
 *                          AP mode (legacy behavior, no AUTH required)
 * @return 0 on success, negative error code on failure
 */
int wifi_udp_start(bool sta_auth_required);

/**
 * @brief Close receive/admission gate without joining the server thread
 *
 * Called from STA link-loss / mode-switch paths that cannot block: revokes
 * active/client authorization and discards any packet that was racing stop.
 * The recv loop exits within its 1 s socket timeout and closes its fd; the
 * next stop/start joins the thread.
 */
void wifi_udp_block(void);
/* Roll back a stream source commit that failed before the stream started. */
void wifi_udp_release_stream_commit(void);
/* Roll back only when the current commit still matches (epoch, ip, port). */
void wifi_udp_release_stream_commit_from(uint32_t epoch, uint32_t ip,
                                         uint16_t port);
/* Hold/release a UDP reconfigure window (pause -> persist -> resume). While
 * held, wifi_udp_start() refuses to resume or open the server. */
void wifi_udp_reconfig_begin(void);
void wifi_udp_reconfig_end(void);

/**
 * @brief Stop the UDP server and wait for the thread to exit
 *
 * Invalidates the active flag and client address/authorization before
 * stopping the socket, joins the thread, confirms single-owner socket
 * closure, then revokes active/client once more after the thread is dead.
 * Must be called before a mode switch or power-down.
 *
 * @return 0 when the server thread confirmed exit, negative on failure
 */
int wifi_udp_stop(void);

/**
 * @brief Check if the UDP server is currently running
 *
 * @return true if server thread is running, false otherwise
 */
bool wifi_udp_is_running(void);

/**
 * @brief Check if a UDP client has sent data
 *
 * @return true if client active, false otherwise
 */
bool wifi_udp_is_active(void);

/**
 * @brief True when the UDP server is running, accepting and not paused
 */
bool wifi_udp_is_ready(void);

/**
 * @brief Invalidate queued/old UDP requests before a mode transition
 *
 * Bumps the authorization epoch, revokes the bound STA peer, pauses packet
 * admission and clears the client address/active flag. Existing queued UDP
 * AT items become stale and are dropped; a following wifi_udp_start()
 * resumes with a fresh epoch/session.
 */
void wifi_udp_invalidate_requests(void);

/**
 * @brief Re-validate a queued UDP request's authorization epoch + source
 */
bool wifi_udp_request_valid(uint32_t epoch, uint32_t ip, uint16_t port);

/**
 * @brief Re-validate and send an AT response to the captured UDP source
 *
 * Holds the receive/auth lock across validation+send so a concurrent
 * revoke/mode switch cannot deliver a stale response. Returns false when
 * dropped (no send attempted).
 */
bool wifi_udp_send_response_to(uint32_t epoch, uint32_t ip, uint16_t port,
                               const uint8_t *data, uint16_t len);

/**
 * @brief Renew the STA idle timer only for a validly-processed UDP request
 */
void wifi_udp_note_activity(uint32_t epoch, uint32_t ip, uint16_t port);

/**
 * @brief Commit the captured source as the transport client for an allowed request
 *
 * Called by at_server after policy/authorization validation and before a
 * handler that may start file transfer. Rejected/queue-full commands never
 * reach this, so they cannot retarget file frames or touch activity state.
 */
bool wifi_udp_accept_request(uint32_t epoch, uint32_t ip, uint16_t port);

/**
 * @brief Invalidate AP client metadata/queued requests on association change
 *
 * Bumps the authorization epoch so old AP-queued requests/responses are
 * dropped, and clears the transport client/active state; the server keeps
 * accepting new AP clients with the new epoch (no pause).
 */
void wifi_udp_rotate_ap_client(void);

/**
 * @brief Revoke the bound STA peer and in-flight epoch, keep serving
 *
 * Used on token rotation (AT+WSTA idempotent token re-fetch): the next
 * AT+AUTH with the new token binds fresh. The server remains accepting.
 */
void wifi_udp_revoke_peer(void);

/* Stop (revoke peer, bump epoch, invalidate queued requests, clear the
 * transport client) and restart with the committed mode/auth if the radio
 * is still operational. Used by AT+UDP=off / target or token rotation so the
 * old bound peer and old flows lose access before the new config publishes. */
int wifi_udp_reconfigure(void);

/**
 * @brief True when STA auth is required and a peer is bound
 */
bool wifi_udp_peer_bound(void);

#endif /* CLIP_WIFI_UDP_H */