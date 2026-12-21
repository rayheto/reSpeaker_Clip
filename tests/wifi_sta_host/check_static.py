#!/usr/bin/env python3
"""S1 static invariants for the pure-C security/policy layer.

S1 only introduces the host-testable modules under applications/clip/{include,src};
the firmware wiring lands in S2/S3, so this check stays scoped to those pure-C
files and their host tests:
  * no Zephyr/RTOs header dependencies in the pure-C modules;
  * official v1.0 command policy (WSTA/WSCAN/UDP/AUTH/START=rtc) and removal
    of the old WIFISTA / WIFI=sta rules;
  * constant-time token compare (no strcmp/memcmp, fixed 16-position loop);
  * sensitive log redaction set {WSTA, WIFI, AUTH, UDP};
  * volatile credential wipes and the config_dirty generation bump;
  * host build uses -Wall -Wextra -Werror plus ASan/UBSan.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
INC = ROOT / "applications" / "clip" / "include"
SRC = ROOT / "applications" / "clip" / "src"
HOST = pathlib.Path(__file__).resolve().parent
failures = []


def check(cond, msg):
    if not cond:
        failures.append(msg)


PURE_HEADERS = [
    "wifi_udp_auth.h",
    "at_cmd_policy.h",
    "at_log.h",
    "wifi_sta_cfg.h",
    "wifi_sta_policy.h",
    "clip_concurrency.h",
    "transfer_busy_policy.h",
    "owner_reset_policy.h",
    "ble_bond_policy.h",
    "ota_wifi_policy.h",
    "battery_wifi_load.h",
    "config_store_policy.h",
    "reset_txn_policy.h",
]
PURE_SOURCES = [
    "wifi_udp_auth.c",
    "at_cmd_policy.c",
    "at_log.c",
    "wifi_sta_cfg.c",
    "wifi_sta_policy.c",
    "config_store_policy.c",
    "reset_txn_policy.c",
]

for name in PURE_HEADERS:
    path = INC / name
    check(path.is_file(), f"missing pure-C header {name}")
    if path.is_file():
        text = path.read_text()
        check("zephyr/" not in text and "<zephyr" not in text,
              f"{name} must not include Zephyr headers")
        check("#include <zephyr" not in text,
              f"{name} must not include Zephyr headers")

for name in PURE_SOURCES:
    path = SRC / name
    check(path.is_file(), f"missing pure-C source {name}")
    if path.is_file():
        text = path.read_text()
        check("zephyr/" not in text and "<zephyr" not in text,
              f"{name} must not include Zephyr headers")
        check("WIFISTA" not in text.upper(),
              f"{name} still references the removed WIFISTA protocol")

policy = (SRC / "at_cmd_policy.c").read_text()
policy_h = (INC / "at_cmd_policy.h").read_text()
for token in ['"WSTA"', '"WSCAN"', '"UDP"', '"AUTH"', '"START"']:
    check(token in policy, f"at_cmd_policy.c missing official token {token}")
check("at_cmd_wsta_udp_allowed" in policy and
      "at_cmd_wsta_udp_allowed" in policy_h,
      "WSTA UDP allow helper missing")
check("at_cmd_start_udp_allowed" in policy and
      "at_cmd_start_udp_allowed" in policy_h,
      "START=rtc UDP allow helper missing")
check("at_cmd_wifi_udp_allowed" in policy and
      "at_cmd_wifi_udp_allowed" in policy_h,
      "WIFI off-only UDP allow helper missing")
check('"WIFISTA"' not in policy.upper(),
      "at_cmd_policy.c still lists the removed WIFISTA command")
check('"sta"' not in policy and '"ap"' not in policy,
      "at_cmd_policy.c still carries WIFI=sta/ap rules")
for token in ['"STOP"', '"PAUSE"', '"RESUME"']:
    check(token in policy, f"UDP whitelist missing {token}")

log_src = (SRC / "at_log.c").read_text()
log_h = (INC / "at_log.h").read_text()
for token in ['"WSTA"', '"WIFI"', '"AUTH"', '"UDP"']:
    check(token in log_src, f"at_log.c sensitive set missing {token}")
check("WIFISTA" not in log_src.upper() and "WIFISTA" not in log_h.upper(),
      "at_log still lists the removed WIFISTA command")
check("ok_envelope" in log_src and '\\"ok\\":true' in log_src and
      '\\"ok\\":false' in log_src,
      "at_log must collapse sensitive responses to the ok envelope")

auth = (SRC / "wifi_udp_auth.c").read_text()
auth_h = (INC / "wifi_udp_auth.h").read_text()
eq_start = auth.index("bool wifi_udp_token_equals")
eq_end = auth.index("void wifi_udp_token_clear", eq_start)
eq_body = auth[eq_start:eq_end]
check("WIFI_UDP_TOKEN_LEN" in eq_body and "diff |=" in eq_body and
      "for (" in eq_body,
      "constant-time token compare loop missing")
check("strcmp" not in eq_body and "memcmp" not in eq_body,
      "token compare must not use strcmp/memcmp")
check("wifi_udp_auth_classify_ex" in auth and
      "wifi_udp_auth_classify_ex" in auth_h,
      "extended classify (session + sync token) missing")
check("sync_server_ip" in auth_h and "sync_token" in auth_h,
      "sync token context missing")
check("wifi_udp_auth_bind_peer_checked" in auth and
      "wifi_udp_auth_rebind_peer" in auth,
      "binding conflict/rebind API missing")
check("volatile unsigned char" in auth,
      "token wipe must use a volatile write loop")

cfg = (SRC / "wifi_sta_cfg.c").read_text()
cfg_h = (INC / "wifi_sta_cfg.h").read_text()
check("volatile unsigned char" in cfg,
      "credential clear must use a volatile write loop")
check("is_hex_char" in cfg and "len == 64U" in cfg,
      "64-char hex PSK validation missing")
check("WIFI_STA_CFG_ERR_FORBIDDEN_CHAR" in cfg and
      "c == ',' || c == '\"' || c == '\\\\'" in cfg,
      "SSID forbidden-character rule missing")
check("wifi_sta_cfg_classify_wsta_args" in cfg and
      "wifi_sta_cfg_is_clear_subcommand" in cfg,
      "WSTA subcommand / clear classifier missing")
check("wifi_sta_cfg_dirty_erase_ram" in cfg and
      "generation++" in cfg and
      "wifi_sta_cfg_dirty_flush_erase" in cfg,
      "config_dirty erase-race model missing")
check("WIFI_STA_PSK_HEX" in cfg_h and "WIFI_STA_PSK_PASSPHRASE" in cfg_h,
      "PSK kind enum missing")

policy_src = (SRC / "wifi_sta_policy.c").read_text()
policy_sta_h = (INC / "wifi_sta_policy.h").read_text()
check("WIFI_STA_CONNECT_TIMEOUT_S    20U" in policy_sta_h and
      "wifi_sta_assoc_deadline_ms" in policy_src and
      "wifi_sta_assoc_budget_ms" in policy_src,
      "20 s x 2 association deadline policy missing")
check("wifi_rpu_lifecycle_cold_boot_park" in policy_src and
      "wifi_rpu_lifecycle_coex_allowed" in policy_src and
      "wifi_rpu_lifecycle_cold_boot_park" in policy_sta_h,
      "RPU cold-boot lifecycle model missing")

makefile = (HOST / "GNUmakefile").read_text()
check("-Wall -Wextra -Werror" in makefile,
      "host CFLAGS must include -Wall -Wextra -Werror")
check("-fsanitize=address,undefined" in makefile,
      "host CFLAGS must include ASan/UBSan")
check("static-check" in makefile and "check_static.py" in makefile,
      "make test must run check_static.py")
for test_name in ["test_wifi_sta.c", "test_wifi_sta_policy.c",
                  "test_clip_concurrency.c", "test_wifi_m2.c",
                  "test_at_server_host.c", "test_sta_m3.c",
                  "test_fix1.c", "test_fix2.c", "test_fix3.c",
                  "test_fix4.c", "test_fix5.c"]:
    path = HOST / test_name
    check(path.is_file(), f"missing host test {test_name}")
    if path.is_file():
        text = path.read_text()
        for legacy in ["wifi_sta_json.h", "wifi_sta_at.h", "at_wifi_format.h",
                       "at_wifi_gate.h", "wifi_udp_frame.h",
                       "display_status_policy.h"]:
            check(legacy not in text,
                  f"{test_name} still depends on removed module {legacy}")

# No real credentials: reject PEM blocks and obviously injected secret markers.
for path in list(HOST.glob("*.c")) + list(INC.glob("*.h")) + \
        list(SRC.glob("*.c")) + list(SRC.glob("*.h")):
    if path.name not in PURE_HEADERS and path.name not in PURE_SOURCES and \
            path.parent != HOST:
        continue
    text = path.read_text()
    check("-----BEGIN" not in text, f"PEM material in {path.name}")



# ---- FIX1 firmware wiring assertions -------------------------------------
prj = (ROOT / "applications" / "clip" / "prj.conf").read_text()
wifi_src = (SRC / "wifi.c").read_text()
wifi_udp_src = (SRC / "wifi_udp.c").read_text()
at_server_src = (SRC / "at_server.c").read_text()
at_commands_src = (SRC / "at_commands.c").read_text()
clip_event_src = (SRC / "clip_event.c").read_text()
config_src = (SRC / "config.c").read_text()
ble_src = (SRC / "ble.c").read_text()

check("CONFIG_BT_BONDING_REQUIRED=y" in prj,
      "BLE bonding must be mandatory")
# Reconnect: restore phase before schedule; helper used.
check("wifi_sta_reconnect_after_failure" in wifi_src,
      "reconnect retry decision helper not wired")
rec_i = wifi_src.index("static int wifi_sta_reconnect_attempt(uint32_t req_gen)\n{")
rec_end = wifi_src.index("exhausted:", rec_i)
rec_body = wifi_src[rec_i:rec_end]
restore_i = rec_body.find("WIFI_PHASE_STA_RECONNECTING);")
check(restore_i != -1 and restore_i < rec_body.find("wifi_sta_reconnect_schedule"),
      "reconnect phase must be restored before scheduling the next round")
# RPU suspect cleared, ECANCELED not suspect, PS0, udp start failures.
check("rpu_state_suspect = false;" in wifi_src,
      "RPU cold boot success must clear rpu_state_suspect")
check("ret == -ECANCELED" in wifi_src,
      "cancelled iface_up/cold_boot must not be treated as RPU fault")
check("wifi_sta_power_save(iface, sta_ps_timeout_ms > 0U)" in wifi_src,
      "AT+WSTA=ps0 must disable 802.11 PS")
check("wifi_session_gen" in wifi_src and "wifi_scan_active" in wifi_src and
      "wifi_scan_cancel" in wifi_src,
      "session generation / scan ownership helpers missing")
check("wifi_radio_scan_allowed(" in wifi_src and
      "wifi_policy_lock()" in wifi_src,
      "scan admission must be reserved under the policy lock")
check("wifi_radio_on_allowed(" in clip_event_src and
      "wifi_scan_active()" in clip_event_src,
      "WiFi ON must be serialized with OTA/scan/owner reset")
# UDP receive path: AT enqueue is not activity; committed mode auth.
hp_i = wifi_udp_src.index("static bool handle_packet(")
hp_end = wifi_udp_src.index("static void udp_close_socket_owner", hp_i)
hp = wifi_udp_src[hp_i:hp_end]
check("sub_rc == 0" not in hp,
      "AT command enqueue must not return true as receive activity")
check("transport_udp_accept_file_ack(" in hp and
      "transfer_is_active()" not in hp,
      "FILE_ACK must be consumed through the matching window, not transfer_is_active")
check("udp_push_window_active()" in wifi_udp_src and
      "udp_push_source_ok" in wifi_udp_src,
      "source filter must apply only inside an unattended window")
check("wifi_get_mode() == WIFI_RADIO_MODE_STA" in wifi_udp_src and
      "udp_auth.require_auth != sta_committed" in wifi_udp_src,
      "UDP auth/source filter must use the committed mode")
sidx = wifi_udp_src.find("sta_auth_required != (actual_mode == WIFI_RADIO_MODE_STA)")
check(sidx != -1 and "return -EINVAL;" in wifi_udp_src[sidx:sidx + 300],
      "UDP start must reject an auth/mode mismatch")
check("K_MSEC(500)" in wifi_udp_src.split("int wifi_udp_stop(void)")[1][:1500],
      "wifi_udp_stop must not wait on the rx lock forever")
check('LOG_ERR("UDP socket failed' in wifi_udp_src,
      "key UDP socket diagnostics must be present")
# at_server: accept/note only after successful handler; after_reply gated.
proc_i = at_server_src.index("static void process_command(")
proc = at_server_src[proc_i:]
check("wifi_udp_accept_request(" not in proc,
      "queries must not commit/retarget the UDP client address")
check(proc.find("cmd->handler(") < proc.find("wifi_udp_note_activity("),
      "UDP idle renewal must happen only after success")
check("bool delivered = at_send_response" in at_server_src and
      "ctx.after_reply && delivered" in at_server_src,
      "after_reply must require an actually delivered reply")
check("at_server_is_owner" in at_server_src,
      "after_reply owner generation check missing")
check("config_owner_reset_active() || clip_data_reset_pending()" in at_server_src,
      "owner/data reset gate missing in at_server")
check('LOG_ERR("reset erase %d"' in at_commands_src and
      'LOG_ERR("Factory reset: config %d"' in at_commands_src,
      "Factory reset key ERR diagnostic missing")
# OTA tracker real rc, bypass wired, scan cancel, chunk fence.
check("wifi_wait_request_done(snap_gen, K_NO_WAIT, &req_rc)" in clip_event_src,
      "OTA tracker must read the real OFF request rc")
check("obs.req_rc = req_rc;" in clip_event_src and
      "obs.req_rc = 0;" not in clip_event_src,
      "OTA tracker must not hardcode req_rc = 0")
check("wifi_force_off_request_allowed(wifi_ap_start_pending()," in clip_event_src,
      "privileged OFF bypass wiring missing")
check("wifi_scan_cancel();" in clip_event_src and
      "ota_upload_chunk_blocked(" in clip_event_src,
      "OTA scan cancel / chunk failure fence missing")
check("ota_off_dispatch_token_active" in clip_event_src and
      "ota_off_dispatch_finish" in clip_event_src,
      "OTA delivery token/gen handshake missing")
# Config: zero-before-read decode, atomic UDP record, AP password csrand.
check("config_setting_decode" in config_src and
      "config_read_field" in config_src,
      "config settings load must clear/NUL-terminate variable fields")
check("SETTING_UDP_RECORD" in config_src and
      "clip_udp_record_validate" in config_src and
      "config_set_udp_record_locked" in config_src,
      "atomic UDP record persistence missing")
check("sys_csrand_get" in config_src and "sys_rand_get" not in config_src,
      "AP password must use sys_csrand_get")
check("config_clear_owner_credentials_locked" in config_src and
      "g_reset_txn_valid || g_owner_reset.ram_pending" in config_src,
      "owner credential clear must be one locked persisted transaction")
own_i = config_src.index("static int config_clear_owner_credentials_locked")
own = config_src[own_i:config_src.index("static int config_clear_owner_credentials_unlocked", own_i)]
check("udp_port = 0U" in own and "8089" not in own,
      "owner clear must zero udp_port without writing 8089 back")
check("fail_safe" in config_src and "persisted = (v != 0U) || fail_safe" in config_src,
      "owner marker read failure must fail closed")
# BLE: bonded gate, pairing plan, async handoff.
check("owner_conn_bonded" in ble_src and "ble_owner_cmd_allowed(" in ble_src,
      "BLE management command owner/bond gate missing")
check("ble_pair_complete_policy(" in ble_src and
      "bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);" in ble_src,
      "unbonded pairing complete must be rejected")
check("owner_stop_wifi_reliable" not in ble_src and
      "clip_maintenance_workq()" in ble_src and
      "&owner_handoff_work, K_MSEC(100))" in ble_src,
      "owner handoff must be an async tick state machine")
# Reset transaction wiring.
check("config_reset_txn_begin(CLIP_RESET_FACTORY" in at_commands_src and
      "config_reset_txn_begin(CLIP_RESET_PAIR" in at_commands_src and
      "wifi_stop_verified_ex(" in at_commands_src and
      "config_reset_txn_disarm(" in at_commands_src and
      "config_reset_txn_finish(" in at_commands_src and
      "at_commands_reset_resume" in at_commands_src,
      "reset transaction wiring incomplete")
check("wifi_after_reply_off_allowed(" in at_commands_src and
      "wifi_session_gen()" in at_commands_src,
      "after_reply session generation gate missing")
check("udp_pause_for_reconfigure(" in at_commands_src and
      "config_set_udp_record(" in at_commands_src and
      "config_clear_udp_record()" in at_commands_src,
      "UDP reconfigure/revoke wiring incomplete")
check("wifi_udp_reconfigure" in (SRC / "wifi_udp.c").read_text() or
      "config_clear_udp_record()" in at_commands_src,
      "UDP revoke/restart path missing")

# ---- FIX2 firmware wiring assertions -------------------------------------
transfer_udp_src = (SRC / "transport_udp.c").read_text()
udp_push_src = (SRC / "udp_push.c").read_text()
rtc_src = (SRC / "rtc_stream.c").read_text()
main_src = (SRC / "main.c").read_text()
usb_src = (SRC / "usb_cdc.c").read_text()

# NEW-B1 reconnect commit phase / cancel teardown / failure tail.
check("wifi_sta_reconnect_commit_ok(" in rec_body and
      "WIFI_PHASE_STA_DHCP" in rec_body,
      "reconnect success commit must accept STA_DHCP")
check("wifi_teardown_all(iface, false, false);" in rec_body and
      "ble_set_wifi_busy(false);" in rec_body,
      "reconnect cancel must tear down and release BLE busy")
check("restored && wifi_sta_reconnect_schedule(attempt)" in rec_body and
      "goto exhausted;" in rec_body,
      "reconnect failure tail must not fall into exhausted on restore failure")
# NEW-B2 bound peer AUTH retry.
copy_i = wifi_udp_src.index("wifi_sta_token_copy(expected)")
copy_window = wifi_udp_src[copy_i - 260:copy_i + 80]
check("!udp_auth.peer_bound" not in copy_window,
      "session token must be copied for a bound peer retry too")
check("udp_auth.require_auth &&" in copy_window,
      "session token copy must depend only on require_auth")
# NEW-B3 / R2 reset transaction, rollback, recovery allowlist, SN check.
check("at_cmd_reset_recovery_allowed(" in at_server_src and
      "Owner reset in progress" in at_server_src,
      "AT reset gate must allow the recovery set only")
check("reset_arm_failure(" in at_commands_src and
      "config_reset_txn_disarm(gen, op)" in at_commands_src,
      "pre-erase reset failure must roll back the gate")
check("reset_clear_bonds_verified" in at_commands_src and
      "ble_clear_bonds()" in at_commands_src and
      "settings_save()" in at_commands_src,
      "reset worker must verify bond clear/settings save")
check("config_sn_ensure_backup(" in at_commands_src and
      "config_sn_backup_matches(" in at_commands_src,
      "reset must verify readable SN backup")
check("config_sn_ensure_backup" in config_src and
      "config_sn_backup_matches" in config_src,
      "config SN backup helpers missing")
check("config_reset_txn_owned(op, gen)" in at_commands_src,
      "reset worker must only retry/act on its own transaction")
check("config_reset_txn_advance" in config_src and
      "config_reset_txn_finish" in config_src and
      "config_reset_txn_disarm" in config_src and
      "clip_reset_txn_can_disarm" in config_src,
      "transaction identity/phase persistence missing")
check("clip_reset_txn_owned_by(&g_reset_txn, op, gen)" in config_src,
      "config must reject a callback with the wrong op/gen")
check("config_owner_reset_prearm_gen" in config_src and
      "g_reset_txn.op != CLIP_RESET_OWNER" in config_src,
      "owner prearm must be mutually exclusive with PAIR/FACTORY")
check("SETTING_RESET_TXN" in config_src and
      "SETTING_STA_RECORD" in config_src,
      "persistent reset txn / STA record keys missing")
reformat_i = config_src.index("int config_reformat_settings(void)")
reformat = config_src[reformat_i:config_src.index("void config_sync_time", reformat_i)]
check(reformat.find("k_mutex_lock(&config_mu") < reformat.find("fs_unmount"),
      "config_reformat_settings must hold config_mu")
check(reformat.find("SETTING_RESET_TXN") < reformat.find("config_save_locked"),
      "reformat must re-persist the reset txn before normal keys")
check("at_commands_reset_resume();" in main_src,
      "boot must resume a persisted reset transaction")
check("owner_handoff_phase = OWNER_OH_START;" in ble_src and
      "config_reset_txn_owned(CLIP_RESET_OWNER" in ble_src,
      "owner handoff must check its own transaction identity")
# R3 BLE persisted ownership verification.
check("settings_get_val_len" in ble_src and
      "ble_pairing_persist_ok(" in ble_src and
      "ble_unpair_persist_ok(" in ble_src,
      "BLE must verify persisted key store/delete results")
check(ble_src.index("ble_pairing_persist_ok(") <
      ble_src.index("owner_conn_bonded = plan.owner_conn_valid;"),
      "owner_conn_bonded must only be set after persistence checks")
check("ble_persisted_key_state(" in ble_src and
      "ble_key_write_proved(" in ble_src and
      "ble_persist_keys_gone(" in ble_src and
      "ble_key_scan_cb" in ble_src,
      "BLE key persistence verification missing")
# R4 auto-sync reservation / cancellation / after_reply generation.
check("clip_post_wifi_on_auto(gen)" in udp_push_src and
      "udp_push_auto_event_valid" in udp_push_src and
      "window_cfg_gen" in udp_push_src and
      "udp_push_window_reconnect_begin" in udp_push_src,
      "auto-sync reservation/config generation/reconnect binding missing")
check("wifi_on_auto" in clip_event_src and
      "wifi_request_mode_async_gen_auto(" in clip_event_src,
      "auto WIFI_ON must use the reserved target")
check("clip_post_wifi_off_revert(req.gen)" in wifi_src,
      "failure revert must be distinguishable from user OFF")
check("wifi_request_off_for_session(" in at_commands_src and
      "wifi_request_off_for_session" in wifi_src,
      "after_reply OFF must be enqueued atomically against its session")
ar_i = at_commands_src.index("static void wifi_off_after_reply")
ar_body = at_commands_src[ar_i:at_commands_src.index("/* WSTA Command Handler", ar_i)]
check(ar_body.index("wifi_off_completion_ok") < ar_body.index("wifi_sta_token_clear();"),
      "after_reply must confirm real OFF before changing token/mode")
# R5 OTA reservation + scan cancel/exit verification.
check("ota_wifi_new_upload_allowed(" in clip_event_src and
      "ota_upload_reserved" in clip_event_src,
      "OTA first chunk/STARTED must share one reservation and preserve failure state")
check(clip_event_src.index("wifi_scan_cancel();") <
      clip_event_src.index("ota_off_tracker_begin(&ota_off_tracker",
                           clip_event_src.index("MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK")),
      "OTA new/resume chunk must cancel scan")
check("scan_cancel" in wifi_src and
      "wifi_scan_radio_released(" in wifi_src and
      "scan_recovery_fence" in wifi_src,
      "scan must re-check cancel and verify powerdown/recovery")
# R6 UDP stream target/ACK window/config generation.
check("transport_udp_accept_file_ack(" in transfer_udp_src and
      "ack_window_consume(" in transfer_udp_src and
      "ack_window_open_for_peer(" in transfer_udp_src and
      "ack_window_set(false" in transfer_udp_src,
      "FILE_ACK window must be opened/closed with peer+transfer generation")
check("stream_bind_locked(" in transfer_udp_src and
      "raw_sendto_stream(" in transfer_udp_src and
      "socket_publish_gen" in transfer_udp_src and
      "client_epoch" in transfer_udp_src,
      "UDP stream target binding/generations missing")
check("udp_push_cfg_gen()" in wifi_udp_src and
      "udp_cfg_gen_live" in wifi_udp_src and
      "udp_stop_locked" in wifi_udp_src,
      "UDP server must detect stale config generation and restart")
check("udp_push_make_sync_token(token)" in at_commands_src and
      "udp_push_issue_sync_token" not in at_commands_src,
      "sync token must only be published after commit")
check("udp_config_apply_failed(" in at_commands_src,
      "UDP config write failure must converge cache/binding")
check("udp_wait_streams_converge(" in at_commands_src,
      "UDP reconfig must wait for transfer/RTC convergence")
check("transfer_start_ex(" in at_commands_src and
      "udp_download_commit_cb" in at_commands_src and
      "transfer_start_ex" in (SRC / "transfer.c").read_text(),
      "DOWNLOAD must commit UDP target only after transfer_start succeeds")
check("wifi_udp_release_stream_commit" in at_commands_src,
      "failed RTC stream start must roll back the committed source")
# R1 / config generation.
check("config_udp_cfg_generation" in config_src and
      "config_udp_cfg_generation" in (SRC / "udp_push.c").read_text(),
      "config UDP generation missing")
# RTC generation / top-level state.
check("rtc_session_gen" in rtc_src and
      "disconnect_target_gen" in rtc_src and
      "rtc_end_locked" in rtc_src,
      "RTC disconnect task must be consumed by session generation")
check("udp_rtc_off" in clip_event_src and
      "current != CLIP_STATE_WIFI_SYNC && !udp_rtc_off" in clip_event_src,
      "RECORDING + UDP RTC OFF must reach the IDLE transition")
check("atomic_cas(&sta_link_loss_xfer_gen" in wifi_src,
      "link-loss transfer cancel must CAS its captured generation")
# Important 12: maintenance queue + key logs restored.
check("clip_maintenance_workq" in config_src and
      "clip_maintenance_workq" in at_commands_src and
      "clip_maintenance_workq" in ble_src and
      "config_save_work" in config_src,
      "slow settings/SD work must leave k_sys_work_q")
for mod in ["audio.c", "storage.c", "battery.c", "transfer.c"]:
    mod_src = (SRC / mod).read_text()
    check("LOG_LEVEL_NONE" not in mod_src and "LOG_LEVEL_ERR" in mod_src,
          f"{mod} must keep the ERR diagnostic floor")
check("CONFIG_BT_HCI_VS=y" in prj and
      "CONFIG_BT_GATT_CLIENT=y" in prj and
      "CONFIG_BT_GATT_SERVICE_CHANGED=y" in prj and
      "CONFIG_BT_GATT_CACHING=y" in prj,
      "official 1.0 BLE identity/GATT baseline must be restored")
check("CONFIG_LOG_RUNTIME_FILTERING=n" in prj and
      "CONFIG_LOG_BACKEND_SHOW_TIMESTAMP=n" not in prj and
      "CONFIG_LOG_BACKEND_SHOW_LEVEL=n" not in prj and
      "CONFIG_LOG_BACKEND_FORMAT_TIMESTAMP=n" not in prj,
      "logging: runtime filtering honest-off, timestamp/level formatting kept")
check("CONFIG_MCUMGR_TRANSPORT_BT_PERM_RW_ENCRYPT=y" in prj,
      "SMP GATT must require link encryption")
check("CONFIG_CLIP_AUDIO_STACK_SIZE=30720" in prj and
      "CLIP_MAINT_STACK_SIZE 3072U" in config_src,
      "stack sizes must be raised (audio 30720, maint 3072)")

# ---- FIX3 firmware wiring assertions -------------------------------------
# UDP client epoch: ACK consume must not retarget; epoch only on real change.
udp_rx = wifi_udp_src[wifi_udp_src.index("static void udp_server_thread"):]
ack_i = udp_rx.index("valid_activity = handle_packet")
check("transport_udp_update_client_addr" not in udp_rx[
          ack_i:ack_i + 900],
      "FILE_ACK must never retarget the client address")
check("udp_client_addr_changed(" in transfer_udp_src and
      "udp_stream_epoch_ok(" in transfer_udp_src and
      "ack_window_consume(" in transfer_udp_src and
      "stream_transfer_gen" in transfer_udp_src,
      "UDP epoch/ACK window/stream transfer generation wiring missing")
check("rtc_stream_set_udp_source(" in at_commands_src and
      "rtc_stream_udp_source_ok(" in at_commands_src and
      "wifi_udp_release_stream_commit_from(" in at_commands_src and
      "rtc_stream_set_udp_source(" in rtc_src,
      "RTC UDP source binding / same-source retry / rollback missing")
# Reset txn validity / quarantine / media identity / SN policy.
check(config_src.count("if (!g_reset_txn_valid ||") >= 4 and
      "memset(&g_reset_txn, 0, sizeof(g_reset_txn));" in config_src and
      "clip_reset_txn_can_finish(&g_reset_txn)" in config_src,
      "reset transaction validity/finish checks missing")
check("quarantined || foreign" in config_src and
      "config_reset_txn_is_quarantined(" in config_src and
      "config_reset_txn_is_quarantined(" in at_commands_src and
      "config_reset_txn_is_quarantined(" in ble_src,
      "corrupt reset transaction quarantine wiring missing")
check("reset_txn_next_phase" in (SRC / "reset_txn_policy.c").read_text() and
      "clip_reset_txn_can_finish" in (SRC / "reset_txn_policy.c").read_text(),
      "reset txn policy must enforce adjacent phases and terminal finish")
check(("auto-format a card inserted later" in at_commands_src or
       "auto-format a card inserted later" in
       (SRC / "reset_txn_policy.c").read_text()) and
      "config_reset_txn_set_sd_media" in config_src and
      "config_reset_txn_sd_reauthorize" in config_src and
      "storage_probe_media(" in at_commands_src and
      "CLIP_RESET_SD_MEDIA_MISMATCH" in at_commands_src and
      "storage_probe_media(" in (SRC / "storage.c").read_text(),
      "reset SD media identity / mismatch refusal wiring missing")
check("config_sn_backup_matches" in config_src and
      "sn_read_slot(&rec_a, SN_SLOT_OFF_A)" in config_src and
      "unprogrammed" in config_src,
      "SN backup policy must require independent A/B and allow empty SN")
check("at_server_is_reset_recovery_cmd(" in ble_src and
      "at_server_is_reset_recovery_cmd(" in at_server_src,
      "BLE recovery set must be reachable for the bonded owner")
# Auto-sync config generation split / lock.
check("config_get_udp_snapshot_gen(" in config_src and
      "config_get_udp_snapshot_gen(" in udp_push_src and
      "clip_udp_record_same_auth(" in config_src and
      "udp_record_apply_locked(&rec, false)" in config_src and
      "wifi_policy_lock();" in udp_push_src.split(
          "bool udp_push_cancel_auto")[1][:600],
      "UDP auto generation split / atomic snapshot / cancel lock missing")
check("wifi_request_mode_async_gen_auto(" in clip_event_src and
      "udp_push_window_start_gen(" in wifi_src and
      "udp_push_window_start_gen(" in udp_push_src and
      "req.aux != 0U" in wifi_src,
      "auto window reservation must reach the WiFi worker")
# Transfer start rollback.
t_start = (SRC / "transfer.c").read_text().split(
    "int transfer_start_ex(")[1].split("int transfer_start(")[0]
check(t_start.index("fs_stat(filepath") <
      t_start.index("current_transfer.state = TRANSFER_STATE_TRANSMITTING"),
      "transfer_start_ex must validate before TRANSMITTING")
check("display_set_transferring(false);" in t_start,
      "transfer_start_ex failure must roll back the display flag")
# BLE bond / key verification.
check("ble_bond_pool_full_action(" in ble_src and
      "BLE_BOND_FULL_CLEAR" in ble_src and
      "BT_HCI_ERR_AUTH_FAIL" in ble_src,
      "Production stranger must not evict the owner bond")
reenc = ble_src.split("Re-encryption failed")[1][:400]
check("bt_unpair" not in reenc,
      "single re-encryption failure must not delete the bond")
check("ble_persisted_key_state(" in ble_src and
      "ble_key_write_proved(" in ble_src and
      "ble_settings_store_readable(" in ble_src and
      "ble_key_delete_proved(" in (INC / "ble_bond_policy.h").read_text(),
      "BLE key state/read-error/delete failure distinction missing")
# OTA cross-upload guards.
check("A zero-offset CHUNK while this upload" in clip_event_src and
      "ota_off_tracker.gen != snap_gen" in clip_event_src and
      "Same lock order as the mcumgr callbacks" in clip_event_src,
      "OTA upload identity / stale observation / cancel lock wiring missing")
# BLE reply ref + RTC STOP generation.
check("bt_conn_ref(conn);" in ble_src and
      "gen != ble_conn_generation()" in ble_src,
      "BLE reply must pin its connection and verify per chunk")
check("clip_post_stop_for(" in rtc_src and
      "clip_post_stop_for(" in clip_event_src and
      "rtc_stream_generation(" in clip_event_src,
      "RTC delayed STOP must carry its session generation")
check("wifi_udp_reconfig_begin(" in at_commands_src and
      "wifi_udp_reconfig_end(" in at_commands_src and
      "transfer_udp_active(" in at_commands_src,
      "UDP reconfigure hold / UDP-only transfer cancel missing")
# no duplicate keys in prj.conf
seen = set()
for line in prj.splitlines():
    t = line.strip()
    if not t or t.startswith("#") or "=" not in t:
        continue
    k = t.split("=", 1)[0]
    check(k not in seen, f"duplicate prj.conf key {k}")
    seen.add(k)
check('LOG_ERR("settings_load stuck' in config_src and
      'LOG_ERR("AP password unavailable' in wifi_src and
      'LOG_ERR("reset erase %d"' in at_commands_src and
      'LOG_ERR("Factory reset: config %d"' in at_commands_src and
      'LOG_ERR("pairing completed without bond' in ble_src,
      "security/recovery key logs must be compiled in")
# Important 14/15: AP empty password + owner checks + tests.
check("AP password unavailable" in wifi_src,
      "AP must reject an empty random password locally")
check("at_ctx_owner_ok(" in at_commands_src,
      "config committing handlers must check the captured owner generation")
check("ble_conn_generation(" in ble_src and
      "ble_send_on_gen(" in ble_src and
      "ble_conn_gen" in at_server_src,
      "BLE reply must be bound to the original connection generation")
check("udp_push_window_active()" in wifi_udp_src and
      "config_get_wifi_auto()" in udp_push_src,
      "window source filter config check missing")

# ---- FIX4 firmware wiring assertions -------------------------------------
storage_src = (SRC / "storage.c").read_text()
rtc_policy_src = (SRC / "reset_txn_policy.c").read_text()
policy_sd_i = rtc_policy_src.index("int reset_sd_authorize_and_format_policy")
policy_sd_body = rtc_policy_src[policy_sd_i:]
mismatch_i = rtc_policy_src.index("static int reset_sd_park_mismatch")
mismatch_body = rtc_policy_src[mismatch_i:policy_sd_i]

# Storage: f_mkfs array size + no implicit mount mkfs, explicit-only format.
check("CONFIG_FS_FATFS_MOUNT_MKFS=n" in prj and
      "CONFIG_FS_FATFS_MKFS=y" in prj,
      "FATFS must disable implicit mount mkfs and keep explicit f_mkfs")
check("FS_MOUNT_FLAG_NO_FORMAT" in storage_src and
      "BUILD_ASSERT(!IS_ENABLED(CONFIG_FS_FATFS_MOUNT_MKFS)" in storage_src and
      "BUILD_ASSERT(IS_ENABLED(CONFIG_FS_FATFS_MKFS)" in storage_src,
      "storage mount must carry NO_FORMAT + build guards")
check('f_mkfs("SD:", &opt, storage_format_workbuf,' in storage_src and
      "sizeof(storage_format_workbuf)" in storage_src and
      "sizeof(workbuf)" not in storage_src,
      "f_mkfs must pass the full 4096-byte work buffer, not sizeof(pointer)")
fmt_i = storage_src.index("int storage_format_card(void)")
fmt_body = storage_src[fmt_i:storage_src.index("/* Internal functions */",
                                               fmt_i)]
check("storage_ensure_mounted(" not in fmt_body and
      "sd_power_up();" in fmt_body and
      'disk_access_init("SD")' in fmt_body,
      "explicit format must work on a blank/unmounted card without mount")
init_i = storage_src.index("int storage_init(void)")
init_body = storage_src[init_i:storage_src.index("int storage_cleanup_empty",
                                                 init_i)]
check("fs_mkdir" not in init_body and "fs_write" not in init_body and
      "ensure_bucket_directories" not in init_body,
      "storage_init/boot mount must not write the SD card")
bucket_i = storage_src.index("static int ensure_bucket_directories")
bucket_body = storage_src[bucket_i:storage_src.index(
    "static int ensure_time_bucket_chunk_directory", bucket_i)]
check("ensure_directory(STORAGE_BASE_PATH)" in bucket_body,
      "REC directory must be created lazily on the first recording write")
probe_i = storage_src.index("int storage_probe_media(")
probe_body = storage_src[probe_i:fmt_i]
check("f_mkfs" not in probe_body and "disk_access_read(" in probe_body,
      "storage_probe_media must only read sector 0 (never write)")
# FIX5 (Neon B1 / Astra R5-1): probe is disk-layer only, never mount.
check("storage_ensure_mounted(" not in probe_body and
      "fs_mount(" not in probe_body and
      'disk_access_init("SD")' in probe_body and
      "disk_access_read(" in probe_body and
      "sd_lifecycle_mutex" in probe_body and
      "storage_probe_classify_init(" in probe_body and
      "sd_power_down();" in probe_body,
      "storage_probe_media must probe via disk_access_init/read only (no mount)")
check("STORAGE_PROBE_DISK_STATUS_NOMEDIA == DISK_STATUS_NOMEDIA" in storage_src,
      "probe policy NOMEDIA constant must match Zephyr DISK_STATUS_NOMEDIA")
check("storage_probe_media(" in at_commands_src and
      at_commands_src.index("storage_probe_media(") <
      at_commands_src.index("storage_format_card()",
                            at_commands_src.index("storage_probe_media(")),
      "reset SD step must probe/fingerprint before formatting")

# OWNER handoff resume: skip completed phases, never regress DONE -> CONFIG.
check("clip_reset_txn_owner_resume_step(" in rtc_policy_src and
      "clip_reset_txn_owner_resume_step(" in ble_src and
      "CLIP_OWNER_STEP_CLEAR_AND_ADVANCE" in ble_src and
      "CLIP_OWNER_STEP_FINISH" in ble_src,
      "OWNER handoff must derive its resume step from the persisted phase")
own_clear_i = ble_src.index("case OWNER_OH_CLEAR:")
own_clear = ble_src[own_clear_i:ble_src.index("static void owner_handoff_kick",
                                              own_clear_i)]
check(own_clear.index("clip_reset_txn_owner_resume_step(") <
      own_clear.index("config_clear_owner_credentials();") and
      own_clear.index("config_clear_owner_credentials();") <
      own_clear.index("config_reset_txn_advance(owner_handoff_gen"),
      "OWNER clear phase must be guarded by the persisted phase")

# RTC duplicate/foreign START must be refused before any UDP commit.
start_i = at_commands_src.index("static int cmd_start_handler")
start_body = at_commands_src[start_i:at_commands_src.index("static int cmd_",
                                                          start_i + 10)]
check("at_cmd_rtc_start_conflict(" in start_body and
      start_body.index("at_cmd_rtc_start_conflict(") <
      start_body.index("udp_commit_for_stream(ctx, response, len)"),
      "duplicate/foreign START=rtc must be refused before UDP source commit")

# UDP TRANSFER_DONE / ERROR frame allowed for the live winding-down gen.
check("transfer_stream_sendable(stream_transfer_gen)" in transfer_udp_src and
      "transfer_stream_sendable(uint32_t transfer_gen)" in
      (SRC / "transfer.c").read_text() and
      "udp_stream_transfer_gen_ok(" in (SRC / "transfer.c").read_text() and
      "bool transfer_stream_sendable(uint32_t transfer_gen);" in
      (INC / "transfer.h").read_text(),
      "UDP stream must allow winding-down completion/error frames by gen")
complete_i = (SRC / "transfer.c").read_text().index(
    "static void send_transfer_complete_once")
complete_body = (SRC / "transfer.c").read_text()[
    complete_i:(SRC / "transfer.c").read_text().index(
        "static void transfer_cleanup", complete_i)]
check("current_transport->ops->send_transfer_done(" in complete_body and
      "if (drc < 0)" in complete_body,
      "TRANSFER_DONE send result must be checked")

# ACK window/mailbox reset happens before FILE_END is sent; wait only waits.
end_i = transfer_udp_src.index(
    "static int udp_send_file_end_impl(const char *filename)\n{")
end_body = transfer_udp_src[end_i:transfer_udp_src.index(
    "static int udp_send_transfer_done_impl(const char *session_id, "
    "uint32_t file_count)\n{", end_i)]
check("ack_window_open_for_peer(" in end_body and
      end_body.index("ack_window_open_for_peer(") <
      end_body.index("raw_sendto_stream(") and
      "ack_mailbox_reset();" in end_body and
      end_body.index("ack_mailbox_reset();") <
      end_body.index("raw_sendto_stream("),
      "ACK mailbox/window must be reset before FILE_END is sent")
wait_i = transfer_udp_src.index("static int wait_for_file_ack")
wait_body = transfer_udp_src[wait_i:transfer_udp_src.index(
    "/* ====", wait_i)]
check("k_sem_reset" not in wait_body and "file_ack_result = -1" not in wait_body,
      "wait_for_file_ack must not reset the mailbox after sending")
check("ack_window_consume(" in transfer_udp_src and
      "k_sem_give(&file_ack_sem);" in transfer_udp_src,
      "ACK consume must still signal under the window lock")

# mcumgr baseline compatibility restored; dead at_server redaction buffers gone.
check("CONFIG_MCUMGR_SMP_SUPPORT_ORIGINAL_PROTOCOL=y" in prj and
      "CONFIG_MCUMGR_GRP_OS_ECHO=y" in prj and
      "CONFIG_MCUMGR_GRP_OS_BOOTLOADER_INFO=y" in prj,
      "official mcumgr protocol/echo/bootloader-info must be restored")
check("at_log_format_" not in at_server_src and
      "AT_REDACTED_LOG_LEN" not in at_server_src and
      '#include "at_log.h"' not in at_server_src,
      "at_server dead redaction buffers/branches must be removed")

# Auto-sync window abort is generation-conditional.
check("void udp_push_window_abort_gen(uint32_t gen)" in udp_push_src and
      "udp_push_window_abort_gen(" in (INC / "udp_push.h").read_text(),
      "generation-conditional window abort missing")
aev_i = udp_push_src.index("bool udp_push_auto_event_valid")
aev_body = udp_push_src[aev_i:udp_push_src.index("static void kick_work_fn",
                                                 aev_i)]
check("udp_push_window_abort_gen(gen)" in aev_body and
      "udp_push_window_abort();" not in aev_body,
      "auto_event_valid must abort only its own reservation gen")
check("udp_push_window_abort_gen(item.wifi_gen);" in clip_event_src and
      "udp_push_window_abort_gen(req.aux);" in wifi_src and
      "udp_push_window_abort_gen(auto_gen);" in wifi_src,
      "stale auto event/failure paths must not clear a newer reservation")

# Reset SD authorization scoped to the confirming boot + reboot park.
check("reset_sd_auth_arm(" in at_commands_src and
      "reset_sd_boot_authorized(" in at_commands_src and
      "clip_reset_txn_park_sd_for_boot(&parked)" in at_commands_src and
      "clip_reset_txn_park_sd_for_boot" in rtc_policy_src,
      "SD reset authorization must be boot-scoped and parked on reboot")
check(at_commands_src.count("reset_sd_auth_arm(gen);") >= 2 and
      "reset_sd_auth_arm(txn->gen);" in at_commands_src,
      "only explicit PAIR/FACTORY commands may arm SD formatting")
sd_auth_i = at_commands_src.index("static int reset_sd_authorize_and_format")
sd_auth_body = at_commands_src[sd_auth_i:at_commands_src.index(
    "static void pair_reset_work_handler", sd_auth_i)]
check("!ops->auth_ok(user, gen)" in policy_sd_body and
      policy_sd_body.index("!ops->auth_ok(user, gen)") <
      policy_sd_body.index("ops->probe(user") and
      "return reset_sd_boot_authorized(gen);" in at_commands_src and
      "reset_sd_authorize_and_format_policy(" in sd_auth_body,
      "reset worker must verify boot authorization before probing/formatting")
check("reset_sd_authorize_and_format_policy(" in at_commands_src and
      "return rc != 0 ? rc : -EAGAIN;" in rtc_policy_src,
      "reset mismatch park must not ignore persistence failure")

# FIX5 (Neon B2 / Astra R5-2): delayed unsynced save work is statically
# initialised so a mount failure at boot cannot leave a NULL handler.
check("K_WORK_DELAYABLE_DEFINE(unsynced_save_work_d, unsynced_save_work_handler)" in storage_src and
      "k_work_init_delayable(&unsynced_save_work_d" not in storage_src,
      "unsynced_save_work_d must be statically initialised")

# FIX5 (Astra R5-3): mismatch / binding-write failure revokes RAM auth so
# retries only persist the park; reset_pending_repeat checks reauthorize rc.
check("reset_sd_auth_revoke(ops, user, gen);" in mismatch_body and
      "reset_sd_auth_revoke(ops, user, gen);" in policy_sd_body and
      policy_sd_body.index("!ops->auth_ok(user, gen)") <
      policy_sd_body.index("ops->probe(user") and
      mismatch_body.index("reset_sd_auth_revoke(ops, user, gen);") <
      mismatch_body.index("ops->set_media(user, CLIP_RESET_SD_MEDIA_MISMATCH"),
      "reset SD policy must revoke RAM authorization on failure paths")
bind_i = policy_sd_body.index("rc = ops->set_media(user, media, fp);")
bind_body = policy_sd_body[bind_i:bind_i + 500]
check("if (rc != 0)" in bind_body and
      "reset_sd_auth_revoke(ops, user, gen);" in bind_body,
      "first media binding write failure must revoke RAM authorization")
check("ops->set_media(user, CLIP_RESET_SD_MEDIA_MISMATCH, 0U)" in mismatch_body and
      "return rc != 0 ? rc : -EAGAIN;" in mismatch_body,
      "mismatch park persist failure must be propagated fail-closed")
check("reset_sd_boot_authorized(" in at_commands_src and
      "reset_sd_auth_clear(" in at_commands_src and
      "reset_sd_authorize_and_format_policy(" in at_commands_src and
      "reset_sd_fw_auth_revoke" in at_commands_src,
      "reset worker must wire boot authorization into the SD policy")
pend_i = at_commands_src.index("static int reset_pending_repeat")
pend_body = at_commands_src[pend_i:at_commands_src.index(
    "static void reset_arm_failure", pend_i)]
check("int rc = config_reset_txn_sd_reauthorize(" in pend_body and
      "if (rc != 0)" in pend_body and
      "reset_sd_auth_clear(txn->gen);" in pend_body and
      "return rc;" in pend_body and
      "if (reset_pending_repeat(txn) != 0)" in at_commands_src and
      at_commands_src.count("reset_pending_repeat_reply(&txn, response, len)") >= 4 and
      "(void)create_json_response(false, \"Reset failed\"" in at_commands_src,
      "reset_pending_repeat must fail closed on reauthorize persist failure")
check("sd_activity_cb();" in fmt_body,
      "storage_format_card must refresh the idle power-off timer")

# ---- S4 final-contract assertions (official 1.0 + hardened router mode) --
# Platform/stack/coex baseline and removed legacy protocol.
check("CONFIG_NET_CONTEXT_RCVTIMEO=y" in prj,
      "F1: SO_RCVTIMEO requires CONFIG_NET_CONTEXT_RCVTIMEO=y")
check("CONFIG_NRF70_IRQ_WQ_STACK_SIZE=2048" in prj and
      "CONFIG_WIFI_NM_WPA_SUPPLICANT_WQ_STACK_SIZE=4400" in prj and
      "CONFIG_WIFI_NM_WPA_SUPPLICANT_THREAD_STACK_SIZE=9216" in prj and
      "CONFIG_BT_RX_STACK_SIZE=3072" in prj and
      "CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=3072" in prj and
      "CONFIG_LOG_PROCESS_THREAD_STACK_SIZE=3072" in prj,
      "F1: workqueue/thread stack sizes must stay raised")
check("CONFIG_NRF70_SR_COEX=y" in prj and
      "CONFIG_WIFI_NM_WPA_SUPPLICANT_NO_DEBUG=y" in prj and
      "CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_IMPLEMENTATION_NONE=y" in prj and
      "CONFIG_NET_CONFIG_SETTINGS=n" in prj,
      "coex/supplicant/network baseline missing from prj.conf")
check(wifi_src.count("wifi_coex_op_allowed(wifi_rpu_active(),") >= 2,
      "F1: every nrf_wifi_coex call must be guarded by RPU_ACTIVE + coex policy")
check("rpu_state_suspect = false;" in wifi_src and
      "ret == -ECANCELED" in wifi_src,
      "F1: RPU suspect clear / ECANCELED handling missing")
check("CONFIG_BT_SMP_APP_PAIRING_ACCEPT=y" in prj and
      "CONFIG_BT_BONDING_REQUIRED=y" in prj,
      "BLE owner pairing/bonding gates missing")
prod_snippet = (ROOT / "applications" / "clip" / "snippets" / "production" /
                "snippet-production.conf").read_text()
check("CONFIG_BT_KEYS_OVERWRITE_OLDEST=n" in prod_snippet and
      "CONFIG_BT_KEYS_OVERWRITE_OLDEST=y" in prj,
      "Production must not let a new phone overwrite the single owner bond")
check("CONFIG_BT_DEVICE_NAME_GATT_WRITABLE=n" in prj and
      "CONFIG_BT_GATT_READ_MULTIPLE=n" in prj and
      "CONFIG_BT_GATT_READ_MULT_VAR_LEN=n" in prj and
      "CONFIG_BT_FILTER_ACCEPT_LIST=n" in prj,
      "optional GATT 4 items must stay off for the flash budget")
check("CONFIG_BT_GATT_CLIENT=y" in prj and
      "CONFIG_BT_HCI_VS=y" in prj and
      "CONFIG_BT_GATT_SERVICE_CHANGED=y" in prj and
      "CONFIG_BT_GATT_CACHING=y" in prj,
      "official BLE identity/GATT baseline must stay on")
check("CONFIG_MCUMGR_SMP_SUPPORT_ORIGINAL_PROTOCOL=y" in prj and
      "CONFIG_MCUMGR_GRP_OS_ECHO=y" in prj and
      "CONFIG_MCUMGR_GRP_OS_BOOTLOADER_INFO=y" in prj and
      "CONFIG_MCUMGR_TRANSPORT_BT_PERM_RW_ENCRYPT=y" in prj,
      "mcumgr 3 compatibility items / encrypted SMP GATT must be restored")
check("CONFIG_FS_FATFS_MOUNT_MKFS=n" in prj and
      "CONFIG_FS_FATFS_MKFS=y" in prj and
      "CONFIG_FS_FATFS_REENTRANT=y" in prj and
      "CONFIG_FS_FATFS_LFN_MODE_STACK=y" in prj and
      "CONFIG_FS_FATFS_MAX_LFN=64" in prj,
      "FATFS no-auto-format + reentrant stack LFN contract missing")

# Watchdog / fault record (official 1.0 platform behaviour).
check("#define WDT_POLL_S 30" in main_src and
      "fault_record_boot();" in main_src and
      "clip_watchdog_start();" in main_src and
      "K_SECONDS(WDT_POLL_S)" in main_src,
      "main loop must retain WDT_POLL_S/fault_record/watchdog baseline")
check("CONFIG_WATCHDOG=y" in prj and
      "# CONFIG_RESET_ON_FATAL_ERROR=y" in prj and
      "# CONFIG_RESET_ON_FATAL_ERROR is not set" not in prj,
      "watchdog enabled and NCS fatal reset handler off")
kconfig_src = (ROOT / "applications" / "clip" / "Kconfig").read_text()
check("config CLIP_WDT_TIMEOUT_S" in kconfig_src and
      "default 60" in kconfig_src[
          kconfig_src.index("config CLIP_WDT_TIMEOUT_S"):
          kconfig_src.index("config CLIP_WDT_STALL_S") + 220] and
      "config CLIP_WDT_STALL_S" in kconfig_src and
      "default 120" in kconfig_src[
          kconfig_src.index("config CLIP_WDT_STALL_S"):
          kconfig_src.index("config CLIP_WDT_STALL_S") + 220],
      "watchdog timeouts must stay 60 s / 120 s")
fault_src = (SRC / "fault_record.c").read_text()
check("k_sys_fatal_error_handler" in fault_src and
      "NRF_POWER->GPREGRET[1]" in fault_src and
      "fault_record_wdt_stall" in fault_src,
      "fault record must use GPREGRET[1] and handle fatal + WDT stall")
check("wifi_get_last_error" in wifi_src and
      'return "";' in wifi_src[wifi_src.index("wifi_get_last_error"):
                               wifi_src.index("wifi_get_last_error") + 120],
      "wifi_get_last_error must honestly return the empty string")

# AT transport policy: UDP whitelist, AUTH UDP-only, BLE/USB-only commands.
check("at_cmd_transport_check(" in at_server_src and
      "Not allowed over UDP" in at_server_src and
      '"Not allowed"' in at_server_src,
      "at_server must enforce the UDP allowlist and deny message")
check("at_cmd_secure_transport_only" in policy and
      'str_eq_ci(name, "AUTH")' in policy,
      "at_cmd_policy must mark AUTH UDP-only + secure-only commands")
check("at_cmd_udp_allowed(" in policy and
      "at_cmd_wifi_udp_allowed(" in policy and
      "at_cmd_wsta_udp_allowed(" in policy and
      "at_cmd_start_udp_allowed(" in policy,
      "UDP allowlist helpers must be present")
check("cmd_auth_handler" in at_commands_src and
      '"{\\"auth\\":\\"bound\\"}"' in at_commands_src and
      '"{\\"auth\\":\\"not_required\\"}"' in at_commands_src and
      "TRANSPORT_TYPE_UDP" in
      at_commands_src[at_commands_src.index("static int cmd_auth_handler"):
                      at_commands_src.index("static int cmd_wificfg_handler")],
      "AT+AUTH handler must be UDP-only and report bound/not_required")
check('\\"auth_required\\":true' in at_commands_src and
      '\\"token\\":\\"%s\\"' in at_commands_src and
      '"64-hex PSK not supported, use 8-63 chars"' in at_commands_src and
      '"64-hex PSK not supported"' in at_commands_src,
      "AT+WSTA must return auth_required/token and refuse 64-hex PSKs")
check("WIFI_STA_WSTA_CLEAR" in at_commands_src and
      "config_clear_wifi_sta()" in at_commands_src and
      '"{\\"configured\\":false,\\"mode\\":\\"ap\\"}"' in at_commands_src,
      "AT+WSTA=clear must wipe STA credentials without touching SD")
check('\\"configured\\":%s,\\"auth_bound\\":%s' in at_commands_src and
      "wifi_udp_peer_bound()" in at_commands_src,
      "AT+WSTA? must report configured/auth_bound without token or PSK")
check("udp_push_make_sync_token(token)" in at_commands_src and
      '\\"token\\":\\"%s\\"' in at_commands_src and
      '\\"has_token\\":%s' in at_commands_src and
      "config_set_udp_record(args" in at_commands_src and
      "config_clear_udp_record()" in at_commands_src,
      "AT+UDP must issue the sync token once and expose only has_token after")
check("cmd_wifi_handler" in at_commands_src and
      "wifi_off_after_reply" in at_commands_src and
      "TRANSPORT_TYPE_UDP" in
      at_commands_src[at_commands_src.index("static int cmd_wifi_handler"):
                      at_commands_src.index("/* AT+AUTH=<16hex>")],
      "AT+WIFI off over UDP must answer first (after_reply)")
# No old WIFISTA protocol anywhere in firmware sources/headers.
for path in list(SRC.glob("*.c")) + list(INC.glob("*.h")):
    check("WIFISTA" not in path.read_text().upper(),
          f"{path.name} still references the removed WIFISTA protocol")

# Credential erase order: STA/UDP credentials wiped before settings rebuild,
# on PAIR/FACTORY and on a new BLE owner.
pair_i = at_commands_src.index("static void pair_reset_work_handler")
pair_body = at_commands_src[pair_i:at_commands_src.index(
    "void at_commands_reset_resume(void)", pair_i)]
check("config_clear_owner_credentials()" in pair_body and
      "config_reformat_settings()" in pair_body and
      pair_body.index("config_clear_owner_credentials()") <
      pair_body.index("config_reformat_settings()") and
      pair_body.index("config_factory_reset()") <
      pair_body.index("config_reformat_settings()"),
      "PAIR/FACTORY must wipe credentials before rebuilding settings")
check("wifi_sta_token_clear();" in pair_body and
      "wifi_udp_invalidate_requests();" in pair_body,
      "reset worker must clear STA token / UDP requests")
owner_i = ble_src.index("case OWNER_OH_CLEAR:")
owner_body = ble_src[owner_i:ble_src.index("static void owner_handoff_kick",
                                            owner_i)]
check("config_clear_owner_credentials();" in owner_body and
      "wifi_sta_token_clear" in owner_body,
      "new BLE owner handoff must clear STA/UDP credentials and token")

# BLE key deletion errors checked, not discarded.
check("ble_delete_persisted_key(" in ble_src and
      "(void)ble_delete_persisted_key" not in ble_src and
      "known_err" in ble_src and
      "int del_rc = ble_delete_persisted_key(" in ble_src,
      "known-address settings_delete errors must be checked and propagated")

if failures:
    for f in failures:
        print(f"STATIC CHECK FAILED: {f}", file=sys.stderr)
    sys.exit(1)
print("static checks: ok")