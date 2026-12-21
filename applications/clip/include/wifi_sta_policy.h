/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C WiFi STA policy helpers (no Zephyr dependencies).
 *
 * These functions hold the deterministic decision logic of the STA engine
 * (deterministic MAC derivation, connect-status classification, bounded
 * retry / reconnect backoff, request-generation cancellation, event phase
 * filtering, verified commit/teardown gates and idle-timeout evaluation)
 * so the exact same code can be compiled into firmware and into host unit
 * tests.
 */

#ifndef CLIP_WIFI_STA_POLICY_H
#define CLIP_WIFI_STA_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Startup association attempts: at most 2 associations, 20 s each
 * (WIFI_STA_CONNECT_TIMEOUT_S). The local worker deadline is exactly
 * 20,000 ms, strictly below the NCS supplicant's timeout + 1 s poll. */
#define WIFI_STA_CONNECT_MAX_ATTEMPTS 2U
#define WIFI_STA_CONNECT_TIMEOUT_S    20U
#define WIFI_STA_DHCP_TIMEOUT_S       15U
/* Background reconnect performs ONE association per backoff round (D3:
 * 3 rounds, 2s/5s/10s). */
#define WIFI_STA_RECONNECT_ASSOC_ATTEMPTS 1U

/* AP enable result wait (12 s) + late-success grace (6 s). */
#define WIFI_AP_ENABLE_RESULT_WAIT_MS 12000U
#define WIFI_AP_ENABLE_LATE_GRACE_MS   6000U

/* Idle timeout polling / enqueue-retry interval. */
#define WIFI_IDLE_POLL_MS   5000U
#define WIFI_IDLE_RETRY_MS  1000U
#define WIFI_STA_CONNECT_SEM_MARGIN_MS 2000U

/* Deterministic locally-administered MAC prefix: 02:43:xx:xx:xx:xx
 * (0x02 = locally administered unicast, 0x43 = 'C' for Clip). */
#define WIFI_STA_MAC_PREFIX_LOCAL 0x02U
#define WIFI_STA_MAC_PREFIX_CLIP  0x43U

/* Raw Wi-Fi connection status values (mirror enum wifi_conn_status from
 * Zephyr's wifi.h, which the pure module must not include). */
#define WIFI_STA_CONN_STATUS_OK           0
#define WIFI_STA_CONN_STATUS_FAIL         1
#define WIFI_STA_CONN_STATUS_WRONG_PASS   2
#define WIFI_STA_CONN_STATUS_TIMEOUT      3
#define WIFI_STA_CONN_STATUS_AP_NOT_FOUND 4

enum wifi_sta_conn_class {
    WIFI_STA_CONN_OK = 0,
    WIFI_STA_CONN_AUTH_FAIL,
    WIFI_STA_CONN_AP_NOT_FOUND,
    WIFI_STA_CONN_TIMEOUT,
    WIFI_STA_CONN_FAIL,
};

/* STA link state (fine-grained sub-state of WIFI_RADIO_MODE_STA). Mirrored
 * from wifi.h; kept here so the pure helpers can operate on the snapshot. */
enum wifi_sta_state {
    WIFI_STA_STATE_IDLE = 0,
    WIFI_STA_STATE_CONNECTING,
    WIFI_STA_STATE_CONNECTED,
    WIFI_STA_STATE_RECONNECTING,
};

/* Thread-safe snapshot of the current STA link (see wifi_sta_get_info). */
struct wifi_sta_info {
    enum wifi_sta_state state;
    char ssid[33];
    char ip[16];
    int8_t rssi;
    uint8_t band;      /* 0 = 2.4 GHz, 1 = 5 GHz */
    uint8_t channel;
};

/* Single-VIF mode phases. Event callbacks filter against these so late
 * events from an older mode/attempt cannot mutate the current one. */
enum wifi_phase {
    WIFI_PHASE_OFF = 0,
    WIFI_PHASE_AP_STARTING,
    WIFI_PHASE_AP_RUNNING,
    WIFI_PHASE_AP_STOPPING,
    WIFI_PHASE_STA_CONNECTING,
    WIFI_PHASE_STA_DHCP,
    WIFI_PHASE_STA_CONNECTED,
    WIFI_PHASE_STA_RECONNECTING,
    WIFI_PHASE_STA_STOPPING,
    WIFI_PHASE_RECOVERY,
};

/* Wrap-safe monotonic request-generation tracker (A/B/OFF isolation).
 *
 * Same-target ON requests received while an identical request is still
 * live are merged into the live generation. A request for the OTHER target
 * (or an OFF) cancels every previously accepted ON generation, because the
 * two targets are mutually exclusive and a cross-target merge would leave
 * the caller waiting on a request that never runs its target. */
struct wifi_gen_state {
    uint32_t next_gen;        /* last allocated generation */
    uint32_t cancel_gen;      /* all req gens <= cancel_gen are cancelled */
    uint32_t live_sta_on_gen; /* currently pending/merged STA_ON gen, 0 = none */
    uint32_t live_ap_on_gen;  /* currently pending/merged AP_ON gen, 0 = none */
};

void wifi_gen_init(struct wifi_gen_state *s);
uint32_t wifi_gen_alloc(struct wifi_gen_state *s);
uint32_t wifi_gen_alloc_sta_on(struct wifi_gen_state *s, bool *merged);
uint32_t wifi_gen_alloc_ap_on(struct wifi_gen_state *s, bool *merged);
void wifi_gen_note_off(struct wifi_gen_state *s, uint32_t off_gen);
void wifi_gen_cancel_pending(struct wifi_gen_state *s);
bool wifi_gen_is_canceled(const struct wifi_gen_state *s, uint32_t gen);
bool wifi_gen_is_latest(const struct wifi_gen_state *s, uint32_t gen);
void wifi_gen_retire_sta_on(struct wifi_gen_state *s, uint32_t gen);
void wifi_gen_retire_ap_on(struct wifi_gen_state *s, uint32_t gen);

/* Bounded completion-result ring indexed by request generation.
 *
 * Generations are monotonically allocated (wrap-safe signed arithmetic), so
 * a generation that is not present in the ring but is not newer than the
 * newest recorded generation has already completed and been evicted. Waiters
 * must return an explicit expired error instead of sleeping forever on a
 * slot that will never be filled again. */
#define WIFI_DONE_RING_SIZE 8U
enum wifi_done_lookup {
    WIFI_DONE_NOT_FOUND = 0,
    WIFI_DONE_FOUND,
    WIFI_DONE_EXPIRED,
};
struct wifi_done_state {
    uint32_t gen[WIFI_DONE_RING_SIZE];
    int rc[WIFI_DONE_RING_SIZE];
    uint8_t used[WIFI_DONE_RING_SIZE];
    uint8_t wr;
    uint32_t max_recorded_gen;
    bool have_recorded;
};

void wifi_done_init(struct wifi_done_state *s);
void wifi_done_record(struct wifi_done_state *s, uint32_t gen, int rc);
enum wifi_done_lookup wifi_done_lookup(const struct wifi_done_state *s,
                                       uint32_t gen, int *rc_out);

enum wifi_revert_action {
    WIFI_REVERT_DROP_STALE = 0,  /* a newer request superseded the failure */
    WIFI_REVERT_DROP_ACTIVE,     /* newer work pending or radio still up */
    WIFI_REVERT_APPLY,
};

enum wifi_revert_action wifi_revert_decide(uint32_t revert_gen,
                                           uint32_t latest_gen,
                                           bool pending_on,
                                           bool radio_running);

/**
 * @brief Classify a NET_EVENT_WIFI_CONNECT_RESULT status code
 */
enum wifi_sta_conn_class wifi_sta_classify_connect_status(int status);

/**
 * @brief Whether a failed association class may be retried
 *
 * Authentication/handshake failures and "AP not found" are terminal;
 * timeouts and generic failures are retried up to the attempt cap.
 */
bool wifi_sta_conn_class_is_retryable(enum wifi_sta_conn_class cls);

/**
 * @brief Whether another startup association attempt is allowed
 *
 * @param attempts_done number of attempts already made (>= 1)
 * @param retryable     classification of the failure just seen
 */
bool wifi_sta_connect_retry_allowed(uint8_t attempts_done, bool retryable);

/**
 * @brief Association attempts to use for a startup vs reconnect round
 */
uint8_t wifi_sta_associate_attempt_cap(bool reconnecting);

/**
 * @brief Backoff delay for background reconnect attempt @p attempt (0-based)
 *
 * Sequence 2 s, 5 s, 10 s (attempts beyond the third cap at 10 s).
 */
uint32_t wifi_sta_reconnect_delay_ms(uint8_t attempt);

/**
 * @brief Decide whether another background reconnect attempt is allowed
 *
 * @param attempt just-failed attempt index (0-based)
 * @param max_attempts configured maximum number of reconnect attempts
 * @param delay_ms     output delay before the next attempt
 * @return true when another attempt should be scheduled
 */
bool wifi_sta_reconnect_next(uint8_t attempt, uint8_t max_attempts,
                             uint32_t *delay_ms);

/**
 * @brief Derive the deterministic Wi-Fi MAC from the device ID (FICR)
 *
 * Result: 02:43:<4 tail bytes of device_id>. Returns false for NULL/empty
 * inputs; shorter IDs are zero-padded in the leading MAC suffix bytes.
 */
bool wifi_sta_mac_from_device_id(const uint8_t *device_id, size_t len,
                                 uint8_t mac[6]);

/**
 * @brief Whether the STA idle timer has expired (wrap/underflow-safe)
 */
bool wifi_sta_idle_timer_expired(uint32_t now_ms, uint32_t last_activity_ms,
                                 uint32_t timeout_ms);

/**
 * @brief Remaining idle time in ms (0 when expired or disabled)
 */
uint32_t wifi_sta_idle_remaining_ms(uint32_t now_ms,
                                    uint32_t last_activity_ms,
                                    uint32_t timeout_ms);

/**
 * @brief Wrap-safe "now has reached deadline" comparison
 */
bool wifi_time_reached(uint32_t now_ms, uint32_t deadline_ms);

/**
 * @brief Compute an idle deadline from a 32-bit activity timestamp
 */
uint32_t wifi_idle_deadline_ms(uint32_t last_activity_ms, uint32_t timeout_ms);

/* Independent idle-timeout token: reason + connection session + activity
 * sequence + absolute deadline. Validated before a timeout OFF is accepted
 * (dispatcher) and before it is executed (worker). */
#define WIFI_IDLE_REASON_NONE 0U
#define WIFI_IDLE_REASON_STA  1U
#define WIFI_IDLE_REASON_AP   2U

struct wifi_idle_token {
    uint32_t session;
    uint32_t activity_seq;
    uint32_t deadline_ms;
    uint8_t reason;
};

/**
 * @brief Validate an idle-timeout token against current state
 *
 * Returns false when the mode/phase/session changed, new client/UDP/transfer
 * activity occurred, an AP still has a client, or the deadline has not yet
 * been reached. AP's client flag only applies to WIFI_IDLE_REASON_AP.
 */
bool wifi_idle_token_valid(const struct wifi_idle_token *tok,
                           uint8_t current_reason, uint32_t current_session,
                           uint32_t current_activity_seq, uint32_t now_ms,
                           uint32_t last_activity_ms, uint32_t timeout_ms,
                           bool transfer_active,
                           bool ap_client_connected);

/* Raw Wi-Fi interface state values used by status queries (mirror enum
 * wifi_state from Zephyr; BUILD_ASSERT-checked in wifi.c). */
#define WIFI_STA_IFACE_STATE_INACTIVE 2
#define WIFI_STA_IFACE_STATE_COMPLETED 9

/* True for intermediate link states that cannot prove a failure result
 * belongs to the current association attempt (scan/auth/assoc/4way/group).
 * Such results are only wake signals; only terminal states may fail an
 * attempt. */
bool wifi_iface_state_is_in_progress(int state);

/* Positive protocol-stop confirmation: status query must succeed AND report
 * state <= INACTIVE (a failed query is NOT accepted as proof of down). */
bool wifi_proto_stop_confirmed(bool query_ok, int state);

/* STA link probe classification:
 * - QUERY_FAILED: IFACE_STATUS query failed; no proof either way.
 * - TRANSIENT: query ok but link is still in an intermediate state.
 * - LOST: query ok and the interface is down or completed with wrong SSID/
 *   non-infra mode.
 * - OK: query ok, COMPLETED with matching SSID and INFRA mode.
 * A no-attempt-id CONNECT/DISCONNECT wake must keep waiting on any result
 * other than OK until the independent attempt deadline. */
enum wifi_sta_link_probe {
    WIFI_STA_LINK_OK = 0,
    WIFI_STA_LINK_QUERY_FAILED,
    WIFI_STA_LINK_TRANSIENT,
    WIFI_STA_LINK_LOST,
};
enum wifi_sta_link_probe wifi_sta_link_probe_classify(bool query_ok, int state,
                                                      bool ssid_match,
                                                      bool infra);

/* AP client event dedup/MAC matching: duplicate CONNECTED for the tracked
 * client and DISCONNECTED for an unknown/other MAC are ignored. */
bool wifi_ap_client_event_accept(enum wifi_phase phase, bool connected,
                                 bool client_known, bool mac_match);

/* Single-client AP association event step on a simulated state. A CONNECTED
 * for a different MAC while a client is tracked is a conflicting/stale event
 * and does not overwrite the tracked association. */
enum wifi_ap_client_step {
    WIFI_AP_CLIENT_STEP_IGNORE = 0,
    WIFI_AP_CLIENT_STEP_CONNECT,
    WIFI_AP_CLIENT_STEP_DISCONNECT,
    WIFI_AP_CLIENT_STEP_REFRESH,
    WIFI_AP_CLIENT_STEP_CONFLICT,
};
enum wifi_ap_client_step wifi_ap_client_event_step(bool *connected, uint8_t mac[6],
                                                   bool evt_connected,
                                                   const uint8_t evt_mac[6]);

/* Lease loss is confirmed only when DHCP is not BOUND and the tracked
 * address is absent. Restored/changed lease or still-present address must
 * refresh/reconcile instead of tearing down the session. */
bool wifi_lease_loss_confirmed(bool lease_bound, bool addr_present,
                               bool tracked_valid);

/* Recovery completion must notify using the original failed request gen,
 * not whatever request generation happens to be latest at completion. */
bool wifi_recovery_token_current(uint32_t failed_gen, uint32_t latest_gen);

/* ACCEPTED AP_ENABLE request arms "possibly active" protocol tracking. */
bool wifi_ap_proto_possible_after_enable(int request_ret);

/* Deferred IPv4 event must still belong to the current CONNECTED session. */
bool wifi_ipv4_evt_session_matches(enum wifi_phase phase,
                                   uint32_t current_session,
                                   uint32_t evt_session);

/* Serialized notification send gate (session-tagged STA notifications). */
#define WIFI_NOTIFY_KIND_STA_CONNECTED 0U
#define WIFI_NOTIFY_KIND_STA_DISCONNECTED 1U
bool wifi_notify_send_allowed(uint8_t kind, enum wifi_phase phase,
                              uint32_t current_session,
                              uint32_t item_session);

/* Reconnect transfer cancel: only the transfer generation captured at link
 * loss may be canceled; a newer transfer instance (different generation) is
 * never touched by the delayed cancel. */
bool wifi_reconnect_should_cancel_xfer(bool transfer_active,
                                       uint32_t current_gen,
                                       uint32_t link_loss_gen);

/* PAIR=reset handoff decision: OFF wait must succeed and radio must be
 * completely quiescent (no running mode, no pending ON/OFF) before clearing
 * bonds/credentials. */
bool wifi_pair_off_wait_ok(int wait_ret, int op_rc, bool running,
                           bool radio_pending);

/* Idempotent user OFF shortcut when radio is already off and idle. */
bool wifi_radio_idle_off_allowed(bool running, bool radio_pending);

/* Phase/event filters (single-VIF late-event rejection). */
bool wifi_phase_is_ap(enum wifi_phase phase);
bool wifi_phase_is_sta(enum wifi_phase phase);
bool wifi_phase_accepts_ap_enable(enum wifi_phase phase);
bool wifi_phase_accepts_ap_disable(enum wifi_phase phase);
bool wifi_phase_accepts_ap_client(enum wifi_phase phase);
bool wifi_phase_accepts_connect_result(enum wifi_phase phase);
bool wifi_phase_accepts_disconnect_complete(enum wifi_phase phase);
bool wifi_phase_rejects_ap_enable_mutation(enum wifi_phase phase);

/* AP role verification after an enable result: admin up + state at least
 * associated + AP mode; SSID is compared only when the driver reports a
 * non-zero ssid_len (hostap's AP status currently leaves ssid_len = 0). */
bool wifi_ap_role_acceptable(bool admin_up, bool state_ge_associated,
                             bool iface_mode_ap, bool ssid_len_known,
                             bool ssid_match);

/* Zephyr net_mgmt callback matching rule (net_mgmt.c
 * mgmt_run_slist_callbacks): layer and layer-code must be EXACTLY equal,
 * and command bits must overlap when both are non-zero. Event masks that
 * OR different layers/codes never match any event. */
bool wifi_nm_callback_matches(uint64_t event, uint64_t callback_mask);
bool wifi_nm_mask_layer_code_ok(uint64_t mask, uint8_t layer, uint8_t code);

enum wifi_disconnect_action {
    WIFI_DISC_IGNORE = 0,
    WIFI_DISC_ATTEMPT_LOST,
    WIFI_DISC_LINK_LOST,
};

enum wifi_disconnect_action wifi_phase_disconnect_action(enum wifi_phase phase);

enum wifi_dhcp_del_action {
    WIFI_DHCP_DEL_IGNORE = 0,
    WIFI_DHCP_DEL_LOST,
};

enum wifi_dhcp_del_action wifi_dhcp_del_action(bool connected,
                                                bool matches_current_addr,
                                                bool addr_still_present);

/* Commit/teardown verification gates. */
bool wifi_connect_commit_allowed(bool iface_completed, bool ssid_match,
                                 bool iface_infra);
bool wifi_dhcp_addr_acceptable(bool is_link_local, bool dhcp_bound,
                               bool matches_requested, bool addr_present,
                               bool is_dhcp_type);
bool wifi_dhcp_commit_allowed(bool iface_completed, bool ssid_match,
                              bool iface_infra, bool addr_ok);
bool wifi_teardown_confirmed(bool udp_stopped, bool xfer_stopped,
                             bool dhcp_stopped, bool ipv4_released,
                             bool disconnect_done, bool iface_down);

/* RPU/coex lifecycle guard: the nRF70 coex commands dereference the RPU
 * context without NULL checks, so they may only be issued while the
 * interface is still admin-up and the RPU was brought up in the current
 * driver cycle. The flag is set by a successful iface bring-up and cleared
 * once admin-down (driver stop / FMAC removal) is confirmed. */
bool wifi_rpu_active_after_ensure_up(bool net_if_up_ok, bool iface_admin_up);
bool wifi_rpu_active_after_teardown(bool rpu_active, bool iface_admin_up);
bool wifi_coex_op_allowed(bool rpu_active, bool iface_admin_up);

/* Association deadline alignment with the NCS supplicant: its status work
 * fires its own disconnect + timeout result one poll interval after
 * connection_timeout (about timeout + 1 s). The worker-side deadline is the
 * configured timeout (no extra margin) so it expires first and drives the
 * disconnect/teardown from the larger wifi worker stack. */
#define WIFI_STA_SUPP_STATUS_POLL_S 1U
uint32_t wifi_sta_assoc_deadline_ms(uint32_t connect_timeout_s);
uint32_t wifi_sta_assoc_budget_ms(uint8_t attempts);
bool wifi_sta_deadline_precedes_supp_timeout(uint32_t connect_timeout_s);

/*
 * RPU cold-boot lifecycle model (pure truth table).
 *
 * The NCS nRF70 coex commands dereference the RPU context without NULL
 * checks. WIFI_FLAG_RPU_ACTIVE and the interface admin-up bit must therefore
 * move together through the official v1.0 cold-boot sequence:
 *   - successful / already-admin-up ensure_up sets RPU_ACTIVE;
 *   - after a confirmed admin-down, cold-boot parks the RPU and clears both;
 *   - an unconfirmed admin-down leaves the state untouched;
 *   - re-enabling after the 2 s park requires BOTH net_if_up and wifi_ready
 *     to succeed before RPU_ACTIVE (and therefore coex ops) is set again.
 * Every coex operation is gated on wifi_rpu_lifecycle_coex_allowed().
 */
enum wifi_rpu_boot_phase {
    WIFI_RPU_BOOT_IDLE = 0,
    WIFI_RPU_BOOT_ACTIVE,
    WIFI_RPU_BOOT_PARKED,
};

struct wifi_rpu_lifecycle {
    bool rpu_active;      /* mirrors WIFI_FLAG_RPU_ACTIVE */
    bool iface_admin_up;  /* net_if_is_admin_up() */
    uint8_t phase;
};

void wifi_rpu_lifecycle_reset(struct wifi_rpu_lifecycle *s);
bool wifi_rpu_lifecycle_ensure_up(struct wifi_rpu_lifecycle *s,
                                  bool net_if_up_ok, bool iface_admin_up);
bool wifi_rpu_lifecycle_cold_boot_park(struct wifi_rpu_lifecycle *s,
                                       bool admin_down_confirmed);
bool wifi_rpu_cold_boot_ready(bool net_if_up_ok, bool wifi_ready_ok);
bool wifi_rpu_lifecycle_cold_boot_ensure_up(struct wifi_rpu_lifecycle *s,
                                            bool net_if_up_ok,
                                            bool wifi_ready_ok);
bool wifi_rpu_lifecycle_teardown(struct wifi_rpu_lifecycle *s,
                                 bool admin_down_confirmed);
bool wifi_rpu_lifecycle_coex_allowed(const struct wifi_rpu_lifecycle *s);

/* Snapshot publish helpers (called under sta_info_mu in firmware). */
void wifi_sta_info_clear(struct wifi_sta_info *info);
void wifi_sta_info_begin(struct wifi_sta_info *info,
                         enum wifi_sta_state state,
                         const char *ssid, uint8_t ssid_len);
void wifi_sta_info_update_link(struct wifi_sta_info *info, bool st_valid,
                               int8_t rssi, uint8_t band, uint8_t channel,
                               uint8_t cfg_band);
void wifi_sta_info_commit_connected(struct wifi_sta_info *info,
                                    const char *ip, int8_t rssi,
                                    uint8_t band, uint8_t channel);
void wifi_sta_info_mark_reconnecting(struct wifi_sta_info *info);
bool wifi_sta_info_peer_ready(const struct wifi_sta_info *info);


/* ---- Foreground reconnect retry decision --------------------------------
 *
 * After a reconnect association attempt fails the worker must restore the
 * STA_RECONNECTING phase before scheduling the next round (schedule requires
 * that phase). This helper decides the outcome so all paths (including the
 * cleanup_ok path) are covered and the 2s/5s/10s x N sequence really runs.
 */
enum wifi_sta_reconnect_decision {
    WIFI_STA_RECONNECT_ABORT = 0, /* canceled or no longer wanted */
    WIFI_STA_RECONNECT_RETRY,     /* restore phase and schedule next round */
    WIFI_STA_RECONNECT_EXHAUST,   /* no more rounds */
};

bool wifi_sta_reconnect_after_failure(bool cleanup_ok, bool canceled,
                                      bool wanted, bool sta_mode,
                                      uint8_t attempt, uint8_t max_attempts,
                                      enum wifi_sta_reconnect_decision *decision,
                                      uint32_t *delay_ms,
                                      uint8_t *next_attempt);

/* ---- Radio owner admission (worker / scan / OTA / owner reset) ----------
 *
 * A scan powers the same single net_if the WiFi worker drives. A scan may
 * only be reserved when no worker request is live/running/recovering, no
 * OTA / owner-reset fence is active and no other scan owns the radio; the
 * check and the reservation happen under the same lock in wifi.c.
 */
bool wifi_radio_scan_allowed(bool wifi_running, bool wifi_pending,
                             bool ops_busy, bool recovering,
                             bool scan_active, bool ota_blocked,
                             bool owner_reset_pending);

bool wifi_radio_on_allowed(bool recovering, bool scan_active,
                           bool ota_blocked, bool owner_reset_pending);

/* Explicit OFF from a host is allowed otherwise; only the OTA-tagged OFF
 * can bypass a pending AP bring-up (the user OFF keeps the historical BUSY
 * protection). */
bool wifi_off_request_allowed(bool ap_start_pending, bool ota_reason);

/* Verified OFF completion: the event must have succeeded AND either a
 * request generation must have completed with rc 0 or the radio must already
 * be fully quiescent (not running, no pending request). */
bool wifi_off_completion_ok(bool event_ok, int wait_ret, int op_rc,
                            bool wifi_running, bool radio_pending);

/* Delayed after_reply teardown: only runs when the reply was actually
 * delivered to the still-valid owner/epoch, the captured Wi-Fi session
 * generation is still the live one (never a newer session) and the committed
 * interface mode still matches the command that scheduled it. */
bool wifi_after_reply_off_allowed(bool delivered, bool owner_ok,
                                  uint32_t captured_session,
                                  uint32_t current_session,
                                  bool operational, bool mode_matches);

/* Reconnect commit gate: association + DHCP leave the phase in STA_DHCP,
 * so a successful round is committable from CONNECTING or DHCP (never
 * after cancel / when reconnect is no longer wanted). */
bool wifi_sta_reconnect_commit_ok(bool canceled, bool wanted,
                                  bool phase_connecting, bool phase_dhcp);

/* After a scan that brought the interface up, the exit is only complete
 * when the interface is admin-down and the RPU is no longer active. */
bool wifi_scan_radio_released(bool admin_up, bool rpu_active);

/* A forced OFF (OTA or reset transaction) may cancel a pending AP bring-up;
 * a normal user OFF keeps the historical BUSY protection. */
bool wifi_force_off_request_allowed(bool ap_start_pending,
                                    bool privileged_reason);

#endif /* CLIP_WIFI_STA_POLICY_H */
