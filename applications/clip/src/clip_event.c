/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Central event dispatcher — table-driven state machine.
 *
 * All state transitions and side effects (audio, haptic, display)
 * are handled here. Button and AT command modules only post events.
 *
 * Events are processed in the main thread (via clip_event_process()).
 * WiFi ON/OFF are the exception: they block for seconds and run on the
 * dedicated WiFi worker thread (wifi.c) — the dispatcher only queues the
 * request and commits the state immediately, so buttons/UI stay alive
 * during the whole nRF70 bring-up/teardown.
 */

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <string.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>
#include <nrfx_clock.h>
#include "clip_event.h"
#include "clip.h"
#include "audio.h"
#include "haptic.h"
#include "display.h"
#include "battery.h"
#include "ble.h"
#include "wifi.h"
#include "storage.h"
#include "transfer.h"
#include "transport.h"
#include "transport_udp.h"
#include "udp_push.h"
#include "rtc_stream.h"
#include "usb_cdc.h"
#include "button.h"
#include "config.h"
#include "ota_wifi_policy.h"

LOG_MODULE_REGISTER(clip_event, LOG_LEVEL_NONE); /* chatty event-flow logs */

/* ========================================================================== */
/* State Transition Table                                                       */
/* ========================================================================== */

#define TRANS_INVALID  0   /* No valid transition */
#define TRANS_SAME     255 /* Stay in current state (MARK, STATUS, POWER_OFF_SHOW) */

/*
 * transition_table[current_state][event] = next_state
 *
 *                  START  STOP   PAUSE  RESUME MARK   WIFI_ON WIFI_OFF POFF_S POFF_E STATUS USB   OTA_S OTA_D
 *
 * WIFI_ON is refused in PAUSED as it is in RECORDING: a paused recording
 * still holds the codec state on the heap. It used to be allowed — the
 * session ended through WIFI_OFF -> IDLE and the device then sat in IDLE
 * with the pipeline still paused (button START answered -EBUSY, STOP is
 * invalid in IDLE) until an AT+STOP force-stop or a reboot.
 */
static const uint8_t transition_table[CLIP_STATE_OTA + 1][CLIP_EVENT_COUNT] = {
    /* UNINITIALIZED */ { 0, 0, 0, 0, 0, 0, 0, TRANS_SAME, TRANS_SAME, 0,    0,    0,    0 },
    /* IDLE          */ { CLIP_STATE_RECORDING, 0, 0, 0, 0,
                         CLIP_STATE_WIFI_SYNC, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* RECORDING     */ { 0, CLIP_STATE_IDLE, CLIP_STATE_PAUSED, 0,
                         TRANS_SAME, 0, 0,
                         TRANS_SAME, TRANS_SAME, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* TRANSMITTING  */ { 0, 0, 0, 0, 0,
                         CLIP_STATE_WIFI_SYNC, 0,
                         TRANS_SAME, TRANS_SAME, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* WIFI_SYNC     */ { 0, 0, 0, 0, 0,
                         TRANS_SAME,
                         CLIP_STATE_IDLE, TRANS_SAME, TRANS_SAME, TRANS_SAME,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* PAUSED        */ { 0, CLIP_STATE_IDLE, 0, CLIP_STATE_RECORDING,
                         TRANS_SAME,
                         0, 0,
                         TRANS_SAME, TRANS_SAME, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* ERROR         */ { CLIP_STATE_IDLE, 0, 0, 0, 0,
                         CLIP_STATE_WIFI_SYNC, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME },
    /* OTA           */ { 0, 0, 0, 0, 0,
                         CLIP_STATE_WIFI_SYNC, 0,
                         TRANS_SAME, TRANS_SAME, TRANS_SAME,
                         0, TRANS_SAME, CLIP_STATE_IDLE },
};

/* ========================================================================== */
/* Event Queue                                                                 */
/* ========================================================================== */

struct clip_event_item {
    enum clip_event event;
    bool start_rtc;
    bool wifi_on_auto;
    int start_transport;
    uint8_t wifi_off_reason;
    uint32_t wifi_gen;   /* WiFi OFF request gen, OTA token, auto window gen */
    struct k_sem *done_sem;
    struct clip_event_result_info *result;
};

static int post_event_async_ex(enum clip_event event, bool start_rtc,
                               uint8_t off_reason, uint32_t wifi_gen);

#define EVENT_QUEUE_SIZE 8

/* Dedicated shutdown path — bypasses the event queue entirely.
 * Rapid button spam fills the 8-deep event queue with STATUS_SHOW
 * events; a POWER_OFF_EXEC posted through it can be dropped (K_NO_WAIT)
 * or delayed behind the backlog, freezing the device on the power-off
 * screen with locked input. The confirming release instead gives this
 * semaphore directly; a dedicated thread with its own stack runs the
 * shutdown sequence without depending on the event thread. */
static K_SEM_DEFINE(shutdown_sem, 0, 1);
/* 4096: this thread runs the FULL stop chain (audio_stop_recording →
 * storage close/session.json with ~1 KiB frames, battery fg save →
 * settings/LittleFS write) — 2048 was flagged tight and is the same
 * stack-overflow class as the transfer-thread freeze. Was 2048. */
#define SHUTDOWN_THREAD_STACK 4096
static K_THREAD_STACK_DEFINE(shutdown_thread_stack, SHUTDOWN_THREAD_STACK);
static struct k_thread shutdown_thread_data;
static void shutdown_thread_fn(void);
K_MSGQ_DEFINE(clip_ev_msgq, sizeof(struct clip_event_item),
              EVENT_QUEUE_SIZE, 4);

/* Set while the dedicated shutdown thread is tearing the system down.
 * The shutdown sequence runs OUTSIDE this file's event loop, so without
 * this gate an AT-posted START (clip_post_event_sync from BLE/USB) during
 * the multi-second window would be dispatched after audio_stop_recording()
 * completed — opening a fresh recording that ship mode (or the 8 s
 * failsafe reboot) then cuts power into mid-write. Cleared only by the
 * failed-ship-mode recovery path (a successful ship mode never returns). */
static atomic_t shutdown_active = ATOMIC_INIT(0);
/* True while the current recording session is a live RTC stream (not stored to SD).
 * Tracked on the event thread so CLIP_EVENT_STOP still knows even after
 * rtc_stream's timeout/disconnect handler already called rtc_stream_session_end(). */
static bool g_current_session_rtc;

/* ========================================================================== */
/* Event Notification Semaphore                                               */
/* ========================================================================== */

/* Signaled when a new event is queued; main loop waits on this */
struct k_sem event_notify_sem;

/* ========================================================================== */
/* OTA Progress Polling (Work Queue)                                             */
/* ========================================================================== */

#define OTA_PROGRESS_POLL_INTERVAL_MS  200

static struct k_work_delayable ota_progress_work;
/* Atomic: read cross-thread from the button callback's input gate. */
static atomic_t ota_in_progress = ATOMIC_INIT(0);
static atomic_t ota_pending = ATOMIC_INIT(0);
/* One upload reservation from the first zero-offset chunk (or STARTED):
 * a new upload/STARTED may not reset a terminal FAILED/WAIT_OFF tracker or
 * its release generation. */
static bool ota_upload_reserved;
static uint32_t ota_upload_gen;

bool clip_event_ota_in_progress(void)
{
	return atomic_get(&ota_in_progress) != 0;
}

bool clip_event_ota_pending(void)
{
	return atomic_get(&ota_pending) != 0;
}

/* OTA-forced WiFi OFF tracking (see ota_wifi_policy.h). */
static struct ota_off_tracker ota_off_tracker;
static struct k_spinlock ota_off_lock;
static struct k_work_delayable ota_wifi_off_work;
/* Dispatcher-thread only: generation/enqueue error from execute_transition(). */
static uint32_t ota_off_dispatched_gen;
static int ota_off_dispatched_err;
bool clip_event_ota_wifi_fence(void)
{
	k_spinlock_key_t key = k_spin_lock(&ota_off_lock);
	bool fence = ota_off_tracker_fence(&ota_off_tracker);

	k_spin_unlock(&ota_off_lock, key);
	return fence;
}

bool clip_event_ota_wifi_failed(void)
{
	k_spinlock_key_t key = k_spin_lock(&ota_off_lock);
	bool failed = ota_off_tracker_failed(&ota_off_tracker);

	k_spin_unlock(&ota_off_lock, key);
	return failed;
}

static void ota_wifi_off_work_handler(struct k_work *work);

static void ota_off_track_ota_end(void)
{
	k_work_reschedule(&ota_wifi_off_work, K_NO_WAIT);
}

static bool ota_off_dispatch_token_active(uint32_t token)
{
	k_spinlock_key_t key = k_spin_lock(&ota_off_lock);
	bool active = token != 0U &&
		      ota_off_tracker.state == OTA_OFF_STATE_POSTED &&
		      ota_off_tracker.token == token;

	k_spin_unlock(&ota_off_lock, key);
	return active;
}

static void ota_off_dispatch_finish(uint32_t token, int rc, uint32_t gen)
{
	k_spinlock_key_t key = k_spin_lock(&ota_off_lock);

	(void)ota_off_tracker_delivery_result(&ota_off_tracker, token,
					      rc == 0, gen,
					      k_uptime_get_32());
	k_spin_unlock(&ota_off_lock, key);
}

static void ota_wifi_off_work_handler(struct k_work *work)
{
	struct ota_off_observation obs;
	enum ota_off_action action;
	k_spinlock_key_t key;
	uint32_t now = k_uptime_get_32();
	uint32_t snap_gen;
	uint8_t snap_state;
	uint32_t post_token = 0U;
	uint32_t next_delay = 0U;
	bool post_needed = false;
	bool req_done = false;
	int32_t req_rc = 0;

	ARG_UNUSED(work);

	key = k_spin_lock(&ota_off_lock);
	snap_gen = ota_off_tracker.gen;
	snap_state = ota_off_tracker.state;
	k_spin_unlock(&ota_off_lock, key);

	memset(&obs, 0, sizeof(obs));
	obs.now_ms = now;
	obs.ota_busy = clip_event_ota_in_progress() || clip_event_ota_pending();
	obs.wifi_running = wifi_is_running();
	obs.wifi_pending = wifi_on_pending();
	obs.wifi_recovering = wifi_is_recovering();
	obs.recovery_terminal = wifi_recovery_terminal();
	obs.wifi_scan_active = wifi_scan_active();
	if (snap_gen != 0U && snap_state == OTA_OFF_STATE_WAIT_OFF) {
		int wrc = wifi_wait_request_done(snap_gen, K_NO_WAIT, &req_rc);

		if (wrc == 0) {
			req_done = true;
		} else if (wrc == -ESTALE) {
			/* Evicted result: never assume success. If the radio is
			 * quiescent the tick's live top branch records DONE; while
			 * anything still runs, keep waiting instead of advancing the
			 * tracker with an unknown outcome. */
			req_done = false;
			req_rc = 0;
		} else if (wrc == -EINVAL) {
			req_done = true;
			req_rc = -EINVAL;
		}
	}
	obs.req_done = req_done;
	obs.req_rc = req_rc;

	key = k_spin_lock(&ota_off_lock);
	/* The tracker may have advanced while the observations were collected
	 * (delivery result, OTA end, new upload): re-read it under the lock and
	 * drop a stale observation instead of advancing the newer state. */
	if (ota_off_tracker.gen != snap_gen ||
	    ota_off_tracker.state != snap_state) {
		k_spin_unlock(&ota_off_lock, key);
		k_work_schedule(&ota_wifi_off_work, K_MSEC(OTA_OFF_POLL_MS));
		return;
	}
	action = ota_off_tracker_tick(&ota_off_tracker, &obs);
	if (action == OTA_OFF_ACTION_POST) {
		post_needed = true;
		post_token = ota_off_tracker.token;
	}
	next_delay = ota_off_tracker.next_delay_ms;
	k_spin_unlock(&ota_off_lock, key);

	if (post_needed) {
		int pret = post_event_async_ex(CLIP_EVENT_WIFI_OFF, false,
					       CLIP_WIFI_OFF_REASON_OTA, post_token);

		if (pret != 0) {
			key = k_spin_lock(&ota_off_lock);
			ota_off_tracker_on_post(&ota_off_tracker, false, now);
			next_delay = ota_off_tracker.next_delay_ms;
			k_spin_unlock(&ota_off_lock, key);
		}
	}

	if (action != OTA_OFF_ACTION_STOP && action != OTA_OFF_ACTION_DONE) {
		if (next_delay == 0U) {
			next_delay = OTA_OFF_POLL_MS;
		}
		k_work_schedule(&ota_wifi_off_work, K_MSEC(next_delay));
	}
}

void clip_request_shutdown(void)
{
	k_sem_give(&shutdown_sem);
}

/* BLE fast-adv restart, deferred off the main thread.
 *
 * ble_adv_restart_fast() calls bt_le_adv_stop/start — SYNCHRONOUS HCI
 * commands that round-trip to the network core. During nRF70 bring-up
 * (RPU download + coex arbitration) that round trip can stall for the
 * whole bring-up, and it used to run directly in the STATUS_SHOW
 * transition — a button press during AT+WIFI=on then parked the MAIN
 * event thread: the "buttons dead while WiFi starts" report. Deferred
 * to the system workqueue; if the stall shows up there instead, the
 * duration log below names it. */
static struct k_work adv_restart_work;

static void adv_restart_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int64_t t0 = k_uptime_get();

	ble_adv_restart_fast();

	int64_t dt = k_uptime_get() - t0;
	if (dt > 100) {
		LOG_DBG("adv restart took %lld ms (net core busy?)",
			(long long)dt);
	}
}

static void ota_progress_work_handler(struct k_work *work)
{
    if (atomic_get(&ota_in_progress) && g_img_mgmt_state.size > 0) {
        size_t offset = g_img_mgmt_state.off;
        size_t total = g_img_mgmt_state.size;
        uint8_t pct = 0;

        if (offset <= total) {
            pct = (uint8_t)((offset * 100) / total);
            display_set_ota_progress(pct);
        }

        /* Reschedule work if OTA still in progress and not complete */
        if (atomic_get(&ota_in_progress) && pct < 100) {
            k_work_schedule(&ota_progress_work, K_MSEC(OTA_PROGRESS_POLL_INTERVAL_MS));
        }
    }
}

/* ========================================================================== */
/* State                                                                       */
/* ========================================================================== */

static atomic_t g_state;
static atomic_t g_boost_refcnt;
static bool current_start_rtc;
static int current_start_transport;

/* OTA progress tracking - protected by ota_mutex (accessed from MCUmgr cb + work queue) */
static K_MUTEX_DEFINE(ota_mutex);
static size_t g_ota_total_size = 0;
static uint32_t g_ota_chunk_count = 0;

/* ========================================================================== */
/* Forward Declarations                                                         */
/* ========================================================================== */

static enum clip_event_result execute_transition(enum clip_event event,
                                                 enum clip_state from,
                                                 enum clip_state to,
                                                 const struct clip_event_item *item,
                                                 struct clip_event_result_info *info);

/* Still alive LONG after POWER_OFF_EXEC started: the shutdown hung.
 * A reboot is the WRONG recovery for a power-off intent — on devices
 * with a degraded settings file the two shutdown-time settings saves
 * legitimately take tens of seconds, and the old 8 s failsafe killed
 * those mid-flight and rebooted: the "device powers itself back on"
 * field report. Instead: blank the screen, lock input, and keep
 * retrying ship mode forever. A k_timer, NOT a work item: the system
 * workqueue may itself be part of the hang (e.g. the fg-save work
 * blocked on a mutex); the timer callback only gives a semaphore and
 * the retry loop runs on a thread of its own.
 *
 * 60 s must exceed the legitimate worst-case chain: audio stop 5 s +
 * slow-SD close 20-30 s + fg/time settings saves on a degraded file +
 * the 9 s post-ship-mode power-cut wait. */
#define SHUTDOWN_FAILSAFE_TIMEOUT_S 60
static K_SEM_DEFINE(shutdown_failsafe_sem, 0, 1);

static void shutdown_failsafe_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const struct device *regulators =
		DEVICE_DT_GET(DT_NODELABEL(npm1300_regulators));

	while (true) {
		k_sem_take(&shutdown_failsafe_sem, K_FOREVER);
		printk("shutdown hung >%d s: dark ship-mode retry\n",
		       SHUTDOWN_FAILSAFE_TIMEOUT_S);

		/* Look off and ignore all input: from here the device must
		 * appear powered down no matter how long the retries take. */
		button_shutdown_lockout();
		display_post_event(UI_EVENT_TIMEOUT);

		while (true) {
			if (device_is_ready(regulators) &&
			    regulator_parent_ship_mode(regulators) == 0) {
				/* Accepted: power cuts within ms. The 9 s
				 * wait only covers a PMIC that acked but
				 * never cut — retry anyway afterwards. */
				k_sleep(K_SECONDS(9));
			} else {
				k_sleep(K_SECONDS(2));
			}
		}
	}
}
static K_THREAD_STACK_DEFINE(shutdown_failsafe_stack, 1024);
static struct k_thread shutdown_failsafe_thread;

static void shutdown_failsafe_fn(struct k_timer *tmr)
{
	ARG_UNUSED(tmr);
	k_sem_give(&shutdown_failsafe_sem);
}
static K_TIMER_DEFINE(shutdown_failsafe, shutdown_failsafe_fn, NULL);

/* ========================================================================== */
/* Init                                                                        */
/* ========================================================================== */

/* MCUmgr DFU callback — notifies display on OTA start/progress/pending */
static enum mgmt_cb_return mcumgr_dfu_cb(uint32_t event, enum mgmt_cb_return prev_status,
                                          int32_t *rc, uint16_t *group, bool *abort_more,
                                          void *data, size_t data_size)
{
    if (event == MGMT_EVT_OP_IMG_MGMT_DFU_STARTED) {
        LOG_INF("OTA started");
        k_mutex_lock(&ota_mutex, K_FOREVER);
        /* The first zero-offset CHUNK usually reserved the upload just
         * before STARTED. Never reset an existing reservation or a
         * terminal/WAIT_OFF tracker from here. */
        if (!ota_upload_reserved) {
            k_spinlock_key_t key;
            bool allowed;

            wifi_policy_lock();
            key = k_spin_lock(&ota_off_lock);
            allowed = ota_wifi_new_upload_allowed(&ota_off_tracker,
                                                  wifi_recovery_terminal());
            if (allowed) {
                atomic_set(&ota_pending, 0);
                atomic_set(&ota_in_progress, 1);
                ota_upload_reserved = true;
                ota_upload_gen++;
                if (ota_upload_gen == 0U) {
                    ota_upload_gen = 1U;
                }
                ota_off_tracker_begin(&ota_off_tracker, k_uptime_get_32());
                wifi_scan_cancel();
            }
            k_spin_unlock(&ota_off_lock, key);
            wifi_policy_unlock();
            if (!allowed) {
                g_ota_total_size = 0;
                g_ota_chunk_count = 0;
                k_mutex_unlock(&ota_mutex);
                if (rc) {
                    *rc = MGMT_ERR_EBUSY;
                }
                return MGMT_CB_ERROR_RC;
            }
            k_work_reschedule(&ota_wifi_off_work, K_NO_WAIT);
            clip_post_event(CLIP_EVENT_OTA_START);
            /* Counters belong to the reservation: reset only when this
             * STARTED actually started a new upload (NCS sends the first
             * zero-offset CHUNK before STARTED; use the CHUNK totals). */
            g_ota_total_size = 0;
            g_ota_chunk_count = 0;
        }
        k_mutex_unlock(&ota_mutex);
        k_work_schedule(&ota_progress_work, K_MSEC(OTA_PROGRESS_POLL_INTERVAL_MS));
    } else if (event == MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK) {
        if (data && data_size >= sizeof(struct img_mgmt_upload_check)) {
            struct img_mgmt_upload_check *check = (struct img_mgmt_upload_check *)data;

            k_mutex_lock(&ota_mutex, K_FOREVER);

            /* Terminal forced-OFF failure blocks every subsequent chunk of
             * this upload (no recovery-gap uploads). */
            if (check->req &&
                ota_upload_chunk_blocked(atomic_get(&ota_in_progress) != 0,
                                         clip_event_ota_wifi_failed())) {
                k_mutex_unlock(&ota_mutex);
                if (rc) {
                    *rc = MGMT_ERR_EBUSY;
                }
                return MGMT_CB_ERROR_RC;
            }

            if (check->req) {
                size_t offset = check->req->off;
                bool in_progress = atomic_get(&ota_in_progress) != 0;
                bool zero = (offset == 0);
                bool first_zero = (zero && !ota_upload_reserved &&
                                   !in_progress);
                bool resume = (offset > 0 && !in_progress);

                /* A zero-offset CHUNK while this upload is still reserved or
                 * in progress is a second image attempt on the same
                 * reservation: reject it so a new image can never inherit
                 * the previous upload's reservation/counters. */
                if (zero && !first_zero) {
                    k_mutex_unlock(&ota_mutex);
                    if (rc) {
                        *rc = MGMT_ERR_EBUSY;
                    }
                    return MGMT_CB_ERROR_RC;
                }
                if (first_zero || resume) {
                    k_spinlock_key_t key;
                    bool allowed;

                    wifi_policy_lock();
                    key = k_spin_lock(&ota_off_lock);
                    if (first_zero) {
                        allowed = ota_wifi_new_upload_allowed(
                            &ota_off_tracker, wifi_recovery_terminal());
                    } else {
                        allowed = ota_wifi_resume_allowed(
                            &ota_off_tracker, wifi_recovery_terminal());
                    }
                    if (allowed) {
                        atomic_set(&ota_pending, 0);
                        atomic_set(&ota_in_progress, 1);
                        ota_upload_reserved = true;
                        ota_upload_gen++;
                        if (ota_upload_gen == 0U) {
                            ota_upload_gen = 1U;
                        }
                        if (first_zero) {
                            ota_off_tracker_begin(&ota_off_tracker,
                                                  k_uptime_get_32());
                        }
                        /* Both a new upload and a non-zero resume preempt
                         * an active scan. */
                        wifi_scan_cancel();
                    }
                    k_spin_unlock(&ota_off_lock, key);
                    wifi_policy_unlock();
                    if (!allowed) {
                        k_mutex_unlock(&ota_mutex);
                        if (rc) {
                            *rc = MGMT_ERR_EBUSY;
                        }
                        return MGMT_CB_ERROR_RC;
                    }
                    if (first_zero) {
                        /* A new upload starts from clean counters. */
                        g_ota_total_size = 0;
                        g_ota_chunk_count = 0;
                        k_work_reschedule(&ota_wifi_off_work, K_NO_WAIT);
                        clip_post_event(CLIP_EVENT_OTA_START);
                    } else {
                        LOG_INF("OTA resumed at offset %zu", offset);
                    }
                    k_work_schedule(&ota_progress_work,
                                    K_MSEC(OTA_PROGRESS_POLL_INTERVAL_MS));
                    k_work_reschedule(&ota_wifi_off_work, K_NO_WAIT);
                }
            }

            if (check->action && g_ota_total_size == 0) {
                unsigned long long action_size = check->action->size;
                if (action_size > 0) {
                    g_ota_total_size = (size_t)action_size;
                    LOG_INF("OTA size: %zu", g_ota_total_size);
                }
            }

            if (check->req) {
                size_t offset = check->req->off;
                size_t req_size = check->req->size;

                LOG_DBG("req: off=%zu, size=%zu", offset, req_size);

                if (g_ota_total_size == 0 && req_size > 0 && req_size != SIZE_MAX) {
                    g_ota_total_size = req_size;
                    LOG_INF("OTA size(req): %zu", g_ota_total_size);
                }

                if (g_ota_total_size > 0 && offset <= g_ota_total_size) {
                    uint8_t pct = (uint8_t)((offset * 100) / g_ota_total_size);
                    LOG_DBG("OTA progress: %u%% (offset=%zu/%zu)",
                            pct, offset, g_ota_total_size);
                    k_mutex_unlock(&ota_mutex);
                    display_set_ota_progress(pct);
                    k_mutex_lock(&ota_mutex, K_FOREVER);
                }
            }

            g_ota_chunk_count++;
            if (g_ota_total_size == 0 && g_ota_chunk_count > 1) {
                uint8_t pct = (g_ota_chunk_count % 90);
                k_mutex_unlock(&ota_mutex);
                display_set_ota_progress(pct);
                LOG_DBG("OTA fallback progress: %u%% (chunk %u)",
                        pct, g_ota_chunk_count);
                k_mutex_lock(&ota_mutex, K_FOREVER);
            }
            k_mutex_unlock(&ota_mutex);
        } else {
            LOG_DBG("DFU: invalid data ptr");
        }
    } else if (event == MGMT_EVT_OP_IMG_MGMT_DFU_PENDING) {
        k_mutex_lock(&ota_mutex, K_FOREVER);
        LOG_INF("OTA done, pending reboot (%u chunks)",
                g_ota_chunk_count);
        g_ota_total_size = 0;
        g_ota_chunk_count = 0;
        ota_upload_reserved = false;
        k_mutex_unlock(&ota_mutex);
        wifi_policy_lock();
        atomic_clear(&ota_in_progress);
        atomic_set(&ota_pending, 1);
        wifi_policy_unlock();
        k_work_reschedule(&ota_wifi_off_work, K_NO_WAIT);
        k_work_cancel_delayable(&ota_progress_work);
        display_set_ota_progress(100);
    } else if (event == MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED) {
        k_mutex_lock(&ota_mutex, K_FOREVER);
        LOG_INF("OTA stopped/cancelled (%u chunks)", g_ota_chunk_count);
        g_ota_total_size = 0;
        g_ota_chunk_count = 0;
        ota_upload_reserved = false;
        k_mutex_unlock(&ota_mutex);
        wifi_policy_lock();
        atomic_clear(&ota_in_progress);
        atomic_set(&ota_pending, 0);
        wifi_policy_unlock();
        ota_off_track_ota_end();
        k_work_cancel_delayable(&ota_progress_work);
        clip_post_event(CLIP_EVENT_OTA_DONE);
    }

    return MGMT_CB_OK;
}

void clip_event_ota_cancel(void)
{
    bool was_in_progress;

    /* Same lock order as the mcumgr callbacks: ota_mutex -> policy lock. */
    k_mutex_lock(&ota_mutex, K_FOREVER);
    wifi_policy_lock();
    was_in_progress = atomic_get(&ota_in_progress) != 0;
    if (was_in_progress) {
        atomic_clear(&ota_in_progress);
        atomic_set(&ota_pending, 0);
        ota_upload_reserved = false;
        g_ota_total_size = 0;
        g_ota_chunk_count = 0;
    }
    wifi_policy_unlock();
    k_mutex_unlock(&ota_mutex);
    if (was_in_progress) {
        LOG_INF("OTA cancelled (BLE disconnect)");
        ota_off_track_ota_end();
        k_work_cancel_delayable(&ota_progress_work);
        clip_post_event(CLIP_EVENT_OTA_DONE);
    }
}

static struct mgmt_callback mcumgr_dfu_cb_started;
static struct mgmt_callback mcumgr_dfu_cb_chunk;
static struct mgmt_callback mcumgr_dfu_cb_pending;
static struct mgmt_callback mcumgr_dfu_cb_stopped;

/* ========================================================================== */
/* SD Idle Power-Off (Work Queue)                                             */
/* ========================================================================== */

#define SD_IDLE_POWEROFF_DELAY_MS  K_MSEC(CONFIG_CLIP_SD_IDLE_DELAY_MS)
static struct k_work_delayable sd_idle_poweroff_work;

/* Deferred fuel-gauge state save at the power-off level (so a 7 s PMIC hard
 * reset that bypasses POWER_OFF_EXEC doesn't lose the SoC). Runs on the system
 * workqueue so it can't block the main event thread / the 3 s power-off flow. */
static struct k_work fg_save_work;
static void fg_save_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	battery_save_fg_state();
}

/*
 * True only when genuinely idle: IDLE state, no recording/transfer/OTA,
 * USB not exposing the SD (MSC), FS log backend off, no file mid-write,
 * and the SD rail is currently up (something to power off).
 */
/* Registered with storage as the busy callback: returns true (busy) if the SD
 * must NOT be idle-powered-off. Evaluated under sd_lifecycle_mutex by
 * storage_idle_poweroff(), closing the TOCTOU with the unlocked tick. */
static bool clip_sd_busy(void)
{
    if ((enum clip_state)atomic_get(&g_state) != CLIP_STATE_IDLE) {
        return true;
    }
    if (transfer_is_active() || audio_is_recording() || ota_in_progress) {
        return true;
    }
    if (usb_cdc_is_enabled()) {
        return true;   /* USB MSC exposes the SD — don't pull the rail */
    }
    if (clip_log_fs_active()) {
        return true;   /* logs write to SD */
    }
    return false;
}

static void sd_idle_poweroff_work_handler(struct k_work *work)
{
    /* storage_idle_poweroff() checks writing_file + the busy callback UNDER
     * the lock, so no TOCTOU with a recording/transfer starting mid-check. */
    (void)storage_idle_poweroff();
    /* Keep re-arming so we re-evaluate each interval (no-op once powered off) */
    k_work_schedule(&sd_idle_poweroff_work, SD_IDLE_POWEROFF_DELAY_MS);
}

void clip_storage_activity_notify(void)
{
    /* Any SD access re-arms the idle timer */
    k_work_reschedule(&sd_idle_poweroff_work, SD_IDLE_POWEROFF_DELAY_MS);
}

int clip_event_init(void)
{
    atomic_set(&g_state, CLIP_STATE_IDLE);
    k_sem_init(&event_notify_sem, 0, 1);

    k_work_init_delayable(&ota_progress_work, ota_progress_work_handler);
    k_work_init_delayable(&ota_wifi_off_work, ota_wifi_off_work_handler);
    k_work_init(&adv_restart_work, adv_restart_work_fn);
    k_work_init_delayable(&sd_idle_poweroff_work, sd_idle_poweroff_work_handler);
    k_thread_create(&shutdown_thread_data, shutdown_thread_stack,
                    K_THREAD_STACK_SIZEOF(shutdown_thread_stack),
                    (k_thread_entry_t)shutdown_thread_fn,
                    NULL, NULL, NULL,
                    K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
    k_thread_name_set(&shutdown_thread_data, "shutdown");

    k_thread_create(&shutdown_failsafe_thread, shutdown_failsafe_stack,
                    K_THREAD_STACK_SIZEOF(shutdown_failsafe_stack),
                    shutdown_failsafe_thread_fn,
                    NULL, NULL, NULL,
                    K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
    k_thread_name_set(&shutdown_failsafe_thread, "shut_failsafe");

    k_work_init(&fg_save_work, fg_save_work_handler);
    storage_set_activity_cb(clip_storage_activity_notify);
    storage_set_busy_cb(clip_sd_busy);
    k_work_schedule(&sd_idle_poweroff_work, SD_IDLE_POWEROFF_DELAY_MS);

    mcumgr_dfu_cb_started.callback = mcumgr_dfu_cb;
    mcumgr_dfu_cb_started.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED;
    mgmt_callback_register(&mcumgr_dfu_cb_started);

    mcumgr_dfu_cb_chunk.callback = mcumgr_dfu_cb;
    mcumgr_dfu_cb_chunk.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK;
    mgmt_callback_register(&mcumgr_dfu_cb_chunk);

    mcumgr_dfu_cb_pending.callback = mcumgr_dfu_cb;
    mcumgr_dfu_cb_pending.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_PENDING;
    mgmt_callback_register(&mcumgr_dfu_cb_pending);

    mcumgr_dfu_cb_stopped.callback = mcumgr_dfu_cb;
    mcumgr_dfu_cb_stopped.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED;
    mgmt_callback_register(&mcumgr_dfu_cb_stopped);

    return 0;
}

/* ========================================================================== */
/* CPU Boost (reference counted)                                                */
/* ========================================================================== */

void clip_cpu_boost_acquire(void)
{
    int ref = atomic_inc(&g_boost_refcnt);
    if (ref == 0) {
#ifdef CLOCK_FEATURE_HFCLK_DIVIDE_PRESENT
        nrfx_clock_divider_set(NRF_CLOCK_DOMAIN_HFCLK, NRF_CLOCK_HFCLK_DIV_1);
        /* Wait for HFCLK divider to stabilize */
        k_busy_wait(20);
        LOG_INF("CPU boost ON (128MHz)");
#endif
    }
}

void clip_cpu_boost_release(void)
{
    int ref = atomic_dec(&g_boost_refcnt);
    if (ref == 1) {
#ifdef CLOCK_FEATURE_HFCLK_DIVIDE_PRESENT
        nrfx_clock_divider_set(NRF_CLOCK_DOMAIN_HFCLK, NRF_CLOCK_HFCLK_DIV_2);
        /* Wait for HFCLK divider to stabilize */
        k_busy_wait(20);
        LOG_INF("CPU boost OFF (64MHz)");
#endif
    }
}

enum clip_state clip_event_get_state(void)
{
    return (enum clip_state)atomic_get(&g_state);
}

/* ========================================================================== */
/* Event Submission                                                            */
/* ========================================================================== */

static int post_event_async_ex(enum clip_event event, bool start_rtc,
                               uint8_t off_reason, uint32_t wifi_gen)
{
    struct clip_event_item item = {
        .event = event,
        .start_rtc = start_rtc,
        .start_transport = TRANSPORT_TYPE_BLE,
        .wifi_off_reason = off_reason,
        .wifi_gen = wifi_gen,
    };

    int ret = k_msgq_put(&clip_ev_msgq, &item, K_NO_WAIT);
    if (ret != 0) {
        LOG_WRN("Event queue full, dropping event %d", event);
        return ret;
    }

    k_sem_give(&event_notify_sem);
    return 0;
}

int clip_post_wifi_on_auto(uint32_t window_gen)
{
    struct clip_event_item item = {
        .event = CLIP_EVENT_WIFI_ON,
        .wifi_on_auto = true,
        .start_transport = TRANSPORT_TYPE_BLE,
        .wifi_off_reason = CLIP_WIFI_OFF_REASON_USER,
        .wifi_gen = window_gen,
    };

    int ret = k_msgq_put(&clip_ev_msgq, &item, K_NO_WAIT);
    if (ret != 0) {
        LOG_WRN("Event queue full, dropping auto WIFI_ON");
        return ret;
    }
    k_sem_give(&event_notify_sem);
    return 0;
}

int clip_post_wifi_off_revert(uint32_t failed_gen)
{
    return post_event_async_ex(CLIP_EVENT_WIFI_OFF, false,
                               CLIP_WIFI_OFF_REASON_REVERT, failed_gen);
}

static int post_event_async(enum clip_event event, bool start_rtc)
{
    return post_event_async_ex(event, start_rtc, CLIP_WIFI_OFF_REASON_USER, 0U);
}

static int post_event_sync_reason(enum clip_event event, bool start_rtc,
                                  int start_transport, uint8_t reason,
                                  uint32_t gen,
                                  struct clip_event_result_info *info)
{
    struct k_sem sem;
    k_sem_init(&sem, 0, 1);

    struct clip_event_item item = {
        .event = event,
        .start_rtc = start_rtc,
        .start_transport = start_transport,
        .wifi_off_reason = reason,
        .wifi_gen = gen,
        .done_sem = &sem,
        .result = info,
    };

    int ret = k_msgq_put(&clip_ev_msgq, &item, K_NO_WAIT);
    if (ret != 0) {
        if (info) {
            info->result = CLIP_EVENT_BUSY;
            info->error_code = ret;
            info->wifi_gen = 0U;
        }
        return ret;
    }

    k_sem_give(&event_notify_sem);
    k_sem_take(&sem, K_FOREVER);
    return 0;
}

static int post_event_sync(enum clip_event event, bool start_rtc,
                           int start_transport,
                           struct clip_event_result_info *info)
{
    return post_event_sync_reason(event, start_rtc, start_transport,
                                  CLIP_WIFI_OFF_REASON_USER, 0U, info);
}

int clip_post_event_sync_reason(enum clip_event event, uint8_t reason,
                                uint32_t gen,
                                struct clip_event_result_info *info)
{
    return post_event_sync_reason(event, false, TRANSPORT_TYPE_BLE, reason,
                                  gen, info);
}

int clip_post_event(enum clip_event event)
{
    return post_event_async(event, false);
}

int clip_post_start_event(bool rtc)
{
    return post_event_async(CLIP_EVENT_START, rtc);
}

int clip_post_stop_for(uint32_t rtc_gen)
{
    return post_event_async_ex(CLIP_EVENT_STOP, false,
                               CLIP_WIFI_OFF_REASON_USER, rtc_gen);
}

int clip_post_event_sync(enum clip_event event,
                         struct clip_event_result_info *info)
{
    return post_event_sync(event, false, TRANSPORT_TYPE_BLE, info);
}

int clip_post_start_event_sync(bool rtc, int transport_type,
                               struct clip_event_result_info *info)
{
    return post_event_sync(CLIP_EVENT_START, rtc, transport_type, info);
}

/* ========================================================================== */
/* Event Processing — called from main thread                                   */
/* ========================================================================== */

void clip_event_wait(k_timeout_t timeout)
{
    k_sem_take(&event_notify_sem, timeout);
}

void clip_event_process(void)
{
    struct clip_event_item item;

    while (k_msgq_get(&clip_ev_msgq, &item, K_NO_WAIT) == 0) {
        enum clip_state current = (enum clip_state)atomic_get(&g_state);

        if (item.result) {
            item.result->result = CLIP_EVENT_ERROR;
            item.result->error_code = 0;
            item.result->wifi_gen = 0U;
        }

        /* Shutdown in progress: refuse new work (see shutdown_active).
         * Drop the event — a queued START replayed after recovery would
         * be stale — and hand sync callers CLIP_EVENT_BUSY. */
        if (atomic_get(&shutdown_active) &&
            item.event != CLIP_EVENT_WIFI_OFF) {
            LOG_INF("shutdown active, refusing event %d", item.event);
            if (item.result) {
                item.result->result = CLIP_EVENT_BUSY;
            }
            goto notify;
        }

        if (item.event >= CLIP_EVENT_COUNT) {
            LOG_DBG("Invalid event: %d", item.event);
            goto notify;
        }

        /* OTA-tagged forced OFF: bypass the transition table (reachable from
         * ANY state, IDLE/recovery included), cancel pending ONs/STA
         * reconnects/scans, and report the REAL request generation / result
         * back to the tracker so a terminal failure can fence the upload. */
        if (item.event == CLIP_EVENT_WIFI_OFF &&
            item.wifi_off_reason == CLIP_WIFI_OFF_REASON_OTA) {
            uint32_t token = item.wifi_gen;
            bool token_active = ota_off_dispatch_token_active(token);
            bool ota_busy = clip_event_ota_in_progress() ||
                            clip_event_ota_pending();
            bool running = wifi_is_running();
            bool pending = wifi_on_pending();
            enum ota_wifi_off_dispatch act =
                ota_wifi_off_dispatch_action(
                    ota_busy, current == CLIP_STATE_WIFI_SYNC,
                    running, pending);

            if (!token_active) {
                /* Duplicate/stale delivery: never enqueue or tear down a
                 * newer session; only converge an empty WIFI_SYNC state. */
                if (act == OTA_OFF_DISPATCH_CONVERGE) {
                    atomic_set(&g_state, CLIP_STATE_IDLE);
                }
                if (item.result) {
                    item.result->result = CLIP_EVENT_OK;
                }
                goto notify;
            }
            if (act == OTA_OFF_DISPATCH_DROP) {
                if (item.result) {
                    item.result->result = CLIP_EVENT_OK;
                }
                goto notify;
            }
            if (act == OTA_OFF_DISPATCH_CONVERGE) {
                atomic_set(&g_state, CLIP_STATE_IDLE);
                ota_off_dispatch_finish(token, 0, 0U);
                if (item.result) {
                    item.result->result = CLIP_EVENT_OK;
                }
                goto notify;
            }
            /* OTA active: force OFF. */
            {
                enum clip_event_result r = CLIP_EVENT_OK;
                bool to_idle = current == CLIP_STATE_WIFI_SYNC;

                ota_off_dispatched_gen = 0U;
                ota_off_dispatched_err = 0;
                r = execute_transition(CLIP_EVENT_WIFI_OFF, current,
                                       to_idle ? CLIP_STATE_IDLE : current,
                                       &item, item.result);
                if (r == CLIP_EVENT_OK && to_idle) {
                    atomic_set(&g_state, (atomic_val_t)CLIP_STATE_IDLE);
                }
                ota_off_dispatch_finish(
                    token,
                    r == CLIP_EVENT_OK ? 0 :
                        (ota_off_dispatched_err ? ota_off_dispatched_err :
                                                  -EIO),
                    r == CLIP_EVENT_OK ? ota_off_dispatched_gen : 0U);
                if (item.result) {
                    item.result->result = r;
                }
                goto notify;
            }
        }

        /* A late RTC timeout/disconnect STOP carries the RTC session
         * generation it belongs to: never stop a newer recording. */
        if (item.event == CLIP_EVENT_STOP && item.wifi_gen != 0U &&
            (!g_current_session_rtc ||
             item.wifi_gen != rtc_stream_generation())) {
            LOG_DBG("stale RTC STOP dropped (gen=%u)",
                    (unsigned)item.wifi_gen);
            if (item.result) {
                item.result->result = CLIP_EVENT_OK;
            }
            goto notify;
        }

        /* The START mode and transport are carried by this queue item, so
         * concurrent producers cannot redirect one another's request. */
        current_start_rtc = item.event == CLIP_EVENT_START && item.start_rtc;
        current_start_transport = item.start_transport;

        /* Special case: stored recording blocked while WiFi active (AP or STA).
         * RTC live streaming IS allowed beside WiFi (audio_start_rtc bypasses
         * SpeexDSP while WiFi is up, so normal Opus fits: ~18 KB free beside AP,
         * ~33 KB beside STA). */
#ifdef CONFIG_CLIP_STA_RECORDING
        bool sta_up = wifi_is_sta_mode() && wifi_is_operational();
#else
        bool sta_up = false;
#endif

        if (current == CLIP_STATE_WIFI_SYNC && item.event == CLIP_EVENT_START &&
            !sta_up && !current_start_rtc) {
            LOG_INF("Recording blocked: WiFi active");
            haptic_play_pattern(HAPTIC_ALERT);
            display_post_event(UI_EVENT_WIFI_BLOCKED);
            if (item.result) {
                item.result->result = CLIP_EVENT_INVALID;
            }
            goto notify;
        }

		/* Special case: recording blocked while USB MSC active. RTC is
		 * exempt: it streams over BLE and never touches the SD, so it
		 * cannot conflict with MSC's exclusive SD access. */
		if (usb_cdc_is_enabled() && item.event == CLIP_EVENT_START &&
		    !current_start_rtc) {
            LOG_INF("Recording blocked: USB MSC active");
            haptic_play_pattern(HAPTIC_ALERT);
            display_post_event(UI_EVENT_USB_BLOCKED);
            if (item.result) {
                item.result->result = CLIP_EVENT_INVALID;
            }
            goto notify;
        }

        /* Special case: no recording while a data reset is wiping the card
         * and the settings. AT+PAIR=reset runs it in the background for
         * ~10 s, and the button still started recordings in that window —
         * the format then pulled the card from under the microphone. */
        if (clip_data_reset_pending() && item.event == CLIP_EVENT_START) {
            LOG_DBG("Recording blocked: data reset in progress");
            if (item.result) {
                item.result->result = CLIP_EVENT_INVALID;
            }
            goto notify;
        }

        bool udp_rtc_off = (item.event == CLIP_EVENT_WIFI_OFF &&
                            current == CLIP_STATE_RECORDING &&
                            rtc_stream_session_active() &&
                            rtc_stream_transport_type() ==
                                TRANSPORT_TYPE_UDP);

        /* A user/revert/reset OFF when the top-level state is not WIFI_SYNC
         * but the radio is still running/recovering (e.g. IDLE + recovery,
         * or a reconnect) must still reach the worker. A UDP RTC stream on a
         * RECORDING state takes the normal path so the state becomes IDLE. */
        if (item.event == CLIP_EVENT_WIFI_OFF &&
            current != CLIP_STATE_WIFI_SYNC && !udp_rtc_off &&
            (wifi_is_running() || wifi_on_pending())) {
            enum clip_event_result r =
                execute_transition(item.event, current, current, &item,
                                   item.result);
            if (item.result) {
                item.result->result = r;
            }
            goto notify;
        }
        if (item.event == CLIP_EVENT_WIFI_OFF &&
            (item.wifi_off_reason == CLIP_WIFI_OFF_REASON_USER ||
             item.wifi_off_reason == CLIP_WIFI_OFF_REASON_RESET) &&
            current != CLIP_STATE_WIFI_SYNC && !udp_rtc_off &&
            wifi_radio_idle_off_allowed(wifi_is_running(),
                                        wifi_on_pending())) {
            /* Idempotent OFF while the radio is already off and idle. */
            if (item.result) {
                item.result->result = CLIP_EVENT_OK;
            }
            goto notify;
        }

        uint8_t next = transition_table[current][item.event];

        if (next == TRANS_INVALID && (sta_up || current_start_rtc)) {
            if (current == CLIP_STATE_WIFI_SYNC && item.event == CLIP_EVENT_START) {
                /* RTC stream (or STA recording) while WiFi stays up */
                next = CLIP_STATE_RECORDING;
            }
        }
        if (next == TRANS_INVALID && current == CLIP_STATE_RECORDING &&
            item.event == CLIP_EVENT_WIFI_OFF &&
            (sta_up || wifi_is_running() || wifi_on_pending())) {
            /* WiFi going down while an RTC stream is running: a UDP stream
             * ends with its WiFi link (back to IDLE); a BLE stream or STA
             * recording stays in RECORDING. */
            if (rtc_stream_session_active() &&
                rtc_stream_transport_type() == TRANSPORT_TYPE_UDP) {
                next = CLIP_STATE_IDLE;
            } else {
                next = TRANS_SAME;
            }
        }
        /* When stopping a recording/RTC stream that ran beside WiFi, return
         * to WIFI_SYNC so AT+WIFI=off / AT+WSTA=off keep working cleanly. */
        if (item.event == CLIP_EVENT_STOP && next == CLIP_STATE_IDLE &&
            (wifi_is_running() || wifi_on_pending())) {
            next = CLIP_STATE_WIFI_SYNC;
        }
        if (next == TRANS_INVALID) {
            LOG_WRN("Invalid transition: state=%d event=%d", current, item.event);
            if (item.event == CLIP_EVENT_WIFI_ON) {
                /* Only the event's own auto reservation gen may be aborted;
                 * a non-auto invalid event (gen 0) or an old queued auto
                 * event must not clear a newer pending reservation. */
                udp_push_window_abort_gen(item.wifi_gen);
            }
            if (item.result) {
                item.result->result = CLIP_EVENT_INVALID;
            }
            goto notify;
        }

        enum clip_state new_state = (next == TRANS_SAME) ? current
                                                         : (enum clip_state)next;

        enum clip_event_result result = execute_transition(item.event, current, new_state,
                                                           &item, item.result);

        if (result == CLIP_EVENT_OK && next != TRANS_SAME) {
            /* Sanity check: warn if state leaves RECORDING while audio active */
            if (current == CLIP_STATE_RECORDING && audio_is_recording()) {
                LOG_WRN("leave REC (%d->%d) audio active",
                         current, new_state);
            }
            atomic_set(&g_state, (atomic_val_t)new_state);
        }

        if (item.result) {
            item.result->result = result;
        }

notify:
        if (item.done_sem) {
            k_sem_give(item.done_sem);
        }
    }
}


/* ========================================================================== */
/* Dedicated shutdown thread                                                    */
/* ========================================================================== */

static void shutdown_thread_fn(void)
{
    int err;

    while (true) {
        k_sem_take(&shutdown_sem, K_FOREVER);

        /* Gate the dispatcher for the whole sequence (see shutdown_active
         * above): everything below runs outside its serialization. */
        atomic_set(&shutdown_active, 1);

        /* Failsafe armed FIRST: everything below is best-effort. If ship
         * mode has not killed us within 8 s, force a clean reboot. */
        k_timer_start(&shutdown_failsafe,
                        K_SECONDS(SHUTDOWN_FAILSAFE_TIMEOUT_S), K_NO_WAIT);

        /* Ignore all button input from here on. */
        button_shutdown_lockout();

        /* Confirmation buzz plays on the haptic thread WHILE we clean up. */
        haptic_play_pattern(HAPTIC_DOUBLE);
        int64_t power_cut_earliest = k_uptime_get() + 800;

        /* Stop recording first — file integrity is the one thing worth
         * waiting for. */
        if (audio_is_recording()) {
            LOG_INF("Stopping recording before power off");
            int stop_rc = audio_stop_recording();
            if (stop_rc != 0) {
                LOG_WRN("audio_stop %d (slow SD) grace", stop_rc);
                k_sleep(K_MSEC(500));
            }
        }

        /* Signal the transfer to stop (flag only). */
        if (transfer_is_active()) {
            LOG_DBG("Cancelling transfer before power off");
            transfer_cancel();
        }

        const struct device *regulators =
            DEVICE_DT_GET(DT_NODELABEL(npm1300_regulators));

        if (device_is_ready(regulators) &&
            battery_fg_state_age_ms() > 60000) {
            battery_save_fg_state();
        }

        /* A setter answers before its write: do not lose it. Then persist
         * the current clock so a same-day reboot restores from power-off
         * time, not from the last recording stop (the overnight gap itself
         * is still unknowable — no RTC). */
        config_flush();
        config_sync_time();

        int64_t left = power_cut_earliest - k_uptime_get();
        if (left > 0) {
            k_sleep(K_MSEC(left));
        }

        /* Feedback window is over: blank the screen. Everything below can
         * legitimately take tens of seconds (slow SD close, degraded
         * settings saves) — the device must look off while it finishes,
         * not sit frozen on the power-off page. */
        display_post_event(UI_EVENT_TIMEOUT);

        if (device_is_ready(regulators)) {
            for (int i = 0; i < 3; i++) {
                err = regulator_parent_ship_mode(regulators);
                if (err == 0) {
                    k_sleep(K_SECONDS(9));
                    err = -ETIMEDOUT;
                    break;
                }
                LOG_WRN("ship mode try %d failed: %d", i + 1, err);
                k_sleep(K_MSEC(100));
            }
        } else {
            err = -ENODEV;
        }

        /* Still alive: ship mode could not be entered. Recover. */
        LOG_ERR("poweroff failed %d", err);
        k_timer_stop(&shutdown_failsafe);

        /* The dispatcher was gated and this thread may have force-stopped
         * audio while the machine still said RECORDING/PAUSED. A STOP
         * through the dispatcher would be INVALID (audio is no longer
         * recording), wedging the machine in a phantom RECORDING state
         * where START/STATUS are table-invalid — re-sync by hand. */
        enum clip_state now = (enum clip_state)atomic_get(&g_state);
        if (now == CLIP_STATE_RECORDING || now == CLIP_STATE_PAUSED) {
            display_set_recording(false, false);
            ble_notify_state_change("IDLE", audio_get_session_id(), -1);
            atomic_set(&g_state, CLIP_STATE_IDLE);
        }

        /* Drop anything queued while gated (a replayed START would be
         * stale), then re-open the dispatcher and the UI. */
        k_msgq_purge(&clip_ev_msgq);
        /* A WIFI_SYNC committed optimistically may have lost its revert
         * to the purge (or the gate). Re-post WIFI_OFF — the handler
         * sorts out pending/running and either tears a real AP down or
         * just commits IDLE. */
        if ((enum clip_state)atomic_get(&g_state) == CLIP_STATE_WIFI_SYNC) {
            clip_post_event(CLIP_EVENT_WIFI_OFF);
        }
        atomic_clear(&shutdown_active);
        button_shutdown_unlock();
        display_post_event(UI_EVENT_STATUS_SHOW);
        ble_notify_event("poweroff", "failed");
    }
}

/* ========================================================================== */
/* Transition Actions — single place for all side effects                     */
/* ========================================================================== */

static enum clip_event_result execute_transition(enum clip_event event,
                                                 enum clip_state from,
                                                 enum clip_state to,
                                                 const struct clip_event_item *item,
                                                 struct clip_event_result_info *info)
{
    struct clip_context *c = clip_get_context();
    int err;

    switch (event) {
    case CLIP_EVENT_START:
    {
        struct clip_context *ctx = clip_get_context();

        /* Critical-battery lockout: a graceful STOP already ran at 3%;
         * refuse new recordings until charging/recovery (VBUS exempts —
         * external power feeds the system). */
        if (!battery_recording_allowed()) {
            LOG_DBG("START refused: battery critical");
            display_post_error("Cannot Record", "Battery Low");
            return CLIP_EVENT_ERROR;
        }

        if (current_start_rtc) {
            /* RTC session: pipeline only — no SD session, works on a full
             * card, over BLE or Wi-Fi UDP. */
            if (current_start_transport == TRANSPORT_TYPE_UDP) {
                if (!wifi_is_operational() || !transport_udp_is_active()) {
                    LOG_DBG("RTC refused: UDP transport not active");
                    return CLIP_EVENT_INVALID;
                }
            } else {
                if (!ble_is_connected() || !ble_is_file_data_notify_enabled()) {
                    LOG_DBG("RTC refused: BLE link or data notify not ready");
                    return CLIP_EVENT_INVALID;
                }
                /* Ask for tight connection parameters only when WiFi is off:
                 * beside WiFi, BLE must stay on ble_set_wifi_busy()'s timing. */
                if (!wifi_ap_is_running()) {
                    ble_request_rtc_conn_params(true);
                }
            }

            err = audio_start_rtc();
            if (err) {
                if (err == -EBUSY) {
                    return CLIP_EVENT_BUSY;
                }
                display_post_error("Cannot Record", "Try Again");
                return CLIP_EVENT_ERROR;
            }

            rtc_stream_session_begin(audio_get_session_id(), current_start_transport);
            g_current_session_rtc = true;
            display_post_event(UI_EVENT_REC_START);
            display_set_recording(true, !wifi_is_operational() && c->config.mode == MODE_ENHANCED);
            ble_notify_state_change("STREAMING", audio_get_session_id(), -1);
            return CLIP_EVENT_OK;
        }

        /* SD may be idle-powered-off — bring it up before recording writes */
        err = storage_ensure_mounted();
        if (err) {
            display_post_error("Cannot Record", "SD Card Error");
            return CLIP_EVENT_ERROR;
        }

        /* Refuse recording if storage is (near) full */
        struct storage_stats st;
        storage_get_stats(&st);   /* refresh free/total */
        if (storage_is_full()) {
            LOG_DBG("Storage full, refusing recording");
            display_post_error("Cannot Record", "Storage Full");
            ble_notify_event("storage", "full");
            return CLIP_EVENT_ERROR;
        }

        err = audio_start_recording(AUDIO_MODE_MERGE);
        if (err) {
            if (err == -EBUSY) {
                return CLIP_EVENT_BUSY;
            }
            display_post_error("Cannot Record", "Try Again");
            return CLIP_EVENT_ERROR;
        }
        g_current_session_rtc = false;
        display_post_event(UI_EVENT_REC_START);
        display_set_recording(true, c->config.mode == MODE_ENHANCED);
        ble_notify_state_change("RECORDING", audio_get_session_id(), -1);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_STOP:
    {
        /* Do NOT gate on audio_is_recording(): during the recording-START
         * window (id minted + sem given, but the audio thread is still
         * inside its multi-second init — recording_active flips only at
         * the very END), that gate silently swallowed the user's STOP —
         * no log, no buzz, no state change — and the machine sat in
         * RECORDING while the pipeline was wedged in session create.
         * audio_stop_recording() itself handles the not-yet-active case
         * (sets stop_requested so the audio thread skips the pending
         * start). The transition table already confines STOP to
         * RECORDING/PAUSED states. */
        /* Read start_pending first. The audio thread clears it only after
         * it has set recording_active, so there is no instant at which
         * both read false while a start is still in flight — and this gate
         * must never commit IDLE for a start that is still initialising:
         * that left the microphone recording behind an IDLE display. */
        if (!audio_start_pending() && !audio_is_recording()) {
            /* The machine says RECORDING but nothing is recording and no
             * start is pending: the audio thread failed to start (it posts
             * this event itself) or already stopped. Refusing here wedged
             * START and STOP until reboot; commit target state instead. */
            LOG_WRN("STOP with nothing recording (state %d) - resync to %s",
                    (int)(enum clip_state)atomic_get(&g_state),
                    clip_state_to_string(to));
            display_set_recording(false, false);
            ble_notify_state_change(clip_state_to_string(to), audio_get_session_id(), -1);
            return CLIP_EVENT_OK;
        }

        bool was_rtc = g_current_session_rtc || rtc_stream_session_active();
        g_current_session_rtc = false;

        /* Feedback FIRST: haptic (non-blocking, own thread) + UI flags post
         * instantly at the button threshold, BEFORE the SD-bound file flush
         * below — which can take hundreds of ms when a transfer is reading
         * the card. The stop itself completes right after. */
        haptic_play_pattern(HAPTIC_DOUBLE);  /* stop = 2 buzzes (button or AT) */
        if (!was_rtc) {
            display_mark_untransferred();
        }
        display_post_event(UI_EVENT_REC_STOP);
        display_set_recording(false, false);

        err = audio_stop_recording();
        if (err == -ETIMEDOUT) {
            /* Stop was requested but the audio thread is slow to flush/close
             * the file (SD busy, e.g. a concurrent transfer reading the card).
             * The stop IS committed and completes asynchronously — commit IDLE
             * now so the state machine never deadlocks in RECORDING (which
             * would drop the IDLE notification and make the host flood STOP).
             * The recording tail may be cut, which is acceptable. */
            LOG_WRN("stop slow (SD busy), IDLE async");
        } else if (err) {
            return CLIP_EVENT_ERROR;
        }

        /* RTC teardown: STREAM_END first (if the stream is up), then state.
         * No-op when STOP was posted by rtc_stream itself (timeout / BLE
         * disconnect already ended the session). (Haptic/UI feedback for
         * the stop already fired in the Feedback-FIRST block above.) */
        if (rtc_stream_session_active()) {
            rtc_stream_stop(RTC_END_REASON_STOPPED);
            rtc_stream_session_end();
        }

        {
            struct audio_stats stats;
            int dur = -1;

            if (audio_get_stats(&stats) == 0) {
                dur = (int)(stats.recording_time_ms / 1000U);
            }
            ble_notify_state_change(clip_state_to_string(to), audio_get_session_id(), dur);
        }

        /* Unattended sync: now that the card is closed, join the router
         * and let the server pull (no-op unless AT+UDP=auto,1; skip for RTC
         * since nothing was written to SD). */
        if (!was_rtc) {
            udp_push_auto_kick();
        }

        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_PAUSE:
    {
        if (!audio_is_recording()) {
            return CLIP_EVENT_INVALID;
        }

        err = audio_pause_recording();
        if (err) {
            return CLIP_EVENT_ERROR;
        }
        display_post_event(UI_EVENT_REC_PAUSE);
        /* The microphones stay on until the audio thread has closed the file
         * (up to about 100 ms): the motor must not be the last thing
         * recorded, so it runs only once they are off. */
        for (int i = 0; i < 15 && !audio_is_paused(); i++) {
            k_msleep(20);
        }
        haptic_play_pattern(HAPTIC_SHORT);
        ble_notify_state_change("PAUSED", audio_get_session_id(), -1);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_RESUME:
    {
        /* Buzz first: the audio thread waits for haptic quiet before
         * re-powering the mics, so the motor noise is not recorded. */
        haptic_play_pattern(HAPTIC_SHORT);
        err = audio_resume_recording();
        if (err) {
            return CLIP_EVENT_ERROR;
        }
        display_post_event(UI_EVENT_REC_RESUME);
        display_set_recording(true, c->config.mode == MODE_ENHANCED);
        ble_notify_state_change("RECORDING", audio_get_session_id(), -1);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_MARK:
    {
        if (!audio_is_recording()) {
            return CLIP_EVENT_INVALID;
        }

        /* RTC sessions have no on-card session to bookmark (button path;
         * AT+MARK is rejected earlier in the AT layer). */
        if (rtc_stream_session_active()) {
            LOG_DBG("MARK not supported in RTC mode");
            haptic_play_pattern(HAPTIC_SHORT);
            return CLIP_EVENT_OK;
        }

        err = audio_add_bookmark();
        if (err) {
            return CLIP_EVENT_ERROR;
        }
        haptic_play_pattern(HAPTIC_SHORT);  /* mark = 1 buzz (button or AT) */
        display_post_event(UI_EVENT_MARK);
        {
            int count = storage_count_bookmarks(audio_get_session_id());

            if (count > 0) {
                ble_notify_mark(audio_get_session_id(), count);
            }
        }
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_WIFI_ON:
    {
        bool auto_start = (item != NULL && item->wifi_on_auto);
        uint32_t auto_gen = (item != NULL) ? item->wifi_gen : 0U;

        if (auto_start && !udp_push_auto_event_valid(auto_gen)) {
            /* Reservation canceled/expired before dispatch: never start
             * an AP from a stale auto event. auto_event_valid already
             * aborted only this gen's own reservation. */
            return CLIP_EVENT_INVALID;
        }
        /* Owner-handoff, OTA and radio-owner admission are checked and the
         * request is queued under the SAME policy lock: a DFU_STARTED or a
         * scan reservation cannot slip between check and enqueue. */
        wifi_policy_lock();
        bool ota_blocked = ota_wifi_start_blocked(
            clip_event_ota_in_progress(), clip_event_ota_pending(),
            clip_event_ota_wifi_fence());
        bool blocked = !wifi_radio_on_allowed(
            wifi_is_recovering(), wifi_scan_active(), ota_blocked,
            config_owner_reset_active());
        if (!blocked && !wifi_is_operational() && !battery_wifi_allowed()) {
            wifi_policy_unlock();
            LOG_DBG("WiFi start refused: battery too low");
            display_post_notice("WiFi Error", "Battery Low");
            if (auto_start) {
                udp_push_window_abort_gen(auto_gen);
            } else {
                udp_push_window_abort();
            }
            return CLIP_EVENT_INVALID;
        }
        if (blocked) {
            wifi_policy_unlock();
            LOG_WRN("wifi start refused: reset/OTA/scan");
            if (auto_start) {
                udp_push_window_abort_gen(auto_gen);
            } else {
                udp_push_window_abort();
            }
            return CLIP_EVENT_INVALID;
        }

        enum wifi_radio_mode target = auto_start ? WIFI_RADIO_MODE_STA :
            (wifi_is_sta_mode() ? WIFI_RADIO_MODE_STA : WIFI_RADIO_MODE_AP);
        uint32_t gen = 0U;

        if (auto_start && !udp_push_auto_event_valid(auto_gen)) {
            wifi_policy_unlock();
            udp_push_window_abort_gen(auto_gen);
            return CLIP_EVENT_INVALID;
        }
        err = wifi_request_mode_async_gen_auto(
            target, auto_start ? auto_gen : 0U, &gen, NULL);
        wifi_policy_unlock();
        if (err) {
            if (info) {
                info->error_code = err;
            }
            LOG_ERR("wifi on request failed: %d", err);
            display_post_notice("WiFi Error", "Try Again");
            if (auto_start) {
                udp_push_window_abort_gen(auto_gen);
            } else {
                udp_push_window_abort();
            }
            return CLIP_EVENT_ERROR;
        }
        if (info) {
            info->wifi_gen = gen;
        }
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_WIFI_OFF:
    {
        bool ota_reason = (item != NULL &&
                           item->wifi_off_reason == CLIP_WIFI_OFF_REASON_OTA);
        bool reset_reason = (item != NULL &&
                             item->wifi_off_reason == CLIP_WIFI_OFF_REASON_RESET);
        bool revert_reason = (item != NULL &&
                              item->wifi_off_reason == CLIP_WIFI_OFF_REASON_REVERT);
        bool privileged = ota_reason || reset_reason;

        if (revert_reason && item->wifi_gen != 0U &&
            wifi_revert_check(item->wifi_gen) != WIFI_REVERT_APPLY) {
            /* A newer WiFi request superseded the failed one: drop the
             * stale revert instead of tearing down the new session. */
            return CLIP_EVENT_OK;
        }

        /* If a UDP RTC stream was riding this WiFi link, end it cleanly so
         * the audio pipeline stops and the state returns to IDLE. */
        if (from == CLIP_STATE_RECORDING && rtc_stream_session_active() &&
            rtc_stream_transport_type() == TRANSPORT_TYPE_UDP) {
            g_current_session_rtc = false;
            rtc_stream_stop(RTC_END_REASON_DISCONNECT);
            rtc_stream_session_end();
            (void)audio_stop_recording();
            display_post_event(UI_EVENT_REC_STOP);
            display_set_recording(false, false);
            ble_notify_state_change("IDLE", audio_get_session_id(), -1);
        }

        /* An AP bring-up keeps its historical BUSY protection; an OTA-tagged
         * or reset-transaction OFF may cancel the pending AP request. */
        if (!wifi_force_off_request_allowed(wifi_ap_start_pending(),
                                            privileged)) {
            LOG_INF("wifi off dropped, bring-up pending");
            return CLIP_EVENT_BUSY;
        }
        if (!wifi_is_running() && !wifi_on_pending()) {
            /* Already quiescent: no request generation needed. */
            return CLIP_EVENT_OK;
        }
        uint32_t gen = 0U;

        err = wifi_request_mode_async_gen(WIFI_RADIO_MODE_OFF, &gen, NULL);
        if (err) {
            if (ota_reason) {
                ota_off_dispatched_err = err;
            }
            if (info) {
                info->error_code = err;
            }
            LOG_ERR("wifi off request failed: %d", err);
            return CLIP_EVENT_ERROR;
        }
        if (ota_reason) {
            ota_off_dispatched_gen = gen;
        }
        if (info) {
            info->wifi_gen = gen;
        }
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_POWER_OFF_SHOW:
    {
        /* A held-long-enough press triggers a PMIC hardware reset that
         * bypasses the software POWER_OFF_EXEC shutdown (where the fuel-gauge
         * state is normally persisted). Queue a save now, at the 3 s poweroff
         * level, so a hard reset doesn't lose it. Deferred to the system
         * workqueue so it cannot block this thread or the 3 s power-off flow;
         * POWER_OFF_EXEC saves a fresh copy again on a graceful release. */
        k_work_submit(&fg_save_work);
        display_post_event(UI_EVENT_POWER_OFF_SHOW);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_POWER_OFF_EXEC:
    {
        /* Route to the dedicated shutdown thread (see shutdown_thread_fn):
         * rapid button spam can fill the event queue and delay or drop
         * this event; the direct semaphore path has no such dependency. */
        k_sem_give(&shutdown_sem);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_STATUS_SHOW:
    {
        /* Deferred — see adv_restart_work_fn: the synchronous HCI round
         * trip must never run on this (main) thread; during WiFi bring-up
         * it stalled the whole dispatcher for seconds. */
        k_work_submit(&adv_restart_work);
        display_post_event(UI_EVENT_STATUS_SHOW);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_USB_CONNECTED:
    {
        display_post_event(UI_EVENT_USB_CONNECTED);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_OTA_START:
    {
        display_post_event(UI_EVENT_OTA_START);
        return CLIP_EVENT_OK;
    }

    case CLIP_EVENT_OTA_DONE:
    {
        display_post_event(UI_EVENT_OTA_DONE);
        return CLIP_EVENT_OK;
    }

    default:
        return CLIP_EVENT_INVALID;
    }
}
