/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * UDP server for CLIP device.
 * Receives AT commands from client and dispatches to AT server.
 * Receives ACK frames and forwards to transport_udp for sliding window.
 *
 * Protocol: CLIP UDP Transfer Protocol (see docs/protocol/udp.md)
 *
 * Server sends: DATA, FILE_START, FILE_END, TRANSFER_DONE, AT_RESP, HEARTBEAT
 * Server receives: ACK, HEARTBEAT, AT commands (plain text)
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_ip.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include "wifi_udp.h"
#include "wifi.h"
#include "wifi_udp_auth.h"
#include "at_cmd_policy.h"
#include "at_server.h"
#include "transport.h"
#include "transport_udp.h"
#include "udp_push.h"
#include "transfer.h"

LOG_MODULE_REGISTER(wifi_udp, LOG_LEVEL_ERR); /* chatty plumbing logs */

/* Pure-C frame validation (S1's wifi_udp_frame.h was not ported; keep the
 * exact protocol checks local to the receive path). */
#define WIFI_UDP_ACK_TYPE        0x03U
#define WIFI_UDP_ACK_BITMAP_MAX  512U
#define WIFI_UDP_ACK_SEQ_MAX     4096U
#define WIFI_UDP_HEARTBEAT_SIZE  5U

struct wifi_udp_ack_info {
    uint8_t result;
    uint16_t total_seqs;
    const uint8_t *bitmap;
    uint16_t bitmap_len;
};

static bool wifi_udp_parse_file_ack(const uint8_t *buf, size_t len,
                                    struct wifi_udp_ack_info *out)
{
    struct wifi_udp_ack_info info = {0};

    if (buf == NULL || out == NULL || len < 2U ||
        buf[0] != WIFI_UDP_ACK_TYPE) {
        return false;
    }
    info.result = buf[1];
    if (info.result == 0x00U) {
        if (len != 2U) {
            return false;
        }
    } else if (info.result == 0x01U) {
        if (len != 2U) {
            uint16_t total;
            size_t bitmap_len;

            if (len < 4U) {
                return false;
            }
            total = (uint16_t)(buf[2] | (buf[3] << 8));
            bitmap_len = len - 4U;
            if (total == 0U || total > WIFI_UDP_ACK_SEQ_MAX ||
                bitmap_len > WIFI_UDP_ACK_BITMAP_MAX ||
                bitmap_len != ((size_t)total + 7U) / 8U) {
                return false;
            }
            info.total_seqs = total;
            info.bitmap = (bitmap_len > 0U) ? &buf[4] : NULL;
            info.bitmap_len = (uint16_t)bitmap_len;
        }
    } else {
        return false;
    }
    *out = info;
    return true;
}

static bool wifi_udp_valid_heartbeat(size_t len)
{
    return len == WIFI_UDP_HEARTBEAT_SIZE;
}

static atomic_t client_active;

/* State */
static K_THREAD_STACK_DEFINE(udp_stack, CONFIG_CLIP_UDP_THREAD_STACK_SIZE);
static struct k_thread udp_thread_data;
static K_SEM_DEFINE(udp_start_sem, 0, 1);
static int udp_start_rc;
/* Serializes start/stop: only one owner drives thread creation/join and
 * socket publication at a time. Never taken by wifi_udp_block(). */
static K_MUTEX_DEFINE(udp_ctl_mutex);
static int udp_stop_locked(void);
static bool udp_thread_started;

/* Receive/update gate. server_running controls the recv loop; accepting is
 * the authorization gate revoked synchronously on stop/link-loss. A packet
 * is only allowed to update the client address, arm active, submit an AT
 * command or notify a FILE_ACK while holding udp_rx_mutex and observing
 * accepting still true. */
static K_MUTEX_DEFINE(udp_rx_mutex);
static volatile bool server_running;
static atomic_t udp_accepting = ATOMIC_INIT(0);
static atomic_t udp_session_gen = ATOMIC_INIT(0);
static atomic_t client_active = ATOMIC_INIT(0);
/* Authorization epoch: bumped on every bind/revoke/start/stop/block/mode
 * transition. Queued UDP AT items carry the epoch at submission and are
 * dropped before dispatch/response if it changed. Guarded by udp_rx_mutex. */
static uint32_t udp_auth_epoch = 1U;
static bool udp_paused;
static uint32_t udp_cfg_gen_live;
static struct wifi_udp_auth_state udp_auth;
/* Last stream source committed by accept_request(), with the auth epoch it
 * was committed under: a failed start rolls back ONLY its own commit. */
static bool committed_valid;
static uint32_t committed_epoch;
static uint32_t committed_ip;
static uint16_t committed_port;
/* Set for the whole duration of an AT+UDP reconfigure (pause -> persist ->
 * resume): wifi_udp_start() refuses to resume/open the server until the
 * single reconfigure owner ends the hold, so a concurrent worker start can
 * never unpause/restart the old snapshot mid-update. */
static atomic_t udp_reconfig_hold = ATOMIC_INIT(0);

static void udp_epoch_bump_locked(void)
{
    udp_auth_epoch++;
    if (udp_auth_epoch == 0U) {
        udp_auth_epoch = 1U;
    }
}

static bool udp_request_valid_locked(uint32_t epoch, uint32_t ip,
                                     uint16_t port)
{
    if (!server_running || !atomic_get(&udp_accepting) || udp_paused ||
        epoch == 0U || epoch != udp_auth_epoch ||
        udp_push_cfg_gen() != udp_cfg_gen_live) {
        return false;
    }
    if (udp_auth.require_auth) {
        return udp_auth.peer_bound && udp_auth.peer_ip == ip &&
               udp_auth.peer_port == port;
    }
    return true;
}

struct wifi_udp_rx_meta {
    bool peer_valid;
    uint32_t peer_ip;
    uint16_t peer_port;
    uint32_t epoch;
};

/* Receive buffer */
static uint8_t udp_recv_buf[CONFIG_CLIP_UDP_RECV_BUF_SIZE];

/**
 * @brief Handle incoming UDP packet
 *
 * @return true for an activity-renewing business packet (a valid FILE_ACK or
 *         an accepted, authenticated non-heartbeat AT command); false for a
 *         heartbeat, malformed/rejected frame or a denied command.
 */
static bool handle_packet(const uint8_t *buf, size_t len,
                          const struct wifi_udp_rx_meta *meta)
{
    if (len < 1) {
        return false;
    }

    uint8_t frame_type = buf[0];

    switch (frame_type) {
    case UDP_FRAME_FILE_ACK: {
        /* FILE_ACK: [type(1)][result(1)] (legacy, 0x00=OK / 0x01=NACK), or
         * [type(1)][result=0x01][total_seqs(2 LE)][bitmap] (selective NACK:
         * bit i set = seq i missing). Malformed/invalid-result frames are
         * rejected before touching activity/client state or the ack mailbox. */
        struct wifi_udp_ack_info ack;

        if (!wifi_udp_parse_file_ack(buf, len, &ack)) {
            return false;
        }
        /* Consume the ACK only inside the matching transfer's waiting
         * window (UDP transfer, its own destination peer and generation);
         * a stray ACK is never activity and never retargets anything. */
        if (meta == NULL || !meta->peer_valid) {
            return false;
        }
        if (!transport_udp_accept_file_ack(meta->peer_ip,
                                           (uint16_t)meta->peer_port,
                                           ack.result, ack.bitmap,
                                           ack.bitmap_len,
                                           ack.total_seqs)) {
            return false;
        }
        return true;
    }

    case UDP_FRAME_HEARTBEAT:
        /* Heartbeat from client (now sent every ~200 ms during transfer to
         * keep the phone's WiFi out of power-save). Per-packet log removed.
         * Malformed heartbeat lengths are rejected before activity/client
         * state is touched. A heartbeat alone must NOT renew the idle timer
         * (only authenticated non-heartbeat business packets or an active
         * outbound transfer do). */
        if (!wifi_udp_valid_heartbeat(len)) {
            return false;
        }
        /* Heartbeats never commit a client address and never renew idle. */
        return false;

    case UDP_FRAME_DATA:
    case UDP_FRAME_FILE_START:
    case UDP_FRAME_FILE_END:
    case UDP_FRAME_TRANSFER_DONE:
    case UDP_FRAME_AT_RESP:
        /* These are server→client frames — ignore if received (echo/loopback) */
        return false;

    default:
        /* Check if it's an AT command (plain text starting with 'A'/'a') */
        if (frame_type == 'A' || frame_type == 'a') {
            char *line = (char *)buf;
            if (len < sizeof(udp_recv_buf) && meta != NULL &&
                meta->peer_valid) {
                line[len] = '\0';
                /* Never log raw AT payloads here: they can carry the UDP
                 * session token (AT+AUTH). at_server logs redacted summaries.
                 * Enqueuing an AT command is NOT receive-layer activity: the
                 * transport client address commit and the idle renewal happen
                 * only after at_server passes the allowlist and the handler
                 * succeeds (wifi_udp_accept_request/note_activity). */
                (void)at_server_submit_udp_cmd(
                    (const uint8_t *)line, (uint16_t)len, meta->peer_ip,
                    meta->peer_port, meta->epoch);
            }
        }
        return false;
    }
}

/* Close the published socket through the single owner (transport fd state),
 * waiting briefly for any in-flight sender reference to drain. */
static void udp_close_socket_owner(void)
{
    transport_udp_socket_begin_close();
    for (int i = 0; i < 50 && !transport_udp_socket_closed(); i++) {
        k_sleep(K_MSEC(10));
    }
}

/**
 * @brief UDP server thread
 */
static void udp_server_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    int rc = -EIO;
    bool start_signaled = false;
    bool recv_timeout_ok = false;
    uint32_t my_session = (uint32_t)atomic_get(&udp_session_gen);
    int sock = -1;

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port   = htons(WIFI_AP_UDP_PORT),
        .sin_addr   = { .s_addr = INADDR_ANY },
    };

    sock = zsock_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        rc = -errno;
        LOG_ERR("UDP socket failed: %d", rc);
        goto out;
    }
    /* Publish immediately: the creating thread is the single owner and will
     * close it itself on every failure/cancel path (no external abort). */
    if (transport_udp_socket_publish(sock) != 0) {
        zsock_close(sock);
        sock = -1;
        rc = -EBUSY;
        (void)0;
        goto out;
    }

    /* Set receive timeout for periodic server_running / stop checks.
     * SO_RCVTIMEO only takes effect when CONFIG_NET_CONTEXT_RCVTIMEO is
     * enabled; if setsockopt fails the receive loop must fall back to
     * zsock_poll() with the same 1 s timeout so wifi_udp_stop() can always
     * join the thread instead of blocking in recvfrom forever. */
    struct timeval tv = {
        .tv_sec = 1,
        .tv_usec = 0,
    };
    int opt_ret = zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv,
                                   sizeof(tv));
    recv_timeout_ok = (opt_ret == 0);
    if (!recv_timeout_ok) {
        (void)0;
    }

    /* Increase socket buffers to reduce packet loss under load */
    int sock_buf = CONFIG_CLIP_UDP_SOCKET_BUF_SIZE;
    zsock_setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sock_buf, sizeof(sock_buf));
    zsock_setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sock_buf, sizeof(sock_buf));

    if (zsock_bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        rc = -errno;
        (void)0;
        goto close_sock;
    }

    if (!server_running || (uint32_t)atomic_get(&udp_session_gen) != my_session) {
        rc = -ECANCELED;
        goto close_sock;
    }

    atomic_set(&udp_accepting, 1);
    udp_start_rc = 0;
    k_sem_give(&udp_start_sem);
    start_signaled = true;

    while (server_running &&
           (uint32_t)atomic_get(&udp_session_gen) == my_session) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int recv_flags = 0;

        if (!recv_timeout_ok) {
            struct zsock_pollfd pfd = {
                .fd = sock,
                .events = ZSOCK_POLLIN,
            };
            int poll_ret = zsock_poll(&pfd, 1, 1000);

            if (poll_ret == 0) {
                /* 1 s timeout elapsed: re-check stop/session gate. */
                continue;
            }
            if (poll_ret < 0) {
                if (errno == EINTR) {
                    continue;
                }
                k_sleep(K_MSEC(100));
                continue;
            }
            recv_flags = ZSOCK_MSG_DONTWAIT;
        }

        memset(udp_recv_buf, 0, sizeof(udp_recv_buf));
        memset(&peer, 0, sizeof(peer));
        int ret = zsock_recvfrom(sock, udp_recv_buf, sizeof(udp_recv_buf) - 1,
                                 recv_flags, (struct sockaddr *)&peer,
                                 &peer_len);

        if (ret < 0) {
            if (!server_running ||
                (uint32_t)atomic_get(&udp_session_gen) != my_session) {
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            k_sleep(K_MSEC(100));
            continue;
        }
        if (ret > 0) {
            bool accepted = false;
            bool valid_activity = false;

            /* Re-check the gate + session AFTER recvfrom returned: a packet
             * racing a stop/link-loss must not resurrect active/client or
             * submit an AT command. Holding udp_rx_mutex closes the window
             * against wifi_udp_stop()/wifi_udp_block(). */
            k_mutex_lock(&udp_rx_mutex, K_FOREVER);
            if (server_running &&
                atomic_get(&udp_accepting) && !udp_paused &&
                udp_push_cfg_gen() == udp_cfg_gen_live &&
                (uint32_t)atomic_get(&udp_session_gen) == my_session) {
                bool accept_packet = true;
                struct wifi_udp_rx_meta meta;
                bool peer_valid = (peer_len > 0) &&
                                  (peer.sin_family == AF_INET);

                memset(&meta, 0, sizeof(meta));
                meta.peer_valid = peer_valid;
                meta.peer_ip = peer_valid ? peer.sin_addr.s_addr : 0U;
                meta.peer_port = peer_valid ?
                                         (uint16_t)peer.sin_port : 0U;

/* Authentication requirement follows the COMMITTED radio mode, not
                 * the desired mode; a mismatch (mode changed mid-flight) fails
                 * closed instead of downgrading to unauthenticated AP. */
                bool sta_committed =
                    (wifi_get_mode() == WIFI_RADIO_MODE_STA);
                if (wifi_get_mode() == WIFI_RADIO_MODE_OFF ||
                    udp_auth.require_auth != sta_committed ||
                    (sta_committed && udp_push_window_active() &&
                     !udp_push_source_ok((struct sockaddr *)&peer))) {
                    accept_packet = false;
                } else {
                    char expected[WIFI_UDP_TOKEN_BUF];
                    char sync_tok[WIFI_UDP_TOKEN_BUF];
                    const char *expected_ptr = NULL;
                    uint32_t sync_ip = 0U;
                    bool sync_valid = false;
                    struct wifi_udp_auth_tokens tokens;
                    enum wifi_udp_rx_decision dec;

                    wifi_udp_token_clear(expected);
                    /* The session token must be available for BOTH the
                     * initial bind and a retry from an already-bound peer
                     * (a lost bind reply or idempotent AT+AUTH retry). */
                    if (udp_auth.require_auth &&
                        wifi_sta_token_copy(expected)) {
                        expected_ptr = expected;
                    }
                    /* One consistent snapshot of server address + token. */
                    udp_push_auth_snapshot(&sync_valid, &sync_ip, sync_tok);
                    memset(&tokens, 0, sizeof(tokens));
                    tokens.session_token = expected_ptr;
                    tokens.sync_token =
                        (sync_valid && sync_tok[0]) ? sync_tok : NULL;
                    tokens.sync_server_valid = sync_valid;
                    tokens.sync_server_ip = sync_ip;
                    dec = wifi_udp_auth_classify_ex(
                        &udp_auth, meta.peer_valid, meta.peer_ip,
                        meta.peer_port, (const char *)udp_recv_buf,
                        (size_t)ret, &tokens);
                    wifi_udp_token_clear(expected);
                    wifi_udp_token_clear(sync_tok);
                    if (dec == WIFI_UDP_RX_AUTHORIZE) {
                        if (wifi_udp_auth_bind_peer_checked(
                                &udp_auth, meta.peer_ip, meta.peer_port) ==
                            WIFI_UDP_AUTH_BIND_CONFLICT) {
                            dec = WIFI_UDP_RX_DROP;
                        } else {
                            udp_epoch_bump_locked();
                        }
                    }
                    accept_packet = (dec != WIFI_UDP_RX_DROP);
                }
                meta.epoch = udp_auth_epoch;
                if (accept_packet) {
                    valid_activity = handle_packet(udp_recv_buf, ret, &meta);
                    /* A valid FILE_ACK only consumes the matching ACK window
                     * and renews activity: it must NEVER retarget the client
                     * or bump client_epoch (that invalidated stream_epoch and
                     * made TRANSFER_DONE / selective repair fail -ESTALE).
                     * AT commands commit the target from at_server or from
                     * the stream-start handlers explicitly. */
                    accepted = true;
                }
            }
            k_mutex_unlock(&udp_rx_mutex);

            if (accepted) {
                /* Only authenticated non-heartbeat business traffic (FILE_ACK
                 * or an accepted AT command) renews the idle timer. Heartbeats
                 * and unauthenticated datagrams never reach this. Outside
                 * udp_rx_mutex: takes wifi locks; never invert their order. */
                if (valid_activity) {
                    wifi_notify_udp_activity();
                }
            } else if (!server_running ||
                       (uint32_t)atomic_get(&udp_session_gen) != my_session) {
                break;
            }
        }
    }

    rc = 0;

close_sock:
    /* Single owner: ask the transport fd state to close; if a sender still
     * holds a reference, its release performs the final close. rc retains
     * bind/cancel failure codes so start never reports success for a dead
     * thread. */
    udp_close_socket_owner();
    sock = -1;

out:
    if (!start_signaled) {
        udp_start_rc = rc;
        k_sem_give(&udp_start_sem);
    }
    atomic_set(&udp_accepting, 0);
    server_running = false;
    LOG_INF("UDP server stopped");
}

/* Public API */

int wifi_udp_init(void)
{
    k_mutex_lock(&udp_ctl_mutex, K_FOREVER);
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    server_running = false;
    atomic_set(&udp_accepting, 0);
    atomic_set(&client_active, 0);
    atomic_set(&udp_session_gen, 0);
    udp_thread_started = false;
    wifi_udp_auth_reset(&udp_auth);
    udp_epoch_bump_locked();
    udp_paused = false;
    k_mutex_unlock(&udp_rx_mutex);
    k_mutex_unlock(&udp_ctl_mutex);

    return 0;
}

void wifi_udp_reconfig_begin(void)
{
    atomic_set(&udp_reconfig_hold, 1);
}

void wifi_udp_reconfig_end(void)
{
    atomic_set(&udp_reconfig_hold, 0);
}

int wifi_udp_start(bool sta_auth_required)
{
    int ret = 0;
    int join_rc;
    enum wifi_radio_mode actual_mode = wifi_get_mode();

    if (atomic_get(&udp_reconfig_hold) != 0) {
        return -EBUSY;
    }
    /* The auth requirement must match the committed radio mode: refuse a
     * mismatched start (fail closed, never run STA unauthenticated). */
    if (actual_mode == WIFI_RADIO_MODE_OFF ||
        sta_auth_required != (actual_mode == WIFI_RADIO_MODE_STA)) {
        (void)0;
        return -EINVAL;
    }

    k_mutex_lock(&udp_ctl_mutex, K_FOREVER);
    {
        bool ready;
        bool alive;
        bool same_cfg;

        k_mutex_lock(&udp_rx_mutex, K_FOREVER);
        alive = server_running;
        ready = alive && atomic_get(&udp_accepting) && !udp_paused;
        same_cfg = (udp_push_cfg_gen() == udp_cfg_gen_live);
        if (alive && ready && same_cfg) {
            k_mutex_unlock(&udp_rx_mutex);
            k_mutex_unlock(&udp_ctl_mutex);
            return 0;
        }
        if (alive && !same_cfg) {
            /* The configuration changed under the live server: never reuse
             * it with the old snapshot/binding. Stop it fully and start a
             * fresh server with the new config generation. */
            k_mutex_unlock(&udp_rx_mutex);
            int src = udp_stop_locked();

            if (src != 0) {
                k_mutex_unlock(&udp_ctl_mutex);
                return src;
            }
            alive = false;
            ready = false;
        } else if (alive) {
            /* Resume a paused/running server without restarting the thread. */
            wifi_udp_auth_reset(&udp_auth);
            wifi_udp_auth_set_required(&udp_auth, sta_auth_required);
            udp_epoch_bump_locked();
            udp_paused = false;
            udp_cfg_gen_live = udp_push_cfg_gen();
            atomic_set(&udp_accepting, 1);
            atomic_set(&client_active, 0);
            k_mutex_unlock(&udp_rx_mutex);
            transport_udp_update_active(false);
            transport_udp_clear_client();
            LOG_INF("UDP server resumed");
            k_mutex_unlock(&udp_ctl_mutex);
            return 0;
        } else {
            k_mutex_unlock(&udp_rx_mutex);
        }
    }
    if (udp_thread_started) {
        /* Reap a thread that exited on a previous stop/block/failure. If it
         * still does not terminate, refuse to reuse its stack. */
        join_rc = k_thread_join(&udp_thread_data, K_SECONDS(2));
        if (join_rc != 0) {
            k_mutex_unlock(&udp_ctl_mutex);
            return -EBUSY;
        }
        udp_thread_started = false;
    }
    if (!transport_udp_socket_closed()) {
        udp_close_socket_owner();
        if (!transport_udp_socket_closed()) {
            k_mutex_unlock(&udp_ctl_mutex);
            return -EBUSY;
        }
    }

    k_sem_reset(&udp_start_sem);
    udp_start_rc = -EINPROGRESS;
    {
        uint32_t next = (uint32_t)atomic_get(&udp_session_gen) + 1U;

        if (next == 0U) {
            next = 1U;
        }
        atomic_set(&udp_session_gen, (atomic_val_t)next);
    }
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    server_running = true;
    atomic_set(&udp_accepting, 0);
    atomic_set(&client_active, 0);
    wifi_udp_auth_reset(&udp_auth);
    wifi_udp_auth_set_required(&udp_auth, sta_auth_required);
    udp_epoch_bump_locked();
    udp_cfg_gen_live = udp_push_cfg_gen();
    udp_paused = false;
    k_mutex_unlock(&udp_rx_mutex);

    k_thread_create(&udp_thread_data, udp_stack,
                    K_THREAD_STACK_SIZEOF(udp_stack),
                    udp_server_thread,
                    NULL, NULL, NULL,
                    CONFIG_CLIP_UDP_THREAD_PRIORITY, 0, K_NO_WAIT);
    udp_thread_started = true;
    k_thread_name_set(&udp_thread_data, "wifi_udp");

    if (k_sem_take(&udp_start_sem, K_SECONDS(2)) != 0) {
        k_mutex_lock(&udp_rx_mutex, K_FOREVER);
        server_running = false;
        atomic_set(&udp_accepting, 0);
        k_mutex_unlock(&udp_rx_mutex);
        /* Cooperative stop only: never k_thread_abort() a thread that may
         * hold the fd lock / be mid-create. Wait for it to observe
         * server_running=false and run its own cleanup; if it does not exit
         * in time, isolate it (keep started=true => stack/fd never reused). */
        join_rc = k_thread_join(&udp_thread_data, K_SECONDS(3));
        if (join_rc == 0) {
            udp_thread_started = false;
            udp_close_socket_owner();
        } else {
            (void)0;
        }
        k_mutex_unlock(&udp_ctl_mutex);
        return -ETIMEDOUT;
    }
    if (udp_start_rc != 0) {
        int rc = udp_start_rc;

        k_mutex_lock(&udp_rx_mutex, K_FOREVER);
        server_running = false;
        atomic_set(&udp_accepting, 0);
        k_mutex_unlock(&udp_rx_mutex);
        join_rc = k_thread_join(&udp_thread_data, K_SECONDS(3));
        if (join_rc == 0) {
            udp_thread_started = false;
            udp_close_socket_owner();
        } else {
            (void)0;
        }
        ret = rc;
        k_mutex_unlock(&udp_ctl_mutex);
        return ret;
    }

    /* A block/cancel racing the bind can let the thread signal then exit;
     * never report success for a server that is already stopped. */
    if (!server_running || !atomic_get(&udp_accepting)) {
        LOG_WRN("UDP start canceled during bind");
        k_mutex_lock(&udp_rx_mutex, K_FOREVER);
        server_running = false;
        atomic_set(&udp_accepting, 0);
        k_mutex_unlock(&udp_rx_mutex);
        join_rc = k_thread_join(&udp_thread_data, K_SECONDS(3));
        if (join_rc == 0) {
            udp_thread_started = false;
            udp_close_socket_owner();
        } else {
            (void)0;
        }
        k_mutex_unlock(&udp_ctl_mutex);
        return -ECANCELED;
    }

    LOG_INF("UDP server starting");
    k_mutex_unlock(&udp_ctl_mutex);
    return 0;
}

void wifi_udp_block(void)
{
    /* Non-blocking admission closure for link-loss/mode-switch paths. Does
     * not join the thread (callers that switch modes call wifi_udp_stop());
     * the loop observes server_running=false and exits within its 1 s
     * recv timeout, closing the socket through the single owner. */
    if (k_mutex_lock(&udp_rx_mutex, K_MSEC(200)) == 0) {
        server_running = false;
        atomic_set(&udp_accepting, 0);
        atomic_set(&client_active, 0);
        wifi_udp_auth_revoke_peer(&udp_auth);
        wifi_udp_auth_set_required(&udp_auth, false);
        udp_epoch_bump_locked();
        udp_paused = false;
        k_mutex_unlock(&udp_rx_mutex);
    } else {
        server_running = false;
        atomic_set(&udp_accepting, 0);
        atomic_set(&client_active, 0);
        (void)0;
    }
    transport_udp_update_active(false);
    transport_udp_clear_client();
}

static int udp_stop_locked(void)
{
    int ret = 0;
    int join_rc;

    if (k_mutex_lock(&udp_rx_mutex, K_MSEC(500)) != 0) {
        (void)0;
        return -EBUSY;
    }
    server_running = false;
    atomic_set(&udp_accepting, 0);
    atomic_set(&client_active, 0);
    wifi_udp_auth_revoke_peer(&udp_auth);
    wifi_udp_auth_set_required(&udp_auth, false);
    udp_epoch_bump_locked();
    udp_paused = false;
    k_mutex_unlock(&udp_rx_mutex);
    transport_udp_update_active(false);
    transport_udp_clear_client();

    if (udp_thread_started) {
        join_rc = k_thread_join(&udp_thread_data, K_SECONDS(3));
        if (join_rc != 0) {
            /* Cooperative stop only; isolate the live thread (no abort, no
             * fd close from another context, no stack reuse). */
            (void)0;
            ret = -ETIMEDOUT;
        } else {
            udp_thread_started = false;
        }
    }

    if (!udp_thread_started) {
        /* Confirm the published fd is gone (single owner closes it). */
        udp_close_socket_owner();
        if (!transport_udp_socket_closed()) {
            (void)0;
            if (ret == 0) {
                ret = -EBUSY;
            }
        }
    }

    /* Final revoke after the thread is confirmed dead: nothing can set
     * active/client again. */
    if (k_mutex_lock(&udp_rx_mutex, K_MSEC(500)) == 0) {
        server_running = false;
        atomic_set(&udp_accepting, 0);
        atomic_set(&client_active, 0);
        wifi_udp_auth_revoke_peer(&udp_auth);
        wifi_udp_auth_set_required(&udp_auth, false);
        udp_epoch_bump_locked();
        udp_paused = false;
        k_mutex_unlock(&udp_rx_mutex);
    } else {
        (void)0;
        if (ret == 0) {
            ret = -EBUSY;
        }
    }
    transport_udp_update_active(false);
    transport_udp_clear_client();

    LOG_INF("UDP server stopped");
    return ret;
}

int wifi_udp_stop(void)
{
    int ret;

    k_mutex_lock(&udp_ctl_mutex, K_FOREVER);
    ret = udp_stop_locked();
    k_mutex_unlock(&udp_ctl_mutex);
    return ret;
}

bool wifi_udp_is_running(void)
{
    return server_running;
}

bool wifi_udp_is_active(void)
{
    return atomic_get(&client_active) != 0;
}

bool wifi_udp_is_ready(void)
{
    bool ready;

    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    ready = server_running && atomic_get(&udp_accepting) && !udp_paused &&
            udp_push_cfg_gen() == udp_cfg_gen_live;
    k_mutex_unlock(&udp_rx_mutex);
    return ready;
}

void wifi_udp_invalidate_requests(void)
{
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    udp_epoch_bump_locked();
    wifi_udp_auth_revoke_peer(&udp_auth);
    udp_paused = true;
    atomic_set(&client_active, 0);
    k_mutex_unlock(&udp_rx_mutex);
    transport_udp_update_active(false);
    transport_udp_clear_client();
}

bool wifi_udp_request_valid(uint32_t epoch, uint32_t ip, uint16_t port)
{
    bool ok;

    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    ok = udp_request_valid_locked(epoch, ip, port);
    k_mutex_unlock(&udp_rx_mutex);
    return ok;
}

bool wifi_udp_send_response_to(uint32_t epoch, uint32_t ip, uint16_t port,
                               const uint8_t *data, uint16_t len)
{
    bool sent = false;
    int ret;

    if (k_mutex_lock(&udp_rx_mutex, K_MSEC(500)) != 0) {
        return false;
    }
    if (udp_request_valid_locked(epoch, ip, port)) {
        /* transport_udp uses non-blocking sends, so holding this lock across
         * the send is bounded and cannot stall stop(). */
        ret = transport_udp_send_response_to(ip, port, data, len);
        sent = (ret >= 0);
    }
    k_mutex_unlock(&udp_rx_mutex);
    return sent;
}

void wifi_udp_note_activity(uint32_t epoch, uint32_t ip, uint16_t port)
{
    bool ok;

    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    ok = udp_request_valid_locked(epoch, ip, port);
    k_mutex_unlock(&udp_rx_mutex);
    if (ok) {
        wifi_notify_udp_activity();
    }
}

bool wifi_udp_accept_request(uint32_t epoch, uint32_t ip, uint16_t port)
{
    bool ok = false;

    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    if (udp_request_valid_locked(epoch, ip, port)) {
        struct sockaddr_in peer;

        memset(&peer, 0, sizeof(peer));
        peer.sin_family = AF_INET;
        peer.sin_port = port;
        peer.sin_addr.s_addr = ip;
        transport_udp_update_client_addr((struct sockaddr *)&peer,
                                         sizeof(peer));
        transport_udp_update_active(true);
        atomic_set(&client_active, 1);
        committed_valid = true;
        committed_epoch = epoch;
        committed_ip = ip;
        committed_port = port;
        ok = true;
    }
    k_mutex_unlock(&udp_rx_mutex);
    return ok;
}

void wifi_udp_release_stream_commit(void)
{
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    committed_valid = false;
    atomic_set(&client_active, 0);
    transport_udp_update_active(false);
    transport_udp_clear_client();
    k_mutex_unlock(&udp_rx_mutex);
}

/* Roll back a stream commit ONLY when it still belongs to this exact
 * (epoch, source): a newer commit or a revoked epoch is never touched. */
void wifi_udp_release_stream_commit_from(uint32_t epoch, uint32_t ip,
                                         uint16_t port)
{
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    if (committed_valid && committed_epoch == epoch &&
        committed_ip == ip && committed_port == port &&
        udp_auth_epoch == epoch) {
        committed_valid = false;
        atomic_set(&client_active, 0);
        transport_udp_update_active(false);
        transport_udp_clear_client();
    }
    k_mutex_unlock(&udp_rx_mutex);
}

void wifi_udp_rotate_ap_client(void)
{
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    udp_epoch_bump_locked();
    wifi_udp_auth_revoke_peer(&udp_auth);
    atomic_set(&client_active, 0);
    /* Clear transport state under the same rx lock that serializes
     * accept_request: a new client's allowed request cannot commit between
     * the epoch bump and this clear. */
    transport_udp_update_active(false);
    transport_udp_clear_client();
    k_mutex_unlock(&udp_rx_mutex);
}

int wifi_udp_reconfigure(void)
{
    enum wifi_radio_mode mode = wifi_get_mode();
    bool operational = wifi_is_operational();
    int rc = wifi_udp_stop();

    if (rc != 0) {
        return rc;
    }
    if (!operational ||
        (mode != WIFI_RADIO_MODE_AP && mode != WIFI_RADIO_MODE_STA)) {
        return 0;
    }
    return wifi_udp_start(mode == WIFI_RADIO_MODE_STA);
}

void wifi_udp_revoke_peer(void)
{
    /* Token rotation: drop the bound STA peer and any in-flight UDP reply,
     * but keep accepting a new AT+AUTH on the running server. */
    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    udp_epoch_bump_locked();
    wifi_udp_auth_revoke_peer(&udp_auth);
    atomic_set(&client_active, 0);
    transport_udp_update_active(false);
    transport_udp_clear_client();
    k_mutex_unlock(&udp_rx_mutex);
}

bool wifi_udp_peer_bound(void)
{
    bool bound;

    k_mutex_lock(&udp_rx_mutex, K_FOREVER);
    bound = udp_auth.require_auth && udp_auth.peer_bound;
    k_mutex_unlock(&udp_rx_mutex);
    return bound;
}
