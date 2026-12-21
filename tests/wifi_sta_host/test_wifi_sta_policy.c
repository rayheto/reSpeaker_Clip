/*
 * Host unit tests for the pure-C WiFi STA policy module (M1):
 *  - deterministic MAC derivation (FICR -> locally administered MAC)
 *  - connect-status classification and bounded retry policy
 *    (20 s x 2 associations, local deadline strictly below supplicant)
 *  - background reconnect backoff/exhaustion policy (one association per round)
 *  - wrap/underflow-safe STA idle-timeout evaluation + timeout tokens
 *  - request generations: A/B/OFF cancellation, duplicate merge, revert isolation
 *  - phase/event filtering (late AP enable, stale connect/disconnect, AP client)
 *  - verified commit/teardown gates and DHCP lease-loss decisions
 *  - RPU cold-boot lifecycle truth table (RPU_ACTIVE/coex guard)
 *  - snapshot publication helpers under real mutex contention (pthreads)
 *
 * Build/run: make -C tests/wifi_sta_host test
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "wifi_sta_policy.h"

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

static void test_connect_classification(void)
{
    CHECK_EQ_INT(wifi_sta_classify_connect_status(WIFI_STA_CONN_STATUS_OK),
                 WIFI_STA_CONN_OK);
    CHECK_EQ_INT(wifi_sta_classify_connect_status(WIFI_STA_CONN_STATUS_WRONG_PASS),
                 WIFI_STA_CONN_AUTH_FAIL);
    CHECK_EQ_INT(wifi_sta_classify_connect_status(WIFI_STA_CONN_STATUS_AP_NOT_FOUND),
                 WIFI_STA_CONN_AP_NOT_FOUND);
    CHECK_EQ_INT(wifi_sta_classify_connect_status(WIFI_STA_CONN_STATUS_TIMEOUT),
                 WIFI_STA_CONN_TIMEOUT);
    CHECK_EQ_INT(wifi_sta_classify_connect_status(WIFI_STA_CONN_STATUS_FAIL),
                 WIFI_STA_CONN_FAIL);
    /* Unknown/negative driver statuses fall into the generic bucket. */
    CHECK_EQ_INT(wifi_sta_classify_connect_status(-999), WIFI_STA_CONN_FAIL);
    CHECK_EQ_INT(wifi_sta_classify_connect_status(42), WIFI_STA_CONN_FAIL);

    CHECK(!wifi_sta_conn_class_is_retryable(WIFI_STA_CONN_OK));
    CHECK(!wifi_sta_conn_class_is_retryable(WIFI_STA_CONN_AUTH_FAIL));
    CHECK(!wifi_sta_conn_class_is_retryable(WIFI_STA_CONN_AP_NOT_FOUND));
    CHECK(wifi_sta_conn_class_is_retryable(WIFI_STA_CONN_TIMEOUT));
    CHECK(wifi_sta_conn_class_is_retryable(WIFI_STA_CONN_FAIL));

    /* D3: at most 2 startup associations. */
    CHECK_EQ_INT(WIFI_STA_CONNECT_MAX_ATTEMPTS, 2);
    CHECK(wifi_sta_connect_retry_allowed(1, true));
    CHECK(!wifi_sta_connect_retry_allowed(2, true));
    CHECK(!wifi_sta_connect_retry_allowed(1, false));
    CHECK(!wifi_sta_connect_retry_allowed(0, false));

    /* I1/I2: background reconnect rounds do ONE association, not two. */
    CHECK_EQ_INT(wifi_sta_associate_attempt_cap(false), 2);
    CHECK_EQ_INT(wifi_sta_associate_attempt_cap(true), 1);
    CHECK_EQ_INT(WIFI_STA_RECONNECT_ASSOC_ATTEMPTS, 1);

    /* PLAN S1: 20 s x 2 association deadline alignment. */
    CHECK_EQ_INT(WIFI_STA_CONNECT_TIMEOUT_S, 20);
    CHECK_EQ_INT(WIFI_STA_DHCP_TIMEOUT_S, 15);
    CHECK_EQ_INT(wifi_sta_assoc_deadline_ms(WIFI_STA_CONNECT_TIMEOUT_S),
                 20000);
    CHECK_EQ_INT(wifi_sta_assoc_budget_ms(0), 0);
    CHECK_EQ_INT(wifi_sta_assoc_budget_ms(1), 20000);
    CHECK_EQ_INT(wifi_sta_assoc_budget_ms(2), 40000);
    CHECK_EQ_INT(wifi_sta_assoc_budget_ms(WIFI_STA_CONNECT_MAX_ATTEMPTS),
                 40000);
    CHECK_EQ_INT((WIFI_STA_CONNECT_TIMEOUT_S +
                  WIFI_STA_SUPP_STATUS_POLL_S) * 1000U, 21000);
    CHECK(wifi_sta_deadline_precedes_supp_timeout(
        WIFI_STA_CONNECT_TIMEOUT_S));
    CHECK(20000U < 21000U);
    /* Two startup attempts are allowed only while retryable. */
    CHECK(wifi_sta_connect_retry_allowed(1, true));
    CHECK(!wifi_sta_connect_retry_allowed(2, true));
    CHECK(!wifi_sta_connect_retry_allowed(1, false));
}

static void test_reconnect_policy(void)
{
    uint32_t delay = 0;

    /* Backoff schedule 2 s / 5 s / 10 s, capped at 10 s. */
    CHECK_EQ_INT(wifi_sta_reconnect_delay_ms(0), 2000);
    CHECK_EQ_INT(wifi_sta_reconnect_delay_ms(1), 5000);
    CHECK_EQ_INT(wifi_sta_reconnect_delay_ms(2), 10000);
    CHECK_EQ_INT(wifi_sta_reconnect_delay_ms(3), 10000);
    CHECK_EQ_INT(wifi_sta_reconnect_delay_ms(9), 10000);

    /* Default max=3: after attempt 0 -> retry #2 at 5 s;
     * after attempt 1 -> retry #3 at 10 s; after attempt 2 -> exhausted. */
    CHECK(wifi_sta_reconnect_next(0, 3, &delay));
    CHECK_EQ_INT(delay, 5000);
    CHECK(wifi_sta_reconnect_next(1, 3, &delay));
    CHECK_EQ_INT(delay, 10000);
    CHECK(!wifi_sta_reconnect_next(2, 3, &delay));

    /* max=0: no reconnect attempts at all. */
    CHECK(!wifi_sta_reconnect_next(0, 0, &delay));
    /* max=1: one attempt, then exhausted. */
    CHECK(!wifi_sta_reconnect_next(0, 1, &delay));
    /* max=2: second attempt after 5 s, then exhausted. */
    CHECK(wifi_sta_reconnect_next(0, 2, &delay));
    CHECK_EQ_INT(delay, 5000);
    CHECK(!wifi_sta_reconnect_next(1, 2, &delay));

    /* NULL delay pointer is tolerated. */
    CHECK(wifi_sta_reconnect_next(0, 3, NULL));
}

static void test_mac_derivation(void)
{
    uint8_t id[8] = { 0x00, 0x11, 0x22, 0x33, 0xAA, 0xBB, 0xCC, 0xDD };
    uint8_t mac[6];
    uint8_t expected[6] = { 0x02, 0x43, 0xAA, 0xBB, 0xCC, 0xDD };

    CHECK(wifi_sta_mac_from_device_id(id, sizeof(id), mac));
    CHECK(memcmp(mac, expected, sizeof(mac)) == 0);
    CHECK_EQ_INT(mac[0] & 0x03, 0x02);
    {
        uint8_t again[6];

        CHECK(wifi_sta_mac_from_device_id(id, sizeof(id), again));
        CHECK(memcmp(mac, again, sizeof(mac)) == 0);
    }
    {
        uint8_t short_id[2] = { 0x12, 0x34 };
        uint8_t short_mac[6];
        uint8_t short_expected[6] = { 0x02, 0x43, 0x00, 0x00, 0x12, 0x34 };

        CHECK(wifi_sta_mac_from_device_id(short_id, sizeof(short_id), short_mac));
        CHECK(memcmp(short_mac, short_expected, sizeof(short_mac)) == 0);
    }
    {
        uint8_t id4[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
        uint8_t mac4[6];
        uint8_t exp4[6] = { 0x02, 0x43, 0xDE, 0xAD, 0xBE, 0xEF };

        CHECK(wifi_sta_mac_from_device_id(id4, sizeof(id4), mac4));
        CHECK(memcmp(mac4, exp4, sizeof(mac4)) == 0);
    }

    CHECK(!wifi_sta_mac_from_device_id(NULL, 8, mac));
    CHECK(!wifi_sta_mac_from_device_id(id, 0, mac));
    CHECK(!wifi_sta_mac_from_device_id(id, 8, NULL));
}

static void test_idle_timer(void)
{
    CHECK(!wifi_sta_idle_timer_expired(1000, 1000, 180000));
    CHECK(!wifi_sta_idle_timer_expired(180999, 1000, 180000));
    CHECK(wifi_sta_idle_timer_expired(181000, 1000, 180000));
    CHECK(wifi_sta_idle_timer_expired(200000, 1000, 180000));

    CHECK_EQ_INT(wifi_sta_idle_remaining_ms(1000, 1000, 180000), 180000);
    CHECK_EQ_INT(wifi_sta_idle_remaining_ms(180999, 1000, 180000), 1);
    CHECK_EQ_INT(wifi_sta_idle_remaining_ms(181000, 1000, 180000), 0);

    /* timeout 0 disables the timer. */
    CHECK(!wifi_sta_idle_timer_expired(1000000, 0, 0));
    CHECK_EQ_INT(wifi_sta_idle_remaining_ms(1000000, 0, 0), 0);

    /* Wrap-around safe (32-bit ms tick). */
    uint32_t last = 0xFFFFFF00U;
    CHECK(!wifi_sta_idle_timer_expired(last + 1000U, last, 180000U));
    CHECK(wifi_sta_idle_timer_expired(last + 180000U, last, 180000U));

    /* Concurrent updater moved last_activity ahead of our earlier `now`
     * snapshot: unsigned subtraction would underflow to ~4e9 ms and fire
     * early. Must be treated as elapsed 0. */
    CHECK(!wifi_sta_idle_timer_expired(500, 1000, 180000));
    CHECK_EQ_INT(wifi_sta_idle_remaining_ms(500, 1000, 180000), 180000);

    /* Deadlines wrap like the tick counter. */
    CHECK(wifi_time_reached(181000, 181000));
    CHECK(!wifi_time_reached(180999, 181000));
    CHECK_EQ_INT(wifi_idle_deadline_ms(0xFFFFFF00U, 180000U),
                 (uint32_t)(0xFFFFFF00U + 180000U));
    CHECK(!wifi_time_reached(0xFFFFFF00U + 1000U,
                             wifi_idle_deadline_ms(0xFFFFFF00U, 180000U)));
    CHECK(wifi_time_reached(0xFFFFFF00U + 180000U,
                            wifi_idle_deadline_ms(0xFFFFFF00U, 180000U)));
}

static void test_idle_tokens(void)
{
    struct wifi_idle_token tok = {
        .session = 5,
        .activity_seq = 9,
        .deadline_ms = 1000 + 180000,
        .reason = WIFI_IDLE_REASON_STA,
    };

    /* 179999 ms vs 180000 ms boundary. */
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 179999, 1000, 180000, false, false));
    CHECK(wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 9,
                                1000 + 180000, 1000, 180000, false, false));
    /* New UDP activity / transfer / new session / mode change invalidate. */
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 10,
                                 1000 + 180000, 1000, 180000, false, false));
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 180000, 1000, 180000, true, false));
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 6, 9,
                                 1000 + 180000, 1000, 180000, false, false));
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_AP, 5, 9,
                                 1000 + 180000, 1000, 180000, false, false));
    /* Deadline changed (last activity moved) while seq matches: invalid. */
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 180000, 1001, 180000, false, false));
    CHECK(!wifi_idle_token_valid(NULL, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 180000, 1000, 180000, false, false));
    CHECK(!wifi_idle_token_valid(&tok, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 180000, 1000, 0, false, false));

    /* Reconnect succeeded but preserved the previous real activity time:
     * the new session token uses the OLD last_activity/deadline, so it can
     * fire immediately (cannot be extended indefinitely by reconnects). */
    struct wifi_idle_token reconnected = {
        .session = 6,
        .activity_seq = 9,
        .deadline_ms = 1000 + 180000,
        .reason = WIFI_IDLE_REASON_STA,
    };
    CHECK(wifi_idle_token_valid(&reconnected, WIFI_IDLE_REASON_STA, 6, 9,
                                1000 + 180000, 1000, 180000, false, false));
    CHECK(!wifi_idle_token_valid(&reconnected, WIFI_IDLE_REASON_STA, 5, 9,
                                 1000 + 180000, 1000, 180000, false, false));

    /* AP idle timeout: client connected blocks; disconnect updates seq. */
    struct wifi_idle_token ap = {
        .session = 2,
        .activity_seq = 4,
        .deadline_ms = 500 + 180000,
        .reason = WIFI_IDLE_REASON_AP,
    };
    CHECK(!wifi_idle_token_valid(&ap, WIFI_IDLE_REASON_AP, 2, 4,
                                 500 + 180000, 500, 180000, false, true));
    CHECK(wifi_idle_token_valid(&ap, WIFI_IDLE_REASON_AP, 2, 4,
                                500 + 180000, 500, 180000, false, false));
    CHECK(!wifi_idle_token_valid(&ap, WIFI_IDLE_REASON_AP, 2, 5,
                                 500 + 180000, 500, 180000, false, false));
}

static void test_generation_cancellation(void)
{
    struct wifi_gen_state gs;
    bool merged = false;
    uint32_t g1, g2, g3, g4;

    /* A (STA_ON) / B (duplicate STA_ON) / OFF sequence: duplicate merges
     * into A, OFF cancels the live generation, new ON after OFF runs. */
    wifi_gen_init(&gs);
    CHECK_EQ_INT(gs.next_gen, 0);
    g1 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g1, 1);
    g2 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(merged);
    CHECK_EQ_INT(g2, g1);

    g3 = wifi_gen_alloc(&gs); /* OFF */
    CHECK_EQ_INT(g3, 2);
    wifi_gen_note_off(&gs, g3);
    CHECK(wifi_gen_is_canceled(&gs, g1));
    CHECK(wifi_gen_is_canceled(&gs, g3));
    CHECK(!wifi_gen_is_latest(&gs, g1));

    g4 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g4, 3);
    CHECK(!wifi_gen_is_canceled(&gs, g4));
    CHECK(wifi_gen_is_latest(&gs, g4));

    /* Two distinct queued STA requests (e.g. reconnect + STA_ON) behind a
     * single OFF: BOTH old generations are cancelled, not just one. */
    wifi_gen_init(&gs);
    {
        uint32_t rec = wifi_gen_alloc(&gs);       /* gen 1 reconnect */
        uint32_t on = wifi_gen_alloc_sta_on(&gs, &merged); /* gen 2 */
        uint32_t off = wifi_gen_alloc(&gs);       /* gen 3 OFF */

        CHECK_EQ_INT(rec, 1);
        CHECK_EQ_INT(on, 2);
        CHECK_EQ_INT(off, 3);
        wifi_gen_note_off(&gs, off);
        CHECK(wifi_gen_is_canceled(&gs, rec));
        CHECK(wifi_gen_is_canceled(&gs, on));
        /* Old revert for either request is stale. */
        CHECK_EQ_INT(wifi_revert_decide(rec, gs.next_gen, false, false),
                     WIFI_REVERT_DROP_STALE);
        CHECK_EQ_INT(wifi_revert_decide(on, gs.next_gen, false, false),
                     WIFI_REVERT_DROP_STALE);
    }

    /* Reconnect backoff OFF: work queued for an old reconnect gen becomes
     * cancelled and not-latest when OFF advances the watermark. */
    wifi_gen_init(&gs);
    {
        uint32_t rec = wifi_gen_alloc(&gs);
        uint32_t off = wifi_gen_alloc(&gs);

        wifi_gen_note_off(&gs, off);
        CHECK(wifi_gen_is_canceled(&gs, rec));
        CHECK(!wifi_gen_is_latest(&gs, rec));
        CHECK(!wifi_gen_is_canceled(&gs, wifi_gen_alloc(&gs)));
    }

    /* Retire clears live STA_ON slot so a later explicit STA_ON is not
     * merged with the completed connection. */
    wifi_gen_init(&gs);
    g1 = wifi_gen_alloc_sta_on(&gs, &merged);
    wifi_gen_retire_sta_on(&gs, g1);
    g2 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g2, g1 + 1);

    /* Generation wrap skips 0 and order comparisons stay signed-safe. */
    wifi_gen_init(&gs);
    gs.next_gen = 0xFFFFFFFEU;
    g1 = wifi_gen_alloc(&gs);
    CHECK_EQ_INT(g1, 0xFFFFFFFFU);
    g2 = wifi_gen_alloc(&gs);
    CHECK_EQ_INT(g2, 1U);
    wifi_gen_note_off(&gs, g2);
    CHECK(wifi_gen_is_canceled(&gs, g1));
    CHECK(!wifi_gen_is_canceled(&gs, wifi_gen_alloc(&gs)));
}

static void test_revert_isolation(void)
{
    /* Current generation, radio down, nothing pending -> apply. */
    CHECK_EQ_INT(wifi_revert_decide(5, 5, false, false), WIFI_REVERT_APPLY);
    /* Newer ON/OFF enqueued -> stale old revert. */
    CHECK_EQ_INT(wifi_revert_decide(5, 6, false, false),
                 WIFI_REVERT_DROP_STALE);
    /* Newer work pending / radio still running/recovery -> active drop. */
    CHECK_EQ_INT(wifi_revert_decide(5, 5, true, false),
                 WIFI_REVERT_DROP_ACTIVE);
    CHECK_EQ_INT(wifi_revert_decide(5, 5, false, true),
                 WIFI_REVERT_DROP_ACTIVE);
    CHECK_EQ_INT(wifi_revert_decide(0, 0, false, false),
                 WIFI_REVERT_DROP_STALE);
}

static void test_phase_filters(void)
{
    /* AP enable accepted only while STARTING; late AP_ENABLE after OFF
     * (or during STA/STOPPING) is rejected so it can never resurrect AP. */
    CHECK(wifi_phase_accepts_ap_enable(WIFI_PHASE_AP_STARTING));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_OFF));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_AP_RUNNING));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_AP_STOPPING));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_STA_CONNECTING));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_STA_CONNECTED));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_RECOVERY));

    /* 12 s result wait + 6 s late-success grace = 18 s boundary. */
    CHECK_EQ_INT(WIFI_AP_ENABLE_RESULT_WAIT_MS, 12000);
    CHECK_EQ_INT(WIFI_AP_ENABLE_LATE_GRACE_MS, 6000);
    CHECK_EQ_INT(WIFI_AP_ENABLE_RESULT_WAIT_MS +
                 WIFI_AP_ENABLE_LATE_GRACE_MS, 18000);
    /* At 18 s the event is still accepted if phase is still STARTING;
     * once the worker has declared failure/OFF it is rejected. */
    CHECK(wifi_phase_accepts_ap_enable(WIFI_PHASE_AP_STARTING));
    CHECK(!wifi_phase_accepts_ap_enable(WIFI_PHASE_OFF));

    CHECK(wifi_phase_accepts_ap_disable(WIFI_PHASE_AP_STOPPING));
    CHECK(!wifi_phase_accepts_ap_disable(WIFI_PHASE_AP_RUNNING));
    CHECK(!wifi_phase_accepts_ap_disable(WIFI_PHASE_OFF));

    /* AP client events must not affect STA sessions/timers/transfers. */
    CHECK(!wifi_phase_accepts_ap_client(WIFI_PHASE_AP_STARTING));
    CHECK(wifi_phase_accepts_ap_client(WIFI_PHASE_AP_RUNNING));
    CHECK(!wifi_phase_accepts_ap_client(WIFI_PHASE_STA_CONNECTED));
    CHECK(!wifi_phase_accepts_ap_client(WIFI_PHASE_STA_RECONNECTING));
    CHECK(!wifi_phase_accepts_ap_client(WIFI_PHASE_OFF));
    CHECK(!wifi_phase_accepts_ap_client(WIFI_PHASE_RECOVERY));

    /* Connect result only for the expected CONNECTING phase. */
    CHECK(wifi_phase_accepts_connect_result(WIFI_PHASE_STA_CONNECTING));
    CHECK(!wifi_phase_accepts_connect_result(WIFI_PHASE_STA_DHCP));
    CHECK(!wifi_phase_accepts_connect_result(WIFI_PHASE_STA_CONNECTED));
    CHECK(!wifi_phase_accepts_connect_result(WIFI_PHASE_STA_RECONNECTING));
    CHECK(!wifi_phase_accepts_connect_result(WIFI_PHASE_OFF));

    /* Disconnect result: during attempt -> invalidate attempt; while
     * connected -> unexpected link loss; everywhere else (teardown, AP,
     * late old event) -> ignore. */
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_STA_CONNECTING),
                 WIFI_DISC_ATTEMPT_LOST);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_STA_DHCP),
                 WIFI_DISC_ATTEMPT_LOST);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_STA_CONNECTED),
                 WIFI_DISC_LINK_LOST);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_STA_STOPPING),
                 WIFI_DISC_IGNORE);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_AP_RUNNING),
                 WIFI_DISC_IGNORE);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_OFF),
                 WIFI_DISC_IGNORE);
    CHECK_EQ_INT(wifi_phase_disconnect_action(WIFI_PHASE_RECOVERY),
                 WIFI_DISC_IGNORE);
}

static void test_commit_and_teardown_gates(void)
{
    /* CONNECTING failed / stale CONNECTED fake: IFACE_STATUS must confirm
     * completed association, matching SSID and INFRA mode. */
    CHECK(wifi_connect_commit_allowed(true, true, true));
    CHECK(!wifi_connect_commit_allowed(false, true, true));
    CHECK(!wifi_connect_commit_allowed(true, false, true));
    CHECK(!wifi_connect_commit_allowed(true, true, false));

    /* DHCP address must be non-link-local, bound, match requested_ip,
     * present on the interface and DHCP-owned. */
    CHECK(wifi_dhcp_addr_acceptable(false, true, true, true, true));
    CHECK(!wifi_dhcp_addr_acceptable(true, true, true, true, true));
    CHECK(!wifi_dhcp_addr_acceptable(false, false, true, true, true));
    CHECK(!wifi_dhcp_addr_acceptable(false, true, false, true, true));
    CHECK(!wifi_dhcp_addr_acceptable(false, true, true, false, true));
    CHECK(!wifi_dhcp_addr_acceptable(false, true, true, true, false));

    /* Atomic publish gate needs link verification + acceptable address. */
    CHECK(wifi_dhcp_commit_allowed(true, true, true, true));
    CHECK(!wifi_dhcp_commit_allowed(false, true, true, true));
    CHECK(!wifi_dhcp_commit_allowed(true, false, true, true));
    CHECK(!wifi_dhcp_commit_allowed(true, true, false, true));
    CHECK(!wifi_dhcp_commit_allowed(true, true, true, false));

    /* Teardown may report success only when every step is confirmed:
     * UDP stopped, transfer stopped, IPv4 released, disconnect/disable
     * confirmed and interface down. Inject each single failure. */
    CHECK(wifi_teardown_confirmed(true, true, true, true, true, true));
    CHECK(!wifi_teardown_confirmed(false, true, true, true, true, true));
    CHECK(!wifi_teardown_confirmed(true, false, true, true, true, true));
    CHECK(!wifi_teardown_confirmed(true, true, false, true, true, true));
    CHECK(!wifi_teardown_confirmed(true, true, true, false, true, true));
    CHECK(!wifi_teardown_confirmed(true, true, true, true, false, true));
    CHECK(!wifi_teardown_confirmed(true, true, true, true, true, false));

    /* DHCP ADD then link drop / lease expiry: ADDR_DEL is a real loss only
     * when connected and the deleted address matches the current one and is
     * actually absent (late ADDR_DEL for still-present slot ignored). */
    CHECK_EQ_INT(wifi_dhcp_del_action(true, true, false), WIFI_DHCP_DEL_LOST);
    CHECK_EQ_INT(wifi_dhcp_del_action(true, true, true), WIFI_DHCP_DEL_IGNORE);
    CHECK_EQ_INT(wifi_dhcp_del_action(true, false, false), WIFI_DHCP_DEL_IGNORE);
    CHECK_EQ_INT(wifi_dhcp_del_action(false, true, false), WIFI_DHCP_DEL_IGNORE);
}

static void test_snapshot_helpers(void)
{
    struct wifi_sta_info info;

    wifi_sta_info_clear(&info);
    CHECK_EQ_INT(info.state, WIFI_STA_STATE_IDLE);
    CHECK(!wifi_sta_info_peer_ready(&info));

    wifi_sta_info_begin(&info, WIFI_STA_STATE_CONNECTING, "HomeNet", 7);
    CHECK_EQ_INT(info.state, WIFI_STA_STATE_CONNECTING);
    CHECK(strcmp(info.ssid, "HomeNet") == 0);
    CHECK(!wifi_sta_info_peer_ready(&info));

    wifi_sta_info_update_link(&info, true, -55, 1, 36, 0);
    CHECK_EQ_INT(info.rssi, -55);
    CHECK_EQ_INT(info.band, 1);
    CHECK_EQ_INT(info.channel, 36);

    wifi_sta_info_commit_connected(&info, "192.168.1.42", -55, 1, 36);
    CHECK_EQ_INT(info.state, WIFI_STA_STATE_CONNECTED);
    CHECK(strcmp(info.ip, "192.168.1.42") == 0);
    CHECK(wifi_sta_info_peer_ready(&info));

    /* Unexpected drop clears IP and marks RECONNECTING together. */
    wifi_sta_info_mark_reconnecting(&info);
    CHECK_EQ_INT(info.state, WIFI_STA_STATE_RECONNECTING);
    CHECK(info.ip[0] == '\0');
    CHECK(!wifi_sta_info_peer_ready(&info));

    /* Fallback link info without IFACE_STATUS uses configured band. */
    wifi_sta_info_begin(&info, WIFI_STA_STATE_CONNECTING, "Net", 3);
    wifi_sta_info_update_link(&info, false, 0, 0, 0, 2);
    CHECK_EQ_INT(info.band, 1);
    CHECK_EQ_INT(info.channel, 0);
}

/* Lock contention / publication test: multiple readers copy the snapshot
 * under a per-step mutex while a writer cycles CONNECTING -> CONNECTED ->
 * RECONNECTING -> IDLE. The writer releases the mutex between every step so
 * readers really observe intermediate states (including CONNECTED); the
 * invariant "CONNECTED implies non-empty IP / non-CONNECTED implies empty IP"
 * can never be observed torn. */
struct snap_shared {
    pthread_mutex_t mu;
    struct wifi_sta_info info;
    atomic_int stop;
    atomic_int errors;
    atomic_int seen_connected;
    atomic_int seen_other;
};

static void *snap_writer(void *arg)
{
    struct snap_shared *sh = arg;

    for (int i = 0; i < 20000; i++) {
        pthread_mutex_lock(&sh->mu);
        wifi_sta_info_begin(&sh->info, WIFI_STA_STATE_CONNECTING, "Home", 4);
        pthread_mutex_unlock(&sh->mu);
        sched_yield();

        pthread_mutex_lock(&sh->mu);
        wifi_sta_info_update_link(&sh->info, true, -50, 0, 6, 0);
        pthread_mutex_unlock(&sh->mu);

        pthread_mutex_lock(&sh->mu);
        wifi_sta_info_commit_connected(&sh->info, "10.0.0.2", -50, 0, 6);
        pthread_mutex_unlock(&sh->mu);
        sched_yield();

        pthread_mutex_lock(&sh->mu);
        wifi_sta_info_mark_reconnecting(&sh->info);
        pthread_mutex_unlock(&sh->mu);

        pthread_mutex_lock(&sh->mu);
        wifi_sta_info_clear(&sh->info);
        pthread_mutex_unlock(&sh->mu);
    }
    atomic_store(&sh->stop, 1);
    return NULL;
}

static void *snap_reader(void *arg)
{
    struct snap_shared *sh = arg;

    while (!atomic_load(&sh->stop)) {
        struct wifi_sta_info copy;

        pthread_mutex_lock(&sh->mu);
        memcpy(&copy, &sh->info, sizeof(copy));
        pthread_mutex_unlock(&sh->mu);

        if (copy.state == WIFI_STA_STATE_CONNECTED) {
            atomic_fetch_add(&sh->seen_connected, 1);
        } else {
            atomic_fetch_add(&sh->seen_other, 1);
        }
        if (copy.state == WIFI_STA_STATE_CONNECTED && copy.ip[0] == '\0') {
            atomic_fetch_add(&sh->errors, 1);
        }
        if (copy.state != WIFI_STA_STATE_CONNECTED && copy.ip[0] != '\0') {
            atomic_fetch_add(&sh->errors, 1);
        }
    }
    return NULL;
}

static void test_snapshot_lock_contention(void)
{
    struct snap_shared sh;
    pthread_t w;
    pthread_t r[4];

    memset(&sh, 0, sizeof(sh));
    pthread_mutex_init(&sh.mu, NULL);
    atomic_init(&sh.stop, 0);
    atomic_init(&sh.errors, 0);
    atomic_init(&sh.seen_connected, 0);
    atomic_init(&sh.seen_other, 0);
    wifi_sta_info_clear(&sh.info);

    pthread_create(&w, NULL, snap_writer, &sh);
    for (int i = 0; i < 4; i++) {
        pthread_create(&r[i], NULL, snap_reader, &sh);
    }
    pthread_join(w, NULL);
    for (int i = 0; i < 4; i++) {
        pthread_join(r[i], NULL);
    }
    pthread_mutex_destroy(&sh.mu);

    CHECK_EQ_INT(atomic_load(&sh.errors), 0);
    CHECK(atomic_load(&sh.seen_connected) > 0);
    CHECK(atomic_load(&sh.seen_other) > 0);
}

static void test_generation_cross_target(void)
{
    struct wifi_gen_state gs;
    bool merged = false;
    uint32_t g1, g2, g3;

    /* STA_ON#1 -> AP_ON -> STA_ON#2: AP cancels STA#1 and clears the live
     * STA slot; STA#2 is a NEW generation (never merged into #1), AP is
     * canceled, and the final requested target is STA. */
    wifi_gen_init(&gs);
    g1 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g1, 1);
    g2 = wifi_gen_alloc_ap_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g2, 2);
    CHECK(wifi_gen_is_canceled(&gs, g1));
    CHECK(!wifi_gen_is_canceled(&gs, g2));
    CHECK(gs.live_sta_on_gen == 0);
    CHECK_EQ_INT(gs.live_ap_on_gen, g2);
    g3 = wifi_gen_alloc_sta_on(&gs, &merged);
    CHECK(!merged);
    CHECK_EQ_INT(g3, 3);
    CHECK(wifi_gen_is_canceled(&gs, g2));
    CHECK(!wifi_gen_is_canceled(&gs, g3));
    CHECK(wifi_gen_is_latest(&gs, g3));

    /* A(STA) -> B(AP) -> C(STA): C never merges with A and is not canceled
     * by B; B is canceled by C. */
    wifi_gen_init(&gs);
    {
        uint32_t a = wifi_gen_alloc_sta_on(&gs, &merged);
        uint32_t b = wifi_gen_alloc_ap_on(&gs, &merged);
        uint32_t c = wifi_gen_alloc_sta_on(&gs, &merged);

        CHECK_EQ_INT(a, 1);
        CHECK_EQ_INT(b, 2);
        CHECK_EQ_INT(c, 3);
        CHECK(wifi_gen_is_canceled(&gs, a));
        CHECK(wifi_gen_is_canceled(&gs, b));
        CHECK(!wifi_gen_is_canceled(&gs, c));
    }

    /* Repeated same-target ON merges explicitly (AP too). */
    wifi_gen_init(&gs);
    {
        uint32_t a1 = wifi_gen_alloc_ap_on(&gs, &merged);
        uint32_t a2;

        CHECK(!merged);
        a2 = wifi_gen_alloc_ap_on(&gs, &merged);
        CHECK(merged);
        CHECK_EQ_INT(a2, a1);
    }

    /* OFF invalidates both live targets. */
    wifi_gen_init(&gs);
    {
        uint32_t a = wifi_gen_alloc_ap_on(&gs, &merged);
        uint32_t off = wifi_gen_alloc(&gs);

        wifi_gen_note_off(&gs, off);
        CHECK(wifi_gen_is_canceled(&gs, a));
        CHECK(gs.live_ap_on_gen == 0);
        CHECK(gs.live_sta_on_gen == 0);
        wifi_gen_retire_ap_on(&gs, a);
        CHECK(gs.live_ap_on_gen == 0);
    }
}

static void test_done_ring_expiry(void)
{
    struct wifi_done_state ds;
    int rc = 0;

    wifi_done_init(&ds);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 1, &rc), WIFI_DONE_NOT_FOUND);

    /* Record 1..10; ring holds the last 8 (3..10), gens 1/2 are expired
     * rather than "still pending" (waiter must get -ESTALE, not hang). */
    for (uint32_t g = 1; g <= 10; g++) {
        wifi_done_record(&ds, g, (int)g * 10);
    }
    CHECK_EQ_INT(wifi_done_lookup(&ds, 1, &rc), WIFI_DONE_EXPIRED);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 2, &rc), WIFI_DONE_EXPIRED);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 3, &rc), WIFI_DONE_FOUND);
    CHECK_EQ_INT(rc, 30);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 10, &rc), WIFI_DONE_FOUND);
    CHECK_EQ_INT(rc, 100);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 11, &rc), WIFI_DONE_NOT_FOUND);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 0, &rc), WIFI_DONE_EXPIRED);
    CHECK_EQ_INT(wifi_done_lookup(NULL, 1, &rc), WIFI_DONE_EXPIRED);

    /* Wrap-safe expiry comparison. */
    wifi_done_init(&ds);
    wifi_done_record(&ds, 0xFFFFFFFEu, 7);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 0xFFFFFFFFu, &rc),
                 WIFI_DONE_NOT_FOUND);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 0xFFFFFFFEu, &rc),
                 WIFI_DONE_FOUND);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 0xFFFFFFFDu, &rc),
                 WIFI_DONE_EXPIRED);
    wifi_done_record(&ds, 2u, 9);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 0xFFFFFFFFu, &rc),
                 WIFI_DONE_EXPIRED);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 1u, &rc), WIFI_DONE_EXPIRED);
    CHECK_EQ_INT(wifi_done_lookup(&ds, 2u, &rc), WIFI_DONE_FOUND);
    CHECK_EQ_INT(rc, 9);
}

static void test_disconnect_complete_and_ap_role(void)
{
    /* DISCONNECT_COMPLETE accepted only during STA teardown/attempt phases */
    CHECK(wifi_phase_accepts_disconnect_complete(WIFI_PHASE_STA_STOPPING));
    CHECK(wifi_phase_accepts_disconnect_complete(WIFI_PHASE_STA_CONNECTING));
    CHECK(wifi_phase_accepts_disconnect_complete(WIFI_PHASE_STA_DHCP));
    CHECK(wifi_phase_accepts_disconnect_complete(WIFI_PHASE_STA_RECONNECTING));
    CHECK(!wifi_phase_accepts_disconnect_complete(WIFI_PHASE_OFF));
    CHECK(!wifi_phase_accepts_disconnect_complete(WIFI_PHASE_AP_RUNNING));
    CHECK(!wifi_phase_accepts_disconnect_complete(WIFI_PHASE_AP_STARTING));
    CHECK(!wifi_phase_accepts_disconnect_complete(WIFI_PHASE_STA_CONNECTED));
    CHECK(!wifi_phase_accepts_disconnect_complete(WIFI_PHASE_RECOVERY));

    /* Late AP_ENABLE may only be converted to RECOVERY from OFF. */
    CHECK(!wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_OFF));
    CHECK(!wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_AP_STARTING));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_AP_RUNNING));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_AP_STOPPING));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_STA_CONNECTING));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_STA_CONNECTED));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_STA_RECONNECTING));
    CHECK(wifi_phase_rejects_ap_enable_mutation(WIFI_PHASE_RECOVERY));

    /* AP role verification */
    CHECK(wifi_ap_role_acceptable(true, true, true, true, true));
    CHECK(wifi_ap_role_acceptable(true, true, true, false, false));
    CHECK(!wifi_ap_role_acceptable(false, true, true, true, true));
    CHECK(!wifi_ap_role_acceptable(true, false, true, true, true));
    CHECK(!wifi_ap_role_acceptable(true, true, false, false, false));
    CHECK(!wifi_ap_role_acceptable(true, true, true, true, false));
}

/* Verify the real net_mgmt dispatch rule with Zephyr's field layout:
 * layer/layer-code must match exactly per callback; ORing L2 WiFi and L3
 * IPv4 masks into one callback matches NOTHING. */
#define NM_EVENT(layer, code, cmd) \
    (0x8000000000000000ULL | 0x4000000000000000ULL | \
     (((uint64_t)(layer) & 0x3U) << 60) | \
     (((uint64_t)(code) & 0x7FU) << 52) | (uint64_t)(cmd))
#define NM_L2_WIFI_CMD(n) NM_EVENT(1, 0x0D, (1ULL << (n)))
#define NM_L3_IPV4_CMD(n) NM_EVENT(2, 0x03, (1ULL << (n)))

static void test_event_mask_matching(void)
{
    const uint64_t ap_ev[] = {
        NM_L2_WIFI_CMD(0), NM_L2_WIFI_CMD(1),
        NM_L2_WIFI_CMD(2), NM_L2_WIFI_CMD(3),
    };
    const uint64_t sta_ev[] = {
        NM_L2_WIFI_CMD(4), NM_L2_WIFI_CMD(5), NM_L2_WIFI_CMD(6),
    };
    const uint64_t ip_ev[] = {
        NM_L3_IPV4_CMD(0), NM_L3_IPV4_CMD(1), NM_L3_IPV4_CMD(2),
    };
    uint64_t wifi_mask = 0;
    uint64_t ipv4_mask = 0;
    int wifi_hits = 0;
    int ipv4_hits = 0;

    for (size_t i = 0; i < sizeof(ap_ev) / sizeof(ap_ev[0]); i++) {
        wifi_mask |= ap_ev[i];
    }
    for (size_t i = 0; i < sizeof(sta_ev) / sizeof(sta_ev[0]); i++) {
        wifi_mask |= sta_ev[i];
    }
    for (size_t i = 0; i < sizeof(ip_ev) / sizeof(ip_ev[0]); i++) {
        ipv4_mask |= ip_ev[i];
    }
    CHECK(wifi_nm_mask_layer_code_ok(wifi_mask, 1, 0x0D));
    CHECK(!wifi_nm_mask_layer_code_ok(wifi_mask, 2, 0x03));
    CHECK(wifi_nm_mask_layer_code_ok(ipv4_mask, 2, 0x03));
    CHECK(!wifi_nm_mask_layer_code_ok(ipv4_mask, 1, 0x0D));

    /* Every WiFi event reaches the WiFi callback and no IPv4 event does. */
    for (size_t i = 0; i < sizeof(ap_ev) / sizeof(ap_ev[0]); i++) {
        CHECK(wifi_nm_callback_matches(ap_ev[i], wifi_mask));
        CHECK(!wifi_nm_callback_matches(ap_ev[i], ipv4_mask));
    }
    for (size_t i = 0; i < sizeof(sta_ev) / sizeof(sta_ev[0]); i++) {
        CHECK(wifi_nm_callback_matches(sta_ev[i], wifi_mask));
        CHECK(!wifi_nm_callback_matches(sta_ev[i], ipv4_mask));
    }
    for (size_t i = 0; i < sizeof(ip_ev) / sizeof(ip_ev[0]); i++) {
        CHECK(wifi_nm_callback_matches(ip_ev[i], ipv4_mask));
        CHECK(!wifi_nm_callback_matches(ip_ev[i], wifi_mask));
    }

    /* Reproduce the R2-B1 regression: ORing both masks into one callback
     * yields layer 3 / code 0x0F and matches ZERO events. */
    {
        uint64_t merged = wifi_mask | ipv4_mask;

        CHECK(!wifi_nm_mask_layer_code_ok(merged, 1, 0x0D));
        CHECK(!wifi_nm_mask_layer_code_ok(merged, 2, 0x03));
        for (size_t i = 0; i < sizeof(ap_ev) / sizeof(ap_ev[0]); i++) {
            CHECK(!wifi_nm_callback_matches(ap_ev[i], merged));
        }
        for (size_t i = 0; i < sizeof(sta_ev) / sizeof(sta_ev[0]); i++) {
            CHECK(!wifi_nm_callback_matches(sta_ev[i], merged));
        }
        for (size_t i = 0; i < sizeof(ip_ev) / sizeof(ip_ev[0]); i++) {
            CHECK(!wifi_nm_callback_matches(ip_ev[i], merged));
        }
    }

    /* Dispatch model: two separate callbacks deliver 100% of events once. */
    for (size_t i = 0; i < sizeof(ap_ev) / sizeof(ap_ev[0]); i++) {
        if (wifi_nm_callback_matches(ap_ev[i], wifi_mask)) wifi_hits++;
        if (wifi_nm_callback_matches(ap_ev[i], ipv4_mask)) ipv4_hits++;
    }
    for (size_t i = 0; i < sizeof(sta_ev) / sizeof(sta_ev[0]); i++) {
        if (wifi_nm_callback_matches(sta_ev[i], wifi_mask)) wifi_hits++;
        if (wifi_nm_callback_matches(sta_ev[i], ipv4_mask)) ipv4_hits++;
    }
    for (size_t i = 0; i < sizeof(ip_ev) / sizeof(ip_ev[0]); i++) {
        if (wifi_nm_callback_matches(ip_ev[i], wifi_mask)) wifi_hits++;
        if (wifi_nm_callback_matches(ip_ev[i], ipv4_mask)) ipv4_hits++;
    }
    CHECK_EQ_INT(wifi_hits, 7);
    CHECK_EQ_INT(ipv4_hits, 3);
}

static void test_rereview3_helpers(void)
{
    /* Reconnect cancel is generation-bound: a newer transfer is never hit. */
    CHECK(wifi_reconnect_should_cancel_xfer(true, 15, 15));
    CHECK(!wifi_reconnect_should_cancel_xfer(true, 16, 15));
    CHECK(!wifi_reconnect_should_cancel_xfer(false, 15, 15));
    CHECK(!wifi_reconnect_should_cancel_xfer(true, 0, 0));

    /* PAIR=reset OFF wait/quiescence decision. */
    CHECK(wifi_pair_off_wait_ok(0, 0, false, false));
    CHECK(!wifi_pair_off_wait_ok(-EAGAIN, 0, false, false));
    CHECK(!wifi_pair_off_wait_ok(0, -EIO, false, false));
    CHECK(!wifi_pair_off_wait_ok(0, 0, true, false));
    CHECK(!wifi_pair_off_wait_ok(0, 0, false, true));
    CHECK(wifi_radio_idle_off_allowed(false, false));
    CHECK(!wifi_radio_idle_off_allowed(true, false));
    CHECK(!wifi_radio_idle_off_allowed(false, true));

    /* Interface state classification: only terminal states may fail an
     * attempt; failed status query is never positive stop proof. */
    CHECK(wifi_iface_state_is_in_progress(3)); /* scanning */
    CHECK(wifi_iface_state_is_in_progress(4));
    CHECK(wifi_iface_state_is_in_progress(5));
    CHECK(wifi_iface_state_is_in_progress(7));
    CHECK(wifi_iface_state_is_in_progress(8));
    CHECK(!wifi_iface_state_is_in_progress(0));
    CHECK(!wifi_iface_state_is_in_progress(2));
    CHECK(wifi_iface_state_is_in_progress(6));
    CHECK(!wifi_iface_state_is_in_progress(9));
    CHECK(wifi_proto_stop_confirmed(true, 0));
    CHECK(wifi_proto_stop_confirmed(true, 2));
    CHECK(!wifi_proto_stop_confirmed(true, 6));
    CHECK(!wifi_proto_stop_confirmed(true, 9));
    CHECK(!wifi_proto_stop_confirmed(false, 0));

    /* AP client duplicate/stale event decisions. */
    CHECK(wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, true,
                                      false, false));
    CHECK(!wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, true,
                                       true, true)); /* duplicate */
    CHECK(wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, true,
                                      true, false)); /* replacement */
    CHECK(wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, false,
                                      true, true));
    CHECK(!wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, false,
                                       false, false)); /* unknown stale */
    CHECK(!wifi_ap_client_event_accept(WIFI_PHASE_AP_RUNNING, false,
                                       true, false)); /* other MAC */
    CHECK(!wifi_ap_client_event_accept(WIFI_PHASE_STA_CONNECTED, true,
                                       false, false));
    CHECK(!wifi_ap_client_event_accept(WIFI_PHASE_AP_STOPPING, false,
                                       true, true));

    /* Deferred IPv4 work must match current CONNECTED session. */
    CHECK(wifi_ipv4_evt_session_matches(WIFI_PHASE_STA_CONNECTED, 7, 7));
    CHECK(!wifi_ipv4_evt_session_matches(WIFI_PHASE_STA_CONNECTED, 8, 7));
    CHECK(!wifi_ipv4_evt_session_matches(WIFI_PHASE_STA_RECONNECTING, 7, 7));
    CHECK(!wifi_ipv4_evt_session_matches(WIFI_PHASE_STA_DHCP, 7, 7));

    /* Serialized notify gate: only matching phase/session may send. */
    CHECK(wifi_notify_send_allowed(WIFI_NOTIFY_KIND_STA_CONNECTED,
                                   WIFI_PHASE_STA_CONNECTED, 4, 4));
    CHECK(!wifi_notify_send_allowed(WIFI_NOTIFY_KIND_STA_CONNECTED,
                                    WIFI_PHASE_STA_CONNECTED, 5, 4));
    CHECK(!wifi_notify_send_allowed(WIFI_NOTIFY_KIND_STA_CONNECTED,
                                    WIFI_PHASE_STA_RECONNECTING, 4, 4));
    CHECK(wifi_notify_send_allowed(WIFI_NOTIFY_KIND_STA_DISCONNECTED,
                                   WIFI_PHASE_STA_RECONNECTING, 4, 4));
    CHECK(!wifi_notify_send_allowed(WIFI_NOTIFY_KIND_STA_DISCONNECTED,
                                    WIFI_PHASE_OFF, 4, 4));
    CHECK(!wifi_notify_send_allowed(99, WIFI_PHASE_STA_CONNECTED, 4, 4));
}

static void test_rereview4_helpers(void)
{
    const uint8_t mac_a[6] = { 0x02, 0x43, 0x00, 0x00, 0x00, 0x0A };
    const uint8_t mac_b[6] = { 0x02, 0x43, 0x00, 0x00, 0x00, 0x0B };
    uint8_t mac[6];
    bool connected;

    /* AP single-client event step: CONNECTED(B) cannot overwrite tracked A. */
    memcpy(mac, mac_a, sizeof(mac));
    connected = true;
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, true, mac_b),
                 WIFI_AP_CLIENT_STEP_CONFLICT);
    CHECK(connected);
    CHECK(memcmp(mac, mac_a, sizeof(mac)) == 0);

    /* Delayed DISCONNECTED(A) followed by reconnect CONNECTED(A) coalesces
     * to the same connected state (no net disconnect destructive action). */
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, false, mac_a),
                 WIFI_AP_CLIENT_STEP_DISCONNECT);
    CHECK(!connected);
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, true, mac_a),
                 WIFI_AP_CLIENT_STEP_CONNECT);
    CHECK(connected);
    CHECK(memcmp(mac, mac_a, sizeof(mac)) == 0);
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, true, mac_a),
                 WIFI_AP_CLIENT_STEP_REFRESH);
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, false, mac_b),
                 WIFI_AP_CLIENT_STEP_IGNORE);

    /* Real handoff requires the tracked client's disconnect first. */
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, false, mac_a),
                 WIFI_AP_CLIENT_STEP_DISCONNECT);
    CHECK_EQ_INT(wifi_ap_client_event_step(&connected, mac, true, mac_b),
                 WIFI_AP_CLIENT_STEP_CONNECT);
    CHECK(memcmp(mac, mac_b, sizeof(mac)) == 0);

    /* Lease loss is confirmed only when no BOUND lease and no address. */
    CHECK(wifi_lease_loss_confirmed(false, false, true));
    CHECK(!wifi_lease_loss_confirmed(true, false, true));
    CHECK(!wifi_lease_loss_confirmed(true, true, true));
    CHECK(!wifi_lease_loss_confirmed(false, true, true));
    CHECK(!wifi_lease_loss_confirmed(false, false, false));

    /* Recovery token uses the original failed generation, not latest. */
    CHECK(wifi_recovery_token_current(5, 5));
    CHECK(!wifi_recovery_token_current(5, 6));
    CHECK(!wifi_recovery_token_current(0, 5));
    CHECK(!wifi_recovery_token_current(0, 0));

    /* AP_ENABLE accepted arms possible-active protocol tracking. */
    CHECK(wifi_ap_proto_possible_after_enable(0));
    CHECK(!wifi_ap_proto_possible_after_enable(-EIO));
    CHECK(!wifi_ap_proto_possible_after_enable(-EBUSY));
}

static void test_rereview5_helpers(void)
{
    enum wifi_sta_link_probe p;

    /* Full link-probe classification. */
    CHECK_EQ_INT(wifi_sta_link_probe_classify(false, 9, true, true),
                 WIFI_STA_LINK_QUERY_FAILED);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 9, true, true),
                 WIFI_STA_LINK_OK);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 9, false, true),
                 WIFI_STA_LINK_LOST);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 9, true, false),
                 WIFI_STA_LINK_LOST);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 3, true, true),
                 WIFI_STA_LINK_TRANSIENT);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 6, true, true),
                 WIFI_STA_LINK_TRANSIENT);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 8, true, true),
                 WIFI_STA_LINK_TRANSIENT);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 10, true, true),
                 WIFI_STA_LINK_TRANSIENT);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 0, true, true),
                 WIFI_STA_LINK_LOST);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 1, true, true),
                 WIFI_STA_LINK_LOST);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 2, true, true),
                 WIFI_STA_LINK_LOST);

    /* Associate wake model: a CONNECT/DISCONNECT wake (no attempt id) is
     * only a wake. Even a DISCONNECTED probe at t>100ms does not terminate
     * before the independent deadline; recovery to COMPLETED commits. */
    p = wifi_sta_link_probe_classify(true, 0, false, false);
    CHECK_EQ_INT(p, WIFI_STA_LINK_LOST);
    CHECK(p != WIFI_STA_LINK_OK); /* old late disconnect: keep waiting */
    p = wifi_sta_link_probe_classify(false, 0, false, false);
    CHECK_EQ_INT(p, WIFI_STA_LINK_QUERY_FAILED); /* first query failed */
    p = wifi_sta_link_probe_classify(true, 9, true, true);
    CHECK_EQ_INT(p, WIFI_STA_LINK_OK); /* second probe recovered -> commit */
    CHECK_EQ_INT(wifi_sta_link_probe_classify(true, 5, true, true),
                 WIFI_STA_LINK_TRANSIENT);

    /* DHCP bound model: a single query failure/transient probe must keep
     * waiting; only a full OK commits, and timeout uses classification. */
    p = wifi_sta_link_probe_classify(false, 9, true, true);
    CHECK_EQ_INT(p, WIFI_STA_LINK_QUERY_FAILED);
    CHECK(p != WIFI_STA_LINK_OK); /* keep waiting after BOUND */
    p = wifi_sta_link_probe_classify(true, 9, true, true);
    CHECK_EQ_INT(p, WIFI_STA_LINK_OK);
    p = wifi_sta_link_probe_classify(true, 6, true, true);
    CHECK_EQ_INT(p, WIFI_STA_LINK_TRANSIENT);
    CHECK(p != WIFI_STA_LINK_OK);
    p = wifi_sta_link_probe_classify(true, 0, false, false);
    CHECK_EQ_INT(p, WIFI_STA_LINK_LOST);
}

/* R5 associate/DHCP wake-only models: a DISCONNECT_RESULT has no attempt
 * id. Even after 100 ms, an old disconnect wake while the interface is
 * transiently DISCONNECTED must not fail the attempt before the independent
 * deadline. Query failure followed by a recovered COMPLETED probe commits;
 * DHCP BOUND with one failed query keeps waiting. */
enum r5_wake_decision {
    R5_WAIT = 0,
    R5_COMMIT,
    R5_DEADLINE_FAIL,
};

static enum r5_wake_decision r5_associate_decision(
    enum wifi_sta_link_probe probe, bool deadline_expired)
{
    if (probe == WIFI_STA_LINK_OK) {
        return R5_COMMIT;
    }
    return deadline_expired ? R5_DEADLINE_FAIL : R5_WAIT;
}

static enum r5_wake_decision r5_dhcp_decision(
    bool bound, enum wifi_sta_link_probe probe, bool deadline_expired)
{
    if (bound && probe == WIFI_STA_LINK_OK) {
        return R5_COMMIT;
    }
    return deadline_expired ? R5_DEADLINE_FAIL : R5_WAIT;
}

static void test_r5_associate_and_dhcp_models(void)
{
    enum wifi_sta_link_probe p;

    /* Late old disconnect (>100 ms): state temporarily DISCONNECTED. */
    p = wifi_sta_link_probe_classify(true, 0, false, false);
    CHECK_EQ_INT(p, WIFI_STA_LINK_LOST);
    CHECK_EQ_INT(r5_associate_decision(p, false), R5_WAIT);
    /* First probe query failed, second recovered COMPLETED. */
    p = wifi_sta_link_probe_classify(false, 0, false, false);
    CHECK_EQ_INT(r5_associate_decision(p, false), R5_WAIT);
    p = wifi_sta_link_probe_classify(true, 9, true, true);
    CHECK_EQ_INT(r5_associate_decision(p, false), R5_COMMIT);
    /* Transient/associated states still wait; only deadline fails. */
    p = wifi_sta_link_probe_classify(true, 6, true, true);
    CHECK_EQ_INT(r5_associate_decision(p, false), R5_WAIT);
    CHECK_EQ_INT(r5_associate_decision(p, true), R5_DEADLINE_FAIL);

    /* DHCP BOUND + single query failure must keep waiting, then commit. */
    p = wifi_sta_link_probe_classify(false, 9, true, true);
    CHECK_EQ_INT(r5_dhcp_decision(true, p, false), R5_WAIT);
    /* Late disconnect during DHCP with DISCONNECTED snapshot waits. */
    p = wifi_sta_link_probe_classify(true, 0, false, false);
    CHECK_EQ_INT(r5_dhcp_decision(true, p, false), R5_WAIT);
    /* Second probe recovers COMPLETED -> commit. */
    p = wifi_sta_link_probe_classify(true, 9, true, true);
    CHECK_EQ_INT(r5_dhcp_decision(true, p, false), R5_COMMIT);
    /* Deadline fails only after wait. */
    p = wifi_sta_link_probe_classify(true, 2, false, false);
    CHECK_EQ_INT(r5_dhcp_decision(true, p, false), R5_WAIT);
    CHECK_EQ_INT(r5_dhcp_decision(true, p, true), R5_DEADLINE_FAIL);
    CHECK_EQ_INT(r5_dhcp_decision(false, p, true), R5_DEADLINE_FAIL);
}

/* F1: RPU/coex teardown guard + association deadline alignment.
 * A recovery teardown may run after net_if_down already removed the FMAC/RPU
 * context; coex commands must only be issued while both flags agree that the
 * interface/RPU is still alive. The local association deadline must expire
 * strictly before the NCS supplicant's own timeout disconnect. */
static void test_f1_coex_guard_and_deadline_alignment(void)
{
    /* RPU active tracking after iface bring-up: up on successful
     * net_if_up, retained when already admin-up, false otherwise. */
    CHECK(wifi_rpu_active_after_ensure_up(true, true));
    CHECK(wifi_rpu_active_after_ensure_up(true, false));
    CHECK(wifi_rpu_active_after_ensure_up(false, true));
    CHECK(!wifi_rpu_active_after_ensure_up(false, false));

    /* RPU active tracked through teardown: only a confirmed admin-down
     * clears it; an incomplete teardown with iface still up keeps it. */
    CHECK(wifi_rpu_active_after_teardown(true, true));
    CHECK(!wifi_rpu_active_after_teardown(true, false));
    CHECK(!wifi_rpu_active_after_teardown(false, true));
    CHECK(!wifi_rpu_active_after_teardown(false, false));

    /* Coex ops (PTA config / HW reset) allowed only on a live RPU+iface. */
    CHECK(wifi_coex_op_allowed(true, true));
    CHECK(!wifi_coex_op_allowed(true, false));
    CHECK(!wifi_coex_op_allowed(false, true));
    CHECK(!wifi_coex_op_allowed(false, false));

    /* Local deadline equals configured timeout; NCS fires at timeout + 1
     * poll (about timeout+1 s), so the worker always expires first. */
    CHECK_EQ_INT(wifi_sta_assoc_deadline_ms(15), 15000);
    CHECK_EQ_INT(wifi_sta_assoc_deadline_ms(5), 5000);
    CHECK_EQ_INT(wifi_sta_assoc_deadline_ms(60), 60000);
    for (uint32_t t = 5U; t <= 60U; t++) {
        uint32_t local = wifi_sta_assoc_deadline_ms(t);
        uint32_t supp = (t + WIFI_STA_SUPP_STATUS_POLL_S) * 1000U;

        CHECK(local < supp);
        CHECK(wifi_sta_deadline_precedes_supp_timeout(t));
    }
    /* A zero timeout disables the NCS timer; never claim alignment. */
    CHECK(!wifi_sta_deadline_precedes_supp_timeout(0));
}

/* PLAN S1: RPU cold-boot lifecycle truth table.
 * WIFI_FLAG_RPU_ACTIVE and the admin-up bit must be cleared only after a
 * confirmed admin-down, and re-set only when both net_if_up and wifi_ready
 * succeed.  Coex operations are permitted exactly when both are true. */
static void test_rpu_cold_boot_truth_table(void)
{
    struct wifi_rpu_lifecycle s;

    /* Standalone helper: cold-boot re-enable needs both successes. */
    CHECK(wifi_rpu_cold_boot_ready(true, true));
    CHECK(!wifi_rpu_cold_boot_ready(true, false));
    CHECK(!wifi_rpu_cold_boot_ready(false, true));
    CHECK(!wifi_rpu_cold_boot_ready(false, false));

    /* Coex guard truth table over all four (active, admin) combinations. */
    for (int active = 0; active <= 1; active++) {
        for (int admin = 0; admin <= 1; admin++) {
            struct wifi_rpu_lifecycle st = {
                .rpu_active = active != 0,
                .iface_admin_up = admin != 0,
                .phase = WIFI_RPU_BOOT_IDLE,
            };

            CHECK_EQ_INT(wifi_rpu_lifecycle_coex_allowed(&st),
                         (active != 0) && (admin != 0));
            CHECK_EQ_INT(wifi_rpu_lifecycle_coex_allowed(&st),
                         wifi_coex_op_allowed(active != 0, admin != 0));
        }
    }

    /* reset -> idle, no coex. */
    wifi_rpu_lifecycle_reset(&s);
    CHECK(!s.rpu_active);
    CHECK(!s.iface_admin_up);
    CHECK_EQ_INT(s.phase, WIFI_RPU_BOOT_IDLE);
    CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));

    /* ensure_up truth table (all four input combinations). */
    for (int up_ok = 0; up_ok <= 1; up_ok++) {
        for (int admin = 0; admin <= 1; admin++) {
            bool expect;

            wifi_rpu_lifecycle_reset(&s);
            expect = wifi_rpu_lifecycle_ensure_up(&s, up_ok != 0,
                                                  admin != 0);
            CHECK_EQ_INT(expect, (up_ok != 0) || (admin != 0));
            CHECK_EQ_INT(s.rpu_active, expect);
            CHECK_EQ_INT(s.iface_admin_up, admin != 0);
            CHECK_EQ_INT(s.phase, expect ? WIFI_RPU_BOOT_ACTIVE :
                                          WIFI_RPU_BOOT_IDLE);
            CHECK_EQ_INT(wifi_rpu_lifecycle_coex_allowed(&s),
                         expect && (admin != 0));
        }
    }

    /* Cold-boot park: unconfirmed admin-down never clears the flags;
     * confirmed admin-down clears both and forbids coex. */
    for (int active = 0; active <= 1; active++) {
        for (int admin = 0; admin <= 1; admin++) {
            wifi_rpu_lifecycle_reset(&s);
            s.rpu_active = active != 0;
            s.iface_admin_up = admin != 0;
            s.phase = (active || admin) ? WIFI_RPU_BOOT_ACTIVE :
                                          WIFI_RPU_BOOT_IDLE;

            CHECK(!wifi_rpu_lifecycle_cold_boot_park(&s, false));
            CHECK_EQ_INT(s.rpu_active, active != 0);
            CHECK_EQ_INT(s.iface_admin_up, admin != 0);

            CHECK(wifi_rpu_lifecycle_cold_boot_park(&s, true));
            CHECK(!s.rpu_active);
            CHECK(!s.iface_admin_up);
            CHECK_EQ_INT(s.phase, WIFI_RPU_BOOT_PARKED);
            CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
            /* Repeating park is idempotent. */
            CHECK(wifi_rpu_lifecycle_cold_boot_park(&s, true));
            CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
        }
    }

    /* Cold-boot re-enable truth table (net_if_up x wifi_ready). */
    for (int up_ok = 0; up_ok <= 1; up_ok++) {
        for (int ready = 0; ready <= 1; ready++) {
            bool expect = (up_ok != 0) && (ready != 0);

            wifi_rpu_lifecycle_reset(&s);
            CHECK_EQ_INT(wifi_rpu_lifecycle_cold_boot_ensure_up(
                             &s, up_ok != 0, ready != 0),
                         expect);
            CHECK_EQ_INT(s.rpu_active, expect);
            CHECK_EQ_INT(s.iface_admin_up, up_ok != 0);
            CHECK_EQ_INT(s.phase, expect ? WIFI_RPU_BOOT_ACTIVE :
                                          WIFI_RPU_BOOT_IDLE);
            CHECK_EQ_INT(wifi_rpu_lifecycle_coex_allowed(&s), expect);
        }
    }

    /* Teardown truth table (admin_down_confirmed). */
    for (int active = 0; active <= 1; active++) {
        for (int admin = 0; admin <= 1; admin++) {
            wifi_rpu_lifecycle_reset(&s);
            s.rpu_active = active != 0;
            s.iface_admin_up = admin != 0;

            CHECK(!wifi_rpu_lifecycle_teardown(&s, false));
            CHECK_EQ_INT(s.rpu_active, active != 0);
            CHECK_EQ_INT(s.iface_admin_up, admin != 0);

            CHECK(wifi_rpu_lifecycle_teardown(&s, true));
            CHECK(!s.rpu_active);
            CHECK(!s.iface_admin_up);
            CHECK_EQ_INT(s.phase, WIFI_RPU_BOOT_IDLE);
            CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
        }
    }

    /* End-to-end cold boot sequence: active -> park -> failed ready ->
    * successful ready -> confirmed teardown. */
    wifi_rpu_lifecycle_reset(&s);
    CHECK(wifi_rpu_lifecycle_ensure_up(&s, true, true));
    CHECK(wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(!wifi_rpu_lifecycle_cold_boot_park(&s, false));
    CHECK(wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(wifi_rpu_lifecycle_cold_boot_park(&s, true));
    CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(!wifi_rpu_lifecycle_cold_boot_ensure_up(&s, true, false));
    CHECK(s.iface_admin_up);
    CHECK(!s.rpu_active);
    CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(!wifi_rpu_lifecycle_cold_boot_ensure_up(&s, false, true));
    CHECK(!s.iface_admin_up);
    CHECK(!s.rpu_active);
    CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(wifi_rpu_lifecycle_cold_boot_ensure_up(&s, true, true));
    CHECK(s.iface_admin_up);
    CHECK(s.rpu_active);
    CHECK(wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(!wifi_rpu_lifecycle_teardown(&s, false));
    CHECK(wifi_rpu_lifecycle_coex_allowed(&s));
    CHECK(wifi_rpu_lifecycle_teardown(&s, true));
    CHECK(!s.rpu_active);
    CHECK(!s.iface_admin_up);
    CHECK(!wifi_rpu_lifecycle_coex_allowed(&s));

    /* NULL-safety. */
    wifi_rpu_lifecycle_reset(NULL);
    CHECK(!wifi_rpu_lifecycle_ensure_up(NULL, true, true));
    CHECK(!wifi_rpu_lifecycle_cold_boot_park(NULL, true));
    CHECK(!wifi_rpu_lifecycle_cold_boot_ensure_up(NULL, true, true));
    CHECK(!wifi_rpu_lifecycle_teardown(NULL, true));
    CHECK(!wifi_rpu_lifecycle_coex_allowed(NULL));
}

int main(void)
{
    test_connect_classification();
    test_reconnect_policy();
    test_mac_derivation();
    test_idle_timer();
    test_idle_tokens();
    test_generation_cancellation();
    test_revert_isolation();
    test_phase_filters();
    test_commit_and_teardown_gates();
    test_snapshot_helpers();
    test_snapshot_lock_contention();
    test_generation_cross_target();
    test_done_ring_expiry();
    test_disconnect_complete_and_ap_role();
    test_event_mask_matching();
    test_rereview3_helpers();
    test_rereview4_helpers();
    test_rereview5_helpers();
    test_r5_associate_and_dhcp_models();
    test_f1_coex_guard_and_deadline_alignment();
    test_rpu_cold_boot_truth_table();

    printf("wifi_sta_policy: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
