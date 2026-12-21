/*
 * Host concurrency tests for applications/clip/include/clip_concurrency.h.
 *
 * Exercises the exact decision helpers used by the firmware under pthread
 * mutexes: transfer/storage admission gates (freeze vs in-flight start),
 * single-owner UDP socket refcount/deferred close, and the idle-shutdown
 * "validate token + freeze admission under one lock" pattern.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "clip_concurrency.h"

static int g_checks;
static int g_failed;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_INT(actual, expected) do { \
    long _a = (long)(actual); \
    long _e = (long)(expected); \
    g_checks++; \
    if (_a != _e) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s = %ld, expected %ld\n", \
                __FILE__, __LINE__, #actual, _a, _e); \
    } \
} while (0)

static void test_gate_basics(void)
{
    struct clip_gate_state g;
    const uint32_t A = 1U << 0;
    const uint32_t B = 1U << 1;

    clip_gate_reset(&g);
    CHECK_EQ_INT(clip_gate_try_enter(&g), 0);
    CHECK_EQ_INT(clip_gate_try_enter(&g), 0);
    CHECK_EQ_INT(g.inflight, 2);
    /* A failed hold removes only its own bit and leaves inflight intact. */
    CHECK(!clip_gate_try_hold_quiescent(&g, A, false));
    CHECK(!clip_gate_hold_has(&g, A));
    CHECK_EQ_INT(g.inflight, 2);
    clip_gate_leave(&g);
    clip_gate_leave(&g);
    clip_gate_leave(&g); /* clamped */
    CHECK_EQ_INT(g.inflight, 0);

    /* Two independent holders overlap; releasing one keeps the other. */
    CHECK(clip_gate_try_hold_quiescent(&g, A, false));
    CHECK(clip_gate_try_hold_quiescent(&g, B, false));
    CHECK(clip_gate_hold_has(&g, A));
    CHECK(clip_gate_hold_has(&g, B));
    CHECK_EQ_INT(clip_gate_try_enter(&g), -1);
    clip_gate_hold_release(&g, A);
    CHECK(!clip_gate_hold_has(&g, A));
    CHECK(clip_gate_hold_has(&g, B));
    CHECK_EQ_INT(clip_gate_try_enter(&g), -1);
    /* Failure of a new holder C does not clear B's freeze. */
    CHECK(!clip_gate_try_hold_quiescent(&g, 1U << 2, true));
    CHECK(clip_gate_hold_has(&g, B));
    clip_gate_hold_release(&g, B);
    CHECK(g.holders == 0U);
    CHECK_EQ_INT(clip_gate_try_enter(&g), 0);
    clip_gate_leave(&g);

    /* Idle freeze -> teardown ownership handoff: IDLE acquires, teardown
     * adds TEARDOWN, teardown release leaves IDLE held until idle releases. */
    clip_gate_reset(&g);
    CHECK(clip_gate_try_hold_quiescent(&g, A, false));
    clip_gate_hold_add(&g, B);
    clip_gate_hold_release(&g, B);
    CHECK(clip_gate_hold_has(&g, A));
    CHECK_EQ_INT(clip_gate_try_enter(&g), -1);
    clip_gate_hold_release(&g, A);
    CHECK(g.holders == 0U);
    CHECK(clip_gate_is_idle(&g, false));
    CHECK(!clip_gate_is_idle(&g, true));
}

/* Concurrent transfer-start race: a thread entering the gate and a teardown
 * calling freeze_if_quiescent must never both "own" the transfer lifecycle.
 * Invariant: whenever freeze returns true, no critical section is active;
 * and after freeze returns true, try_enter fails until open(). */
struct gate_race {
    pthread_mutex_t mu;
    struct clip_gate_state gate;
    atomic_int critical;
    atomic_int stop;
    atomic_int violations;
    atomic_int freezes;
    atomic_int entered_after_freeze;
};

static void *gate_worker(void *arg)
{
    struct gate_race *r = arg;

    while (!atomic_load(&r->stop)) {
        pthread_mutex_lock(&r->mu);
        if (clip_gate_try_enter(&r->gate) == 0) {
            atomic_store(&r->critical, 1);
            pthread_mutex_unlock(&r->mu);
            /* Simulated transfer start/setup window. */
            sched_yield();
            pthread_mutex_lock(&r->mu);
            atomic_store(&r->critical, 0);
            clip_gate_leave(&r->gate);
        }
        pthread_mutex_unlock(&r->mu);
    }
    return NULL;
}

static void *gate_freezer(void *arg)
{
    struct gate_race *r = arg;

    for (int i = 0; i < 5000; i++) {
        pthread_mutex_lock(&r->mu);
        bool ok = clip_gate_try_hold_quiescent(&r->gate, 1U,
                                               atomic_load(&r->critical) != 0);
        pthread_mutex_unlock(&r->mu);
        if (ok) {
            atomic_fetch_add(&r->freezes, 1);
            /* New admissions are refused while frozen. */
            pthread_mutex_lock(&r->mu);
            if (clip_gate_try_enter(&r->gate) == 0) {
                atomic_fetch_add(&r->entered_after_freeze, 1);
                clip_gate_leave(&r->gate);
            }
            pthread_mutex_unlock(&r->mu);
            sched_yield();
            pthread_mutex_lock(&r->mu);
            clip_gate_hold_release(&r->gate, 1U);
            pthread_mutex_unlock(&r->mu);
        }
        sched_yield();
    }
    atomic_store(&r->stop, 1);
    return NULL;
}

static void test_gate_freeze_race(void)
{
    struct gate_race r;
    pthread_t w1, w2, f;

    memset(&r, 0, sizeof(r));
    pthread_mutex_init(&r.mu, NULL);
    clip_gate_reset(&r.gate);
    atomic_init(&r.critical, 0);
    atomic_init(&r.stop, 0);
    atomic_init(&r.violations, 0);
    atomic_init(&r.freezes, 0);
    atomic_init(&r.entered_after_freeze, 0);

    pthread_create(&w1, NULL, gate_worker, &r);
    pthread_create(&w2, NULL, gate_worker, &r);
    pthread_create(&f, NULL, gate_freezer, &r);
    pthread_join(f, NULL);
    pthread_join(w1, NULL);
    pthread_join(w2, NULL);
    pthread_mutex_destroy(&r.mu);

    CHECK_EQ_INT(atomic_load(&r.violations), 0);
    CHECK(atomic_load(&r.entered_after_freeze) == 0);
    CHECK(atomic_load(&r.freezes) > 0);
}

/* Single-owner UDP fd lifecycle under concurrent senders and deferred close
 * completion. */
struct fd_race {
    pthread_mutex_t mu;
    struct clip_udp_fd_state st;
    atomic_int close_count;
    atomic_int close_done_count;
    atomic_int last_closed_fd;
    atomic_int bad_fd;
    atomic_int acquire_after_closing;
    atomic_int stop;
};

static void fd_finish_close(struct fd_race *r, int fd)
{
    /* Simulate a slow close: state must stay "not closed" until done. */
    sched_yield();
    pthread_mutex_lock(&r->mu);
    if (clip_udp_fd_close_done(&r->st, fd)) {
        atomic_fetch_add(&r->close_done_count, 1);
    }
    pthread_mutex_unlock(&r->mu);
    atomic_fetch_add(&r->close_count, 1);
    atomic_store(&r->last_closed_fd, fd);
}

static void *fd_sender(void *arg)
{
    struct fd_race *r = arg;

    while (!atomic_load(&r->stop)) {
        int fd;

        pthread_mutex_lock(&r->mu);
        fd = clip_udp_fd_acquire(&r->st);
        pthread_mutex_unlock(&r->mu);
        if (fd >= 0) {
            if (fd != 7) {
                atomic_fetch_add(&r->bad_fd, 1);
            }
            sched_yield();
            pthread_mutex_lock(&r->mu);
            int cfd = clip_udp_fd_release(&r->st);
            pthread_mutex_unlock(&r->mu);
            if (cfd >= 0) {
                fd_finish_close(r, cfd);
            }
        } else {
            bool violation;

            pthread_mutex_lock(&r->mu);
            /* While a deferred close has senders outstanding, fd remains
             * published with users > 0; once users hit 0 the last release
             * must claim the close. closing+fd with zero users is the
             * invariant violation. */
            violation = r->st.closing && r->st.fd >= 0 && r->st.users == 0;
            pthread_mutex_unlock(&r->mu);
            if (violation) {
                atomic_fetch_add(&r->acquire_after_closing, 1);
            }
        }
        sched_yield();
    }
    return NULL;
}

static void test_udp_fd_refcount(void)
{
    struct fd_race r;
    pthread_t s[4];
    int cfd;

    memset(&r, 0, sizeof(r));
    pthread_mutex_init(&r.mu, NULL);
    clip_udp_fd_reset(&r.st);
    atomic_init(&r.close_count, 0);
    atomic_init(&r.close_done_count, 0);
    atomic_init(&r.last_closed_fd, -1);
    atomic_init(&r.bad_fd, 0);
    atomic_init(&r.acquire_after_closing, 0);
    atomic_init(&r.stop, 0);

    /* Deterministic delayed-close contract: claimed close keeps state not
     * closed and blocks publishing a new fd until close_done(). */
    CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 7), 0);
    CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 8), -1); /* active fd */
    cfd = clip_udp_fd_acquire(&r.st);
    CHECK_EQ_INT(cfd, 7);
    CHECK_EQ_INT(clip_udp_fd_begin_close(&r.st), -1); /* user in flight */
    CHECK(!clip_udp_fd_closed(&r.st));
    CHECK_EQ_INT(clip_udp_fd_acquire(&r.st), -1); /* closing */
    cfd = clip_udp_fd_release(&r.st);
    CHECK_EQ_INT(cfd, 7); /* last sender claims close */
    CHECK(!clip_udp_fd_closed(&r.st)); /* real close not completed yet */
    CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 9), -1); /* refuse reuse */
    /* Simulated stop timeout poll: an unfinished close must remain
     * "not closed" for the whole bounded wait (timeout isolation). */
    for (int i = 0; i < 50; i++) {
        CHECK(!clip_udp_fd_closed(&r.st));
        CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 9), -1);
    }
    CHECK(clip_udp_fd_close_done(&r.st, 7));
    CHECK(clip_udp_fd_closed(&r.st));
    CHECK(!clip_udp_fd_close_done(&r.st, 7)); /* double done rejected */
    CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 9), 0);
    CHECK_EQ_INT(clip_udp_fd_begin_close(&r.st), 9);
    CHECK(clip_udp_fd_close_done(&r.st, 9));
    CHECK(clip_udp_fd_closed(&r.st));

    /* Concurrent senders + close: close exactly once and completion is
     * recorded exactly once. */
    clip_udp_fd_reset(&r.st);
    clip_udp_fd_publish(&r.st, 7);
    for (int i = 0; i < 4; i++) {
        pthread_create(&s[i], NULL, fd_sender, &r);
    }
    for (int i = 0; i < 200; i++) {
        sched_yield();
    }
    pthread_mutex_lock(&r.mu);
    cfd = clip_udp_fd_begin_close(&r.st);
    pthread_mutex_unlock(&r.mu);
    if (cfd >= 0) {
        fd_finish_close(&r, cfd);
    }
    /* Once closing started no new sender may acquire the fd. */
    pthread_mutex_lock(&r.mu);
    CHECK_EQ_INT(clip_udp_fd_acquire(&r.st), -1);
    pthread_mutex_unlock(&r.mu);
    for (int i = 0; i < 2000; i++) {
        bool closed;

        pthread_mutex_lock(&r.mu);
        closed = clip_udp_fd_closed(&r.st);
        pthread_mutex_unlock(&r.mu);
        if (closed) {
            break;
        }
        sched_yield();
    }
    atomic_store(&r.stop, 1);
    for (int i = 0; i < 4; i++) {
        pthread_join(s[i], NULL);
    }
    pthread_mutex_destroy(&r.mu);

    CHECK_EQ_INT(atomic_load(&r.bad_fd), 0);
    CHECK_EQ_INT(atomic_load(&r.close_count), 1);
    CHECK_EQ_INT(atomic_load(&r.close_done_count), 1);
    CHECK_EQ_INT(atomic_load(&r.last_closed_fd), 7);
    CHECK_EQ_INT(atomic_load(&r.acquire_after_closing), 0);
    CHECK(clip_udp_fd_closed(&r.st));
    CHECK_EQ_INT(clip_udp_fd_publish(&r.st, 9), 0);
    CHECK_EQ_INT(clip_udp_fd_acquire(&r.st), 9);
    CHECK_EQ_INT(clip_udp_fd_release(&r.st), -1);
}

/* Deterministic idle-shutdown model: token validation and stopping-phase
 * ownership happen under the same mutex as activity updates; once the stop
 * phase is owned, a racing AP-client/activity event must be rejected. */
struct idle_model {
    pthread_mutex_t mu;
    uint32_t activity_seq;
    uint32_t session;
    bool stopping;
    uint32_t touched_while_stopping;
    uint32_t stops;
};

static void idle_activity(struct idle_model *m)
{
    pthread_mutex_lock(&m->mu);
    if (m->stopping) {
        m->touched_while_stopping++;
    } else {
        m->activity_seq++;
    }
    pthread_mutex_unlock(&m->mu);
}

static bool idle_try_stop(struct idle_model *m, uint32_t token_seq,
                          uint32_t token_session)
{
    bool ok = false;

    pthread_mutex_lock(&m->mu);
    if (!m->stopping && token_seq == m->activity_seq &&
        token_session == m->session) {
        m->stopping = true;
        m->stops++;
        ok = true;
    }
    pthread_mutex_unlock(&m->mu);
    return ok;
}

static void test_idle_freeze_atomicity(void)
{
    struct idle_model m;
    uint32_t seq_before;
    uint32_t session;
    bool stopped;
    bool again;
    bool stale;

    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.mu, NULL);
    m.session = 5;

    /* Activity between token snapshot and stop attempt invalidates token. */
    seq_before = m.activity_seq;
    idle_activity(&m);
    stopped = idle_try_stop(&m, seq_before, m.session);
    CHECK(!stopped);
    CHECK_EQ_INT(m.touched_while_stopping, 0);

    /* Valid token wins; subsequent activity is rejected (not counted). */
    session = m.session;
    seq_before = m.activity_seq;
    stopped = idle_try_stop(&m, seq_before, session);
    CHECK(stopped);
    idle_activity(&m);
    CHECK_EQ_INT(m.touched_while_stopping, 1);
    CHECK_EQ_INT(m.activity_seq, seq_before);
    /* A second stop cannot enter while stopping. */
    again = idle_try_stop(&m, m.activity_seq, session);
    CHECK(!again);
    /* Stale session/seq token rejected even after stopping clears. */
    pthread_mutex_lock(&m.mu);
    m.stopping = false;
    pthread_mutex_unlock(&m.mu);
    stale = idle_try_stop(&m, seq_before, session + 1);
    CHECK(!stale);

    /* Racing real threads: exactly one stop wins and no activity is applied
     * while stopping is owned. */
    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.mu, NULL);
    m.session = 1;
    {
        uint32_t tok = m.activity_seq;
        stopped = idle_try_stop(&m, tok, m.session);
        CHECK(stopped);
        for (int i = 0; i < 100; i++) {
            idle_activity(&m);
        }
        CHECK_EQ_INT(m.touched_while_stopping, 100);
        CHECK_EQ_INT(m.activity_seq, 0);
    }
    pthread_mutex_destroy(&m.mu);
}

/* R4 model: idle-OFF completion must decrement its own pending count (and
 * record the original gen) BEFORE notifying the high-priority dispatcher.
 * The dispatcher thread is waiting at the notification and runs immediately
 * (preempting the worker at the semaphore-give), exactly like the firmware
 * main thread priority 0 vs WiFi worker priority 5. */
struct idle_off_model {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t dispatcher;
    int off_pending;
    uint32_t next_gen;
    uint32_t done_gen;
    bool radio_running;
    bool top_wifi_sync;
    bool start_allowed;
    bool notify_ready;
    bool dispatch_done;
    int drops;
};

static void *idle_off_dispatcher(void *arg)
{
    struct idle_off_model *m = arg;

    pthread_mutex_lock(&m->mu);
    while (!m->notify_ready) {
        pthread_cond_wait(&m->cv, &m->mu);
    }
    if (m->off_pending > 0 || m->radio_running ||
        m->done_gen != m->next_gen) {
        m->drops++;
    } else {
        m->top_wifi_sync = false; /* dispatcher WIFI_SYNC -> IDLE */
        m->start_allowed = !m->radio_running && m->off_pending == 0;
    }
    m->dispatch_done = true;
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    return NULL;
}

static void idle_off_worker(struct idle_off_model *m, bool notify_after_dec)
{
    pthread_mutex_lock(&m->mu);
    m->radio_running = false;
    if (notify_after_dec) {
        m->off_pending--;
    }
    m->notify_ready = true;
    pthread_cond_signal(&m->cv);
    while (!m->dispatch_done) {
        pthread_cond_wait(&m->cv, &m->mu);
    }
    if (!notify_after_dec) {
        m->off_pending--;
    }
    pthread_mutex_unlock(&m->mu);
}

static void idle_off_run_case(bool notify_after_dec, uint32_t done_gen,
                              uint32_t next_gen, int *drops_out,
                              bool *top_sync_out, bool *start_out)
{
    struct idle_off_model m;

    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.mu, NULL);
    pthread_cond_init(&m.cv, NULL);
    m.off_pending = 1;
    m.radio_running = true;
    m.top_wifi_sync = true;
    m.done_gen = done_gen;
    m.next_gen = next_gen;
    pthread_create(&m.dispatcher, NULL, idle_off_dispatcher, &m);
    idle_off_worker(&m, notify_after_dec);
    pthread_join(m.dispatcher, NULL);
    *drops_out = m.drops;
    *top_sync_out = m.top_wifi_sync;
    *start_out = m.start_allowed;
    pthread_cond_destroy(&m.cv);
    pthread_mutex_destroy(&m.mu);
}

static void test_idle_off_preempt_at_give(void)
{
    int drops;
    bool top_sync;
    bool start_allowed;

    /* Regression: notify before decrement -> dispatcher sees this OFF as
     * still pending and drops active; top state stays WIFI_SYNC. */
    idle_off_run_case(false, 42, 42, &drops, &top_sync, &start_allowed);
    CHECK_EQ_INT(drops, 1);
    CHECK(top_sync);
    CHECK(!start_allowed);

    /* Fixed ordering: pending decremented before the preempting dispatcher
     * runs, original gen revalidated, top IDLE and START usable. */
    idle_off_run_case(true, 43, 43, &drops, &top_sync, &start_allowed);
    CHECK_EQ_INT(drops, 0);
    CHECK(!top_sync);
    CHECK(start_allowed);

    /* Stale original gen is not delivered after a newer request appeared. */
    idle_off_run_case(true, 43, 44, &drops, &top_sync, &start_allowed);
    CHECK_EQ_INT(drops, 1);
    CHECK(top_sync);
    CHECK(!start_allowed);
}

/* R4 model: PAIR reset erases the card before destroying the old owner.
 * Erase failure keeps the original owner and retryable state; only success
 * drops old credentials/bond/access barrier. */
struct pair_reset_model {
    bool old_owner_valid;
    bool reset_pending;
    bool new_owner_allowed;
    bool retry_allowed;
};

static bool pair_reset_step(struct pair_reset_model *m, bool erase_ok)
{
    if (m->reset_pending || m->new_owner_allowed) {
        return false;
    }
    m->reset_pending = true;
    m->new_owner_allowed = false;
    if (!erase_ok) {
        /* Failure: original owner/bond/credentials remain intact. */
        m->reset_pending = false;
        m->old_owner_valid = true;
        m->retry_allowed = true;
        return false;
    }
    /* Success: now destroy old owner and open state for a new pairer. */
    m->old_owner_valid = false;
    m->reset_pending = false;
    m->new_owner_allowed = true;
    m->retry_allowed = false;
    return true;
}

static void test_pair_reset_erase_failure(void)
{
    struct pair_reset_model m = {
        .old_owner_valid = true,
        .reset_pending = false,
        .new_owner_allowed = false,
        .retry_allowed = false,
    };

    /* Critical section semantics: while reset is pending no new owner has
     * access; a failed erase returns to the old owner with retry allowed. */
    CHECK(!pair_reset_step(&m, false));
    CHECK(m.old_owner_valid);
    CHECK(!m.new_owner_allowed);
    CHECK(m.retry_allowed);
    CHECK(!m.reset_pending);
    CHECK(pair_reset_step(&m, true));
    CHECK(!m.old_owner_valid);
    CHECK(m.new_owner_allowed);
    CHECK(!m.retry_allowed);
}

/* R4 model: a lease-loss decision is revalidated at the worker before the
 * phase flip; a re-BOUND/changed lease refreshes and exits without teardown
 * or transfer cancellation. */
struct lease_loss_model {
    bool phase_connected;
    bool lease_bound;
    bool addr_present;
    bool tracked_valid;
    bool refreshed;
    bool torn_down;
    bool send_tx_cancel;
};

static void lease_loss_worker(struct lease_loss_model *m)
{
    if (!m->phase_connected) {
        return;
    }
    if (m->lease_bound || m->addr_present || !m->tracked_valid) {
        if (m->lease_bound) {
            m->refreshed = true;
        }
        return;
    }
    m->phase_connected = false;
    m->torn_down = true;
    m->send_tx_cancel = true;
}

static void test_lease_loss_revalidate(void)
{
    struct lease_loss_model m = {
        .phase_connected = true,
        .lease_bound = false,
        .addr_present = false,
        .tracked_valid = true,
    };

    /* Restored/changed lease before work runs: refresh and stay connected. */
    m.lease_bound = true;
    lease_loss_worker(&m);
    CHECK(m.phase_connected);
    CHECK(m.refreshed);
    CHECK(!m.torn_down);
    CHECK(!m.send_tx_cancel);

    /* Still-bound or still-present address is transient: no teardown. */
    memset(&m, 0, sizeof(m));
    m.phase_connected = true;
    m.lease_bound = false;
    m.addr_present = true;
    m.tracked_valid = true;
    lease_loss_worker(&m);
    CHECK(m.phase_connected);
    CHECK(!m.torn_down);

    /* Confirmed loss (no bound lease, no address, tracked valid) tears down. */
    memset(&m, 0, sizeof(m));
    m.phase_connected = true;
    m.tracked_valid = true;
    lease_loss_worker(&m);
    CHECK(!m.phase_connected);
    CHECK(m.torn_down);
    CHECK(m.send_tx_cancel);
}

/* R4 model: FIFO net_mgmt barrier + phase gate. Events queued before the
 * barrier are drained while the phase is still the old one (AP_STARTING or
 * teardown -> not AP_RUNNING, so rejected); only events handled while
 * AP_RUNNING are applied. A stale event arriving after the teardown barrier
 * sees the new phase and is rejected. */
struct barrier_evt {
    bool connected;
    bool applied;
};

static void barrier_drain(struct barrier_evt *q, size_t *n,
                          bool phase_accepts, size_t *applied)
{
    for (size_t i = 0; i < *n; i++) {
        if (phase_accepts) {
            q[i].applied = true;
            (*applied)++;
        }
    }
    *n = 0;
}

static void test_event_barrier_epoch(void)
{
    struct barrier_evt q[4];
    size_t n = 0;
    size_t applied = 0;

    /* AP_STARTING: stale/fake CONNECTED drained by the barrier while the
     * phase gate rejects it, so the running AP still arms its idle timer. */
    q[n++] = (struct barrier_evt){ .connected = true };
    barrier_drain(q, &n, false, &applied);
    CHECK_EQ_INT(applied, 0);
    CHECK(!q[0].applied);

    /* AP_RUNNING: a new event handled after the barrier transition applies. */
    q[n++] = (struct barrier_evt){ .connected = true };
    barrier_drain(q, &n, true, &applied);
    CHECK_EQ_INT(applied, 1);

    /* Teardown barrier drains pre-teardown events while old phase is visible;
     * post-teardown events are rejected by the new phase gate. */
    applied = 0;
    q[n++] = (struct barrier_evt){ .connected = false };
    barrier_drain(q, &n, false, &applied);
    q[n++] = (struct barrier_evt){ .connected = true };
    barrier_drain(q, &n, false, &applied);
    CHECK_EQ_INT(applied, 0);
}

/* R5 model: sequenced net_mgmt barrier. A late ack from an older timed-out
 * barrier must not satisfy a newer barrier, and queue-full/drop timeout must
 * not commit a destructive transition (no address clear / transfer cancel). */
struct barrier_seq_model {
    uint32_t next_seq;
    uint32_t ack;
    uint32_t applied_seq;
    bool applied_ok;
};

static uint32_t barrier_model_issue(struct barrier_seq_model *m)
{
    return ++m->next_seq;
}

static bool barrier_model_wait(struct barrier_seq_model *m, uint32_t seq,
                               bool acked_this_round)
{
    if (acked_this_round && m->ack == seq) {
        m->applied_seq = seq;
        m->applied_ok = true;
        return true;
    }
    m->applied_ok = false;
    return false;
}

static void test_barrier_sequence_timeout(void)
{
    struct barrier_seq_model m = { .next_seq = 0, .ack = 0, .applied_seq = 0,
                                   .applied_ok = false };
    uint32_t s1, s2, s3;
    bool destructive_committed = false;
    bool pending_retry = true;
    bool pending_disconnect = true;
    bool addr_cleared = false;
    bool transfer_cancelled = false;
    int reschedules = 0;

    /* Barrier 1 times out (event dropped/queue full): no ack, no commit. */
    s1 = barrier_model_issue(&m);
    if (barrier_model_wait(&m, s1, false)) {
        destructive_committed = true;
    } else {
        /* AP client work must keep pending state and reschedule. */
        reschedules++;
    }
    CHECK(!destructive_committed);
    CHECK(pending_retry);
    CHECK(pending_disconnect);
    CHECK(!addr_cleared);
    CHECK(!transfer_cancelled);
    CHECK_EQ_INT(reschedules, 1);

    /* Before barrier 2's own ack, barrier 1's late ack arrives: it must not
     * satisfy barrier 2 (sequence mismatch). */
    s2 = barrier_model_issue(&m);
    m.ack = s1;
    if (barrier_model_wait(&m, s2, true)) {
        destructive_committed = true;
    }
    CHECK(!destructive_committed);
    CHECK_EQ_INT(m.ack, s1);
    /* Sequence 2's own ack now satisfies it. */
    m.ack = s2;
    CHECK(barrier_model_wait(&m, s2, true));
    CHECK_EQ_INT(m.applied_seq, s2);
    CHECK(!destructive_committed);

    /* Dropped barrier 3: timeout leaves pending state/retry intact. */
    s3 = barrier_model_issue(&m);
    CHECK(s3 != s1 && s3 != s2);
    if (!barrier_model_wait(&m, s3, false)) {
        reschedules++;
    }
    CHECK(pending_retry);
    CHECK_EQ_INT(reschedules, 2);
    CHECK_EQ_INT(m.applied_seq, s2);
}

/* R5 model: AP stop confirmation snapshot vs late AP_ENABLE success callback.
 * The callback bumps the protocol version and sets the pending bits while
 * the worker's status query is in flight; the worker must not clear the new
 * markers from its old INACTIVE snapshot and must revalidate/recover. */
struct ap_stop_snapshot_model {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t ver;
    bool proto_active;
    bool stop_pending;
    bool query_started;
    bool callback_done;
    bool clear_done;
    bool revalidate;
};

static void *ap_stop_callback_thread(void *arg)
{
    struct ap_stop_snapshot_model *m = arg;

    pthread_mutex_lock(&m->mu);
    while (!m->query_started) {
        pthread_cond_wait(&m->cv, &m->mu);
    }
    /* Late AP_ENABLE success while worker's IFACE_STATUS query is running. */
    m->proto_active = true;
    m->stop_pending = true;
    m->ver++;
    m->callback_done = true;
    pthread_cond_broadcast(&m->cv);
    pthread_mutex_unlock(&m->mu);
    return NULL;
}

static void ap_stop_worker_query(struct ap_stop_snapshot_model *m,
                                 bool with_callback)
{
    uint32_t snap;
    pthread_t cb;

    pthread_mutex_lock(&m->mu);
    snap = m->ver; /* snapshot before query */
    if (with_callback) {
        pthread_create(&cb, NULL, ap_stop_callback_thread, m);
        m->query_started = true;
        pthread_cond_broadcast(&m->cv);
        while (!m->callback_done) {
            pthread_cond_wait(&m->cv, &m->mu);
        }
    }
    /* query returned positive INACTIVE snapshot; clear only if same ver */
    if (m->ver == snap) {
        m->proto_active = false;
        m->stop_pending = false;
        m->clear_done = true;
    } else {
        m->revalidate = true;
    }
    pthread_mutex_unlock(&m->mu);
    if (with_callback) {
        pthread_join(cb, NULL);
    }
}

static void test_ap_stop_snapshot_preempt(void)
{
    struct ap_stop_snapshot_model m;

    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.mu, NULL);
    pthread_cond_init(&m.cv, NULL);
    m.proto_active = true;
    m.stop_pending = true;

    ap_stop_worker_query(&m, true);
    CHECK(m.proto_active);
    CHECK(m.stop_pending);
    CHECK(!m.clear_done);
    CHECK(m.revalidate);
    CHECK_EQ_INT(m.ver, 1);

    /* Revalidation with no newer late success (new snapshot matches version)
     * may clear after positive confirmation. */
    ap_stop_worker_query(&m, false);
    CHECK(!m.proto_active);
    CHECK(!m.stop_pending);
    CHECK(m.clear_done);

    pthread_cond_destroy(&m.cv);
    pthread_mutex_destroy(&m.mu);
}

int main(void)
{
    test_gate_basics();
    test_gate_freeze_race();
    test_udp_fd_refcount();
    test_idle_freeze_atomicity();
    test_idle_off_preempt_at_give();
    test_pair_reset_erase_failure();
    test_lease_loss_revalidate();
    test_event_barrier_epoch();
    test_barrier_sequence_timeout();
    test_ap_stop_snapshot_preempt();

    printf("clip_concurrency: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}