/*
 * FIX2 host tests: R2-G1 blocking fixes and important policy helpers.
 *
 * Covers the pure-C decision logic wired into the firmware for:
 *  - reconnect success phase (CONNECTING/DHCP), cancel cleanup, retry rounds;
 *  - already-bound peer retrying a valid AT+AUTH=<session_token> (NEW-B2);
 *  - crash-recoverable reset transaction phases/identity/rollback (R2);
 *  - atomic STA credential record + long->short settings replay;
 *  - reset recovery AT allowlist / atomic after_reply session gate;
 *  - UDP target/socket generations, ACK window matching, config generation;
 *  - OTA upload reservation vs terminal FAILED/WAIT_OFF and scan fence;
 *  - BLE persisted-bond verification helpers.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "at_cmd_policy.h"
#include "ble_bond_policy.h"
#include "config_store_policy.h"
#include "ota_wifi_policy.h"
#include "reset_txn_policy.h"
#include "transfer_busy_policy.h"
#include "wifi_sta_policy.h"
#include "wifi_udp_auth.h"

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

static void test_reconnect_phase_and_cancel(void)
{
    /* NEW-B1: a successful round ends in STA_DHCP (association+DHCP) and
     * must be accepted for commit. */
    CHECK(wifi_sta_reconnect_commit_ok(false, true, true, false));
    CHECK(wifi_sta_reconnect_commit_ok(false, true, false, true));
    /* Cancelled / no longer wanted / wrong phase must abort. */
    CHECK(!wifi_sta_reconnect_commit_ok(true, true, true, false));
    CHECK(!wifi_sta_reconnect_commit_ok(true, true, false, true));
    CHECK(!wifi_sta_reconnect_commit_ok(false, false, true, false));
    CHECK(!wifi_sta_reconnect_commit_ok(false, true, false, false));

    /* Simulated RECONNECTING -> CONNECTING -> DHCP -> CONNECTED path:
     * the commit gate accepts DHCP; a cancel during DHCP tears down. */
    bool connected = false;
    bool connecting = true;
    bool dhcp = false;
    if (wifi_sta_reconnect_commit_ok(false, true, connecting, dhcp)) {
        /* still connecting: not committed yet */
    }
    dhcp = true;
    connecting = false;
    if (wifi_sta_reconnect_commit_ok(false, true, connecting, dhcp)) {
        connected = true;
    }
    CHECK(connected);
    connected = false;
    if (wifi_sta_reconnect_commit_ok(true, true, connecting, dhcp)) {
        connected = true;
    }
    CHECK(!connected);

    /* Failure retry sequence remains 2s/5s/10s x 3 rounds. */
    enum wifi_sta_reconnect_decision dec;
    uint32_t delay = 0;
    uint8_t next = 0;

    CHECK(wifi_sta_reconnect_delay_ms(0) == 2000U);
    CHECK(wifi_sta_reconnect_delay_ms(1) == 5000U);
    CHECK(wifi_sta_reconnect_delay_ms(2) == 10000U);
    CHECK(wifi_sta_reconnect_after_failure(true, false, true, true, 0, 3,
                                           &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_RETRY && delay == 5000U && next == 1U);
    CHECK(wifi_sta_reconnect_after_failure(true, false, true, true, 1, 3,
                                           &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_RETRY && delay == 10000U && next == 2U);
    CHECK(!wifi_sta_reconnect_after_failure(true, false, true, true, 2, 3,
                                            &dec, &delay, &next));
    CHECK(dec == WIFI_STA_RECONNECT_EXHAUST);
}

static void test_bound_auth_retry(void)
{
    struct wifi_udp_auth_state s;
    struct wifi_udp_auth_tokens tokens;
    const char *session = "0123456789abcdef";
    const char *sync = "fedcba9876543210";
    const uint32_t peer_ip = 0x0100007fU;
    const uint16_t peer_port = 0x211fU;

    wifi_udp_auth_reset(&s);
    wifi_udp_auth_set_required(&s, true);
    memset(&tokens, 0, sizeof(tokens));
    tokens.session_token = session;
    tokens.sync_token = sync;
    tokens.sync_server_valid = true;
    tokens.sync_server_ip = peer_ip;

    const char line[] = "AT+AUTH=0123456789abcdef";
    /* First AUTH from an unbound peer authorizes and binds it. */
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, line,
                                    sizeof(line) - 1, &tokens) ==
          WIFI_UDP_RX_AUTHORIZE);
    CHECK(wifi_udp_auth_bind_peer_checked(&s, peer_ip, peer_port) ==
          WIFI_UDP_AUTH_BIND_OK);
    CHECK(wifi_udp_auth_bound_to(&s, peer_ip, peer_port));

    /* NEW-B2: retry from the already-bound same peer with the CORRECT
     * session token must be accepted (not silently dropped). */
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, line,
                                    sizeof(line) - 1, &tokens) ==
          WIFI_UDP_RX_ACCEPT);
    /* Wrong or malformed AUTH from the bound peer stays silently dropped. */
    const char bad[] = "AT+AUTH=ffffffffffffffff";
    const char malformed[] = "AT+AUTH=xyz";
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, bad,
                                    sizeof(bad) - 1, &tokens) ==
          WIFI_UDP_RX_DROP);
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, malformed,
                                    sizeof(malformed) - 1, &tokens) ==
          WIFI_UDP_RX_DROP);
    /* Correct token from a different source is still dropped. */
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip + 1U, peer_port, line,
                                    sizeof(line) - 1, &tokens) ==
          WIFI_UDP_RX_DROP);
    /* Non-AUTH business traffic from the bound peer is accepted. */
    const char list[] = "AT+LIST";
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, list,
                                    sizeof(list) - 1, &tokens) ==
          WIFI_UDP_RX_ACCEPT);
    /* Missing session token (the FIX1 bug) must fail closed, not accept. */
    tokens.session_token = NULL;
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, line,
                                    sizeof(line) - 1, &tokens) ==
          WIFI_UDP_RX_DROP);
    tokens.session_token = session;
    /* Same-source sync token retry works as well. */
    const char sync_line[] = "AT+AUTH=fedcba9876543210";
    CHECK(wifi_udp_auth_classify_ex(&s, true, peer_ip, peer_port, sync_line,
                                    sizeof(sync_line) - 1, &tokens) ==
          WIFI_UDP_RX_ACCEPT);
    /* Sync token from a non-server IP is rejected/not applicable. */
    CHECK(!wifi_udp_auth_sync_applicable(&tokens, peer_ip + 2U));
}

static void test_reset_transaction(void)
{
    struct clip_reset_txn t;
    struct clip_reset_txn bad;

    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 7U,
                        CLIP_RESET_PHASE_PREPARED);
    CHECK(clip_reset_txn_validate(&t));
    CHECK(clip_reset_txn_owned_by(&t, CLIP_RESET_PAIR, 7U));
    CHECK(!clip_reset_txn_owned_by(&t, CLIP_RESET_FACTORY, 7U));
    CHECK(!clip_reset_txn_owned_by(&t, CLIP_RESET_PAIR, 8U));
    CHECK(clip_reset_txn_can_disarm(&t));
    CHECK(clip_reset_txn_resume_needed(&t));

    /* CRC/tamper detection. */
    bad = t;
    bad.phase = CLIP_RESET_PHASE_CONFIG;
    CHECK(!clip_reset_txn_validate(&bad));
    bad = t;
    bad.gen++;
    CHECK(!clip_reset_txn_validate(&bad));
    bad = t;
    bad.op = 99U;
    CHECK(!clip_reset_txn_validate(&bad));

    /* Forward-only phases, crash replay safe: a power cut keeps the last
     * completed phase so the idempotent step is simply replayed. */
    CHECK(!clip_reset_txn_advance(&t, 200U));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(clip_reset_txn_validate(&t));
    CHECK(!clip_reset_txn_can_disarm(&t));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_PREPARED));
    /* Only the legal adjacent step is accepted: same phase is rejected by
     * the strict policy (config_reset_txn_advance handles idempotence). */
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE)); /* skip */
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_SD));
    clip_reset_txn_set_sd_no_card(&t, true);
    CHECK(clip_reset_txn_validate(&t) && t.sd_no_card == 1U);
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_BONDS));
    CHECK(!clip_reset_txn_can_finish(&t));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(clip_reset_txn_can_finish(&t));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG)); /* back */
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE)); /* same */
    CHECK(clip_reset_txn_validate(&t) && t.phase == CLIP_RESET_PHASE_DONE);

    /* Owner handoff cannot enter SD-only phases. */
    clip_reset_txn_init(&t, CLIP_RESET_OWNER, 9U,
                        CLIP_RESET_PHASE_PREPARED);
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE)); /* skip */
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(clip_reset_txn_can_finish(&t));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_SD));
    CHECK(clip_reset_txn_phase_valid_for_op(CLIP_RESET_OWNER,
                                            CLIP_RESET_PHASE_SD) == false);

    /* Failure before any destructive step can be disarmed; a second
     * transaction generation cannot finish the first one. */
    struct clip_reset_txn f;

    clip_reset_txn_init(&f, CLIP_RESET_FACTORY, 11U,
                        CLIP_RESET_PHASE_PREPARED);
    CHECK(sizeof(struct clip_reset_txn) == 24U);
    CHECK(f.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);
    CHECK(clip_reset_txn_set_sd_media(&f, CLIP_RESET_SD_MEDIA_PRESENT,
                                      0x12345678U));
    CHECK(f.sd_media == CLIP_RESET_SD_MEDIA_PRESENT &&
          f.sd_media_fp == 0x12345678U);
    CHECK(clip_reset_txn_set_sd_media(&f, CLIP_RESET_SD_MEDIA_ABSENT, 9U));
    CHECK(f.sd_media == CLIP_RESET_SD_MEDIA_ABSENT && f.sd_media_fp == 0U);
    CHECK(!clip_reset_txn_set_sd_media(&f, 99U, 0U));
    CHECK(clip_reset_txn_can_disarm(&f));
    CHECK(!clip_reset_txn_owned_by(&f, CLIP_RESET_FACTORY, 12U));
    CHECK(clip_reset_txn_advance(&f, CLIP_RESET_PHASE_CONFIG));
    CHECK(!clip_reset_txn_can_disarm(&f));
    CHECK(clip_reset_txn_advance(&f, CLIP_RESET_PHASE_SD));
    CHECK(clip_reset_txn_advance(&f, CLIP_RESET_PHASE_BONDS));
    CHECK(clip_reset_txn_advance(&f, CLIP_RESET_PHASE_DONE));
    CHECK(!clip_reset_txn_advance(&f, CLIP_RESET_PHASE_SD));
}

static void test_sta_record_and_decode(void)
{
    struct clip_sta_record r;
    struct clip_sta_record bad;

    clip_sta_record_init(&r, "192.168.100.200", "secret-pass");
    CHECK(sizeof(struct clip_sta_record) == 112U);
    CHECK(clip_sta_record_validate(&r));
    CHECK(!clip_sta_record_disabled(&r));
    CHECK(strcmp(r.ssid, "192.168.100.200") == 0);
    CHECK(strcmp(r.psk, "secret-pass") == 0);

    /* Any field change without CRC update is rejected (mixed pair). */
    bad = r;
    bad.psk[0] = 'X';
    CHECK(!clip_sta_record_validate(&bad));
    bad = r;
    bad.ssid[0] = '_';
    CHECK(!clip_sta_record_validate(&bad));

    /* Blank record disables credentials; ssid-without-psk-only is bad. */
    clip_sta_record_clear(&r);
    CHECK(clip_sta_record_validate(&r));
    CHECK(clip_sta_record_disabled(&r));
    clip_sta_record_init(&r, "", "psk-only");
    CHECK(!clip_sta_record_validate(&r));
    CHECK(!clip_sta_record_disabled(&r));
    (void)bad;

    /* Long->short replay clears the stale tail in fixed fields. */
    char field[16];
    memset(field, 'Q', sizeof(field));
    CHECK(config_setting_decode(field, sizeof(field), true,
                                "LongRouterName", 14) == 14);
    CHECK(config_setting_decode(field, sizeof(field), true, "Hi", 2) == 2);
    CHECK(strcmp(field, "Hi") == 0);
    for (size_t i = 3; i < sizeof(field); i++) {
        CHECK(field[i] == '\0');
    }
}

static void test_after_reply_and_at_recovery(void)
{
    /* after_reply must match the captured operational session/mode. */
    CHECK(wifi_after_reply_off_allowed(true, true, 5U, 5U, true, true));
    CHECK(!wifi_after_reply_off_allowed(false, true, 5U, 5U, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, false, 5U, 5U, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 5U, 6U, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 0U, 0U, true, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 5U, 5U, false, true));
    CHECK(!wifi_after_reply_off_allowed(true, true, 5U, 5U, true, false));

    /* Reset gate recovery allowlist: only REBOOT EXEC, PAIR=reset and
     * FACTORY=confirm/yes; everything else stays blocked. */
    CHECK(at_cmd_reset_recovery_allowed("REBOOT", 2U, ""));
    CHECK(at_cmd_reset_recovery_allowed("PAIR", 1U, "reset"));
    CHECK(at_cmd_reset_recovery_allowed("FACTORY", 1U, "confirm"));
    CHECK(at_cmd_reset_recovery_allowed("FACTORY", 1U, "YES"));
    CHECK(!at_cmd_reset_recovery_allowed("FACTORY", 1U, "no"));
    CHECK(!at_cmd_reset_recovery_allowed("PAIR", 2U, "reset"));
    CHECK(!at_cmd_reset_recovery_allowed("REBOOT", 1U, ""));
    CHECK(!at_cmd_reset_recovery_allowed("LIST", 2U, ""));
    CHECK(!at_cmd_reset_recovery_allowed("WSTA", 1U, "off"));
    CHECK(!at_cmd_reset_recovery_allowed("UDP", 1U, "off"));
    CHECK(!at_cmd_reset_recovery_allowed("GSTAT", 2U, ""));
    CHECK(!at_cmd_reset_recovery_allowed(NULL, 2U, ""));

    /* Forced OFF (reset/OTA) may cancel a pending AP; user OFF may not. */
    CHECK(!wifi_force_off_request_allowed(true, false));
    CHECK(wifi_force_off_request_allowed(true, true));
    CHECK(wifi_force_off_request_allowed(false, false));
}

static void test_udp_target_ack_and_config_gen(void)
{
    /* Stream binding requires matching client/socket generations. */
    CHECK(udp_stream_target_ok(true, true, 3U, 3U, 7U, 7U));
    CHECK(!udp_stream_target_ok(false, true, 3U, 3U, 7U, 7U));
    CHECK(!udp_stream_target_ok(true, true, 3U, 4U, 7U, 7U));
    CHECK(!udp_stream_target_ok(true, true, 3U, 3U, 7U, 8U));
    /* Non-stream sends (AT responses) are not restricted. */
    CHECK(udp_stream_target_ok(false, false, 1U, 2U, 1U, 2U));

    /* ACK is consumed only inside the matching transfer window. */
    CHECK(udp_ack_window_matches(true, true, 9U, 9U, 0x0A000005U,
                                 0x0A000005U, 0x1234U, 0x1234U));
    CHECK(!udp_ack_window_matches(false, true, 9U, 9U, 1U, 1U, 2U, 2U));
    CHECK(!udp_ack_window_matches(true, false, 9U, 9U, 1U, 1U, 2U, 2U));
    CHECK(!udp_ack_window_matches(true, true, 0U, 0U, 1U, 1U, 2U, 2U));
    CHECK(!udp_ack_window_matches(true, true, 9U, 10U, 1U, 1U, 2U, 2U));
    CHECK(!udp_ack_window_matches(true, true, 9U, 9U, 1U, 2U, 2U, 2U));
    CHECK(!udp_ack_window_matches(true, true, 9U, 9U, 1U, 1U, 2U, 3U));

    /* Configuration generation mismatch forces a clean restart. */
    CHECK(udp_config_restart_needed(true, true, 4U, 5U));
    CHECK(udp_config_restart_needed(true, false, 5U, 5U));
    CHECK(!udp_config_restart_needed(true, true, 5U, 5U));
    CHECK(!udp_config_restart_needed(false, false, 4U, 5U));
}

static void test_ota_reservation_and_scan_fence(void)
{
    struct ota_off_tracker t;
    struct ota_off_observation obs;
    uint32_t now = 1000U;

    memset(&t, 0, sizeof(t));
    memset(&obs, 0, sizeof(obs));
    /* New upload allowed from IDLE/DONE. */
    CHECK(ota_wifi_new_upload_allowed(&t, false));
    ota_off_tracker_begin(&t, now);
    /* A started forced-OFF release (NEED_POST/POSTED/WAIT_OFF) blocks a new
     * upload until the radio release is confirmed; FAILED blocks too. */
    CHECK(!ota_wifi_new_upload_allowed(&t, false));
    CHECK(!ota_wifi_new_upload_allowed(&t, true));
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_running = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_POST);
    uint32_t token = t.token;
    CHECK(ota_off_tracker_delivery_result(&t, token, true, 42U, now));
    CHECK(!ota_wifi_new_upload_allowed(&t, false)); /* WAIT_OFF */
    CHECK(!ota_wifi_new_upload_allowed(&t, true));

    /* Confirmed radio release -> tracker DONE -> new upload allowed. */
    obs.now_ms = now + 200U;
    obs.ota_busy = false;
    obs.wifi_running = false;
    obs.wifi_pending = false;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_DONE);
    CHECK(ota_wifi_new_upload_allowed(&t, false));

    /* Terminal failure rejects new upload and stays fenced. */
    memset(&t, 0, sizeof(t));
    memset(&obs, 0, sizeof(obs));
    ota_off_tracker_begin(&t, now);
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_running = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_POST);
    token = t.token;
    CHECK(ota_off_tracker_delivery_result(&t, token, true, 7U, now));
    obs.now_ms = now + 200U;
    obs.ota_busy = true;
    obs.wifi_running = true;
    obs.req_done = true;
    obs.req_rc = -EIO;
    obs.recovery_terminal = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_FAILED);
    CHECK(ota_off_tracker_failed(&t));
    CHECK(!ota_wifi_new_upload_allowed(&t, true));
    CHECK(!ota_wifi_resume_allowed(&t, true));

    /* Scan fence: active scan blocks DONE even if running/pending false;
     * a failed scan exit keeps the fence (scan_active) asserted. */
    CHECK(ota_wifi_scan_fence_blocks_done(true, false));
    CHECK(ota_wifi_scan_fence_blocks_done(false, true));
    CHECK(!ota_wifi_scan_fence_blocks_done(false, false));
    memset(&t, 0, sizeof(t));
    ota_off_tracker_begin(&t, now);
    obs = (struct ota_off_observation){0};
    obs.now_ms = now;
    obs.ota_busy = true;
    obs.wifi_scan_active = true;
    CHECK(ota_off_tracker_tick(&t, &obs) == OTA_OFF_ACTION_WAIT);
    CHECK(t.state == OTA_OFF_STATE_NEED_POST);
    CHECK(!wifi_scan_radio_released(true, false));
    CHECK(!wifi_scan_radio_released(false, true));
    CHECK(wifi_scan_radio_released(false, false));
}

static void test_ble_persistence_helpers(void)
{
    CHECK(ble_pairing_persist_ok(true, 0, true));
    CHECK(!ble_pairing_persist_ok(true, -EIO, true));
    CHECK(!ble_pairing_persist_ok(true, 0, false));
    CHECK(!ble_pairing_persist_ok(false, 0, true));
    CHECK(ble_unpair_persist_ok(true, true));
    CHECK(!ble_unpair_persist_ok(false, true));
    CHECK(!ble_unpair_persist_ok(true, false));

    /* FIX3 B1: a stranger (-ENOMEM) in Production must not evict the owner. */
    CHECK(ble_bond_pool_full_action(false, false) ==
          BLE_BOND_FULL_DISCONNECT_ONLY);
    CHECK(ble_bond_pool_full_action(true, false) == BLE_BOND_FULL_CLEAR);
    CHECK(ble_bond_pool_full_action(false, true) == BLE_BOND_FULL_CLEAR);

    /* FIX3 B6: negative/zero key state is never present; a stale same-addr
     * record surviving a failed write does not prove the new pairing. */
    CHECK(ble_key_state_absent(0));
    CHECK(!ble_key_state_absent(-EIO));
    CHECK(ble_key_state_present(16));
    CHECK(!ble_key_state_present(0));
    CHECK(ble_key_state_error(-EINVAL));
    CHECK(!ble_key_write_proved(0, 0, 0, false, 0, 0));
    CHECK(!ble_key_write_proved(-EIO, 0, 0, false, 0, 0));
    CHECK(ble_key_write_proved(120, 120, 0xAAAAU, false, 0, 0));
    CHECK(ble_key_write_proved(120, 120, 0xBBBBU, true, 120, 0xAAAAU));
    CHECK(!ble_key_write_proved(120, 120, 0xAAAAU, true, 120, 0xAAAAU));
    CHECK(ble_key_delete_proved(0));
    CHECK(!ble_key_delete_proved(-EIO));
    CHECK(!ble_key_delete_proved(8));
}

int main(void)
{
    test_reconnect_phase_and_cancel();
    test_bound_auth_retry();
    test_reset_transaction();
    test_sta_record_and_decode();
    test_after_reply_and_at_recovery();
    test_udp_target_ack_and_config_gen();
    test_ota_reservation_and_scan_fence();
    test_ble_persistence_helpers();

    printf("test_fix2: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}