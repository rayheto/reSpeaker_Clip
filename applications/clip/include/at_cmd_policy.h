/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C transport policy for the official v1.0 AT command set.
 *
 * Security model (fail-closed):
 *   - UDP uses an explicit allowlist: only the sync data-plane and the few
 *     agreed lifecycle commands are accepted; every management, credential,
 *     diagnostic and destructive command is denied by default.
 *   - The official v1.0 STA/diagnostic commands are BLE/USB-only:
 *       AT+WSTA  : <ssid>,<psk> | on | clear | ? | scan | diag | ps<ms>
 *                  except the bare AT+WSTA=off|0 teardown form, which an
 *                  authenticated UDP peer may send.
 *       AT+WSCAN : never over UDP.
 *       AT+UDP   : never over UDP.
 *       AT+WIFI  : on/? never over UDP; off|0 allowed on authenticated UDP.
 *       AT+START : only START=rtc over UDP (plain recording is not).
 *   - AT+AUTH is UDP only (BLE/USB get "Not allowed").
 *   - Deprecated private STA/mode command forms carry no rules: they are
 *     unknown to the official command table and denied over UDP by the
 *     default deny.
 */

#ifndef CLIP_AT_CMD_POLICY_H
#define CLIP_AT_CMD_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AT_CMD_POLICY_ARGS_MAX 256U

enum at_transport_kind {
    AT_TRANSPORT_BLE = 0,
    AT_TRANSPORT_UDP,
    AT_TRANSPORT_USB,
    AT_TRANSPORT_OTHER,
};

enum at_transport_decision {
    AT_TRANSPORT_OK = 0,
    AT_TRANSPORT_DENY_UDP, /* reject with "Not allowed over UDP" */
    AT_TRANSPORT_DENY,     /* reject with "Not allowed" */
};

/**
 * @brief Explicit UDP allowlist
 *
 * Allowed: AUTH, LIST, MARKS, DOWNLOAD, CANCEL, GSTAT, BATT, STORAGE,
 * DEVICE, VERSION, STOP, PAUSE, RESUME, WIFI=off|0, WSTA=off|0 and
 * START=rtc (the rtc parameter only).  Everything else (FORMAT, DELETE,
 * PURGE, GC, PAIR, FACTORY, SN, DFU, REBOOT, POWEROFF, USB, NAME, MODE,
 * TIME, AUTODEL, LOG, MARK, BRIGHTNESS, WIFICFG, WSTA credentials/on/query/
 * scan/diag/ps/clear, WSCAN, UDP, WIFI=on/1/?, START plain/normal/enhanced/
 * merge, unknown names, ...) is denied over UDP by default.
 */
bool at_cmd_udp_allowed(const char *name, const char *args);

/**
 * @brief Commands restricted to BLE (encrypted link) or USB CDC
 *
 * Includes the STA/diagnostic configuration commands and the official
 * management/destructive commands.  Operation-aware commands (WIFI, WSTA,
 * START) also have per-argument checks via the helpers below and
 * at_cmd_udp_allowed().
 */
bool at_cmd_secure_transport_only(const char *name);

/**
 * @brief Commands accepted only on the UDP channel (AT+AUTH)
 */
bool at_cmd_udp_only(const char *name);

/**
 * @brief Operation-aware UDP rules for the official command set
 */
bool at_cmd_wifi_udp_allowed(const char *args);
bool at_cmd_wsta_udp_allowed(const char *args);
bool at_cmd_start_udp_allowed(const char *args);

/**
 * @brief START=rtc must be refused before any UDP source commit while a
 * recording or RTC session is already active: a duplicate/foreign START must
 * never roll back the in-flight stream's endpoint.
 */
static inline bool at_cmd_rtc_start_conflict(bool recording,
                                             bool start_pending,
                                             bool rtc_active)
{
    return recording || start_pending || rtc_active;
}

/**
 * @brief Extract the command name from a raw AT line
 *
 * Mirrors at_server.c parse_command(): optional "AT" prefix (case-insensitive
 * here so a lower-case bypass is still caught), whitespace, optional '+',
 * name up to '=', '?' or whitespace.  Embedded NUL bytes are rejected.
 */
bool at_cmd_line_parse_name(const char *line, size_t len, char *name,
                            size_t name_size);

/**
 * @brief Extract name and args (SET/EXEC style) from a raw AT line
 */
bool at_cmd_line_parse(const char *line, size_t len, char *name,
                       size_t name_size, char *args, size_t args_size);

/**
 * @brief True when a raw AT line is allowed over UDP
 */
bool at_cmd_line_udp_allowed(const char *line, size_t len);

/**
 * @brief Combined transport policy decision for a command name + args
 */
enum at_transport_decision at_cmd_transport_check(enum at_transport_kind kind,
                                                  const char *name,
                                                  const char *args);

/**
 * @brief Validate a 14-digit session id (YYYYMMDDHHMMSS)
 */
bool at_session_id_valid(const char *id);

/**
 * @brief Validate a logical DOWNLOAD filename (NNNN.opus, 1..max_chunks)
 */
bool at_download_filename_valid(const char *filename, uint32_t max_chunks);

enum at_download_parse_result {
    AT_DOWNLOAD_OK = 0,
    AT_DOWNLOAD_ERR_MISSING,
    AT_DOWNLOAD_ERR_TOO_LONG,
    AT_DOWNLOAD_ERR_BAD_FILENAME,
    AT_DOWNLOAD_ERR_BAD_SESSION,
};

/**
 * @brief Parse AT+DOWNLOAD=<session_id>[:<filename>] arguments
 *
 * Mirrors cmd_download_handler()'s validation order and error classes so
 * host tests and the firmware share the same real parameter checks.
 */
enum at_download_parse_result at_download_parse_args(
    const char *args, char *session_out, size_t session_size,
    char *filename_out, size_t filename_size, uint32_t max_chunks);

/* While a reset transaction (PAIR/FACTORY/owner handoff) is active, only
 * the minimal recovery set is allowed through the global AT gate:
 * AT+REBOOT (EXEC), AT+PAIR=reset and AT+FACTORY=confirm/yes. Everything
 * else (credential queries, business commands) stays blocked. */
bool at_cmd_reset_recovery_allowed(const char *name, uint8_t cmd_type,
                                   const char *args);

#endif /* CLIP_AT_CMD_POLICY_H */