/*
 * Host unit tests for the S1 pure-C power/OTA policy logic:
 *  - battery_wifi_load.h : AP/STA idle + transfer unseen-load selection
 *  - ota_wifi_policy.h   : OTA <-> WiFi mutual exclusion decisions
 *
 * Build/run: make -C tests/wifi_sta_host test
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "battery_wifi_load.h"
#include "ota_wifi_policy.h"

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

static struct battery_wifi_load_config default_load_cfg(void)
{
    struct battery_wifi_load_config cfg = {
        .compensation_enabled = true,
        .ap_idle_ma = CLIP_BATTERY_WIFI_AP_IDLE_MA_DEFAULT,
        .tx_ma = CLIP_BATTERY_WIFI_TX_MA_DEFAULT,
        .sta_idle_ma = CLIP_BATTERY_WIFI_STA_IDLE_MA_DEFAULT,
    };

    return cfg;
}

static int select_load(const struct battery_wifi_load_config *cfg,
                       bool ap_running, bool sta_active, bool transfer)
{
    struct battery_wifi_load_inputs in = {
        .ap_running = ap_running,
        .sta_active = sta_active,
        .transfer_active = transfer,
    };

    return battery_wifi_load_ma(cfg, &in);
}

static void test_battery_wifi_load(void)
{
    struct battery_wifi_load_config cfg = default_load_cfg();

    /* Calibrated defaults: AP 59 mA, STA 50 mA, transfer 99 mA. */
    CHECK_EQ_INT(CLIP_BATTERY_WIFI_AP_IDLE_MA_DEFAULT, 59);
    CHECK_EQ_INT(CLIP_BATTERY_WIFI_STA_IDLE_MA_DEFAULT, 50);
    CHECK_EQ_INT(CLIP_BATTERY_WIFI_TX_MA_DEFAULT, 99);

    /* Five states: OFF, AP, STA_CONNECTING, STA_CONNECTED, TRANSFER. */
    CHECK_EQ_INT(select_load(&cfg, false, false, false), 0);   /* OFF */
    CHECK_EQ_INT(select_load(&cfg, true, false, false), 59);   /* AP */
    CHECK_EQ_INT(select_load(&cfg, false, true, false), 50);   /* STA_CONNECTING/CONNECTED */
    CHECK_EQ_INT(select_load(&cfg, false, true, true), 99);    /* TRANSFER */

    /* Off / idle radio never bills an unseen WiFi load. */
    CHECK_EQ_INT(select_load(&cfg, false, false, false), 0);
    CHECK_EQ_INT(select_load(&cfg, false, false, true), 0);

    /* AP behavior is unchanged: 59 mA idle, 99 mA transfer. */
    CHECK_EQ_INT(select_load(&cfg, true, false, false), 59);
    CHECK_EQ_INT(select_load(&cfg, true, false, true), 99);

    /* STA: 50 mA idle tier, shared 99 mA TX tier while transferring. */
    CHECK_EQ_INT(select_load(&cfg, false, true, false), 50);
    CHECK_EQ_INT(select_load(&cfg, false, true, true), 99);

    /* AP and STA are mutually exclusive in firmware; if both flags are
     * observed transiently during a switch AP wins (no mode downgrade). */
    CHECK_EQ_INT(select_load(&cfg, true, true, false), 59);
    CHECK_EQ_INT(select_load(&cfg, true, true, true), 99);

    /* Values come from the caller/Kconfig, never hardcoded. */
    cfg.ap_idle_ma = 41;
    cfg.tx_ma = 83;
    cfg.sta_idle_ma = 37;
    CHECK_EQ_INT(select_load(&cfg, true, false, false), 41);
    CHECK_EQ_INT(select_load(&cfg, true, false, true), 83);
    CHECK_EQ_INT(select_load(&cfg, false, true, false), 37);
    CHECK_EQ_INT(select_load(&cfg, false, true, true), 83);

    /* CLIP_BATTERY_WIFI_LOAD_COMPENSATION=n yields an all-zero baseline. */
    cfg.compensation_enabled = false;
    CHECK_EQ_INT(select_load(&cfg, true, false, false), 0);
    CHECK_EQ_INT(select_load(&cfg, true, false, true), 0);
    CHECK_EQ_INT(select_load(&cfg, false, true, false), 0);
    CHECK_EQ_INT(select_load(&cfg, false, true, true), 0);

    /* Defensive NULL handling. */
    CHECK_EQ_INT(battery_wifi_load_ma(NULL, NULL), 0);
}

static void test_ota_wifi_policy(void)
{
    /* WiFi starts are rejected during upload AND while an image waits for
     * reboot; only the fully idle state allows ON. */
    CHECK(ota_wifi_on_allowed(false, false));
    CHECK(!ota_wifi_on_allowed(true, false));
    CHECK(!ota_wifi_on_allowed(false, true));
    CHECK(!ota_wifi_on_allowed(true, true));

    /* OTA must release both a running/queued session and a queued OFF. */
    CHECK(!ota_wifi_off_needed(false, false, false));
    CHECK(!ota_wifi_off_needed(false, true, true));
    CHECK(!ota_wifi_off_needed(true, false, false));
    CHECK(ota_wifi_off_needed(true, true, false));
    CHECK(ota_wifi_off_needed(true, false, true));
    CHECK(ota_wifi_off_needed(true, true, true));

    /* Only an OTA-tagged OFF bypasses AP-start-pending BUSY. */
    CHECK(ota_wifi_off_bypasses_ap_pending(true, true));
    CHECK(!ota_wifi_off_bypasses_ap_pending(false, true));
    CHECK(!ota_wifi_off_bypasses_ap_pending(true, false));
    CHECK(!ota_wifi_off_bypasses_ap_pending(false, false));

    /* Active OTA always forces OFF, including AP pending / STA connected. */
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(true, true, true, false),
                 OTA_OFF_DISPATCH_FORCE_OFF);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(true, true, false, true),
                 OTA_OFF_DISPATCH_FORCE_OFF);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(true, false, true, true),
                 OTA_OFF_DISPATCH_FORCE_OFF);

    /* OTA ended: a late OFF only converges an empty WIFI_SYNC state. */
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(false, true, false, false),
                 OTA_OFF_DISPATCH_CONVERGE);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(false, true, true, false),
                 OTA_OFF_DISPATCH_DROP);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(false, true, false, true),
                 OTA_OFF_DISPATCH_DROP);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(false, false, false, false),
                 OTA_OFF_DISPATCH_DROP);
    CHECK_EQ_INT(ota_wifi_off_dispatch_action(false, false, true, false),
                 OTA_OFF_DISPATCH_DROP);
}


static struct ota_off_observation base_obs(uint32_t now)
{
    struct ota_off_observation obs = {0};

    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_running = true;
    return obs;
}

static void test_ota_off_fence_and_backoff(void)
{
    CHECK(!ota_wifi_start_blocked(false, false, false));
    CHECK(ota_wifi_start_blocked(true, false, false));
    CHECK(ota_wifi_start_blocked(false, true, false));
    CHECK(ota_wifi_start_blocked(false, false, true));
    CHECK(ota_wifi_start_blocked(true, true, true));

    CHECK(ota_upload_chunk_blocked(true, true));
    CHECK(!ota_upload_chunk_blocked(true, false));
    CHECK(!ota_upload_chunk_blocked(false, true));

    CHECK_EQ_INT(ota_off_retry_delay_ms(0), 200);
    CHECK_EQ_INT(ota_off_retry_delay_ms(1), 200);
    CHECK_EQ_INT(ota_off_retry_delay_ms(2), 400);
    CHECK_EQ_INT(ota_off_retry_delay_ms(3), 800);
    CHECK_EQ_INT(ota_off_retry_delay_ms(4), 1600);
    CHECK_EQ_INT(ota_off_retry_delay_ms(9), 1600);
}

/* B2: event queue full for >1 s must keep retrying/backoff, not stop after
 * a fixed five polls; only enqueue/delivery failure counts as a failed try. */
static void test_ota_off_tracker_queue_full_retry(void)
{
    struct ota_off_tracker t = {0};
    uint32_t now = 0U;
    uint32_t last_post_ms = 0U;
    uint32_t req_gen = 0U;
    bool req_done = false;
    int32_t req_rc = 0;
    bool running = true;
    int posts = 0;
    int failed_posts = 0;
    int accepted = 0;

    ota_off_tracker_begin(&t, now);
    for (int i = 0; i < 100; i++) {
        struct ota_off_observation obs = base_obs(now);
        enum ota_off_action a;

        obs.ota_busy = true;
        obs.wifi_running = running;
        obs.wifi_pending = false;
        obs.req_done = req_done;
        obs.req_rc = req_rc;
        a = ota_off_tracker_tick(&t, &obs);
        if (a == OTA_OFF_ACTION_POST) {
            posts++;
            last_post_ms = now;
            ota_off_tracker_on_post(&t, true, now);
            if (now < 1200U) {
                /* Dispatcher reports the WiFi request queue is full. */
                failed_posts++;
                ota_off_tracker_delivery_result(&t, t.token, false, 0U, now);
            } else {
                accepted++;
                ota_off_tracker_delivery_result(
                    &t, t.token, true, 100U + (uint32_t)posts, now);
            }
        } else if (a == OTA_OFF_ACTION_WAIT) {
            if (t.state == OTA_OFF_STATE_WAIT_OFF && t.gen != 0U &&
                req_gen != t.gen) {
                req_gen = t.gen;
                req_done = true;
                req_rc = 0;
                running = false;
            }
        } else if (a == OTA_OFF_ACTION_DONE) {
            break;
        }
        now += t.next_delay_ms ? t.next_delay_ms : OTA_OFF_POLL_MS;
        if (now > 10000U) {
            break;
        }
    }

    CHECK_EQ_INT(posts, 4);
    CHECK_EQ_INT(failed_posts, 3);
    CHECK_EQ_INT(accepted, 1);
    CHECK(last_post_ms >= 1200U);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
    CHECK(!ota_off_tracker_failed(&t));
    CHECK(!ota_off_tracker_fence(&t));
    CHECK(now < 5000U);
}

/* B2: OTA before old OFF->ON ordering. The old OFF pending must not count as
 * the OTA's own forced-OFF attempt; the OTA issues one fresh OFF that cancels
 * the later ON. */
static void test_ota_off_tracker_old_off_then_on(void)
{
    struct ota_off_tracker t = {0};
    struct ota_off_observation obs;
    enum ota_off_action a;

    ota_off_tracker_begin(&t, 0U);
    obs = base_obs(0U);
    obs.wifi_running = true;
    obs.wifi_pending = true; /* old OFF + later ON are queued */
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    CHECK(t.token != 0U);
    ota_off_tracker_on_post(&t, true, 0U);
    CHECK(ota_off_tracker_delivery_result(&t, t.token, true, 7U, 0U));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    CHECK_EQ_INT(t.gen, 7U);
    CHECK(ota_off_tracker_fence(&t));

    /* Request still executing (radio/pending still present). */
    obs = base_obs(200U);
    obs.wifi_running = true;
    obs.wifi_pending = true;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_WAIT);

    obs = base_obs(400U);
    obs.wifi_running = false;
    obs.wifi_pending = false;
    obs.req_done = true;
    obs.req_rc = 0;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_DONE);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
    CHECK(!ota_off_tracker_fence(&t));
}

/* B1: teardown failures enter the worker's bounded recovery chain. The
 * tracker must not enqueue a new OFF every tick: failed_gen stays stable,
 * the recovery attempts reach terminal failure, and the failure is visible.
 * An explicit OFF retry (radio off) clears the fence/failed state. */
static void test_ota_off_tracker_recovery_no_reset(void)
{
    struct ota_off_tracker t = {0};
    uint32_t now = 0U;
    uint32_t failed_gen = 0U;
    uint32_t recovery_gen = 0U;
    uint32_t next_recovery_ms = 0U;
    int posts = 0;
    int schedule_calls = 0;
    int attempts = 0;
    bool req_done = false;
    int32_t req_rc = 0;
    bool recovering = false;
    bool terminal = false;
    bool running = true;
    enum ota_off_action a = OTA_OFF_ACTION_STOP;

    ota_off_tracker_begin(&t, now);
    for (int i = 0; i < 500 && t.state != OTA_OFF_STATE_DONE; i++) {
        struct ota_off_observation obs;

        if (recovering && !terminal &&
            ota_off_time_reached(now, next_recovery_ms)) {
            attempts++;
            if (attempts >= 3) {
                terminal = true;
            } else {
                next_recovery_ms = now + 500U * (uint32_t)attempts;
            }
        }
        obs = base_obs(now);
        obs.ota_busy = true;
        obs.wifi_running = running;
        obs.wifi_pending = false;
        obs.wifi_recovering = recovering;
        obs.recovery_terminal = terminal;
        obs.req_done = req_done;
        obs.req_rc = req_rc;
        a = ota_off_tracker_tick(&t, &obs);
        if (a == OTA_OFF_ACTION_POST) {
            uint32_t new_gen = 100U + (uint32_t)posts;

            posts++;
            ota_off_tracker_on_post(&t, true, now);
            ota_off_tracker_delivery_result(&t, t.token, true, new_gen, now);
            if (posts == 1) {
                recovery_gen = new_gen;
                req_done = false;
                req_rc = 0;
            } else {
                /* A duplicate OFF would re-run teardown and reset recovery. */
                failed_gen = new_gen;
                schedule_calls++;
                attempts = 0;
                terminal = false;
                recovering = false;
                req_done = false;
            }
        } else if (a == OTA_OFF_ACTION_WAIT) {
            if (t.state == OTA_OFF_STATE_WAIT_OFF && t.gen != 0U &&
                !req_done) {
                req_done = true;
                req_rc = -5; /* teardown failed */
                if (posts == 1 && schedule_calls == 0) {
                    failed_gen = recovery_gen;
                    schedule_calls++;
                    attempts = 0;
                    terminal = false;
                    recovering = true;
                    next_recovery_ms = now + 500U;
                }
            }
        }
        now += t.next_delay_ms ? t.next_delay_ms : OTA_OFF_POLL_MS;
        if (terminal && now > 5000U) {
            break;
        }
        if (now > 30000U) {
            break;
        }
    }

    CHECK_EQ_INT(posts, 1);
    CHECK_EQ_INT(schedule_calls, 1);
    CHECK_EQ_INT(failed_gen, 100U);
    CHECK_EQ_INT(recovery_gen, 100U);
    CHECK_EQ_INT(attempts, 3);
    CHECK(terminal);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK(ota_off_tracker_failed(&t));
    CHECK(ota_off_tracker_fence(&t));

    /* Explicit retry: user/AT OFF succeeds and clears recovery terminal. */
    {
        struct ota_off_observation obs = base_obs(now + 1000U);

        obs.wifi_running = false;
        obs.wifi_pending = false;
        obs.wifi_recovering = false;
        obs.recovery_terminal = false;
        obs.req_done = true;
        obs.req_rc = 0;
        a = ota_off_tracker_tick(&t, &obs);
        CHECK_EQ_INT(a, OTA_OFF_ACTION_DONE);
        CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
        CHECK(!ota_off_tracker_failed(&t));
        CHECK(!ota_off_tracker_fence(&t));
    }
}

/* B2: pending-phase failure stays visible/fenced without new OFF posts, and
 * explicit retry clears it. New OTA begin advances the token monotonically. */
static void test_ota_off_tracker_pending_failure_and_retry(void)
{
    struct ota_off_tracker t = {0};
    struct ota_off_observation obs;
    enum ota_off_action a;
    uint32_t first_token;

    ota_off_tracker_begin(&t, 0U);
    obs = base_obs(0U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    first_token = t.token;
    CHECK(first_token != 0U);
    ota_off_tracker_on_post(&t, true, 0U);
    CHECK(ota_off_tracker_delivery_result(&t, t.token, true, 9U, 0U));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    CHECK_EQ_INT(t.gen, 9U);

    obs = base_obs(400U);
    obs.req_done = true;
    obs.req_rc = -5;
    obs.wifi_recovering = true;
    obs.recovery_terminal = true;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_FAILED);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK(ota_upload_chunk_blocked(true, ota_off_tracker_failed(&t)));
    CHECK(!ota_upload_chunk_blocked(false, ota_off_tracker_failed(&t)));

    /* Pending-only / OTA ended: monitor without posting, fence preserved. */
    obs = base_obs(1400U);
    obs.ota_busy = false;
    obs.wifi_running = true;
    obs.wifi_recovering = true;
    obs.recovery_terminal = true;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_FAILED);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK(ota_off_tracker_fence(&t));

    /* Explicit retry succeeds -> done, fence/failed cleared. */
    obs = base_obs(2400U);
    obs.ota_busy = false;
    obs.wifi_running = false;
    obs.wifi_pending = false;
    obs.wifi_recovering = false;
    obs.recovery_terminal = false;
    obs.req_done = true;
    obs.req_rc = 0;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_DONE);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
    CHECK(!ota_off_tracker_failed(&t));
    CHECK(!ota_off_tracker_fence(&t));

    /* New upload resets the tracker but advances the delivery token. */
    ota_off_tracker_begin(&t, 3000U);
    obs = base_obs(3000U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    CHECK(t.token > first_token);
}

/* B2: OTA ending before delivery ack (no accepted gen) stops the tracker and
 * never posts a late OFF that could tear down a newer session. Also an
 * accepted OFF that reports success must not tear down a newer session after
 * OTA ended. */
static void test_ota_off_tracker_stale_after_ota_end(void)
{
    struct ota_off_tracker t = {0};
    struct ota_off_observation obs;
    enum ota_off_action a;

    ota_off_tracker_begin(&t, 0U);
    obs = base_obs(0U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    ota_off_tracker_on_post(&t, true, 0U);

    obs = base_obs(200U);
    obs.ota_busy = false;
    obs.wifi_running = true; /* newer session is running */
    obs.wifi_pending = false;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_STOP);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_IDLE);
    CHECK(!ota_off_tracker_fence(&t));
    CHECK(!ota_off_tracker_failed(&t));

    /* Accepted OFF + OTA ended + newer session running: result 0 stops. */
    ota_off_tracker_begin(&t, 1000U);
    obs = base_obs(1000U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    ota_off_tracker_on_post(&t, true, 1000U);
    CHECK(ota_off_tracker_delivery_result(&t, t.token, true, 11U, 1000U));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    obs = base_obs(1400U);
    obs.ota_busy = false;
    obs.wifi_running = true;
    obs.req_done = true;
    obs.req_rc = 0;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_STOP);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_IDLE);
    CHECK(!ota_off_tracker_fence(&t));
}


/* B1 resume: after the original OFF reached FAILED while disconnected, a
 * resume of the last non-zero-offset chunk must be rejected (EBUSY path),
 * preserve FAILED/gen, and only become allowed after explicit OFF confirms
 * the radio is off. */
static void test_ota_resume_failed_terminal_last_chunk(void)
{
    struct ota_off_tracker t = {0};
    struct ota_off_observation obs;
    enum ota_off_action a;
    uint32_t token_before;
    uint32_t gen_before;

    ota_off_tracker_begin(&t, 0U);
    obs = base_obs(0U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    ota_off_tracker_on_post(&t, true, 0U);
    CHECK(ota_off_tracker_delivery_result(&t, t.token, true, 100U, 0U));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    CHECK_EQ_INT(t.gen, 100U);
    token_before = t.token;
    gen_before = t.gen;

    /* BLE disconnect clears OTA busy; recovery reaches terminal failure. */
    obs = base_obs(5000U);
    obs.ota_busy = false;
    obs.wifi_running = true;
    obs.wifi_recovering = true;
    obs.recovery_terminal = true;
    obs.req_done = true;
    obs.req_rc = -5;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_FAILED);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);
    CHECK(ota_off_tracker_failed(&t));
    CHECK(ota_off_tracker_fence(&t));

    /* Reconnect and resume same image with only the last chunk (off > 0):
     * must reject before admitting the chunk and preserve state/gen. */
    CHECK(!ota_wifi_resume_allowed(&t, true));
    CHECK(!ota_wifi_resume_allowed(&t, false));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);
    CHECK(ota_upload_chunk_blocked(true, ota_off_tracker_failed(&t)));

    /* Explicit OFF succeeds: tracker observes radio off -> DONE. */
    obs = base_obs(6000U);
    obs.ota_busy = false;
    obs.wifi_running = false;
    obs.wifi_pending = false;
    obs.wifi_recovering = false;
    obs.recovery_terminal = false;
    obs.req_done = true;
    obs.req_rc = 0;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_DONE);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
    CHECK(!ota_off_tracker_failed(&t));
    CHECK(!ota_off_tracker_fence(&t));

    /* Resume allowed without resetting prior gen; no new OFF requested. */
    CHECK(ota_wifi_resume_allowed(&t, false));
    obs = base_obs(7000U);
    obs.wifi_running = false;
    obs.wifi_pending = false;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_DONE);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_DONE);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);
}

/* B1 resume: while the original OFF is still in the recovery chain (not yet
 * failed), resume must not reset WAIT_OFF/gen or emit an extra OFF. */
static void test_ota_resume_recovery_no_extra_off(void)
{
    struct ota_off_tracker t = {0};
    struct ota_off_observation obs;
    enum ota_off_action a;
    uint32_t token_before;
    uint32_t gen_before;
    uint32_t now = 0U;

    ota_off_tracker_begin(&t, now);
    obs = base_obs(now);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    ota_off_tracker_on_post(&t, true, now);
    CHECK(ota_off_tracker_delivery_result(&t, t.token, true, 100U, now));
    token_before = t.token;
    gen_before = t.gen;
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);

    /* Disconnect during recovery (not terminal yet): tracker waits. */
    now = 1000U;
    obs = base_obs(now);
    obs.ota_busy = false;
    obs.wifi_running = true;
    obs.wifi_recovering = true;
    obs.recovery_terminal = false;
    obs.req_done = true;
    obs.req_rc = -5;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_WAIT);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);

    /* Resume off > 0 is allowed but leaves WAIT_OFF/gen untouched. */
    CHECK(ota_wifi_resume_allowed(&t, false));
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);

    /* Continued upload ticks: recovery retries must not trigger POST. */
    for (int i = 0; i < 20 && !obs.recovery_terminal; i++) {
        now += OTA_OFF_POLL_MS;
        obs = base_obs(now);
        obs.ota_busy = true;
        obs.wifi_running = true;
        obs.wifi_recovering = true;
        obs.recovery_terminal = false;
        obs.req_done = true;
        obs.req_rc = -5;
        a = ota_off_tracker_tick(&t, &obs);
        CHECK_EQ_INT(a, OTA_OFF_ACTION_WAIT);
        CHECK_EQ_INT(t.state, OTA_OFF_STATE_WAIT_OFF);
        CHECK_EQ_INT(t.gen, gen_before);
        CHECK_EQ_INT(t.token, token_before);
    }

    obs = base_obs(now + 500U);
    obs.ota_busy = true;
    obs.wifi_running = true;
    obs.wifi_recovering = true;
    obs.recovery_terminal = true;
    obs.req_done = true;
    obs.req_rc = -5;
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_FAILED);
    CHECK_EQ_INT(t.state, OTA_OFF_STATE_FAILED);
    CHECK_EQ_INT(t.gen, gen_before);
    CHECK_EQ_INT(t.token, token_before);
    CHECK(ota_upload_chunk_blocked(true, ota_off_tracker_failed(&t)));
    CHECK(!ota_wifi_resume_allowed(&t, true));

    /* A new upload (off == 0) still resets via begin() and posts fresh. */
    ota_off_tracker_begin(&t, now + 1000U);
    obs = base_obs(now + 1000U);
    a = ota_off_tracker_tick(&t, &obs);
    CHECK_EQ_INT(a, OTA_OFF_ACTION_POST);
    CHECK(t.token > token_before);
}

int main(void)
{
    test_battery_wifi_load();
    test_ota_wifi_policy();
    test_ota_off_fence_and_backoff();
    test_ota_off_tracker_queue_full_retry();
    test_ota_off_tracker_old_off_then_on();
    test_ota_off_tracker_recovery_no_reset();
    test_ota_off_tracker_pending_failure_and_retry();
    test_ota_off_tracker_stale_after_ota_end();
    test_ota_resume_failed_terminal_last_chunk();
    test_ota_resume_recovery_no_extra_off();

    printf("sta_m3: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}