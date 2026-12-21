/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef UDP_PUSH_H
#define UDP_PUSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include "wifi_udp_auth.h"

/* "Sync server" support for phone-less LAN deployments (see udp_push.c). */

/* Initialize the module's work items and the cached server address. Call
 * after settings are loaded (wifi_init() does). */
int udp_push_init(void);

/* Parse the configured server (AT+UDP) into the cached address. Call after
 * settings load and whenever the target changes. */
void udp_push_refresh(void);

/* True when a server is configured (announcements are sent to it). */
bool udp_push_server_configured(void);

/* Source filter for the UDP receive path: with a server configured, only
 * datagrams from that host are accepted; the AT+AUTH sync token then binds
 * the exact (IP, port) peer. */
bool udp_push_source_ok(const struct sockaddr *addr);

/* Configured sync-server IPv4 address, in network byte order. Returns false
 * when no valid server is configured (used for sync_token eligibility). */
bool udp_push_server_ip(uint32_t *ip_net);

/* Consistent snapshot of the sync-server address + token for one classify
 * call (never a mix of a new address and an old token). */
void udp_push_auth_snapshot(bool *server_valid, uint32_t *server_ip,
                            char token_out[WIFI_UDP_TOKEN_BUF]);

/* Persistent sync token (AT+UDP=<ip>,<port> issues one; S3 persists it in
 * settings and loads it back at boot). Never logged or announced. */
const char *udp_push_sync_token(void);

/* Generate a fresh 16-hex sync token, store it and return it in @p out.
 * Returns false on RNG failure (out zeroed). S3 calls this when AT+UDP is
 * configured and persists @p out. */
bool udp_push_issue_sync_token(char out[WIFI_UDP_TOKEN_BUF]);
/* Generate a fresh token into @p out WITHOUT publishing it to the cache;
 * udp_push_refresh() publishes token+address together after persistence. */
bool udp_push_make_sync_token(char out[WIFI_UDP_TOKEN_BUF]);
/* Implementation generation of the currently published config snapshot. */
uint32_t udp_push_cfg_gen(void);

/* Restore / clear the in-RAM sync token (boot settings load, AT+UDP=off). */
bool udp_push_set_sync_token(const char *token);
void udp_push_clear_sync_token(void);

/* True when unattended sync (AT+UDP=auto,1) is configured and usable. */
bool udp_push_auto_configured(void);

/* Device id: 16 hex chars of the chip's FICR device id (out must hold 17). */
void udp_push_device_id(char *out, size_t len);

/* WiFi came up / is about to go down: announce to the server. Called from
 * wifi.c on every session, AP or STA. */
void udp_push_announce(bool up);

/* Unattended sync: join the router by itself when there is something to
 * upload. Called after a recording stops, at boot, and after the router
 * dropped us. */
void udp_push_auto_kick(void);
void udp_push_link_lost(void);

/* A session started by udp_push_auto_kick() stays up only while a transfer
 * runs and for CLIP_STA_WINDOW_S afterwards. Called from wifi_on(). */
bool udp_push_window_start(void);
/* Bind the reserved auto window @p expected_gen to the new session before
 * UDP receive opens; false when the reservation was lost/canceled. */
bool udp_push_window_start_gen(uint32_t expected_gen);

/* Reserve/report the auto-start reservation identity. The queued WIFI_ON
 * event carries this id; clipping a reservation invalidates a queued event. */
uint32_t udp_push_window_reservation_gen(void);
bool udp_push_auto_event_valid(uint32_t gen);
bool udp_push_window_owned(void);
/* Link loss: keep ownership across the foreground reconnect so the new
 * session is bound before receiving opens. */
void udp_push_window_reconnect_begin(void);

/* True while an unattended upload window (AT+UDP=auto,1) owns the WiFi link. */
bool udp_push_window_active(void);

/* Cancel pending/active unattended sync work (config change, off). */
bool udp_push_cancel_auto(void);

/* Abort a window that was requested but whose WiFi start failed/cancelled
 * (never leave window_expected set for a later manual session). */
void udp_push_window_abort(void);
/* Abort only when @p gen is still the current reservation generation (a
 * stale event/failure must not clear a newer reservation; gen 0 is a no-op). */
void udp_push_window_abort_gen(uint32_t gen);

/* Preempt an unattended upload window so a button press can start recording
 * right away: cancels any transfer, closes STA asynchronously without
 * blocking the caller, and posts CLIP_EVENT_START once WiFi is down. */
void udp_push_preempt_for_recording(void);

#endif /* UDP_PUSH_H */
