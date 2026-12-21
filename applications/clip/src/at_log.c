/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>

#include "at_log.h"

static char ascii_upper(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }
    return c;
}

static bool str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (ascii_upper(*a) != ascii_upper(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

bool at_log_cmd_is_sensitive(const char *cmd_name)
{
    return str_eq_ci(cmd_name, "WSTA") ||
           str_eq_ci(cmd_name, "WIFI") ||
           str_eq_ci(cmd_name, "AUTH") ||
           str_eq_ci(cmd_name, "UDP");
}

/* Safe ok-envelope extractor: never copies any response bytes. */
static const char *ok_envelope(const char *response)
{
    if (response != NULL && strncmp(response, "{\"ok\":true", 10U) == 0) {
        return "{\"ok\":true}";
    }
    return "{\"ok\":false}";
}

int at_log_format_cmd(char *out, size_t out_size, const char *cmd_name,
                      uint8_t cmd_type, const char *args)
{
    const char *name = cmd_name ? cmd_name : "";

    if (out == NULL || out_size == 0U) {
        return 0;
    }
    if (at_log_cmd_is_sensitive(name)) {
        return snprintf(out, out_size,
                        "AT command: %s type=%u args=(redacted)",
                        name, (unsigned int)cmd_type);
    }
    return snprintf(out, out_size, "AT command: %s type=%u args=%s",
                    name, (unsigned int)cmd_type, args ? args : "");
}

int at_log_format_response(char *out, size_t out_size, const char *cmd_name,
                           const char *response)
{
    const char *name = cmd_name ? cmd_name : "";

    if (out == NULL || out_size == 0U) {
        return 0;
    }
    if (at_log_cmd_is_sensitive(name)) {
        return snprintf(out, out_size, "AT Response [%s]: %s",
                        name, ok_envelope(response));
    }
    return snprintf(out, out_size, "AT Response [%s]: %s",
                    name, response ? response : "");
}

int at_log_format_transport(char *out, size_t out_size, uint8_t transport_type,
                            const char *cmd_name, const char *response)
{
    const char *name = cmd_name ? cmd_name : "";

    if (out == NULL || out_size == 0U) {
        return 0;
    }
    if (at_log_cmd_is_sensitive(name)) {
        return snprintf(out, out_size, "AT[%u] %s -> %s",
                        (unsigned int)transport_type, name,
                        ok_envelope(response));
    }
    return snprintf(out, out_size, "AT[%u] %s -> %s",
                    (unsigned int)transport_type, name,
                    response ? response : "");
}