/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C transfer admission/busy decision shared by transfer.c and host tests.
 */

#ifndef CLIP_TRANSFER_BUSY_POLICY_H
#define CLIP_TRANSFER_BUSY_POLICY_H

#include <stdbool.h>
#include <stdint.h>

enum transfer_busy_result {
    TRANSFER_BUSY_NEW = 0, /* no active transfer: start a new one */
    TRANSFER_BUSY_REISSUE, /* identical active leg: answer OK without restart */
    TRANSFER_BUSY_ACTIVE,  /* another transfer is active: -EBUSY */
};

/**
 * @brief Classify a new DOWNLOAD against the current transfer leg
 */
static inline enum transfer_busy_result transfer_busy_decide(
    bool active, bool transmitting, uint8_t current_type, uint8_t request_type,
    bool same_session)
{
    if (!active) {
        return TRANSFER_BUSY_NEW;
    }
    if (transmitting && current_type == request_type && same_session) {
        return TRANSFER_BUSY_REISSUE;
    }
    return TRANSFER_BUSY_ACTIVE;
}

/* ---- UDP stream target / ACK-window / config-generation policy ---------
 *
 * The file/RTC stream is bound to an immutable destination plus socket and
 * client generations at start; a new socket/client epoch invalidates the old
 * stream (it can never borrow the new target). A FILE_ACK is consumed only
 * while the matching file transfer is waiting for it, from the same peer and
 * for the same transfer generation. A config generation change forces the
 * UDP server to restart instead of reusing the old snapshot. */
static inline bool udp_stream_target_ok(bool bound, bool require_stream,
                                        uint32_t bind_epoch,
                                        uint32_t current_epoch,
                                        uint32_t bind_socket_gen,
                                        uint32_t current_socket_gen)
{
    if (!require_stream) {
        return true;
    }
    return bound && bind_epoch == current_epoch &&
           bind_socket_gen == current_socket_gen;
}

static inline bool udp_ack_window_matches(bool window_open, bool transfer_active,
                                          uint32_t window_gen,
                                          uint32_t current_gen,
                                          uint32_t window_ip,
                                          uint32_t ack_ip,
                                          uint16_t window_port,
                                          uint16_t ack_port)
{
    return window_open && transfer_active && window_gen != 0U &&
           window_gen == current_gen && window_ip == ack_ip &&
           window_port == ack_port;
}

static inline bool udp_config_restart_needed(bool alive, bool ready,
                                             uint32_t started_cfg_gen,
                                             uint32_t current_cfg_gen)
{
    if (!alive) {
        return false;
    }
    return !ready || started_cfg_gen != current_cfg_gen;
}

/* Client-epoch policy (shared by transport_udp.c and the host linkage
 * tests): a commit to the SAME destination (or a re-issued stream start from
 * the same peer) must NOT bump the epoch, or the stream bound to that peer
 * (stream_epoch == client_epoch) would immediately become -ESTALE and drop
 * TRANSFER_DONE / selective repair. Only a real address change bumps it. */
static inline bool udp_client_addr_changed(bool had_addr, uint32_t old_ip,
                                           uint16_t old_port, uint32_t new_ip,
                                           uint16_t new_port)
{
    return !had_addr || old_ip != new_ip || old_port != new_port;
}

static inline uint32_t udp_epoch_next(uint32_t epoch)
{
    epoch++;
    if (epoch == 0U) {
        epoch = 1U;
    }
    return epoch;
}

/* A bound stream may send only while its client/socket epochs still match
 * the live ones (and, for file streams, the transfer generation is active
 * and unchanged). */
static inline bool udp_stream_epoch_ok(bool bound, uint32_t stream_epoch,
                                       uint32_t client_epoch,
                                       uint32_t stream_socket_gen,
                                       uint32_t socket_publish_gen)
{
    return bound && stream_epoch == client_epoch &&
           stream_socket_gen == socket_publish_gen;
}

/* A file stream is bound to the transfer generation that opened it. The
 * final TRANSFER_DONE/error frame is emitted after the transfer state has
 * already become COMPLETED/ERROR (winding down) and before cleanup resets
 * IDLE, so "active" alone would drop it (-ESTALE). Allow the same live
 * generation while it is active OR winding down; a new transfer bumps the
 * generation and any older/cleaned-up stream stays refused. A zero stream
 * generation is a non-file (RTC) stream that does not depend on transfers. */
static inline bool udp_stream_transfer_gen_ok(uint32_t stream_transfer_gen,
                                              uint32_t current_transfer_gen,
                                              bool active, bool finishing)
{
    if (stream_transfer_gen == 0U) {
        return true;
    }
    return stream_transfer_gen == current_transfer_gen &&
           (active || finishing);
}

#endif /* CLIP_TRANSFER_BUSY_POLICY_H */
