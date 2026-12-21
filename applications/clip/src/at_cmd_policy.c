/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdint.h>

#include "at_cmd_policy.h"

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

static bool arg_is_off(const char *args)
{
    return str_eq_ci(args, "off") || str_eq_ci(args, "0");
}

static bool arg_is_rtc(const char *args)
{
    return str_eq_ci(args, "rtc");
}

bool at_cmd_wifi_udp_allowed(const char *args)
{
    /* Only the teardown form is safe over UDP; on/1/? are BLE/USB-only so
     * an unauthenticated LAN cannot read AP credentials or switch modes. */
    return arg_is_off(args);
}

bool at_cmd_wsta_udp_allowed(const char *args)
{
    /* Only AT+WSTA=off|0 is allowed over an authenticated UDP session. */
    return arg_is_off(args);
}

bool at_cmd_start_udp_allowed(const char *args)
{
    /* Live RTC stream over UDP is allowed; plain SD recording is not. */
    return arg_is_rtc(args);
}

bool at_cmd_udp_allowed(const char *name, const char *args)
{
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    if (at_cmd_udp_only(name)) {
        return true; /* AUTH (the UDP auth layer gates it further) */
    }
    if (str_eq_ci(name, "LIST") || str_eq_ci(name, "MARKS") ||
        str_eq_ci(name, "DOWNLOAD") || str_eq_ci(name, "CANCEL") ||
        str_eq_ci(name, "GSTAT") || str_eq_ci(name, "BATT") ||
        str_eq_ci(name, "STORAGE") || str_eq_ci(name, "DEVICE") ||
        str_eq_ci(name, "VERSION") || str_eq_ci(name, "STOP") ||
        str_eq_ci(name, "PAUSE") || str_eq_ci(name, "RESUME")) {
        return true;
    }
    if (str_eq_ci(name, "WIFI")) {
        return at_cmd_wifi_udp_allowed(args);
    }
    if (str_eq_ci(name, "WSTA")) {
        return at_cmd_wsta_udp_allowed(args);
    }
    if (str_eq_ci(name, "START")) {
        return at_cmd_start_udp_allowed(args);
    }
    return false;
}

bool at_cmd_secure_transport_only(const char *name)
{
    if (name == NULL) {
        return false;
    }
    if (str_eq_ci(name, "WSTA") || str_eq_ci(name, "WSCAN") ||
        str_eq_ci(name, "UDP") || str_eq_ci(name, "WIFICFG")) {
        return true;
    }
    return str_eq_ci(name, "FORMAT") || str_eq_ci(name, "DELETE") ||
           str_eq_ci(name, "PURGE") || str_eq_ci(name, "GC") ||
           str_eq_ci(name, "PAIR") || str_eq_ci(name, "FACTORY") ||
           str_eq_ci(name, "SN") || str_eq_ci(name, "DFU") ||
           str_eq_ci(name, "REBOOT") || str_eq_ci(name, "POWEROFF") ||
           str_eq_ci(name, "USB") || str_eq_ci(name, "NAME") ||
           str_eq_ci(name, "MODE") || str_eq_ci(name, "TIME") ||
           str_eq_ci(name, "AUTODEL") || str_eq_ci(name, "LOG") ||
           str_eq_ci(name, "MARK") || str_eq_ci(name, "BRIGHTNESS");
}

bool at_cmd_udp_only(const char *name)
{
    return str_eq_ci(name, "AUTH");
}

bool at_cmd_line_parse_name(const char *line, size_t len, char *name,
                            size_t name_size)
{
    size_t p = 0U;
    size_t start;
    size_t n;

    if (line == NULL || name == NULL || name_size < 2U) {
        return false;
    }
    name[0] = '\0';
    if (len < 2U) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\0') {
            return false;
        }
    }
    if ((ascii_upper(line[0]) != 'A') ||
        (ascii_upper(line[1]) != 'T')) {
        return false;
    }
    p = 2U;
    while (p < len && (line[p] == ' ' || line[p] == '\t' ||
                       line[p] == '\r' || line[p] == '\n')) {
        p++;
    }
    if (p < len && line[p] == '+') {
        p++;
    }
    start = p;
    while (p < len) {
        char c = line[p];

        if (c == '=' || c == '?' || c == ' ' || c == '\t' ||
            c == '\r' || c == '\n') {
            break;
        }
        p++;
    }
    n = p - start;
    if (n == 0U || n >= name_size) {
        return false;
    }
    memcpy(name, line + start, n);
    name[n] = '\0';
    return true;
}

bool at_cmd_line_parse(const char *line, size_t len, char *name,
                       size_t name_size, char *args, size_t args_size)
{
    size_t p = 2U;
    size_t start;
    size_t n;

    if (args == NULL || args_size == 0U) {
        return false;
    }
    args[0] = '\0';
    if (!at_cmd_line_parse_name(line, len, name, name_size)) {
        return false;
    }
    /* Skip whitespace after AT, optional '+' and command name. */
    while (p < len && (line[p] == ' ' || line[p] == '\t' ||
                       line[p] == '\r' || line[p] == '\n')) {
        p++;
    }
    if (p < len && line[p] == '+') {
        p++;
    }
    while (p < len && line[p] != '=' && line[p] != '?' &&
           line[p] != ' ' && line[p] != '\t' &&
           line[p] != '\r' && line[p] != '\n') {
        p++;
    }
    while (p < len && (line[p] == ' ' || line[p] == '\t')) {
        p++;
    }
    if (p >= len || line[p] == '?' || line[p] == '\r' || line[p] == '\n') {
        return true; /* query / no args */
    }
    if (line[p] != '=') {
        return true;
    }
    p++;
    while (p < len && (line[p] == ' ' || line[p] == '\t')) {
        p++;
    }
    start = p;
    while (p < len && line[p] != '\r' && line[p] != '\n') {
        p++;
    }
    /* Keep trailing characters: official parse_command() copies the whole
     * argument up to CR/LF without trimming, and handlers compare exact. */
    n = p - start;
    if (n >= args_size) {
        return false;
    }
    memcpy(args, line + start, n);
    args[n] = '\0';
    return true;
}

bool at_cmd_line_udp_allowed(const char *line, size_t len)
{
    char name[32];
    char args[AT_CMD_POLICY_ARGS_MAX];

    if (!at_cmd_line_parse(line, len, name, sizeof(name), args,
                           sizeof(args))) {
        return false;
    }
    return at_cmd_udp_allowed(name, args);
}

enum at_transport_decision at_cmd_transport_check(enum at_transport_kind kind,
                                                  const char *name,
                                                  const char *args)
{
    if (kind == AT_TRANSPORT_UDP) {
        return (name != NULL && name[0] != '\0' &&
                at_cmd_udp_allowed(name, args)) ? AT_TRANSPORT_OK :
                                                  AT_TRANSPORT_DENY_UDP;
    }
    if (name == NULL || name[0] == '\0') {
        return AT_TRANSPORT_DENY;
    }
    if (at_cmd_udp_only(name)) {
        return AT_TRANSPORT_DENY;
    }
    if (kind == AT_TRANSPORT_BLE || kind == AT_TRANSPORT_USB) {
        return AT_TRANSPORT_OK;
    }
    /* Unknown transport: fail closed unless explicitly allowed by both the
     * UDP allowlist and the secure-only predicate. */
    if (at_cmd_secure_transport_only(name)) {
        return AT_TRANSPORT_DENY;
    }
    return at_cmd_udp_allowed(name, args) ? AT_TRANSPORT_OK :
                                            AT_TRANSPORT_DENY;
}

bool at_cmd_reset_recovery_allowed(const char *name, uint8_t cmd_type,
                                   const char *args)
{
    if (name == NULL) {
        return false;
    }
    if (str_eq_ci(name, "REBOOT")) {
        return cmd_type == 2U; /* AT_CMD_TYPE_EXEC */
    }
    if (str_eq_ci(name, "PAIR")) {
        return cmd_type == 1U && args != NULL &&
               str_eq_ci(args, "reset");
    }
    if (str_eq_ci(name, "FACTORY")) {
        if (cmd_type != 1U || args == NULL) {
            return false;
        }
        return str_eq_ci(args, "confirm") || str_eq_ci(args, "yes");
    }
    return false;
}

bool at_session_id_valid(const char *id)
{
    if (id == NULL || strlen(id) != 14U) {
        return false;
    }
    for (size_t i = 0; i < 14U; i++) {
        if (id[i] < '0' || id[i] > '9') {
            return false;
        }
    }
    return true;
}

bool at_download_filename_valid(const char *filename, uint32_t max_chunks)
{
    uint32_t index = 0;

    if (filename == NULL || strlen(filename) != 9U ||
        strcmp(filename + 4, ".opus") != 0) {
        return false;
    }
    for (size_t i = 0; i < 4U; i++) {
        if (filename[i] < '0' || filename[i] > '9') {
            return false;
        }
        index = index * 10U + (uint32_t)(filename[i] - '0');
    }
    return index > 0U && index <= max_chunks;
}

enum at_download_parse_result at_download_parse_args(
    const char *args, char *session_out, size_t session_size,
    char *filename_out, size_t filename_size, uint32_t max_chunks)
{
    char copy[128];
    size_t len;
    char *colon;
    char *filename = NULL;

    if (session_out == NULL || session_size == 0U ||
        filename_out == NULL || filename_size == 0U) {
        return AT_DOWNLOAD_ERR_BAD_SESSION;
    }
    session_out[0] = '\0';
    filename_out[0] = '\0';
    if (args == NULL || args[0] == '\0') {
        return AT_DOWNLOAD_ERR_MISSING;
    }
    len = 0U;
    while (len < sizeof(copy) && args[len] != '\0') {
        len++;
    }
    if (len >= sizeof(copy)) {
        return AT_DOWNLOAD_ERR_TOO_LONG;
    }
    memcpy(copy, args, len + 1U);
    colon = strchr(copy, ':');
    if (colon != NULL) {
        *colon = '\0';
        filename = colon + 1;
        if (strchr(filename, ':') != NULL ||
            !at_download_filename_valid(filename, max_chunks)) {
            return AT_DOWNLOAD_ERR_BAD_FILENAME;
        }
    }
    if (!at_session_id_valid(copy)) {
        return AT_DOWNLOAD_ERR_BAD_SESSION;
    }
    if (strlen(copy) >= session_size ||
        (filename != NULL && strlen(filename) >= filename_size)) {
        return AT_DOWNLOAD_ERR_TOO_LONG;
    }
    strcpy(session_out, copy);
    if (filename != NULL) {
        strcpy(filename_out, filename);
    }
    return AT_DOWNLOAD_OK;
}