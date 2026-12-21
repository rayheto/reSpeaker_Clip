/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Log-redaction helpers for AT commands that carry credentials or tokens.
 *
 * Pure C (no Zephyr dependencies) so the redaction contract is unit-tested
 * on the host. at_server.c formats its log lines through these helpers:
 * sensitive commands (WSTA, WIFI, AUTH, UDP) log only the command name and
 * the {"ok":true|false} envelope — never the arguments or response body.
 */

#ifndef CLIP_AT_LOG_H
#define CLIP_AT_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief True when command arguments/response body must never be logged
 */
bool at_log_cmd_is_sensitive(const char *cmd_name);

/**
 * @brief Format a command log line
 *
 * @return snprintf result (may exceed out_size when truncated)
 */
int at_log_format_cmd(char *out, size_t out_size, const char *cmd_name,
                      uint8_t cmd_type, const char *args);

/**
 * @brief Format a response log line
 *
 * For sensitive commands the output carries only the {"ok":...} envelope.
 */
int at_log_format_response(char *out, size_t out_size, const char *cmd_name,
                           const char *response);

/**
 * @brief Format the transport send/response log line
 *
 * For sensitive commands the output is
 * "AT[<transport>] <CMD> -> {\"ok\":true|false}" (no args/body).
 */
int at_log_format_transport(char *out, size_t out_size, uint8_t transport_type,
                            const char *cmd_name, const char *response);

#endif /* CLIP_AT_LOG_H */