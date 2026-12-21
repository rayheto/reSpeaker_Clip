/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CLIP_AT_SERVER_H
#define CLIP_AT_SERVER_H

#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stdint.h>

/* AT Command Types */
#define AT_CMD_TYPE_TEST   0  /* AT+CMD? - Query */
#define AT_CMD_TYPE_SET    1  /* AT+CMD=... - Set */
#define AT_CMD_TYPE_EXEC   2  /* AT+CMD - Execute */
#define AT_CMD_TYPE_READ   3  /* AT+CMD? - Read (same as TEST) */

/* AT Server Error Codes */
#define AT_OK              0   /* Success */
#define AT_ERR_PARSE       1   /* Command parsing error */
#define AT_ERR_PARAM       2   /* Parameter error */
#define AT_ERR_STATE       3   /* State error */
#define AT_ERR_NOMEM       4   /* Memory insufficient */
#define AT_ERR_STORAGE     5   /* Storage error */
#define AT_ERR_NETWORK     6   /* Network error */
#define AT_ERR_TIMEOUT     7   /* Timeout */
#define AT_ERR_NOT_FOUND   8   /* Resource not found */
#define AT_ERR_NOT_ALLOWED 9   /* Operation not allowed */

/* AT Command Flags */
#define AT_CMD_SET    (1 << 0)  /* Supports SET operation */
#define AT_CMD_QUERY  (1 << 1)  /* Supports QUERY operation */
#define AT_CMD_EXEC   (1 << 2)  /* Supports EXEC operation */

/* AT Command Context */
struct at_cmd_ctx {
    const char *name;           /* Command name (e.g., "GSTAT") */
    uint8_t type;               /* Command type (SET/QUERY/EXEC) */
    const char *args;           /* Arguments string */
    uint8_t transport_type;     /* Transport type for response */
    uint32_t udp_epoch;         /* Validated UDP request authorization epoch */
    uint32_t udp_ip;            /* Captured UDP source IP (network order) */
    uint16_t udp_port;          /* Captured UDP source port (network order) */

    /* Set by a handler whose work would cut the path its own reply takes
     * (WiFi turned off over UDP). The server sends the response first and
     * calls this on the AT server thread right after, only when the reply
     * was actually delivered and the owner/epoch is still valid. The handler
     * captures its original session generation in after_wifi_gen. */
    void (*after_reply)(const struct at_cmd_ctx *ctx);
    uint32_t after_wifi_gen;
    uint8_t after_kind;         /* 1 = AP off, 2 = STA off (back to AP) */
    uint32_t owner_gen;         /* AT owner generation at dispatch */
    uint32_t ble_conn_gen;      /* BLE link generation at submit */
};

/* AT Command Handler */
typedef int (*at_cmd_handler_t)(struct at_cmd_ctx *ctx, char *response, size_t len);

/* AT Command Definition */
struct at_command {
    const char *name;           /* Command name */
    uint8_t flags;              /* Supported operations */
    at_cmd_handler_t handler;   /* Command handler */
};

/**
 * @brief Register an AT command
 *
 * @param cmd Command definition
 * @return 0 on success, negative error code on failure
 */
int at_server_register_cmd(const struct at_command *cmd);

/**
 * @brief Initialize AT server
 *
 * @return 0 on success, negative error code on failure
 */
int at_server_init(void);

/**
 * @brief Submit AT command to server queue
 *
 * @param data Command data
 * @param len Data length
 * @param transport_type Transport type (for response routing)
 * @return 0 on success, negative error code on failure
 */
int at_server_submit_cmd(const uint8_t *data, uint16_t len, uint8_t transport_type);

/**
 * @brief Submit an authorized UDP command with its source and auth epoch
 *
 * The item is dropped before dispatch if its authorization epoch/source is
 * no longer valid, and the response is routed back to this exact source only.
 *
 * @return 0 on queue success, -EINVAL on bad input/embedded NUL, negative on
 *         queue full
 */
int at_server_submit_udp_cmd(const uint8_t *data, uint16_t len, uint32_t ip,
                             uint16_t port, uint32_t auth_epoch);

/**
 * @brief Invalidate all queued AT commands (owner/credential handoff)
 *
 * Bumps the owner generation so items submitted before the call are dropped
 * before dispatch and their stale responses are not sent.
 */
void at_server_invalidate_pending(void);

/**
 * @brief Get error message for error code
 *
 * @param err_code Error code
 * @return Error message string
 */
const char *at_server_err_msg(uint8_t err_code);

/* True when @p owner_gen is still the current AT owner generation. */
bool at_server_is_owner(uint32_t owner_gen);

/* True when raw command bytes are in the minimal reset recovery set. */
bool at_server_is_reset_recovery_cmd(const uint8_t *data, uint16_t len);

#endif /* CLIP_AT_SERVER_H */
