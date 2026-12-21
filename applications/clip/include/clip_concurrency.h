/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Small pure-C concurrency decision helpers shared by the firmware and the
 * host tests.
 *
 * These structs intentionally contain no kernel primitives: the firmware
 * guards each helper call with its mutex/critical section, while the host
 * tests wrap the same helpers in pthread mutexes and drive real concurrent
 * counterexamples. Keeping the admission/ownership decisions here means the
 * host tests exercise the exact branch logic compiled into the firmware.
 */

#ifndef CLIP_CONCURRENCY_H
#define CLIP_CONCURRENCY_H

#include <stdbool.h>

/* Admission gate with an in-flight counter and owner bitmask.
 *
 * Any number of lifecycle operations may hold the gate simultaneously under
 * independent owner bits; new admissions are refused while any owner holds.
 * A failed hold/check only removes the caller's own owner bit, never another
 * owner's freeze (WiFi teardown vs storage format vs PAIR reset vs idle
 * freeze→teardown handoff).
 *
 * - try_enter() refuses while any holder is present and otherwise counts one
 *   admission in progress.
 * - try_hold_quiescent() adds the owner bit, then proves no admission is in
 *   flight and the caller's runtime_busy predicate is false; on failure it
 *   removes ONLY the caller's bit.
 */
struct clip_gate_state {
    uint32_t holders;
    int inflight;
};

static inline void clip_gate_reset(struct clip_gate_state *g)
{
    g->holders = 0U;
    g->inflight = 0;
}

/* Returns 0 when admitted (caller must call clip_gate_leave), -1 when held. */
static inline int clip_gate_try_enter(struct clip_gate_state *g)
{
    if (g->holders != 0U) {
        return -1;
    }
    g->inflight++;
    return 0;
}

static inline void clip_gate_leave(struct clip_gate_state *g)
{
    if (g->inflight > 0) {
        g->inflight--;
    }
}

static inline void clip_gate_hold_add(struct clip_gate_state *g,
                                      uint32_t owner)
{
    g->holders |= owner;
}

static inline void clip_gate_hold_release(struct clip_gate_state *g,
                                          uint32_t owner)
{
    g->holders &= ~owner;
}

static inline bool clip_gate_hold_has(const struct clip_gate_state *g,
                                      uint32_t owner)
{
    return (g->holders & owner) != 0U;
}

static inline bool clip_gate_try_hold_quiescent(struct clip_gate_state *g,
                                                uint32_t owner,
                                                bool runtime_busy)
{
    g->holders |= owner;
    if (g->inflight == 0 && !runtime_busy) {
        return true;
    }
    g->holders &= ~owner;
    return false;
}

static inline bool clip_gate_is_idle(const struct clip_gate_state *g,
                                     bool runtime_busy)
{
    return g->inflight == 0 && !runtime_busy;
}

/* Single-owner UDP socket lifetime with deferred close completion.
 *
 * Senders acquire the fd under the owning lock (users++), send outside the
 * lock, then release. Once closing starts, no new sender may acquire it.
 * The closer (or last sender) claims the fd into close_pending_fd; state is
 * NOT reported closed until close_done() is called after zsock_close()
 * actually completed. Publishing a new socket is refused until then, so a
 * stop() can never observe "closed" and let a new bind reuse the number while
 * the old close is still in progress.
 */
struct clip_udp_fd_state {
    int fd;
    int users;
    bool closing;
    int close_pending_fd;
};

static inline void clip_udp_fd_reset(struct clip_udp_fd_state *s)
{
    s->fd = -1;
    s->users = 0;
    s->closing = false;
    s->close_pending_fd = -1;
}

/* Publish a newly created bound socket fd. Returns 0 on success or -EBUSY
 * while a previous fd is still active/closing. */
static inline int clip_udp_fd_publish(struct clip_udp_fd_state *s, int fd)
{
    if (s->fd >= 0 || s->close_pending_fd >= 0 || s->users != 0) {
        return -1;
    }
    s->fd = fd;
    s->closing = false;
    return 0;
}

/* Returns fd for the caller to send on, or -1 when unavailable. */
static inline int clip_udp_fd_acquire(struct clip_udp_fd_state *s)
{
    if (s->fd < 0 || s->closing || s->close_pending_fd >= 0) {
        return -1;
    }
    s->users++;
    return s->fd;
}

/* Returns fd claimed for close (caller must zsock_close then close_done),
 * or -1. */
static inline int clip_udp_fd_release(struct clip_udp_fd_state *s)
{
    if (s->users > 0) {
        s->users--;
    }
    if (s->users == 0 && s->closing && s->fd >= 0 &&
        s->close_pending_fd < 0) {
        s->close_pending_fd = s->fd;
        s->fd = -1;
        return s->close_pending_fd;
    }
    return -1;
}

/* Mark closing. Returns fd to close now (no users), or -1 if a sender still
 * owns a reference (the last release claims it). */
static inline int clip_udp_fd_begin_close(struct clip_udp_fd_state *s)
{
    if (s->fd < 0) {
        return -1;
    }
    s->closing = true;
    if (s->users == 0 && s->close_pending_fd < 0) {
        s->close_pending_fd = s->fd;
        s->fd = -1;
        return s->close_pending_fd;
    }
    return -1;
}

/* Report completion of the real zsock_close() for the claimed fd. */
static inline bool clip_udp_fd_close_done(struct clip_udp_fd_state *s, int fd)
{
    if (s->close_pending_fd != fd || fd < 0) {
        return false;
    }
    s->close_pending_fd = -1;
    s->closing = false;
    return true;
}

/* True only after the published fd was claimed AND close_done() reported the
 * real close finished and no sender remains. */
static inline bool clip_udp_fd_closed(const struct clip_udp_fd_state *s)
{
    return s->fd < 0 && s->close_pending_fd < 0 && s->users == 0;
}

#endif /* CLIP_CONCURRENCY_H */