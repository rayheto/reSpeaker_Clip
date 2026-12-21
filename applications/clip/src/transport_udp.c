/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * UDP Transport — Fire-and-forget DATA frames with per-file CRC32 verification.
 *
 * Protocol: see docs/protocol/udp.md
 *
 * Memory usage: ~100 bytes static state. No frame buffering.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/fs/fs.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/sys/crc.h>
#include <string.h>
#include <errno.h>
#include "clip_concurrency.h"
#include "transport.h"
#include "transport_udp.h"
#include "wifi.h"
#include "wifi_udp.h"
#include "transfer.h"
#include "transfer_busy_policy.h"

LOG_MODULE_REGISTER(transport_udp, LOG_LEVEL_NONE);

/* ---- Configuration ---- */
#define MAX_FRAME_SIZE       (UDP_DATA_HEADER_SIZE + UDP_MAX_DATA_PER_FRAME)
#define FILE_ACK_TIMEOUT     2000  /* ms to wait for FILE_ACK after FILE_END */
#define NACK_BITMAP_MAX_BYTES  512  /* 4096 seqs / 8; covers a full 4 MB file */
#define FILE_END_RETRIES     3     /* max FILE_END retransmissions before abort */

/* ---- State ---- */
/* Serializes client address + published socket ownership. Never held across
 * zsock_sendto(): senders acquire a fd reference, copy the client address,
 * unlock, send, then release (the last release closes a pending close). */
static K_MUTEX_DEFINE(udp_mutex);
static atomic_t udp_ready = ATOMIC_INIT(0);
static struct clip_udp_fd_state udp_fd;
static struct sockaddr_in udp_client_addr;
static socklen_t udp_client_len;
/* Per-stream immutable destination snapshot (bound when a file/RTC stream
 * starts) and generation counters that invalidate old streams. */
static uint32_t client_epoch = 1U;
static uint32_t socket_publish_gen;
static bool stream_bound;
static struct sockaddr_in stream_addr;
static socklen_t stream_len;
static uint32_t stream_epoch;
static uint32_t stream_socket_gen;
/* File streams are also tied to the transfer instance that bound them
 * (0 = not tied, e.g. an RTC stream): a new transfer generation can never
 * reuse frames from an old stream. */
static uint32_t stream_transfer_gen;

/* FILE_ACK window: only valid while udp_send_file_end_impl waits, for the
 * matching transfer generation and destination peer. Protected by
 * ack_window_mu so the check, mailbox write and semaphore signal form ONE
 * critical section against window close/reopen (no cross-window delivery). */
static K_MUTEX_DEFINE(ack_window_mu);
static bool ack_window_open;
static uint32_t ack_transfer_gen;
static uint32_t ack_peer_ip;
static uint16_t ack_peer_port;

/* Sequence tracking (for frame identification, not ACK) */
static uint16_t next_seq;
static uint16_t udp_stream_seq;

/* FILE_ACK signaling: recv thread notifies via notify_file_ack() */
static struct k_sem file_ack_sem;
static volatile int8_t file_ack_result;  /* -1=none, 0=OK, 1=NACK */

/* Selective-repeat: missing-seq bitmap from the last NACK.
 * nack_bitmap_len == 0 means "no bitmap" → caller retransmits whole file. */
static uint8_t  nack_bitmap[NACK_BITMAP_MAX_BYTES];
static uint16_t nack_bitmap_len;
static uint16_t nack_total_seqs;

/* Connection activity tracking (for UDP inactivity timeout) */
static int64_t last_activity_time;

/* Per-file transfer state */
static uint32_t current_file_crc;

/* ---- Forward declarations ---- */
static int udp_send(const uint8_t *data, uint16_t len);
static int udp_send_file_data_impl(const uint8_t *data, uint16_t len);
static int udp_send_file_data_at(uint16_t seq, const uint8_t *data, uint16_t len);
static int udp_repair_missing(struct fs_file_t *file, uint32_t file_size, uint32_t pace_us);
static int udp_send_file_start_impl(const char *session_id, const char *filename, uint32_t size);
static int udp_send_file_end_impl(const char *filename);
static int udp_send_transfer_done_impl(const char *session_id, uint32_t file_count);
static bool udp_is_connected(void);
static void *udp_get_conn(void);
static void update_activity(void);
static int raw_sendto(const void *buf, size_t len);
static int raw_sendto_stream(const void *buf, size_t len);

/* Transport operations (compatible with transport.h) */
static const struct transport_ops udp_ops = {
    .send = udp_send,
    .send_file_data = udp_send_file_data_impl,
    .repair_missing = udp_repair_missing,
    .send_file_start = udp_send_file_start_impl,
    .send_file_end = udp_send_file_end_impl,
    .send_transfer_done = udp_send_transfer_done_impl,
    .is_connected = udp_is_connected,
    .get_conn = udp_get_conn,
};

/* Transport instance */
static struct transport udp_transport = {
    .type = TRANSPORT_TYPE_UDP,
    .ready = false,
    .conn = NULL,
    .ops = &udp_ops,
    .event_cb = NULL,
    .user_data = NULL,
};

/* ========================================================================== */
/* Helpers                                                                     */
/* ========================================================================== */

/** Compute IEEE CRC32 matching binascii.crc32(data) */
static inline uint32_t compute_crc32(const uint8_t *data, size_t len)
{
    return crc32_ieee_update(0, data, len);
}

static void update_activity(void)
{
    last_activity_time = k_uptime_get();
}

/* ========================================================================== */
/* Low-level send                                                              */
/* ========================================================================== */

/* Complete a claimed fd close: perform the real zsock_close, then record
 * close_done under the lock. Until close_done() the fd state stays closing
 * and transport_udp_socket_closed() returns false. */
static void udp_fd_finish_close(int fd)
{
    int cr = zsock_close(fd);

    if (cr != 0) {
        LOG_ERR("UDP socket close(%d) failed: %d", fd, cr);
    }
    k_mutex_lock(&udp_mutex, K_FOREVER);
    (void)clip_udp_fd_close_done(&udp_fd, fd);
    k_mutex_unlock(&udp_mutex);
}

/* Send to an explicit captured sockaddr_in (AT responses). Uses the same
 * published-fd single-owner lifecycle as raw_sendto. */
static int raw_sendto_explicit(const void *buf, size_t len, uint32_t ip_net,
                               uint16_t port_net)
{
    struct sockaddr_in addr;
    int fd;
    int ret;
    int close_fd;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = port_net;
    addr.sin_addr.s_addr = ip_net;

    k_mutex_lock(&udp_mutex, K_FOREVER);
    fd = clip_udp_fd_acquire(&udp_fd);
    k_mutex_unlock(&udp_mutex);
    if (fd < 0) {
        return -EBADF;
    }

    /* Non-blocking: a full TX queue must not stall the caller (or the UDP
     * receive lock held around a directed AT response). */
    ret = zsock_sendto(fd, buf, len, ZSOCK_MSG_DONTWAIT,
                       (struct sockaddr *)&addr, sizeof(addr));

    k_mutex_lock(&udp_mutex, K_FOREVER);
    close_fd = clip_udp_fd_release(&udp_fd);
    k_mutex_unlock(&udp_mutex);
    if (close_fd >= 0) {
        udp_fd_finish_close(close_fd);
    }

    if (ret < 0) {
        LOG_ERR("UDP sendto error: %d", errno);
        return -errno;
    }
    /* Directed AT responses (including rejections/first AUTH) must not renew
     * connection/transfer activity; only valid traffic paths do that. */
    return ret;
}

static int stream_bind_locked(uint32_t transfer_gen, uint32_t *bind_gen_out)
{
    if (udp_client_len == 0) {
        return -ENOTCONN;
    }
    stream_addr = udp_client_addr;
    stream_len = udp_client_len;
    stream_epoch = client_epoch;
    stream_socket_gen = socket_publish_gen;
    stream_transfer_gen = transfer_gen;
    stream_bound = true;
    if (bind_gen_out != NULL) {
        *bind_gen_out = stream_socket_gen ^ (stream_epoch << 16) ^
                        (transfer_gen * 2654435761U);
    }
    return 0;
}

int transport_udp_bind_stream(uint32_t transfer_gen, uint32_t *bind_gen_out)
{
    int rc;

    k_mutex_lock(&udp_mutex, K_FOREVER);
    rc = stream_bind_locked(transfer_gen, bind_gen_out);
    k_mutex_unlock(&udp_mutex);
    return rc;
}

void transport_udp_unbind_stream(void)
{
    k_mutex_lock(&udp_mutex, K_FOREVER);
    stream_bound = false;
    stream_len = 0;
    memset(&stream_addr, 0, sizeof(stream_addr));
    k_mutex_unlock(&udp_mutex);
}

static int raw_sendto_impl(const void *buf, size_t len, bool require_stream)
{
    struct sockaddr_in addr;
    socklen_t addr_len = 0;
    int fd;
    int ret;
    int close_fd = -1;
    bool have_fd = false;

    /* Snapshot fd + client address under the lock, then send outside it so
     * clear_client()/close never block behind a send. */
    k_mutex_lock(&udp_mutex, K_FOREVER);
    if (require_stream && !stream_bound) {
        k_mutex_unlock(&udp_mutex);
        return -ESTALE;
    }
    if (stream_bound) {
        /* A file stream may also send while its own generation is winding
         * down (COMPLETED/ERROR) so the final TRANSFER_DONE/error frame is
         * not refused with -ESTALE; a new transfer bumps the generation
         * and a cleaned-up stream (IDLE) is refused again. */
        bool xfer_ok = transfer_stream_sendable(stream_transfer_gen);

        if (!udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                                 stream_socket_gen, socket_publish_gen) ||
            !xfer_ok) {
            k_mutex_unlock(&udp_mutex);
            return -ESTALE;
        }
        addr = stream_addr;
        addr_len = stream_len;
    } else if (udp_client_len > 0) {
        addr = udp_client_addr;
        addr_len = udp_client_len;
    }
    fd = clip_udp_fd_acquire(&udp_fd);
    if (fd >= 0) {
        have_fd = true;
        if (addr_len == 0) {
            close_fd = clip_udp_fd_release(&udp_fd);
            fd = -1;
        }
    }
    k_mutex_unlock(&udp_mutex);
    if (close_fd >= 0) {
        udp_fd_finish_close(close_fd);
    }
    if (!have_fd) {
        return -EBADF;
    }
    if (fd < 0 || addr_len == 0) {
        return -ENOTCONN;
    }

    ret = zsock_sendto(fd, buf, len, ZSOCK_MSG_DONTWAIT,
                       (struct sockaddr *)&addr, addr_len);

    k_mutex_lock(&udp_mutex, K_FOREVER);
    close_fd = clip_udp_fd_release(&udp_fd);
    k_mutex_unlock(&udp_mutex);
    if (close_fd >= 0) {
        udp_fd_finish_close(close_fd);
    }

    if (ret < 0) {
        LOG_ERR("UDP sendto error: %d", errno);
        return -errno;
    }
    update_activity();
    return ret;
}

static int raw_sendto(const void *buf, size_t len)
{
    return raw_sendto_impl(buf, len, false);
}

static int raw_sendto_stream(const void *buf, size_t len)
{
    return raw_sendto_impl(buf, len, true);
}

/* ========================================================================== */
/* FILE_ACK waiting                                                            */
/* ========================================================================== */

/**
 * Wait for FILE_ACK from client after sending FILE_END.
 * Does NOT read from the socket — waits for notify_file_ack() to signal.
 */
static void ack_window_set(bool open, uint32_t peer_ip, uint16_t peer_port,
                           uint32_t tgen)
{
    k_mutex_lock(&ack_window_mu, K_FOREVER);
    ack_window_open = open;
    if (open) {
        ack_peer_ip = peer_ip;
        ack_peer_port = peer_port;
        ack_transfer_gen = tgen;
    } else {
        ack_peer_ip = 0U;
        ack_peer_port = 0U;
        ack_transfer_gen = 0U;
    }
    k_mutex_unlock(&ack_window_mu);
}

/* Arm/reset the ACK mailbox. Always called with ack_window_mu held. */
static void ack_mailbox_reset_locked(void)
{
    file_ack_result = -1;
    nack_bitmap_len = 0;
    k_sem_reset(&file_ack_sem);
}

/* Open the ACK window AND reset its mailbox in the same critical section,
 * BEFORE FILE_END leaves the socket: a fast LAN reply can never be consumed
 * and then erased by a later reset (which used to cause a 2 s timeout). */
static void ack_window_open_for_peer(uint32_t peer_ip, uint16_t peer_port,
                                     uint32_t tgen)
{
    k_mutex_lock(&ack_window_mu, K_FOREVER);
    ack_mailbox_reset_locked();
    ack_window_open = true;
    ack_peer_ip = peer_ip;
    ack_peer_port = peer_port;
    ack_transfer_gen = tgen;
    k_mutex_unlock(&ack_window_mu);
}

/* Reset the mailbox for a (re)transmission while the window is open. The
 * reset must finish before raw_sendto_stream() sends FILE_END. */
static void ack_mailbox_reset(void)
{
    k_mutex_lock(&ack_window_mu, K_FOREVER);
    if (ack_window_open) {
        ack_mailbox_reset_locked();
    }
    k_mutex_unlock(&ack_window_mu);
}

/* Consume one FILE_ACK inside the matching window. The window check, the
 * mailbox write and the semaphore signal are done under ack_window_mu, so a
 * packet that matched window A can never be delivered into window B. */
static bool ack_window_consume(uint32_t peer_ip, uint16_t peer_port,
                               uint8_t result, const uint8_t *bitmap,
                               uint16_t bitmap_len, uint16_t total_seqs)
{
    uint32_t cur_gen;
    bool active;

    if (!atomic_get(&udp_ready)) {
        return false;
    }
    cur_gen = transfer_get_generation();
    active = transfer_is_active();

    k_mutex_lock(&ack_window_mu, K_FOREVER);
    bool ok = ack_window_open && ack_peer_ip == peer_ip &&
              ack_peer_port == peer_port && ack_transfer_gen != 0U &&
              active && ack_transfer_gen == cur_gen;

    if (ok) {
        update_activity();
        file_ack_result = (result == 0x00) ? 0 : 1;
        if (file_ack_result == 1 && bitmap && bitmap_len > 0 &&
            bitmap_len <= NACK_BITMAP_MAX_BYTES) {
            memcpy(nack_bitmap, bitmap, bitmap_len);
            nack_bitmap_len = bitmap_len;
            nack_total_seqs = total_seqs;
        } else {
            nack_bitmap_len = 0;
        }
        k_sem_give(&file_ack_sem);
    }
    k_mutex_unlock(&ack_window_mu);
    return ok;
}

static int wait_for_file_ack(int timeout_ms)
{
    /* The mailbox was reset and the window opened BEFORE FILE_END was sent
     * (ack_window_open_for_peer / ack_mailbox_reset). Only wait and read
     * here so an early ACK is never lost. */
    if (k_sem_take(&file_ack_sem, K_MSEC(timeout_ms)) != 0) {
        return -ETIMEDOUT;
    }

    k_mutex_lock(&ack_window_mu, K_FOREVER);
    int8_t result = file_ack_result;

    k_mutex_unlock(&ack_window_mu);
    if (result == 0) {
        return 0;  /* CRC OK */
    }
    return -EAGAIN;  /* NACK */
}

/* ========================================================================== */
/* Frame builders                                                              */
/* ========================================================================== */

/** Build a DATA frame in the provided buffer. Returns total frame length. */
static int build_data_frame(uint8_t *buf, uint16_t seq,
                            const uint8_t *data, uint16_t data_len)
{
    if (data_len > UDP_MAX_DATA_PER_FRAME) {
        data_len = UDP_MAX_DATA_PER_FRAME;
    }

    uint32_t crc = compute_crc32(data, data_len);

    buf[0] = UDP_FRAME_DATA;
    buf[1] = seq & 0xFF;
    buf[2] = (seq >> 8) & 0xFF;
    buf[3] = data_len & 0xFF;
    buf[4] = (data_len >> 8) & 0xFF;
    buf[5] = crc & 0xFF;
    buf[6] = (crc >> 8) & 0xFF;
    buf[7] = (crc >> 16) & 0xFF;
    buf[8] = (crc >> 24) & 0xFF;
    memcpy(&buf[UDP_DATA_HEADER_SIZE], data, data_len);

    return UDP_DATA_HEADER_SIZE + data_len;
}

/** Build FILE_START frame. Returns total frame length. */
static int build_file_start_frame(uint8_t *buf, const char *filename, uint32_t size)
{
    uint8_t fn_len = strlen(filename);
    if (fn_len > 63) fn_len = 63;

    buf[0] = UDP_FRAME_FILE_START;
    buf[1] = fn_len;
    memcpy(&buf[2], filename, fn_len);
    buf[2 + fn_len]     = size & 0xFF;
    buf[2 + fn_len + 1] = (size >> 8) & 0xFF;
    buf[2 + fn_len + 2] = (size >> 16) & 0xFF;
    buf[2 + fn_len + 3] = (size >> 24) & 0xFF;

    return 2 + fn_len + 4;
}

/** Build FILE_END frame. Returns total frame length. */
static int build_file_end_frame(uint8_t *buf, uint32_t crc32)
{
    buf[0] = UDP_FRAME_FILE_END;
    buf[1] = crc32 & 0xFF;
    buf[2] = (crc32 >> 8) & 0xFF;
    buf[3] = (crc32 >> 16) & 0xFF;
    buf[4] = (crc32 >> 24) & 0xFF;
    return 5;
}

/** Build TRANSFER_DONE frame. Returns total frame length. */
static int build_transfer_done_frame(uint8_t *buf, const char *session_id, uint32_t file_count)
{
    uint8_t sid_len = strlen(session_id);
    if (sid_len > 63) sid_len = 63;

    buf[0] = UDP_FRAME_TRANSFER_DONE;
    buf[1] = sid_len;
    memcpy(&buf[2], session_id, sid_len);
    buf[2 + sid_len]     = file_count & 0xFF;
    buf[2 + sid_len + 1] = (file_count >> 8) & 0xFF;
    buf[2 + sid_len + 2] = (file_count >> 16) & 0xFF;
    buf[2 + sid_len + 3] = (file_count >> 24) & 0xFF;

    return 2 + sid_len + 4;
}

/* ========================================================================== */
/* Transport operations                                                        */
/* ========================================================================== */

static int udp_send(const uint8_t *data, uint16_t len)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }
    return raw_sendto(data, len);
}

/**
 * Fire-and-forget DATA send.
 *
 * Sends all data as frames without waiting for per-frame ACK.
 * Slices data > UDP_MAX_DATA_PER_FRAME into multiple frames. On a sendto
 * failure, backs off briefly (CLIP_UDP_SEND_BACKOFF_US) before continuing.
 */
static int udp_send_file_data_impl(const uint8_t *data, uint16_t len)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }
    /* The device is actively transferring: this is an explicit allowed
     * idle-timer renewal (authenticated non-heartbeat RX is the other). */
    wifi_activity_touch();

    uint16_t offset = 0;
    while (offset < len) {
        uint16_t data_len = len - offset;
        if (data_len > UDP_MAX_DATA_PER_FRAME) {
            data_len = UDP_MAX_DATA_PER_FRAME;
        }

        /* CRC always covers the FULL file, independent of send success, so
         * FILE_END's CRC matches the complete file the client reassembles.
         * A frame whose sendto fails is later repaired by selective repeat. */
        current_file_crc = crc32_ieee_update(current_file_crc, data + offset, data_len);

        uint8_t frame[MAX_FRAME_SIZE];
        uint16_t seq = next_seq;
        int frame_len = build_data_frame(frame, seq, data + offset, data_len);

        int ret = raw_sendto_stream(frame, frame_len);
        if (ret < 0) {
            if (!atomic_get(&udp_ready)) {
                return -ENOTCONN;
            }
            /* Transient send error — skip this frame (selective repeat will
             * repair it). Back off briefly before the next frame. */
            if (CONFIG_CLIP_UDP_SEND_BACKOFF_US > 0) {
                k_usleep(CONFIG_CLIP_UDP_SEND_BACKOFF_US);
            }
        }

        next_seq = (seq + 1) & (UDP_SEQ_MODULO - 1);
        offset += data_len;
    }

    return len;
}

/**
 * Send a single DATA frame at an EXPLICIT sequence number (selective retransmit).
 * Used by the transfer layer to repair only the frames the client reported
 * missing. Does NOT touch current_file_crc (the file CRC is already final).
 */
static int udp_send_file_data_at(uint16_t seq, const uint8_t *data, uint16_t len)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }
    if (len > UDP_MAX_DATA_PER_FRAME) {
        len = UDP_MAX_DATA_PER_FRAME;
    }
    uint8_t frame[MAX_FRAME_SIZE];
    int frame_len = build_data_frame(frame, seq, data, len);
    return raw_sendto_stream(frame, frame_len);
}

/**
 * Selective-repeat repair: retransmit only the DATA frames the client reported
 * missing in the last NACK bitmap (bit i set = seq i missing). Reads each
 * missing frame by seq from the open file and resends it at its original seq,
 * with @p pace_us between frames. Does not touch current_file_crc (already
 * final). Returns the number of frames retransmitted, or a negative error.
 */
static int udp_repair_missing(struct fs_file_t *file, uint32_t file_size, uint32_t pace_us)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }
    if (nack_bitmap_len == 0) {
        return 0;  /* no bitmap → caller falls back to whole-file retransmit */
    }

    static uint8_t fbuf[UDP_MAX_DATA_PER_FRAME];  /* single transfer thread */
    int resent = 0;

    for (uint16_t seq = 0; seq < nack_total_seqs; seq++) {
        uint16_t byte = seq >> 3;
        uint8_t  bit  = seq & 0x7;
        if (byte >= nack_bitmap_len || !(nack_bitmap[byte] & (1u << bit))) {
            continue;  /* not reported missing */
        }

        uint32_t off = (uint32_t)seq * UDP_MAX_DATA_PER_FRAME;
        if (off >= file_size) {
            break;  /* seq beyond file */
        }
        uint16_t flen = UDP_MAX_DATA_PER_FRAME;
        if (off + flen > file_size) {
            flen = (uint16_t)(file_size - off);  /* last (short) frame */
        }

        if (fs_seek(file, off, FS_SEEK_SET) != 0) {
            return -EIO;
        }
        ssize_t n = fs_read(file, fbuf, flen);
        if (n <= 0) {
            return -EIO;
        }

        int ret = udp_send_file_data_at(seq, fbuf, (uint16_t)n);
        if (ret < 0) {
            return ret;
        }
        resent++;

        if (pace_us > 0) {
            k_usleep(pace_us);  /* repair pacing (递减 per round, set by caller) */
        }
    }

    LOG_DBG("selective repair: resent %d frame(s)", resent);
    return resent;
}

static int udp_send_file_start_impl(const char *session_id, const char *filename, uint32_t size)
{
    ARG_UNUSED(session_id);

    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }

    /* Bind this file stream to its own destination + generations before
     * the first frame. */
    {
        uint32_t tgen = transfer_get_generation();

        k_mutex_lock(&udp_mutex, K_FOREVER);
        int brc = stream_bind_locked(tgen, NULL);

        k_mutex_unlock(&udp_mutex);
        if (brc != 0) {
            return brc;
        }
    }

    /* Reset file state */
    transport_udp_reset_file_state();

    /* Build and send frame (fire-and-forget) */
    uint8_t frame[128];
    int frame_len = build_file_start_frame(frame, filename, size);
    return raw_sendto_stream(frame, frame_len);
}

/**
 * Send FILE_END and wait for FILE_ACK from client.
 *
 * Returns:
 *   0        — client confirmed CRC OK
 *   -EAGAIN  — client reported CRC mismatch (NACK), caller should retransmit file
 *   -ETIMEDOUT — no FILE_ACK received after retries
 */
static int udp_send_file_end_impl(const char *filename)
{
    ARG_UNUSED(filename);

    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }

    /* Drain pause: UDP has no ordering guarantee, so a FILE_END sent
     * immediately after the last DATA frame can overtake it and make the
     * client CRC-check an incomplete file (NACK). Let in-flight DATA land
     * first. */
    if (CONFIG_CLIP_UDP_FILE_END_DELAY_US > 0) {
        k_usleep(CONFIG_CLIP_UDP_FILE_END_DELAY_US);
    }

    uint32_t final_crc = current_file_crc;

    /* Open the ACK window for this exact stream peer + transfer generation
     * before FILE_END leaves the socket. */
    uint32_t peer_ip = 0U;
    uint16_t peer_port = 0U;
    uint32_t tgen = transfer_get_generation();

    k_mutex_lock(&udp_mutex, K_FOREVER);
    if (!udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                             stream_socket_gen, socket_publish_gen)) {
        k_mutex_unlock(&udp_mutex);
        return -ESTALE;
    }
    peer_ip = stream_addr.sin_addr.s_addr;
    peer_port = stream_addr.sin_port;
    k_mutex_unlock(&udp_mutex);
    ack_window_open_for_peer(peer_ip, peer_port, tgen);

    /* Build FILE_END frame */
    uint8_t frame[8];
    int frame_len = build_file_end_frame(frame, final_crc);

    /* Retry loop: send FILE_END and wait for FILE_ACK */
    for (int retry = 0; retry < FILE_END_RETRIES; retry++) {
        ack_mailbox_reset();
        int ret = raw_sendto_stream(frame, frame_len);
        if (ret < 0) {
            if (!atomic_get(&udp_ready)) {
                ack_window_set(false, 0U, 0U, 0U);
                return -ENOTCONN;
            }
            k_msleep(100);
            continue;
        }

        int ack_ret = wait_for_file_ack(FILE_ACK_TIMEOUT);
        if (ack_ret == 0) {
            ack_window_set(false, 0U, 0U, 0U);
            return 0;  /* CRC OK */
        }
        if (ack_ret == -EAGAIN) {
            LOG_WRN("FILE_ACK NACK (retry %d/%d)", retry + 1, FILE_END_RETRIES);
            ack_window_set(false, 0U, 0U, 0U);
            return -EAGAIN;  /* Let caller retransmit entire file */
        }
        /* Timeout — retry FILE_END */
        LOG_WRN("FILE_ACK timeout (retry %d/%d)", retry + 1, FILE_END_RETRIES);
    }

    ack_window_set(false, 0U, 0U, 0U);
    LOG_ERR("FILE_ACK timeout after %d retries", FILE_END_RETRIES);
    return -ETIMEDOUT;
}

static int udp_send_transfer_done_impl(const char *session_id, uint32_t file_count)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }

    uint8_t frame[128];
    int frame_len = build_transfer_done_frame(frame, session_id, file_count);
    return raw_sendto_stream(frame, frame_len);
}

static bool udp_is_connected(void)
{
    if (atomic_get(&udp_ready)) {
        int64_t elapsed = k_uptime_get() - last_activity_time;
        if (elapsed > CONFIG_CLIP_UDP_CONNECTION_TIMEOUT_MS) {
            LOG_WRN("Connection timeout (%u ms)", (unsigned int)elapsed);
            atomic_set(&udp_ready, 0);
            udp_transport.ready = false;
        }
    }
    return atomic_get(&udp_ready) != 0;
}

static void *udp_get_conn(void)
{
    return (void *)&udp_client_addr;
}

/* ========================================================================== */
/* Public API                                                                  */
/* ========================================================================== */

int transport_udp_init(void)
{
    atomic_set(&udp_ready, 0);
    memset(&udp_client_addr, 0, sizeof(udp_client_addr));
    udp_client_len = 0;
    clip_udp_fd_reset(&udp_fd);

    /* FILE_ACK signaling */
    next_seq = 0;
    file_ack_result = -1;
    k_sem_init(&file_ack_sem, 0, 1);

    last_activity_time = k_uptime_get();

    /* File state */
    current_file_crc = 0;

    LOG_INF("UDP transport init (per-file CRC)");
    return 0;
}

void transport_udp_reset_file_state(void)
{
    next_seq = 0;
    file_ack_result = -1;
    k_sem_reset(&file_ack_sem);

    current_file_crc = 0;
}

int transport_udp_send(const uint8_t *data, uint16_t len)
{
    return udp_send(data, len);
}

int transport_udp_send_file_data(const uint8_t *data, uint16_t len)
{
    return udp_send_file_data_impl(data, len);
}

int transport_udp_send_file_start(const char *filename, uint32_t file_size)
{
    return udp_send_file_start_impl(NULL, filename, file_size);
}

int transport_udp_send_file_end(void)
{
    return udp_send_file_end_impl(NULL);
}

int transport_udp_send_transfer_done(const char *session_id, uint32_t file_count)
{
    return udp_send_transfer_done_impl(session_id, file_count);
}

int transport_udp_send_response(const uint8_t *data, uint16_t len)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }

    /* Build AT_RESP frame: type(1) + len(2) + data */
    uint8_t frame[3 + len];
    frame[0] = UDP_FRAME_AT_RESP;
    frame[1] = len & 0xFF;
    frame[2] = (len >> 8) & 0xFF;
    memcpy(&frame[3], data, len);

    return raw_sendto(frame, sizeof(frame));
}

/* RTC live stream frames over UDP (official v1.0: same 0x13/0x14/0x15 wire
 * format as BLE). Sent to the transport's bound client peer. */
int transport_udp_send_stream_start(const char *session_id)
{
    if (!atomic_get(&udp_ready) || !session_id) {
        return -ENOTCONN;
    }

    size_t sid_len = strlen(session_id);

    if (sid_len > 63) {
        sid_len = 63;
    }

    uint8_t frame[2 + 63];
    frame[0] = UDP_FRAME_STREAM_START;
    frame[1] = (uint8_t)sid_len;
    memcpy(&frame[2], session_id, sid_len);

    {
        k_mutex_lock(&udp_mutex, K_FOREVER);
        int brc = stream_bind_locked(0U, NULL);

        k_mutex_unlock(&udp_mutex);
        if (brc != 0) {
            return brc;
        }
    }
    udp_stream_seq = 0;
    int ret = raw_sendto_stream(frame, 2 + sid_len);
    return (ret > 0) ? 0 : ret;
}

int transport_udp_send_stream_data(const uint8_t *data, uint16_t len)
{
    if (!atomic_get(&udp_ready) || !data || len == 0) {
        return -ENOTCONN;
    }
    if (len > CONFIG_CLIP_RTC_FRAME_MAX_BYTES) {
        return -EMSGSIZE;
    }

    uint8_t frame[5 + CONFIG_CLIP_RTC_FRAME_MAX_BYTES];
    frame[0] = UDP_FRAME_STREAM_DATA;
    frame[1] = udp_stream_seq & 0xFF;
    frame[2] = (udp_stream_seq >> 8) & 0xFF;
    frame[3] = len & 0xFF;
    frame[4] = (len >> 8) & 0xFF;
    memcpy(&frame[5], data, len);

    int ret = raw_sendto_stream(frame, 5 + len);
    if (ret > 0) {
        udp_stream_seq++;
        return 0;
    }
    return ret;
}

int transport_udp_send_stream_end(uint8_t reason)
{
    if (!atomic_get(&udp_ready)) {
        return -ENOTCONN;
    }

    uint8_t frame[2] = { UDP_FRAME_STREAM_END, reason };
    int ret = raw_sendto_stream(frame, sizeof(frame));
    return (ret > 0) ? 0 : ret;
}

/* Unsolicited JSON event (UDP_FRAME_EVENT 0x40) to an explicit address: the
 * sync-server announcement. Uses the published fd without re-pointing the
 * transport's client address. json must be < 480 bytes. */
int transport_udp_send_event_to(const struct sockaddr *addr, socklen_t alen,
                                const char *json)
{
    size_t n = json ? strlen(json) : 0;
    uint8_t frame[3 + 480];

    if (!addr || alen == 0) {
        return -ENOTCONN;
    }
    if (n == 0 || n > 480) {
        return -EINVAL;
    }
    frame[0] = UDP_FRAME_EVENT;
    frame[1] = n & 0xFF;
    frame[2] = (n >> 8) & 0xFF;
    memcpy(&frame[3], json, n);
    if (addr->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;

        return raw_sendto_explicit(frame, 3 + n, sin->sin_addr.s_addr,
                                   sin->sin_port);
    }
    return -EAFNOSUPPORT;
}

int transport_udp_send_response_to(uint32_t ip_net, uint16_t port_net,
                                   const uint8_t *data, uint16_t len)
{
    /* A validated epoch/source directed response only needs a published
     * socket (raw_sendto_explicit acquires it); it must work before the
     * first file-transfer client commit arms the transfer-ready flag. */
    uint8_t frame[3 + len];
    frame[0] = UDP_FRAME_AT_RESP;
    frame[1] = len & 0xFF;
    frame[2] = (len >> 8) & 0xFF;
    memcpy(&frame[3], data, len);

    return raw_sendto_explicit(frame, sizeof(frame), ip_net, port_net);
}

bool transport_udp_is_active(void)
{
    return atomic_get(&udp_ready) != 0;
}

void transport_udp_update_active(bool active)
{
    atomic_set(&udp_ready, active ? 1 : 0);
    udp_transport.ready = active;

    if (!active) {
        transport_udp_reset_file_state();
        /* Wake transfer thread if blocked waiting for FILE_ACK */
        file_ack_result = -1;
        ack_window_set(false, 0U, 0U, 0U);
        k_sem_give(&file_ack_sem);
        k_mutex_lock(&udp_mutex, K_FOREVER);
        client_epoch = udp_epoch_next(client_epoch);
        stream_bound = false;
        stream_len = 0;
        k_mutex_unlock(&udp_mutex);
    }
    update_activity();
}

void transport_udp_update_client_addr(const struct sockaddr *addr, socklen_t len)
{
    if (addr && len > 0) {
        k_mutex_lock(&udp_mutex, K_FOREVER);
        if (udp_fd.fd >= 0 && !udp_fd.closing) {
            socklen_t copy_len = len < sizeof(udp_client_addr)
                                     ? len
                                     : sizeof(udp_client_addr);
            /* Bump client_epoch only when the destination actually changes
             * (or when there was none): re-committing the same peer must not
             * invalidate the in-flight stream bound to that peer. */
            struct sockaddr_in new_addr;

            memset(&new_addr, 0, sizeof(new_addr));
            memcpy(&new_addr, addr, copy_len);
            bool had_addr = (udp_client_len != 0);
            bool changed = (udp_client_len != len) ||
                           udp_client_addr_changed(
                               had_addr, udp_client_addr.sin_addr.s_addr,
                               udp_client_addr.sin_port,
                               new_addr.sin_addr.s_addr,
                               new_addr.sin_port);

            udp_client_addr = new_addr;
            udp_client_len = len;
            if (changed) {
                client_epoch = udp_epoch_next(client_epoch);
            }
        }
        k_mutex_unlock(&udp_mutex);
        update_activity();
    }
}

void transport_udp_clear_client(void)
{
    k_mutex_lock(&udp_mutex, K_FOREVER);
    memset(&udp_client_addr, 0, sizeof(udp_client_addr));
    udp_client_len = 0;
    client_epoch = udp_epoch_next(client_epoch);
    stream_bound = false;
    stream_len = 0;
    k_mutex_unlock(&udp_mutex);
}

int transport_udp_socket_publish(int fd)
{
    int rc;

    k_mutex_lock(&udp_mutex, K_FOREVER);
    rc = clip_udp_fd_publish(&udp_fd, fd);
    if (rc == 0) {
        socket_publish_gen++;
        if (socket_publish_gen == 0U) {
            socket_publish_gen = 1U;
        }
        stream_bound = false;
    }
    k_mutex_unlock(&udp_mutex);
    return rc;
}

void transport_udp_socket_begin_close(void)
{
    int fd;

    k_mutex_lock(&udp_mutex, K_FOREVER);
    fd = clip_udp_fd_begin_close(&udp_fd);
    k_mutex_unlock(&udp_mutex);
    if (fd >= 0) {
        udp_fd_finish_close(fd);
    }
}

bool transport_udp_socket_closed(void)
{
    bool closed;

    k_mutex_lock(&udp_mutex, K_FOREVER);
    closed = clip_udp_fd_closed(&udp_fd);
    k_mutex_unlock(&udp_mutex);
    return closed;
}

void transport_udp_notify_file_ack(uint8_t result, const uint8_t *bitmap,
				   uint16_t bitmap_len, uint16_t total_seqs)
{
    if (!atomic_get(&udp_ready)) {
        return;
    }
    k_mutex_lock(&ack_window_mu, K_FOREVER);
    update_activity();
    file_ack_result = (result == 0x00) ? 0 : 1;
    if (file_ack_result == 1 && bitmap && bitmap_len > 0 &&
        bitmap_len <= NACK_BITMAP_MAX_BYTES) {
        memcpy(nack_bitmap, bitmap, bitmap_len);
        nack_bitmap_len = bitmap_len;
        nack_total_seqs = total_seqs;
    } else {
        nack_bitmap_len = 0;
    }
    k_sem_give(&file_ack_sem);
    k_mutex_unlock(&ack_window_mu);
}

bool transport_udp_accept_file_ack(uint32_t peer_ip, uint16_t peer_port,
				   uint8_t result, const uint8_t *bitmap,
				   uint16_t bitmap_len, uint16_t total_seqs)
{
    return ack_window_consume(peer_ip, peer_port, result, bitmap, bitmap_len,
                              total_seqs);
}

struct transport *transport_udp_get(void)
{
    return &udp_transport;
}
