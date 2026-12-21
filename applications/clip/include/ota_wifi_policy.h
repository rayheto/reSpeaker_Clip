/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C OTA <-> WiFi mutual-exclusion policy.
 *
 * BLE OTA uploads own the radio: WiFi starts are refused while an upload is
 * in progress or an uploaded image is pending reboot, and an active or
 * queued WiFi session is forced off (even across a pending AP bring-up).
 */

#ifndef CLIP_OTA_WIFI_POLICY_H
#define CLIP_OTA_WIFI_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* WiFi ON admission: closed while an upload is running or an image awaits
 * reboot (the pending fence holds until a new upload/cancel/reboot). */
static inline bool ota_wifi_on_allowed(bool ota_in_progress, bool ota_pending)
{
    return !ota_in_progress && !ota_pending;
}

/* WiFi ON admission including the OTA radio-release fence: while an accepted
 * forced-OFF request is still executing/recovering, or after a terminal
 * recovery failure, new WiFi starts stay blocked even if the OTA session
 * itself ended. */
static inline bool ota_wifi_start_blocked(bool ota_in_progress, bool ota_pending,
                                          bool release_fence)
{
    return !ota_wifi_on_allowed(ota_in_progress, ota_pending) ||
           release_fence;
}

/* Continue an OTA upload only while the forced WiFi shutdown has not failed.
 * The release fence may still be pending (teardown overlap is allowed); a
 * terminal/unconfirmed failure rejects the next chunk. */
static inline bool ota_upload_chunk_blocked(bool ota_in_progress,
                                            bool wifi_release_failed)
{
    return ota_in_progress && wifi_release_failed;
}

/* OTA must actively request WiFi OFF when a session is up or any request
 * (including an ON not yet drained by the worker) is still pending. */
static inline bool ota_wifi_off_needed(bool ota_busy, bool wifi_running,
                                       bool wifi_on_pending)
{
    return ota_busy && (wifi_running || wifi_on_pending);
}

/* An OTA-tagged OFF may cancel a pending AP bring-up; normal user/revert
 * OFF paths keep their historical AP-start-pending BUSY protection. */
static inline bool ota_wifi_off_bypasses_ap_pending(bool ota_reason,
                                                    bool ap_start_pending)
{
    return ota_reason && ap_start_pending;
}

enum ota_wifi_off_dispatch {
    OTA_OFF_DISPATCH_DROP = 0, /* stale: keep state/session untouched */
    OTA_OFF_DISPATCH_CONVERGE, /* empty WIFI_SYNC -> IDLE */
    OTA_OFF_DISPATCH_FORCE_OFF,
};

/* Dispatcher decision for a CLIP_WIFI_OFF_OTA event.
 *
 * While OTA is active the OFF is forced. Once OTA has ended, a late tagged
 * event is stale and must never tear down a newer/active session; it only
 * converges a WIFI_SYNC state whose radio is already fully idle. */
static inline enum ota_wifi_off_dispatch ota_wifi_off_dispatch_action(
    bool ota_busy, bool top_wifi_sync, bool wifi_running, bool wifi_on_pending)
{
    if (!ota_busy) {
        if (top_wifi_sync && !wifi_running && !wifi_on_pending) {
            return OTA_OFF_DISPATCH_CONVERGE;
        }
        return OTA_OFF_DISPATCH_DROP;
    }
    return OTA_OFF_DISPATCH_FORCE_OFF;
}

/* ---- OTA forced-OFF delivery/execution tracker ---------------------------
 *
 * Delivery retry is separated from execution of an accepted WiFi OFF request:
 *  - one event/token is posted at a time; while POSTED no new event is queued;
 *  - only an enqueue failure (event/request queue full) or a lost dispatch
 *    ack causes a backed-off retry;
 *  - the dispatcher records the accepted OFF generation directly in the
 *    tracker; while that generation executes or enters the WiFi worker's
 *    bounded RECOVERY chain no new OFF request is created (so the worker's
 *    failed_gen/attempts/terminal state is never reset by OTA polling);
 *  - a terminal recovery failure (or unconfirmed teardown) moves to FAILED,
 *    keeps the radio-release fence + failure visible, and upload chunks are
 *    rejected until the radio is actually off (explicit OFF retry) or a new
 *    OTA begins.
 */
#define OTA_OFF_RETRY_MIN_MS     200U
#define OTA_OFF_RETRY_MAX_MS     1600U
#define OTA_OFF_POLL_MS          200U
#define OTA_OFF_ACK_TIMEOUT_MS   2000U
#define OTA_OFF_FAILED_POLL_MS   1000U

enum ota_off_state {
    OTA_OFF_STATE_IDLE = 0,
    OTA_OFF_STATE_NEED_POST,
    OTA_OFF_STATE_POSTED,
    OTA_OFF_STATE_WAIT_OFF,
    OTA_OFF_STATE_FAILED,
    OTA_OFF_STATE_DONE,
};

struct ota_off_tracker {
    uint8_t state;
    uint8_t post_failures;
    uint32_t token;
    uint32_t gen;
    uint32_t retry_at_ms;
    uint32_t posted_at_ms;
    uint32_t next_delay_ms;
};

enum ota_off_action {
    OTA_OFF_ACTION_STOP = 0,
    OTA_OFF_ACTION_POST,
    OTA_OFF_ACTION_WAIT,
    OTA_OFF_ACTION_DONE,
    OTA_OFF_ACTION_FAILED,
};

struct ota_off_observation {
    uint32_t now_ms;
    bool ota_busy;
    bool wifi_running;
    bool wifi_pending;
    bool wifi_recovering;
    bool recovery_terminal;
    bool req_done;
    int32_t req_rc;
    bool wifi_scan_active; /* active scan owns the radio: wait, do not POST */
};

static inline uint32_t ota_off_retry_delay_ms(uint8_t failures)
{
    if (failures <= 1U) {
        return OTA_OFF_RETRY_MIN_MS;
    }
    if (failures == 2U) {
        return 2U * OTA_OFF_RETRY_MIN_MS;
    }
    if (failures == 3U) {
        return 4U * OTA_OFF_RETRY_MIN_MS;
    }
    return OTA_OFF_RETRY_MAX_MS;
}

static inline bool ota_off_time_reached(uint32_t now_ms, uint32_t deadline_ms)
{
    return (int32_t)(now_ms - deadline_ms) >= 0;
}

static inline bool ota_off_tracker_failed(const struct ota_off_tracker *t)
{
    return t != NULL && t->state == OTA_OFF_STATE_FAILED;
}

static inline bool ota_off_tracker_fence(const struct ota_off_tracker *t)
{
    return t != NULL && (t->state == OTA_OFF_STATE_WAIT_OFF ||
                         t->state == OTA_OFF_STATE_FAILED);
}

/* Non-zero-offset upload resume must preserve an already accepted OFF
 * generation (WAIT_OFF) and any terminal/unconfirmed failure. It is rejected
 * while FAILED or while the original release hit a terminal recovery failure;
 * after an explicit OFF confirms the radio off the tracker tick moves to DONE
 * and resume is allowed again. New uploads (off == 0) use begin() instead. */
static inline bool ota_wifi_resume_allowed(const struct ota_off_tracker *t,
                                           bool recovery_terminal)
{
    if (t == NULL) {
        return false;
    }
    if (ota_off_tracker_failed(t)) {
        return false;
    }
    if (t->state == OTA_OFF_STATE_WAIT_OFF && recovery_terminal) {
        return false;
    }
    return true;
}

/* A new upload (first zero-offset chunk / DFU_STARTED without a reservation)
 * may only begin when no terminal failure or unconfirmed release (WAIT_OFF)
 * is still pending; an accepted release generation is never reset by a new
 * upload. */
static inline bool ota_wifi_new_upload_allowed(const struct ota_off_tracker *t,
                                               bool recovery_terminal)
{
    if (t == NULL) {
        return true;
    }
    if (ota_off_tracker_failed(t)) {
        return false;
    }
    if (t->state == OTA_OFF_STATE_WAIT_OFF ||
        t->state == OTA_OFF_STATE_POSTED ||
        t->state == OTA_OFF_STATE_NEED_POST) {
        return false;
    }
    (void)recovery_terminal;
    return true;
}

/* A scan exit that failed to power the radio down must keep the scan fence
 * active so the OTA tracker cannot judge the release DONE. */
static inline bool ota_wifi_scan_fence_blocks_done(bool scan_active,
                                                   bool scan_exit_failed)
{
    return scan_active || scan_exit_failed;
}

static inline void ota_off_tracker_begin(struct ota_off_tracker *t,
                                         uint32_t now_ms)
{
    uint32_t token;

    if (t == NULL) {
        return;
    }
    token = t->token;
    t->state = OTA_OFF_STATE_NEED_POST;
    t->post_failures = 0U;
    t->token = token;
    t->gen = 0U;
    t->retry_at_ms = now_ms;
    t->posted_at_ms = 0U;
    t->next_delay_ms = 0U;
}

static inline void ota_off_tracker_on_post(struct ota_off_tracker *t,
                                           bool posted, uint32_t now_ms)
{
    uint32_t delay;

    if (t == NULL) {
        return;
    }
    if (posted) {
        t->next_delay_ms = OTA_OFF_POLL_MS;
        return;
    }
    t->post_failures++;
    delay = ota_off_retry_delay_ms(t->post_failures);
    t->state = OTA_OFF_STATE_NEED_POST;
    t->retry_at_ms = now_ms + delay;
    t->next_delay_ms = delay;
}

/* Dispatcher records the result of the posted event (only when the tracker
 * is still waiting for that exact POSTED token). */
static inline bool ota_off_tracker_delivery_result(
    struct ota_off_tracker *t, uint32_t token, bool enqueue_ok,
    uint32_t gen, uint32_t now_ms)
{
    uint32_t delay;

    if (t == NULL || t->state != OTA_OFF_STATE_POSTED ||
        t->token != token) {
        return false;
    }
    if (enqueue_ok && gen != 0U) {
        t->gen = gen;
        t->state = OTA_OFF_STATE_WAIT_OFF;
        t->post_failures = 0U;
        t->next_delay_ms = OTA_OFF_POLL_MS;
        return true;
    }
    if (!enqueue_ok) {
        t->post_failures++;
    }
    delay = enqueue_ok ? OTA_OFF_POLL_MS :
                         ota_off_retry_delay_ms(t->post_failures);
    t->state = OTA_OFF_STATE_NEED_POST;
    t->retry_at_ms = now_ms + delay;
    t->next_delay_ms = delay;
    return true;
}

static inline enum ota_off_action ota_off_tracker_tick(
    struct ota_off_tracker *t, const struct ota_off_observation *obs)
{
    uint32_t now;
    uint32_t delay;

    if (t == NULL || obs == NULL) {
        return OTA_OFF_ACTION_STOP;
    }
    now = obs->now_ms;

    /* Radio confirmed released (no running mode, no queued ON/OFF). An
     * active scan still owns the radio: wait for its cancel/exit first. */
    if (!obs->wifi_running && !obs->wifi_pending) {
        if (obs->wifi_scan_active) {
            t->next_delay_ms = OTA_OFF_POLL_MS;
            return OTA_OFF_ACTION_WAIT;
        }
        if (t->state != OTA_OFF_STATE_IDLE) {
            t->state = OTA_OFF_STATE_DONE;
        }
        t->post_failures = 0U;
        t->next_delay_ms = 0U;
        return OTA_OFF_ACTION_DONE;
    }

    if (t->state == OTA_OFF_STATE_FAILED) {
        /* Keep fence/monitor until an explicit retry turns the radio off. */
        t->next_delay_ms = OTA_OFF_FAILED_POLL_MS;
        return OTA_OFF_ACTION_FAILED;
    }

    if (t->state == OTA_OFF_STATE_WAIT_OFF) {
        if (!obs->req_done) {
            t->next_delay_ms = OTA_OFF_POLL_MS;
            return OTA_OFF_ACTION_WAIT;
        }
        if (obs->req_rc == 0) {
            if (!obs->ota_busy) {
                /* OTA ended and the accepted OFF succeeded; any mode still
                 * running belongs to a newer request: do not tear it down. */
                t->state = OTA_OFF_STATE_IDLE;
                t->gen = 0U;
                t->next_delay_ms = 0U;
                return OTA_OFF_ACTION_STOP;
            }
            /* Teardown success while a mode/request is still present:
             * deliver one fresh OFF after a poll (not every tick). */
            t->gen = 0U;
            t->state = OTA_OFF_STATE_NEED_POST;
            t->post_failures = 0U;
            t->retry_at_ms = now + OTA_OFF_POLL_MS;
            t->next_delay_ms = OTA_OFF_POLL_MS;
            return OTA_OFF_ACTION_WAIT;
        }
        if (obs->wifi_recovering) {
            if (obs->recovery_terminal) {
                t->state = OTA_OFF_STATE_FAILED;
                t->next_delay_ms = OTA_OFF_FAILED_POLL_MS;
                return OTA_OFF_ACTION_FAILED;
            }
            /* Recovery owns the retry cadence; never post another OFF. */
            t->next_delay_ms = OTA_OFF_POLL_MS;
            return OTA_OFF_ACTION_WAIT;
        }
        t->state = OTA_OFF_STATE_FAILED;
        t->next_delay_ms = OTA_OFF_FAILED_POLL_MS;
        return OTA_OFF_ACTION_FAILED;
    }

    if (!obs->ota_busy) {
        t->state = OTA_OFF_STATE_IDLE;
        t->gen = 0U;
        t->post_failures = 0U;
        t->next_delay_ms = 0U;
        return OTA_OFF_ACTION_STOP;
    }
    if (t->state == OTA_OFF_STATE_IDLE || t->state == OTA_OFF_STATE_DONE) {
        t->state = OTA_OFF_STATE_NEED_POST;
        t->post_failures = 0U;
        t->gen = 0U;
        t->retry_at_ms = now;
        t->next_delay_ms = 0U;
    }

    if (t->state == OTA_OFF_STATE_NEED_POST) {
        if (!ota_off_time_reached(now, t->retry_at_ms)) {
            uint32_t left = t->retry_at_ms - now;

            t->next_delay_ms = left ? left : 1U;
            return OTA_OFF_ACTION_WAIT;
        }
        t->token++;
        if (t->token == 0U) {
            t->token = 1U;
        }
        t->state = OTA_OFF_STATE_POSTED;
        t->posted_at_ms = now;
        t->next_delay_ms = OTA_OFF_POLL_MS;
        return OTA_OFF_ACTION_POST;
    }

    /* POSTED: waiting for the dispatcher to record delivery_result(). */
    if ((int32_t)(now - t->posted_at_ms) >=
        (int32_t)OTA_OFF_ACK_TIMEOUT_MS) {
        t->post_failures++;
        delay = ota_off_retry_delay_ms(t->post_failures);
        t->state = OTA_OFF_STATE_NEED_POST;
        t->retry_at_ms = now + delay;
        t->next_delay_ms = delay;
        return OTA_OFF_ACTION_WAIT;
    }
    t->next_delay_ms = OTA_OFF_POLL_MS;
    return OTA_OFF_ACTION_WAIT;
}

#endif /* CLIP_OTA_WIFI_POLICY_H */