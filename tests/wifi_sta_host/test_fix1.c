/*
 * FIX1 host tests: real pure-C logic added/used by the firmware fixes.
 *
 * Covers:
 *  - config settings decode (long -> short appended replay leaves no tail);
 *  - atomic UDP record build/validate/CRC/tombstone;
 *  - foreground reconnect retry decision (2s/5s/10s x 3 rounds);
 *  - radio owner admission (scan vs worker/OTA/owner reset) and OFF checks;
 *  - after_reply session-generation gate;
 *  - BLE pairing-complete/access decisions (unbonded, marker write failure,
 *    known bond, new bond);
 *  - OTA forced-OFF tracker with real rc, terminal failure fence, scan wait.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config_store_policy.h"
#include "wifi_sta_policy.h"
#include "ble_bond_policy.h"
#include "owner_reset_policy.h"
#include "ota_wifi_policy.h"

static int checks;
static int failed;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failed++;                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                    \
    } while (0)

static void test_config_setting_decode(void)
{
    char field[16];

    /* Long value first, then the shorter appended value (replay order). */
    memset(field, 'X', sizeof(field));
    CHECK(config_setting_decode(field, sizeof(field), true,
                                "LongRouterName", 14) == 14);
    CHECK(strcmp(field, "LongRouterName") == 0);
    CHECK(config_setting_decode(field, sizeof(field), true,
                                "Home", 4) == 4);
    CHECK(strcmp(field, "Home") == 0);
    for (size_t i = 5; i < sizeof(field); i++) {
        CHECK(field[i] == '\0');
    }

    /* Full-size string without NUL: last byte is forced NUL. */
    char raw[8];
    memset(raw, 'A', sizeof(raw));
    CHECK(config_setting_decode(field, 8, true, raw, sizeof(raw)) == 8);
    CHECK(field[7] == '\0');
    CHECK(strncmp(field, "AAAAAAA", 7) == 0);

    /* Non-string field is zeroed then copied; short value clears tail. */
    uint16_t port = 0xFFFF;
    uint8_t buf[4];
    CHECK(config_setting_decode(buf, sizeof(buf), false, &port, 2) == 2);
    CHECK(buf[2] == 0 && buf[3] == 0);
    port = 0x1234;
    uint8_t tmp[2] = { 0x34, 0x12 };
    CHECK(config_setting_decode(&port, sizeof(port), false, tmp,
                                sizeof(tmp)) == 2);
    CHECK(port == 0x1234);

    /* NULL source clears the whole field. */
    memset(field, 'Z', sizeof(field));
    CHECK(config_setting_decode(field, sizeof(field), true, NULL, 0) == 0);
    for (size_t i = 0; i < sizeof(field); i++) {
        CHECK(field[i] == '\0');
    }
}

static void test_udp_record(void)
{
    struct clip_udp_record r;
    struct clip_udp_record blank;

    CHECK(sizeof(struct clip_udp_record) == 52U);
    clip_udp_record_init(&r, "192.168.100.200", 8089, true,
                         "0123456789abcdef");
    CHECK(clip_udp_record_validate(&r));
    CHECK(!clip_udp_record_disabled(&r));
    CHECK(strcmp(r.host, "192.168.100.200") == 0);
    CHECK(r.port == 8089);
    CHECK(r.auto_join == 1);
    CHECK(strcmp(r.token, "0123456789abcdef") == 0);

    /* Bit flip invalidates CRC; no mixed/old target accepted. */
    struct clip_udp_record bad = r;
    bad.port = 8088;
    CHECK(!clip_udp_record_validate(&bad));
    bad = r;
    bad.host[0] = '9';
    CHECK(!clip_udp_record_validate(&bad));
    bad = r;
    bad.token[15] = 'g';
    bad.crc = 0;
    CHECK(!clip_udp_record_validate(&bad));

    /* Blank tombstone. */
    clip_udp_record_clear(&blank);
    CHECK(clip_udp_record_validate(&blank));
    CHECK(clip_udp_record_disabled(&blank));
    CHECK(blank.host[0] == '\0' && blank.port == 0 && blank.auto_join == 0 &&
          blank.token[0] == '\0');

    /* Replacing a target: same IP token rotation produces a different record
     * (new CRC/contents). */
    struct clip_udp_record rot;
    clip_udp_record_init(&rot, r.host, r.port, true, "fedcba9876543210");
    CHECK(clip_udp_record_validate(&rot));
    CHECK(memcmp(&rot, &r, sizeof(r)) != 0);

    /* Host-empty record with a port or token is rejected. */
    struct clip_udp_record incoherent;
    clip_udp_record_init(&incoherent, "", 8089, false, "");
    CHECK(!clip_udp_record_validate(&incoherent));
    clip_udp_record_init(&incoherent, "", 0, false, "0123456789abcdef");
    CHECK(!clip_udp_record_validate(&incoherent));
    clip_udp_record_init(&incoherent, "10.0.0.1", 0, false, "");
    CHECK(!clip_udp_record_validate(&incoherent));

    /* Oversize host/token input is truncated and NUL-terminated. */
    char long_host[40];
    char long_tok[40];
    memset(long_host, '1', sizeof(long_host));
    long_host[sizeof(long_host) - 1] = '\0';
    memset(long_tok, 'a', sizeof(long_tok));
    long_tok[sizeof(long_tok) - 1] = '\0';
    clip_udp_record_init(&r, long_host, 8089, false, long_tok);
    CHECK(r.host[sizeof(r.host) - 1] == '\0');
    CHECK(r.token[sizeof(r.token) - 1] == '\0');
    CHECK(clip_udp_record_validate(&r));
}

static void test_reconnect_retry_decision(void)
{
    enum wifi_sta_reconnect_decision dec;
    uint32_t delay = 0;
    uint8_t next = 0;

    /* Round 0 fails -> retry in 5 s (attempt 1). Initial 2 s delay was
     * scheduled by link loss. */
    CHECK(wifi_sta_reconnect_after_failure(true, false, true, true, 0, 3,
                                           &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_RETRY);
    CHECK(delay == 5000U);
    CHECK(next == 1);
    /* Round 1 fails -> retry in 10 s (attempt 2). */
    CHECK(wifi_sta_reconnect_after_failure(true, false, true, true, 1, 3,
                                           &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_RETRY);
    CHECK(delay == 10000U);
    CHECK(next == 2);
    /* Round 2 fails -> exhausted: exactly 3 rounds total. */
    CHECK(!wifi_sta_reconnect_after_failure(true, false, true, true, 2, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_EXHAUST);

    /* Delay sequence helper still matches 2s/5s/10s. */
    CHECK(wifi_sta_reconnect_delay_ms(0) == 2000U);
    CHECK(wifi_sta_reconnect_delay_ms(1) == 5000U);
    CHECK(wifi_sta_reconnect_delay_ms(2) == 10000U);
    CHECK(wifi_sta_reconnect_delay_ms(9) == 10000U);

    /* Canceled / no longer wanted / wrong mode -> abort (never schedule). */
    CHECK(!wifi_sta_reconnect_after_failure(true, true, true, true, 0, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_ABORT);
    CHECK(!wifi_sta_reconnect_after_failure(true, false, false, true, 0, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_ABORT);
    CHECK(!wifi_sta_reconnect_after_failure(true, false, true, false, 0, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_ABORT);

    /* Cleanup failure -> exhausted even with rounds left. */
    CHECK(!wifi_sta_reconnect_after_failure(false, false, true, true, 0, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_EXHAUST);
}

static void test_radio_owner_and_off(void)
{
    /* Scan admission matrix. */
    CHECK(wifi_radio_scan_allowed(false, false, false, false, false, false,
                                 false));
    CHECK(!wifi_radio_scan_allowed(true, false, false, false, false, false,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, true, false, false, false, false,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, false, true, false, false, false,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, false, false, true, false, false,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, false, false, false, true, false,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, false, false, false, false, true,
                                   false));
    CHECK(!wifi_radio_scan_allowed(false, false, false, false, false, false,
                                   true));

    /* ON admission: never beside scan/OTA/owner reset/recovery. */
    CHECK(wifi_radio_on_allowed(false, false, false, false));
    CHECK(!wifi_radio_on_allowed(true, false, false, false));
    CHECK(!wifi_radio_on_allowed(false, true, false, false));
    CHECK(!wifi_radio_on_allowed(false, false, true, false));
    CHECK(!wifi_radio_on_allowed(false, false, false, true));

    /* OFF: user OFF keeps AP pending BUSY; OTA OFF bypasses. */
    CHECK(!wifi_off_request_allowed(true, false));
    CHECK(wifi_off_request_allowed(true, true));
    CHECK(wifi_off_request_allowed(false, false));

    /* Verified OFF completion. */
    CHECK(wifi_off_completion_ok(true, 0, 0, false, false));
    CHECK(!wifi_off_completion_ok(true, 0, 0, true, false));
    CHECK(!wifi_off_completion_ok(true, 0, 0, false, true));
    CHECK(!wifi_off_completion_ok(true, 0, -EIO, false, false));
    CHECK(!wifi_off_completion_ok(false, 0, 0, false, false));
    CHECK(wifi_off_completion_ok(true, -EAGAIN, 0, false, false));
    CHECK(!wifi_off_completion_ok(true, -EAGAIN, 0, true, false));

    /* Delayed after_reply teardown: delivered + owner ok + same live STA
     * session only. */
    CHECK(wifi_after_reply_off_allowed(true, true, 7, 7, true, true));
    CHECK(!wifi_after_reply_off_allowed(false, true, 7, 7, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, false, 7, 7, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 7, 8, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 0, 0, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 7, 7, false, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 7, 7, true, false));
}

static void test_ble_pairing_plan(void)
{
    struct ble_pair_complete_plan p;

    /* Unbonded pairing: reject link, never disarm marker, fail closed. */
    ble_pair_complete_policy(false, true, true, true, &p);
    CHECK(!p.accept_connection);
    CHECK(p.keep_marker);
    CHECK(p.schedule_handoff);
    CHECK(!p.owner_conn_valid);
    CHECK(p.clear_sta_credentials);
    ble_pair_complete_policy(false, true, true, false, &p);
    CHECK(!p.accept_connection);
    CHECK(p.keep_marker);
    CHECK(!p.schedule_handoff);
    CHECK(!p.owner_conn_valid);

    /* New bonded owner with marker written: accept + handoff. */
    ble_pair_complete_policy(true, true, true, false, &p);
    CHECK(p.accept_connection);
    CHECK(p.schedule_handoff);
    CHECK(p.owner_conn_valid);
    CHECK(p.clear_sta_credentials);
    CHECK(p.regenerate_ap_password);

    /* New bond whose marker write failed: reject, keep marker. */
    ble_pair_complete_policy(true, true, false, true, &p);
    CHECK(!p.accept_connection);
    CHECK(p.keep_marker);
    CHECK(!p.owner_conn_valid);

    /* Old bonded peer reconnect: accept, no handoff. */
    ble_pair_complete_policy(true, false, true, false, &p);
    CHECK(p.accept_connection);
    CHECK(!p.schedule_handoff);
    CHECK(p.owner_conn_valid);
    CHECK(!p.clear_sta_credentials);
    CHECK(!p.regenerate_ap_password);
    /* Prior pending marker is not withdrawn by an old peer reconnect. */
    ble_pair_complete_policy(true, false, true, true, &p);
    CHECK(p.keep_marker);

    /* Command access gate. */
    CHECK(ble_owner_cmd_allowed(true, true, true, false));
    CHECK(!ble_owner_cmd_allowed(false, true, true, false));
    CHECK(!ble_owner_cmd_allowed(true, false, true, false));
    CHECK(!ble_owner_cmd_allowed(true, true, false, false));
    CHECK(!ble_owner_cmd_allowed(true, true, true, true));

    /* Bonding is mandatory. */
    CHECK(ble_pairing_accept_allowed(true));
    CHECK(!ble_pairing_accept_allowed(false));
}

static void test_owner_reset_gate(void)
{
    struct owner_reset_state s;

    owner_reset_state_boot(&s, true); /* marker loaded */
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));
    /* Marker cleared while cleanup still outstanding keeps the gate. */
    owner_reset_marker_cleared(&s);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    owner_reset_mark_clear_done(&s);
    CHECK(!owner_reset_wifi_allowed(&s));
    owner_reset_mark_regen_done(&s);
    CHECK(owner_reset_wifi_allowed(&s)); /* marker cleared + both done */

    owner_reset_state_begin(&s);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    owner_reset_state_begin(&s);
    CHECK(owner_reset_state_prearm(&s, false) == false);
    CHECK(owner_reset_state_prearm(&s, true) == true);
    owner_reset_state_disarm(&s, false);
    CHECK(!owner_reset_wifi_allowed(&s)); /* deletion failed: still gated */
    owner_reset_state_disarm(&s, true);
    CHECK(owner_reset_wifi_allowed(&s));
}

static void test_ota_tracker_real_rc_and_scan(void)
{
    struct ota_off_tracker t;
    struct ota_off_observation obs;
    uint32_t now = 1000U;

    memset(&t, 0, sizeof(t));
    memset(&obs, 0, sizeof(obs));
    ota_off_tracker_begin(&t, now);
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_running = true;
    /* First tick posts an OFF event. */
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_POST);
    uint32_t token = t.token;
    CHECK(t.state == OTA_OFF_STATE_POSTED);
    /* Dispatcher records the real accepted OFF generation. */
    CHECK(ota_off_tracker_delivery_result(&t, token, true, 42U, now));
    CHECK(t.state == OTA_OFF_STATE_WAIT_OFF);
    CHECK(t.gen == 42U);

    /* OFF completed with a real non-zero rc while recovering (non-terminal):
     * must NOT re-post (no recovery-gap storm), stays WAIT_OFF. */
    obs.now_ms = now + 200U;
    obs.req_done = true;
    obs.req_rc = -EIO;
    obs.wifi_recovering = true;
    obs.recovery_terminal = false;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_WAIT);
    CHECK(t.state == OTA_OFF_STATE_WAIT_OFF);
    CHECK(t.token == token);

    /* Terminal recovery failure -> FAILED fence, chunks blocked, no re-post. */
    obs.recovery_terminal = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_FAILED);
    CHECK(ota_off_tracker_failed(&t));
    CHECK(ota_off_tracker_fence(&t));
    CHECK(!ota_wifi_resume_allowed(&t, true));
    CHECK(ota_upload_chunk_blocked(true, ota_off_tracker_failed(&t)));
    for (int i = 0; i < 5; i++) {
        obs.now_ms += 1000U;
        CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_FAILED);
        CHECK(t.state == OTA_OFF_STATE_FAILED);
    }

    /* A successful OFF while OTA still busy and a mode still present posts
     * exactly one fresh OFF after the poll interval, not every tick. */
    memset(&t, 0, sizeof(t));
    ota_off_tracker_begin(&t, now);
    obs = (struct ota_off_observation){0};
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_running = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_POST);
    token = t.token;
    CHECK(ota_off_tracker_delivery_result(&t, token, true, 7U, now));
    obs.now_ms = now + 200U;
    obs.req_done = true;
    obs.req_rc = 0;
    obs.wifi_running = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_WAIT);
    CHECK(t.state == OTA_OFF_STATE_NEED_POST);
    /* Before retry deadline: WAIT, no POST. */
    obs.now_ms = now + 250U;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_WAIT);
    /* At deadline: one POST. */
    obs.now_ms = now + 400U;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_POST);
    CHECK(t.token != token);

    /* Active scan owns the radio: tracker waits, neither DONE nor POST. */
    memset(&t, 0, sizeof(t));
    ota_off_tracker_begin(&t, now);
    obs = (struct ota_off_observation){0};
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_scan_active = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_WAIT);
    CHECK(t.state == OTA_OFF_STATE_NEED_POST);
    /* Scan ended, nothing running: DONE. */
    obs.wifi_scan_active = false;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_DONE);
    CHECK(t.state == OTA_OFF_STATE_DONE);
}

int main(void)
{
    test_config_setting_decode();
    test_udp_record();
    test_reconnect_retry_decision();
    test_radio_owner_and_off();
    test_ble_pairing_plan();
    test_owner_reset_gate();
    test_ota_tracker_real_rc_and_scan();

    printf("test_fix1: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}