/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "at_server.h"
#include "at_cmd_policy.h"
#include "storage.h"
#include "transport.h"
#include "transport_udp.h"
#include "wifi_udp.h"
#include "usb_cdc.h"
#include "config.h"
#include "ble.h"
#include "clip.h"

LOG_MODULE_REGISTER(at_server, LOG_LEVEL_ERR); /* chatty plumbing logs */

#define AT_MAX_CMD_NAME_LEN 32
#define AT_MAX_ARGS_LEN     256

/* Command queue item */
struct at_queue_item {
    uint8_t data[CONFIG_CLIP_AT_MAX_CMD_LEN];
    uint16_t len;
    uint8_t transport_type;
    uint32_t owner_gen;   /* owner generation at submit */
    uint32_t udp_epoch;   /* wifi_udp authorization epoch (UDP only) */
    uint32_t udp_ip;      /* captured source sin_addr.s_addr (network order) */
    uint16_t udp_port;    /* captured source sin_port (network order) */
    uint32_t ble_conn_gen; /* BLE link generation at submit */
};

/* AT Server Context */
static struct {
    struct k_msgq msgq;
    char msgq_buffer[sizeof(struct at_queue_item) * CONFIG_CLIP_AT_SERVER_QUEUE_SIZE];
    struct k_thread thread;
    k_thread_stack_t stack_area[CONFIG_CLIP_AT_SERVER_STACK_SIZE];
    bool running;
    char response_buffer[CONFIG_CLIP_AT_MAX_RESPONSE_LEN];
} at_ctx = {
    .running = false,
};

/* Command registry. 32 were used at 1.0.0 (a 33rd command returned -ENOMEM
 * and silently aborted the registration of everything after it); leave
 * headroom so new commands do not have to be folded into subcommands. */
#define AT_MAX_COMMANDS 48

static struct {
    const struct at_command *cmds[AT_MAX_COMMANDS];
    int count;
} cmd_registry = { .count = 0 };

/* Owner generation: bumped on owner/credential handoff so already queued
 * commands from the previous owner are dropped before any side effect and
 * stale responses are never sent. */
static atomic_t at_owner_gen = ATOMIC_INIT(1);

/* Forward declarations */
static void at_server_thread_func(void *p1, void *p2, void *p3);

/* Register an AT command */
int at_server_register_cmd(const struct at_command *cmd)
{
    if (!cmd || !cmd->name || !cmd->handler) {
        return -EINVAL;
    }

    if (cmd_registry.count >= AT_MAX_COMMANDS) {
        return -ENOMEM;
    }

    cmd_registry.cmds[cmd_registry.count++] = cmd;
    LOG_DBG("Registered command: %s", cmd->name);
    return 0;
}

/* Skip whitespace */
static const char *skip_whitespace(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
    }
    return p;
}

/* Parse AT command line (bounded, rejects embedded NUL) */
static int parse_command(const char *input, size_t len,
                         char *cmd_name, size_t cmd_name_size,
                         char *args, size_t args_size, uint8_t *type)
{
    const char *p = input;
    const char *end = input + len;

    if (!input || !cmd_name || !args || !type ||
        cmd_name_size == 0 || args_size == 0) {
        return AT_ERR_PARSE;
    }
    if (memchr(input, '\0', len) != NULL) {
        return AT_ERR_PARSE;
    }

    /* Skip "AT" prefix */
    if (len < 2 || p[0] != 'A' || p[1] != 'T') {
        return AT_ERR_PARSE;
    }
    p += 2;

    /* Skip whitespace after AT */
    p = skip_whitespace(p, end);
    if (p >= end) {
        return AT_ERR_PARSE;
    }

    /* Check for + prefix */
    if (*p == '+') {
        p++;
    }

    /* Extract command name */
    const char *name_start = p;
    while (p < end && *p != '=' && *p != '?' && *p != ' ' && *p != '\t' &&
           *p != '\r' && *p != '\n') {
        p++;
    }

    size_t name_len = p - name_start;
    if (name_len == 0 || name_len >= cmd_name_size ||
        name_len >= AT_MAX_CMD_NAME_LEN) {
        return AT_ERR_PARSE;
    }

    memcpy(cmd_name, name_start, name_len);
    cmd_name[name_len] = '\0';

    /* Skip whitespace */
    p = skip_whitespace(p, end);

    /* Determine command type and extract arguments */
    *type = AT_CMD_TYPE_EXEC;

    if (p < end && *p == '=') {
        p++;  /* Skip '=' */
        p = skip_whitespace(p, end);

        if (p < end && *p == '?') {
            *type = AT_CMD_TYPE_TEST;  /* AT+CMD=? */
        } else {
            *type = AT_CMD_TYPE_SET;   /* AT+CMD=... */
            /* Copy arguments */
            const char *arg_start = p;
            while (p < end && *p != '\r' && *p != '\n') {
                p++;
            }
            size_t arg_len = p - arg_start;
            if (arg_len >= args_size || arg_len >= AT_MAX_ARGS_LEN) {
                return AT_ERR_PARAM;
            }
            memcpy(args, arg_start, arg_len);
            args[arg_len] = '\0';
        }
    } else if (p < end && *p == '?') {
        p++;  /* Skip '?' */
        p = skip_whitespace(p, end);

        /* Check if there are arguments after '?' (e.g., AT+LIST?2&10) */
        if (p < end && *p != '\r' && *p != '\n') {
            *type = AT_CMD_TYPE_SET;   /* AT+CMD?args... */
            /* Copy arguments including '?' */
            const char *arg_start = p - 1;  /* Include '?' in args */
            while (p < end && *p != '\r' && *p != '\n') {
                p++;
            }
            size_t arg_len = p - arg_start;
            if (arg_len >= args_size || arg_len >= AT_MAX_ARGS_LEN) {
                return AT_ERR_PARAM;
            }
            memcpy(args, arg_start, arg_len);
            args[arg_len] = '\0';
        } else {
            *type = AT_CMD_TYPE_READ;   /* AT+CMD? (no args) */
        }
    }

    return AT_OK;
}

/* True when the raw command bytes are in the minimal reset recovery set
 * (AT+REBOOT, AT+PAIR=reset, AT+FACTORY=confirm|yes). Used by the BLE write
 * gate so the bonded owner can still drive recovery while a reset/handoff
 * gate is active. Never opens any other command. */
bool at_server_is_reset_recovery_cmd(const uint8_t *data, uint16_t len)
{
    char name[AT_MAX_CMD_NAME_LEN] = {0};
    char args[AT_MAX_ARGS_LEN] = {0};
    uint8_t type = AT_CMD_TYPE_EXEC;

    if (data == NULL || len == 0 || len >= 256U) {
        return false;
    }
    if (parse_command((const char *)data, len, name, sizeof(name), args,
                      sizeof(args), &type) != AT_OK) {
        return false;
    }
    return at_cmd_reset_recovery_allowed(name, type, args);
}

/* Create JSON response */
static int create_json_response(bool success, const char *message,
                                const char *data, char *response, size_t len)
{
    int n = 0;

    if (success) {
        n = snprintf(response, len, "{\"ok\":true");
    } else {
        n = snprintf(response, len, "{\"ok\":false");
    }

    if (n < 0 || n >= len) {
        return AT_ERR_NOMEM;
    }

    if (message) {
        int ret = snprintf(response + n, len - n, ",\"msg\":\"%s\"", message);
        if (ret < 0 || ret >= (len - n)) {
            return AT_ERR_NOMEM;
        }
        n += ret;
    }

    if (data) {
        int ret = snprintf(response + n, len - n, ",\"data\":%s", data);
        if (ret < 0 || ret >= (len - n)) {
            return AT_ERR_NOMEM;
        }
        n += ret;
    }

    /* Always add closing brace, newline and an explicit NUL terminator. */
    if (n + 3 <= len) {
        response[n] = '}';
        response[n + 1] = '\n';
        response[n + 2] = '\0';
        return n + 2;
    }

    return AT_ERR_NOMEM;
}

/* Send response to the captured source/transport; drop stale responses. */
static bool send_response_direct(const struct at_queue_item *item,
                                 const uint8_t *data, size_t len)
{
    if (item->owner_gen != (uint32_t)atomic_get(&at_owner_gen)) {
        return false;
    }
    if (item->transport_type == TRANSPORT_TYPE_UDP) {
        return wifi_udp_send_response_to(item->udp_epoch, item->udp_ip,
                                         item->udp_port, data, (uint16_t)len);
    }
    if (item->transport_type == TRANSPORT_TYPE_USB) {
        usb_cdc_send_response((uint8_t *)data, (uint16_t)len);
    } else {
        /* BLE replies are bound to the original connection generation and
         * only go to the bonded current owner connection. */
        if (item->transport_type == TRANSPORT_TYPE_BLE) {
            if (!ble_owner_command_allowed()) {
                return false;
            }
            if (item->ble_conn_gen != 0U &&
                item->ble_conn_gen != ble_conn_generation()) {
                return false;
            }
            if (ble_send_on_gen(item->ble_conn_gen, data,
                                (uint16_t)len) != 0) {
                return false;
            }
        } else {
            transport_send_to(item->transport_type, data, (uint16_t)len);
        }
    }
    return true;
}

static const struct at_command *find_command(const char *name)
{
    for (int i = 0; i < cmd_registry.count; i++) {
        if (strcmp(cmd_registry.cmds[i]->name, name) == 0) {
            return cmd_registry.cmds[i];
        }
    }
    return NULL;
}

/* Send the current response and drop stale replies. Single out-of-line
 * copy keeps the dispatcher small. Responses/arguments are never logged
 * here: the compiled log level is ERR and sensitive commands carry
 * credentials, so no dead redaction buffer/branch is kept. */
static bool at_send_response(const struct at_queue_item *item,
                             const char *cmd_name)
{
    char *buf = at_ctx.response_buffer;
    const size_t cap = sizeof(at_ctx.response_buffer);

    ARG_UNUSED(cmd_name);
    buf[cap - 1] = '\0';
    size_t resp_len = strnlen(buf, cap);

    if (!send_response_direct(item, (const uint8_t *)buf, resp_len)) {
        LOG_DBG("stale AT response dropped");
        return false;
    }
    return true;
}

/* Process single AT command */
static void process_command(struct at_queue_item *item)
{
    char cmd_name[AT_MAX_CMD_NAME_LEN] = {0};
    char args[AT_MAX_ARGS_LEN] = {0};
    uint8_t cmd_type = AT_CMD_TYPE_EXEC;
    const struct at_command *cmd;
    int ret;

    /* Drop stale owner/authorization items before any parsing or side effect. */
    if (item->owner_gen != (uint32_t)atomic_get(&at_owner_gen)) {
        LOG_DBG("stale AT command dropped");
        return;
    }
    if (item->transport_type == TRANSPORT_TYPE_UDP &&
        !wifi_udp_request_valid(item->udp_epoch, item->udp_ip,
                                item->udp_port)) {
        LOG_DBG("unauthorized/stale UDP AT command dropped");
        return;
    }

    /* Clear response buffer */
    memset(at_ctx.response_buffer, 0, sizeof(at_ctx.response_buffer));

    /* Parse command first (pure) so the reset gate can allow the minimal
     * recovery set (REBOOT / retry PAIR=reset / FACTORY=confirm) without
     * opening any credential query or business command. */
    ret = parse_command((const char *)item->data, item->len, cmd_name,
                        sizeof(cmd_name), args, sizeof(args), &cmd_type);
    if (ret != AT_OK) {
        create_json_response(false, at_server_err_msg(ret), NULL, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
        at_send_response(item, cmd_name);
        return;
    }

    /* Any owner/reset transaction gates every management query/write entry
     * on all transports until it completes (fail closed). */
    if (config_owner_reset_active() || clip_data_reset_pending()) {
        if (!at_cmd_reset_recovery_allowed(cmd_name, cmd_type, args)) {
            create_json_response(false, "Owner reset in progress", NULL,
                                 at_ctx.response_buffer,
                                 sizeof(at_ctx.response_buffer));
            at_send_response(item, cmd_name);
            return;
        }
    }

    /* Transport policy: UDP uses an explicit allowlist (default deny for
     * every management/destructive/credential command); AUTH is UDP only. */
    {
        enum at_transport_kind kind = AT_TRANSPORT_OTHER;
        enum at_transport_decision decision;

        if (item->transport_type == TRANSPORT_TYPE_BLE) {
            kind = AT_TRANSPORT_BLE;
        } else if (item->transport_type == TRANSPORT_TYPE_UDP) {
            kind = AT_TRANSPORT_UDP;
        } else if (item->transport_type == TRANSPORT_TYPE_USB) {
            kind = AT_TRANSPORT_USB;
        }
        decision = at_cmd_transport_check(kind, cmd_name, args);
        if (decision != AT_TRANSPORT_OK) {
            create_json_response(false,
                                 decision == AT_TRANSPORT_DENY_UDP ?
                                     "Not allowed over UDP" : "Not allowed",
                                 NULL, at_ctx.response_buffer,
                                 sizeof(at_ctx.response_buffer));
            at_send_response(item, cmd_name);
            return;
        }
    }

    cmd = find_command(cmd_name);
    if (cmd == NULL) {
        /* Never log the raw args of an unknown command. */
        create_json_response(false, "Unknown command", NULL,
                             at_ctx.response_buffer,
                             sizeof(at_ctx.response_buffer));
        at_ctx.response_buffer[sizeof(at_ctx.response_buffer) - 1] = '\0';
        size_t resp_len = strnlen(at_ctx.response_buffer, sizeof(at_ctx.response_buffer));

        if (send_response_direct(item, (const uint8_t *)at_ctx.response_buffer,
                                 resp_len)) {
            (void)0;
        }
        return;
    }

    /* Check if operation is supported */
    switch (cmd_type) {
    case AT_CMD_TYPE_SET:
        if (!(cmd->flags & AT_CMD_SET)) {
            create_json_response(false, "SET not supported", NULL, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
            at_send_response(item, cmd_name);
            return;
        }
        break;
    case AT_CMD_TYPE_TEST:
    case AT_CMD_TYPE_READ:
        if (!(cmd->flags & AT_CMD_QUERY)) {
            create_json_response(false, "QUERY not supported", NULL, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
            at_send_response(item, cmd_name);
            return;
        }
        break;
    case AT_CMD_TYPE_EXEC:
        if (!(cmd->flags & AT_CMD_EXEC)) {
            create_json_response(false, "EXEC not supported", NULL, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
            at_send_response(item, cmd_name);
            return;
        }
        break;
    }

    struct at_cmd_ctx ctx = {
        .name = cmd_name,
        .type = cmd_type,
        .args = args,
        .transport_type = item->transport_type,
        .udp_epoch = item->udp_epoch,
        .udp_ip = item->udp_ip,
        .udp_port = item->udp_port,
        .owner_gen = item->owner_gen,
        .ble_conn_gen = item->ble_conn_gen,
    };

    /* The handler owns the card for its whole run: one that has just
     * mounted an idle card (a listing, a delete, a download start)
     * must not have the idle power-off cut the rail under it. */
    storage_card_hold();
    ret = cmd->handler(&ctx, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
    storage_card_release();

    if (ret < 0) {
        /* Handler returned error, create error response */
        create_json_response(false, at_server_err_msg(-ret), NULL, at_ctx.response_buffer, sizeof(at_ctx.response_buffer));
    }

    if (!at_server_is_owner(item->owner_gen)) {
        /* Owner changed while the handler ran: never commit activity or
         * reply to the old requester. */
        LOG_DBG("owner changed during handler, response dropped");
        return;
    }

    /* Commit the authorized UDP source and renew the STA idle timer only
     * after the allowlist passed AND the handler reported success. Handlers
     * that start a file/stream transfer commit the source themselves right
     * before starting it (wifi_udp_accept_request) - rejected commands never
     * retarget file frames or touch activity state. */
    bool udp_ok_reply = strncmp(at_ctx.response_buffer, "{\"ok\":true", 10) == 0;
    if (item->transport_type == TRANSPORT_TYPE_UDP && udp_ok_reply &&
        at_server_is_owner(item->owner_gen)) {
        /* Queries renew activity only; they never retarget an in-flight
         * stream/file transfer (handlers that start a stream commit their
         * own destination before starting it). */
        wifi_udp_note_activity(item->udp_epoch, item->udp_ip, item->udp_port);
    }

    /* Ensure null-termination and send response */
    bool delivered = at_send_response(item, cmd_name);
    if (ctx.after_reply && delivered &&
        item->owner_gen == (uint32_t)atomic_get(&at_owner_gen)) {
        bool epoch_ok = true;

        if (item->transport_type == TRANSPORT_TYPE_UDP) {
            epoch_ok = wifi_udp_request_valid(item->udp_epoch, item->udp_ip,
                                              item->udp_port);
        }
        if (epoch_ok) {
            ctx.after_reply(&ctx);
        }
    }
}

/* AT Server Thread */
static void at_server_thread_func(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    LOG_INF("AT Server thread started");

    struct at_queue_item item;
    while (at_ctx.running) {
        /* Wait for command (message is copied into item) */
        k_msgq_get(&at_ctx.msgq, &item, K_FOREVER);
        process_command(&item);
    }

    LOG_INF("AT Server thread stopped");
}

/* Initialize AT server */
int at_server_init(void)
{
    /* Initialize message queue */
    k_msgq_init(&at_ctx.msgq,
                at_ctx.msgq_buffer,
                sizeof(struct at_queue_item),
                CONFIG_CLIP_AT_SERVER_QUEUE_SIZE);

    /* Start thread */
    at_ctx.running = true;
    k_thread_create(&at_ctx.thread, at_ctx.stack_area, K_KERNEL_STACK_SIZEOF(at_ctx.stack_area),
                   at_server_thread_func, NULL, NULL, NULL,
                   CONFIG_CLIP_AT_SERVER_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(&at_ctx.thread, "at_server");

    LOG_INF("AT Server initialized");
    return 0;
}

/* Submit AT command to server queue */
int at_server_submit_cmd(const uint8_t *data, uint16_t len, uint8_t transport_type)
{
    struct at_queue_item item;

    if (!data || len == 0 || len >= CONFIG_CLIP_AT_MAX_CMD_LEN) {
        return -EINVAL;
    }
    if (memchr(data, '\0', len) != NULL) {
        return -EINVAL;
    }

    memset(&item, 0, sizeof(item));
    item.len = len;
    item.transport_type = transport_type;
    item.owner_gen = (uint32_t)atomic_get(&at_owner_gen);
    if (transport_type == TRANSPORT_TYPE_BLE) {
        item.ble_conn_gen = ble_conn_generation();
    }
    memcpy(item.data, data, len);

    /* Submit to queue (message is copied) */
    return k_msgq_put(&at_ctx.msgq, &item, K_NO_WAIT);
}

int at_server_submit_udp_cmd(const uint8_t *data, uint16_t len, uint32_t ip,
                             uint16_t port, uint32_t auth_epoch)
{
    struct at_queue_item item;

    if (!data || len == 0 || len >= CONFIG_CLIP_AT_MAX_CMD_LEN ||
        auth_epoch == 0U || port == 0U) {
        return -EINVAL;
    }
    if (memchr(data, '\0', len) != NULL) {
        return -EINVAL;
    }

    memset(&item, 0, sizeof(item));
    item.len = len;
    item.transport_type = TRANSPORT_TYPE_UDP;
    item.owner_gen = (uint32_t)atomic_get(&at_owner_gen);
    item.udp_epoch = auth_epoch;
    item.udp_ip = ip;
    item.udp_port = port;
    memcpy(item.data, data, len);

    return k_msgq_put(&at_ctx.msgq, &item, K_NO_WAIT);
}

void at_server_invalidate_pending(void)
{
    uint32_t old = (uint32_t)atomic_inc(&at_owner_gen);
    uint32_t next = old + 1U;

    if (next == 0U) {
        atomic_set(&at_owner_gen, 1);
    }
}

bool at_server_is_owner(uint32_t owner_gen)
{
    return owner_gen != 0U &&
           owner_gen == (uint32_t)atomic_get(&at_owner_gen);
}

/* Get error message */
const char *at_server_err_msg(uint8_t err_code)
{
    switch (err_code) {
    case AT_OK:              return "OK";
    case AT_ERR_PARSE:       return "Parse error";
    case AT_ERR_PARAM:       return "Invalid parameter";
    case AT_ERR_STATE:       return "Invalid state";
    case AT_ERR_NOMEM:       return "Out of memory";
    case AT_ERR_STORAGE:     return "Storage error";
    case AT_ERR_NETWORK:     return "Network error";
    case AT_ERR_TIMEOUT:     return "Timeout";
    case AT_ERR_NOT_FOUND:   return "Not found";
    case AT_ERR_NOT_ALLOWED: return "Not allowed";
    default:                 return "Unknown error";
    }
}