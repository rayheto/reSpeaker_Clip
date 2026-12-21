/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "wifi_sta_policy.h"

enum wifi_sta_conn_class wifi_sta_classify_connect_status(int status)
{
    switch (status) {
    case WIFI_STA_CONN_STATUS_OK:
        return WIFI_STA_CONN_OK;
    case WIFI_STA_CONN_STATUS_WRONG_PASS:
        return WIFI_STA_CONN_AUTH_FAIL;
    case WIFI_STA_CONN_STATUS_AP_NOT_FOUND:
        return WIFI_STA_CONN_AP_NOT_FOUND;
    case WIFI_STA_CONN_STATUS_TIMEOUT:
        return WIFI_STA_CONN_TIMEOUT;
    default:
        return WIFI_STA_CONN_FAIL;
    }
}

bool wifi_sta_conn_class_is_retryable(enum wifi_sta_conn_class cls)
{
    switch (cls) {
    case WIFI_STA_CONN_TIMEOUT:
    case WIFI_STA_CONN_FAIL:
        return true;
    default:
        return false;
    }
}

bool wifi_sta_connect_retry_allowed(uint8_t attempts_done, bool retryable)
{
    return retryable && attempts_done < WIFI_STA_CONNECT_MAX_ATTEMPTS;
}

uint8_t wifi_sta_associate_attempt_cap(bool reconnecting)
{
    return reconnecting ? WIFI_STA_RECONNECT_ASSOC_ATTEMPTS
                        : WIFI_STA_CONNECT_MAX_ATTEMPTS;
}

uint32_t wifi_sta_reconnect_delay_ms(uint8_t attempt)
{
    static const uint32_t delays[] = { 2000U, 5000U, 10000U };
    const uint8_t count = (uint8_t)(sizeof(delays) / sizeof(delays[0]));
    uint8_t idx = attempt < count ? attempt : (uint8_t)(count - 1U);

    return delays[idx];
}

bool wifi_sta_reconnect_next(uint8_t attempt, uint8_t max_attempts,
                             uint32_t *delay_ms)
{
    uint8_t next;

    if (attempt >= max_attempts) {
        return false;
    }
    next = (uint8_t)(attempt + 1U);
    if (next >= max_attempts) {
        return false;
    }
    if (delay_ms != NULL) {
        *delay_ms = wifi_sta_reconnect_delay_ms(next);
    }
    return true;
}

bool wifi_sta_mac_from_device_id(const uint8_t *device_id, size_t len,
                                 uint8_t mac[6])
{
    size_t off;
    size_t copy_len;

    if (device_id == NULL || mac == NULL || len == 0U) {
        return false;
    }

    mac[0] = WIFI_STA_MAC_PREFIX_LOCAL;
    mac[1] = WIFI_STA_MAC_PREFIX_CLIP;
    memset(&mac[2], 0, 4U);

    /* Use the tail 4 bytes, aligned to the tail of the MAC suffix so the
     * full 8-byte nRF device id maps to 02:43:<id[4..7]>. */
    off = len > 4U ? len - 4U : 0U;
    copy_len = len - off;
    if (copy_len > 4U) {
        copy_len = 4U;
    }
    memcpy(&mac[6U - copy_len], &device_id[off], copy_len);
    return true;
}

bool wifi_sta_idle_timer_expired(uint32_t now_ms, uint32_t last_activity_ms,
                                 uint32_t timeout_ms)
{
    int32_t elapsed;

    if (timeout_ms == 0U) {
        return false;
    }
    /* Signed diff: if a concurrent updater moved last_activity ahead of
     * our earlier `now` snapshot, treat elapsed as 0 instead of letting
     * unsigned subtraction underflow to ~4 billion ms and expire early. */
    elapsed = (int32_t)(now_ms - last_activity_ms);
    if (elapsed < 0) {
        return false;
    }
    return (uint32_t)elapsed >= timeout_ms;
}

uint32_t wifi_sta_idle_remaining_ms(uint32_t now_ms,
                                    uint32_t last_activity_ms,
                                    uint32_t timeout_ms)
{
    int32_t elapsed;

    if (timeout_ms == 0U) {
        return 0U;
    }
    elapsed = (int32_t)(now_ms - last_activity_ms);
    if (elapsed < 0) {
        return timeout_ms;
    }
    if ((uint32_t)elapsed >= timeout_ms) {
        return 0U;
    }
    return timeout_ms - (uint32_t)elapsed;
}

bool wifi_time_reached(uint32_t now_ms, uint32_t deadline_ms)
{
    return (int32_t)(now_ms - deadline_ms) >= 0;
}

uint32_t wifi_idle_deadline_ms(uint32_t last_activity_ms, uint32_t timeout_ms)
{
    return last_activity_ms + timeout_ms;
}

bool wifi_idle_token_valid(const struct wifi_idle_token *tok,
                           uint8_t current_reason, uint32_t current_session,
                           uint32_t current_activity_seq, uint32_t now_ms,
                           uint32_t last_activity_ms, uint32_t timeout_ms,
                           bool transfer_active,
                           bool ap_client_connected)
{
    if (tok == NULL || timeout_ms == 0U) {
        return false;
    }
    if (tok->reason == WIFI_IDLE_REASON_NONE ||
        tok->reason != current_reason) {
        return false;
    }
    if (tok->session != current_session ||
        tok->activity_seq != current_activity_seq) {
        return false;
    }
    if (transfer_active) {
        return false;
    }
    if (tok->reason == WIFI_IDLE_REASON_AP && ap_client_connected) {
        return false;
    }
    if (tok->deadline_ms != wifi_idle_deadline_ms(last_activity_ms,
                                                  timeout_ms)) {
        return false;
    }
    if (!wifi_time_reached(now_ms, tok->deadline_ms)) {
        return false;
    }
    return wifi_sta_idle_timer_expired(now_ms, last_activity_ms, timeout_ms);
}

void wifi_gen_init(struct wifi_gen_state *s)
{
    if (s == NULL) {
        return;
    }
    s->next_gen = 0U;
    s->cancel_gen = 0U;
    s->live_sta_on_gen = 0U;
    s->live_ap_on_gen = 0U;
}

uint32_t wifi_gen_alloc(struct wifi_gen_state *s)
{
    if (s == NULL) {
        return 0U;
    }
    s->next_gen++;
    if (s->next_gen == 0U) {
        /* Generation 0 is reserved as "none"; skip it on wrap. */
        s->next_gen = 1U;
    }
    return s->next_gen;
}

uint32_t wifi_gen_alloc_sta_on(struct wifi_gen_state *s, bool *merged)
{
    if (merged != NULL) {
        *merged = false;
    }
    if (s == NULL) {
        return 0U;
    }
    if (s->live_sta_on_gen != 0U &&
        !wifi_gen_is_canceled(s, s->live_sta_on_gen)) {
        if (merged != NULL) {
            *merged = true;
        }
        return s->live_sta_on_gen;
    }
    /* New STA target: invalidate any pending AP_ON / reconnect / stale
     * generations first so the new gen is allocated above the watermark. */
    wifi_gen_cancel_pending(s);
    s->live_sta_on_gen = wifi_gen_alloc(s);
    return s->live_sta_on_gen;
}

uint32_t wifi_gen_alloc_ap_on(struct wifi_gen_state *s, bool *merged)
{
    if (merged != NULL) {
        *merged = false;
    }
    if (s == NULL) {
        return 0U;
    }
    if (s->live_ap_on_gen != 0U &&
        !wifi_gen_is_canceled(s, s->live_ap_on_gen)) {
        if (merged != NULL) {
            *merged = true;
        }
        return s->live_ap_on_gen;
    }
    /* AP target: cancel every pending STA_ON / reconnect generation and
     * clear both live slots so a following STA_ON cannot merge with the
     * superseded STA request (STA_ON#1 -> AP_ON -> STA_ON#2). */
    wifi_gen_cancel_pending(s);
    s->live_ap_on_gen = wifi_gen_alloc(s);
    return s->live_ap_on_gen;
}

void wifi_gen_note_off(struct wifi_gen_state *s, uint32_t off_gen)
{
    if (s == NULL) {
        return;
    }
    s->cancel_gen = off_gen;
    s->live_sta_on_gen = 0U;
    s->live_ap_on_gen = 0U;
}

void wifi_gen_cancel_pending(struct wifi_gen_state *s)
{
    if (s == NULL) {
        return;
    }
    s->cancel_gen = s->next_gen;
    s->live_sta_on_gen = 0U;
    s->live_ap_on_gen = 0U;
}

bool wifi_gen_is_canceled(const struct wifi_gen_state *s, uint32_t gen)
{
    if (s == NULL || gen == 0U) {
        return true;
    }
    /* Wrap-safe: cancel_gen is monotonic; gen is cancelled when it is not
     * newer than the cancellation watermark. */
    return (int32_t)(s->cancel_gen - gen) >= 0;
}

bool wifi_gen_is_latest(const struct wifi_gen_state *s, uint32_t gen)
{
    if (s == NULL || gen == 0U) {
        return false;
    }
    return s->next_gen == gen;
}

void wifi_gen_retire_sta_on(struct wifi_gen_state *s, uint32_t gen)
{
    if (s != NULL && s->live_sta_on_gen == gen) {
        s->live_sta_on_gen = 0U;
    }
}

void wifi_gen_retire_ap_on(struct wifi_gen_state *s, uint32_t gen)
{
    if (s != NULL && s->live_ap_on_gen == gen) {
        s->live_ap_on_gen = 0U;
    }
}

void wifi_done_init(struct wifi_done_state *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof(*s));
}

void wifi_done_record(struct wifi_done_state *s, uint32_t gen, int rc)
{
    if (s == NULL) {
        return;
    }
    s->gen[s->wr] = gen;
    s->rc[s->wr] = rc;
    s->used[s->wr] = 1U;
    s->wr = (uint8_t)((s->wr + 1U) % WIFI_DONE_RING_SIZE);
    if (!s->have_recorded ||
        (int32_t)(gen - s->max_recorded_gen) > 0) {
        s->max_recorded_gen = gen;
        s->have_recorded = true;
    }
}

enum wifi_done_lookup wifi_done_lookup(const struct wifi_done_state *s,
                                       uint32_t gen, int *rc_out)
{
    if (s == NULL || gen == 0U) {
        return WIFI_DONE_EXPIRED;
    }
    for (unsigned int i = 0; i < WIFI_DONE_RING_SIZE; i++) {
        if (s->used[i] && s->gen[i] == gen) {
            if (rc_out != NULL) {
                *rc_out = s->rc[i];
            }
            return WIFI_DONE_FOUND;
        }
    }
    if (s->have_recorded && (int32_t)(s->max_recorded_gen - gen) >= 0) {
        return WIFI_DONE_EXPIRED;
    }
    return WIFI_DONE_NOT_FOUND;
}

enum wifi_revert_action wifi_revert_decide(uint32_t revert_gen,
                                           uint32_t latest_gen,
                                           bool pending_on,
                                           bool radio_running)
{
    if (revert_gen == 0U || revert_gen != latest_gen) {
        return WIFI_REVERT_DROP_STALE;
    }
    if (pending_on || radio_running) {
        return WIFI_REVERT_DROP_ACTIVE;
    }
    return WIFI_REVERT_APPLY;
}

bool wifi_reconnect_should_cancel_xfer(bool transfer_active,
                                       uint32_t current_gen,
                                       uint32_t link_loss_gen)
{
    return transfer_active && link_loss_gen != 0U &&
           current_gen == link_loss_gen;
}

bool wifi_pair_off_wait_ok(int wait_ret, int op_rc, bool running,
                           bool radio_pending)
{
    return wait_ret == 0 && op_rc == 0 && !running && !radio_pending;
}

bool wifi_radio_idle_off_allowed(bool running, bool radio_pending)
{
    return !running && !radio_pending;
}

bool wifi_iface_state_is_in_progress(int state)
{
    return state > WIFI_STA_IFACE_STATE_INACTIVE &&
           state < WIFI_STA_IFACE_STATE_COMPLETED;
}

bool wifi_proto_stop_confirmed(bool query_ok, int state)
{
    return query_ok && state <= WIFI_STA_IFACE_STATE_INACTIVE;
}

enum wifi_sta_link_probe wifi_sta_link_probe_classify(bool query_ok, int state,
                                                      bool ssid_match,
                                                      bool infra)
{
    if (!query_ok) {
        return WIFI_STA_LINK_QUERY_FAILED;
    }
    if (state == WIFI_STA_IFACE_STATE_COMPLETED) {
        return (ssid_match && infra) ? WIFI_STA_LINK_OK : WIFI_STA_LINK_LOST;
    }
    if (wifi_iface_state_is_in_progress(state) ||
        state > WIFI_STA_IFACE_STATE_COMPLETED) {
        /* Intermediate association/handshake states (or an unknown/newer
         * state) are transient, never a confirmed failure. */
        return WIFI_STA_LINK_TRANSIENT;
    }
    return WIFI_STA_LINK_LOST;
}

bool wifi_ap_client_event_accept(enum wifi_phase phase, bool connected,
                                 bool client_known, bool mac_match)
{
    if (phase != WIFI_PHASE_AP_RUNNING) {
        return false;
    }
    if (connected) {
        /* Duplicate CONNECTED for the already-tracked client is a no-op. */
        return !(client_known && mac_match);
    }
    /* DISCONNECTED must match a currently-tracked associated client. */
    return client_known && mac_match;
}

bool wifi_ipv4_evt_session_matches(enum wifi_phase phase,
                                   uint32_t current_session,
                                   uint32_t evt_session)
{
    return phase == WIFI_PHASE_STA_CONNECTED &&
           current_session == evt_session;
}

bool wifi_notify_send_allowed(uint8_t kind, enum wifi_phase phase,
                              uint32_t current_session,
                              uint32_t item_session)
{
    if (kind == WIFI_NOTIFY_KIND_STA_CONNECTED) {
        return phase == WIFI_PHASE_STA_CONNECTED &&
               current_session == item_session;
    }
    if (kind == WIFI_NOTIFY_KIND_STA_DISCONNECTED) {
        return phase == WIFI_PHASE_STA_RECONNECTING &&
               current_session == item_session;
    }
    return false;
}

bool wifi_phase_is_ap(enum wifi_phase phase)
{
    return phase == WIFI_PHASE_AP_STARTING ||
           phase == WIFI_PHASE_AP_RUNNING ||
           phase == WIFI_PHASE_AP_STOPPING;
}

bool wifi_phase_is_sta(enum wifi_phase phase)
{
    return phase == WIFI_PHASE_STA_CONNECTING ||
           phase == WIFI_PHASE_STA_DHCP ||
           phase == WIFI_PHASE_STA_CONNECTED ||
           phase == WIFI_PHASE_STA_RECONNECTING ||
           phase == WIFI_PHASE_STA_STOPPING;
}

bool wifi_phase_accepts_ap_enable(enum wifi_phase phase)
{
    return phase == WIFI_PHASE_AP_STARTING;
}

bool wifi_phase_accepts_ap_disable(enum wifi_phase phase)
{
    return phase == WIFI_PHASE_AP_STOPPING;
}

bool wifi_phase_accepts_ap_client(enum wifi_phase phase)
{
    /* Only a fully running AP accepts client events: AP_STARTING is still
     * bringing up the AP and must not let a stale/fake association prevent
     * the idle timer from being armed at running. */
    return phase == WIFI_PHASE_AP_RUNNING;
}

bool wifi_phase_accepts_connect_result(enum wifi_phase phase)
{
    return phase == WIFI_PHASE_STA_CONNECTING;
}

bool wifi_phase_accepts_disconnect_complete(enum wifi_phase phase)
{
    switch (phase) {
    case WIFI_PHASE_STA_STOPPING:
    case WIFI_PHASE_STA_CONNECTING:
    case WIFI_PHASE_STA_DHCP:
    case WIFI_PHASE_STA_RECONNECTING:
        return true;
    default:
        return false;
    }
}

bool wifi_phase_rejects_ap_enable_mutation(enum wifi_phase phase)
{
    /* A late AP_ENABLE_RESULT(success) must never rewrite an established
     * AP or STA session; only a genuinely OFF radio may be flagged for
     * recovery. */
    return phase != WIFI_PHASE_OFF && phase != WIFI_PHASE_AP_STARTING;
}

bool wifi_ap_role_acceptable(bool admin_up, bool state_ge_associated,
                             bool iface_mode_ap, bool ssid_len_known,
                             bool ssid_match)
{
    if (!admin_up || !state_ge_associated || !iface_mode_ap) {
        return false;
    }
    if (ssid_len_known && !ssid_match) {
        return false;
    }
    return true;
}

/* Zephyr net_mgmt 64-bit event layout (mirrored in wifi.c BUILD_ASSERTs). */
#define WIFI_NM_LAYER_MASK       0x3000000000000000ULL
#define WIFI_NM_LAYER_CODE_MASK  0x07F0000000000000ULL
#define WIFI_NM_COMMAND_MASK     0x000FFFFFFFFFFFFFULL

static uint64_t wifi_nm_get(uint64_t v, uint64_t mask, unsigned int shift)
{
    return (v & mask) >> shift;
}

bool wifi_nm_mask_layer_code_ok(uint64_t mask, uint8_t layer, uint8_t code)
{
    return wifi_nm_get(mask, WIFI_NM_LAYER_MASK, 60) == layer &&
           wifi_nm_get(mask, WIFI_NM_LAYER_CODE_MASK, 52) == code;
}

bool wifi_nm_callback_matches(uint64_t event, uint64_t callback_mask)
{
    uint64_t e_layer = wifi_nm_get(event, WIFI_NM_LAYER_MASK, 60);
    uint64_t m_layer = wifi_nm_get(callback_mask, WIFI_NM_LAYER_MASK, 60);
    uint64_t e_code = wifi_nm_get(event, WIFI_NM_LAYER_CODE_MASK, 52);
    uint64_t m_code = wifi_nm_get(callback_mask, WIFI_NM_LAYER_CODE_MASK, 52);
    uint64_t e_cmd = event & WIFI_NM_COMMAND_MASK;
    uint64_t m_cmd = callback_mask & WIFI_NM_COMMAND_MASK;

    if (e_layer != m_layer || e_code != m_code) {
        return false;
    }
    if (e_cmd != 0U && m_cmd != 0U && (e_cmd & m_cmd) == 0U) {
        return false;
    }
    return true;
}

enum wifi_disconnect_action wifi_phase_disconnect_action(enum wifi_phase phase)
{
    switch (phase) {
    case WIFI_PHASE_STA_CONNECTING:
    case WIFI_PHASE_STA_DHCP:
        return WIFI_DISC_ATTEMPT_LOST;
    case WIFI_PHASE_STA_CONNECTED:
        return WIFI_DISC_LINK_LOST;
    default:
        return WIFI_DISC_IGNORE;
    }
}

enum wifi_dhcp_del_action wifi_dhcp_del_action(bool connected,
                                                bool matches_current_addr,
                                                bool addr_still_present)
{
    if (!connected || !matches_current_addr) {
        return WIFI_DHCP_DEL_IGNORE;
    }
    if (addr_still_present) {
        /* Late ADDR_DEL for a slot that still holds the address. */
        return WIFI_DHCP_DEL_IGNORE;
    }
    return WIFI_DHCP_DEL_LOST;
}

bool wifi_connect_commit_allowed(bool iface_completed, bool ssid_match,
                                 bool iface_infra)
{
    return iface_completed && ssid_match && iface_infra;
}

bool wifi_dhcp_addr_acceptable(bool is_link_local, bool dhcp_bound,
                               bool matches_requested, bool addr_present,
                               bool is_dhcp_type)
{
    return !is_link_local && dhcp_bound && matches_requested &&
           addr_present && is_dhcp_type;
}

bool wifi_dhcp_commit_allowed(bool iface_completed, bool ssid_match,
                              bool iface_infra, bool addr_ok)
{
    return wifi_connect_commit_allowed(iface_completed, ssid_match,
                                       iface_infra) && addr_ok;
}

bool wifi_teardown_confirmed(bool udp_stopped, bool xfer_stopped,
                             bool dhcp_stopped, bool ipv4_released,
                             bool disconnect_done, bool iface_down)
{
    return udp_stopped && xfer_stopped && dhcp_stopped &&
           ipv4_released && disconnect_done && iface_down;
}

bool wifi_rpu_active_after_ensure_up(bool net_if_up_ok, bool iface_admin_up)
{
    return net_if_up_ok || iface_admin_up;
}

bool wifi_rpu_active_after_teardown(bool rpu_active, bool iface_admin_up)
{
    /* Only a confirmed admin-down clears the RPU-active state: an
     * incomplete teardown leaves the interface (and RPU) up for recovery. */
    return rpu_active && iface_admin_up;
}

bool wifi_coex_op_allowed(bool rpu_active, bool iface_admin_up)
{
    return rpu_active && iface_admin_up;
}

uint32_t wifi_sta_assoc_deadline_ms(uint32_t connect_timeout_s)
{
    return connect_timeout_s * 1000U;
}

uint32_t wifi_sta_assoc_budget_ms(uint8_t attempts)
{
    return (uint32_t)attempts *
           wifi_sta_assoc_deadline_ms(WIFI_STA_CONNECT_TIMEOUT_S);
}

bool wifi_sta_deadline_precedes_supp_timeout(uint32_t connect_timeout_s)
{
    if (connect_timeout_s == 0U) {
        return false;
    }
    return wifi_sta_assoc_deadline_ms(connect_timeout_s) <
           (connect_timeout_s + WIFI_STA_SUPP_STATUS_POLL_S) * 1000U;
}

void wifi_rpu_lifecycle_reset(struct wifi_rpu_lifecycle *s)
{
    if (s == NULL) {
        return;
    }
    s->rpu_active = false;
    s->iface_admin_up = false;
    s->phase = WIFI_RPU_BOOT_IDLE;
}

bool wifi_rpu_lifecycle_ensure_up(struct wifi_rpu_lifecycle *s,
                                  bool net_if_up_ok, bool iface_admin_up)
{
    if (s == NULL) {
        return false;
    }
    s->iface_admin_up = iface_admin_up;
    s->rpu_active = wifi_rpu_active_after_ensure_up(net_if_up_ok,
                                                    iface_admin_up);
    s->phase = s->rpu_active ? WIFI_RPU_BOOT_ACTIVE : WIFI_RPU_BOOT_IDLE;
    return s->rpu_active;
}

bool wifi_rpu_lifecycle_cold_boot_park(struct wifi_rpu_lifecycle *s,
                                       bool admin_down_confirmed)
{
    if (s == NULL || !admin_down_confirmed) {
        return false;
    }
    /* Only a confirmed admin-down proves the FMAC/RPU context is gone. */
    s->rpu_active = false;
    s->iface_admin_up = false;
    s->phase = WIFI_RPU_BOOT_PARKED;
    return true;
}

bool wifi_rpu_cold_boot_ready(bool net_if_up_ok, bool wifi_ready_ok)
{
    return net_if_up_ok && wifi_ready_ok;
}

bool wifi_rpu_lifecycle_cold_boot_ensure_up(struct wifi_rpu_lifecycle *s,
                                            bool net_if_up_ok,
                                            bool wifi_ready_ok)
{
    if (s == NULL) {
        return false;
    }
    s->iface_admin_up = net_if_up_ok;
    s->rpu_active = wifi_rpu_cold_boot_ready(net_if_up_ok, wifi_ready_ok);
    s->phase = s->rpu_active ? WIFI_RPU_BOOT_ACTIVE : WIFI_RPU_BOOT_IDLE;
    return s->rpu_active;
}

bool wifi_rpu_lifecycle_teardown(struct wifi_rpu_lifecycle *s,
                                 bool admin_down_confirmed)
{
    if (s == NULL || !admin_down_confirmed) {
        return false;
    }
    /* A confirmed admin-down clears the RPU-active flag and admin bit. */
    s->rpu_active = wifi_rpu_active_after_teardown(s->rpu_active, false);
    s->iface_admin_up = false;
    s->phase = WIFI_RPU_BOOT_IDLE;
    return true;
}

bool wifi_rpu_lifecycle_coex_allowed(const struct wifi_rpu_lifecycle *s)
{
    if (s == NULL) {
        return false;
    }
    return wifi_coex_op_allowed(s->rpu_active, s->iface_admin_up);
}

void wifi_sta_info_clear(struct wifi_sta_info *info)
{
    if (info == NULL) {
        return;
    }
    memset(info, 0, sizeof(*info));
    info->state = WIFI_STA_STATE_IDLE;
}

void wifi_sta_info_begin(struct wifi_sta_info *info,
                         enum wifi_sta_state state,
                         const char *ssid, uint8_t ssid_len)
{
    char keep_ssid[sizeof(info->ssid)];

    if (info == NULL) {
        return;
    }
    memset(keep_ssid, 0, sizeof(keep_ssid));
    if (ssid != NULL && ssid_len <= 32U) {
        memcpy(keep_ssid, ssid, ssid_len);
    }
    wifi_sta_info_clear(info);
    info->state = state;
    memcpy(info->ssid, keep_ssid, sizeof(info->ssid));
}

void wifi_sta_info_update_link(struct wifi_sta_info *info, bool st_valid,
                               int8_t rssi, uint8_t band, uint8_t channel,
                               uint8_t cfg_band)
{
    if (info == NULL) {
        return;
    }
    if (st_valid) {
        info->rssi = rssi;
        info->band = band;
        info->channel = channel;
    } else {
        info->rssi = 0;
        info->band = (cfg_band == 2U) ? 1U : 0U;
        info->channel = 0;
    }
}

void wifi_sta_info_commit_connected(struct wifi_sta_info *info,
                                    const char *ip, int8_t rssi,
                                    uint8_t band, uint8_t channel)
{
    if (info == NULL) {
        return;
    }
    memset(info->ip, 0, sizeof(info->ip));
    if (ip != NULL) {
        size_t len = strlen(ip);

        if (len >= sizeof(info->ip)) {
            len = sizeof(info->ip) - 1U;
        }
        memcpy(info->ip, ip, len);
    }
    info->rssi = rssi;
    info->band = band;
    info->channel = channel;
    info->state = WIFI_STA_STATE_CONNECTED;
}

void wifi_sta_info_mark_reconnecting(struct wifi_sta_info *info)
{
    if (info == NULL) {
        return;
    }
    info->state = WIFI_STA_STATE_RECONNECTING;
    info->ip[0] = '\0';
}

bool wifi_sta_info_peer_ready(const struct wifi_sta_info *info)
{
    if (info == NULL) {
        return false;
    }
    return info->state == WIFI_STA_STATE_CONNECTED && info->ip[0] != '\0';
}

/* Single-client AP association event step. Returns the state transition
 * caused by one event when applied to a simulated (connected, mac) state.
 * With a single-client cap a CONNECTED for a different MAC while a client is
 * already tracked is a stale/conflicting event and is ignored instead of
 * overwriting the tracked association. */
enum wifi_ap_client_step wifi_ap_client_event_step(bool *connected, uint8_t mac[6],
                                                   bool evt_connected,
                                                   const uint8_t evt_mac[6])
{
    if (connected == NULL || mac == NULL || evt_mac == NULL) {
        return WIFI_AP_CLIENT_STEP_IGNORE;
    }
    if (evt_connected) {
        if (*connected) {
            if (memcmp(mac, evt_mac, 6) != 0) {
                return WIFI_AP_CLIENT_STEP_CONFLICT;
            }
            return WIFI_AP_CLIENT_STEP_REFRESH;
        }
        memcpy(mac, evt_mac, 6);
        *connected = true;
        return WIFI_AP_CLIENT_STEP_CONNECT;
    }
    if (*connected && memcmp(mac, evt_mac, 6) == 0) {
        memset(mac, 0, 6);
        *connected = false;
        return WIFI_AP_CLIENT_STEP_DISCONNECT;
    }
    return WIFI_AP_CLIENT_STEP_IGNORE;
}

/* Lease loss is confirmed only when the DHCP client is no longer BOUND and
 * the previously valid IPv4 address is gone as well. A still-BOUND lease
 * (possibly renewed/changed) or a still-present address means the session
 * must be refreshed/reconciled instead of torn down. */
bool wifi_lease_loss_confirmed(bool lease_bound, bool addr_present,
                               bool tracked_valid)
{
    return tracked_valid && !lease_bound && !addr_present;
}

/* Recovery completion may notify only for the original failed request gen
 * and only while it is still the current generation. */
bool wifi_recovery_token_current(uint32_t failed_gen, uint32_t latest_gen)
{
    return failed_gen != 0U && failed_gen == latest_gen;
}

/* An accepted AP_ENABLE request means the AP protocol may become active even
 * if the result event is lost or every status query fails. */
bool wifi_ap_proto_possible_after_enable(int request_ret)
{
    return request_ret == 0;
}

bool wifi_sta_reconnect_after_failure(bool cleanup_ok, bool canceled,
                                      bool wanted, bool sta_mode,
                                      uint8_t attempt, uint8_t max_attempts,
                                      enum wifi_sta_reconnect_decision *decision,
                                      uint32_t *delay_ms,
                                      uint8_t *next_attempt)
{
    uint32_t delay = 0U;

    if (decision != NULL) {
        *decision = WIFI_STA_RECONNECT_ABORT;
    }
    if (delay_ms != NULL) {
        *delay_ms = 0U;
    }
    if (next_attempt != NULL) {
        *next_attempt = attempt;
    }
    if (canceled || !wanted || !sta_mode) {
        return false;
    }
    if (!cleanup_ok ||
        !wifi_sta_reconnect_next(attempt, max_attempts, &delay)) {
        if (decision != NULL) {
            *decision = WIFI_STA_RECONNECT_EXHAUST;
        }
        return false;
    }
    if (decision != NULL) {
        *decision = WIFI_STA_RECONNECT_RETRY;
    }
    if (delay_ms != NULL) {
        *delay_ms = delay;
    }
    if (next_attempt != NULL) {
        *next_attempt = (uint8_t)(attempt + 1U);
    }
    return true;
}

bool wifi_radio_scan_allowed(bool wifi_running, bool wifi_pending,
                             bool ops_busy, bool recovering,
                             bool scan_active, bool ota_blocked,
                             bool owner_reset_pending)
{
    if (owner_reset_pending || ota_blocked || scan_active) {
        return false;
    }
    if (wifi_running || wifi_pending || ops_busy || recovering) {
        return false;
    }
    return true;
}

bool wifi_radio_on_allowed(bool recovering, bool scan_active,
                           bool ota_blocked, bool owner_reset_pending)
{
    return !recovering && !scan_active && !ota_blocked && !owner_reset_pending;
}

bool wifi_off_request_allowed(bool ap_start_pending, bool ota_reason)
{
    return !ap_start_pending || ota_reason;
}

bool wifi_force_off_request_allowed(bool ap_start_pending,
                                    bool privileged_reason)
{
    return !ap_start_pending || privileged_reason;
}

bool wifi_sta_reconnect_commit_ok(bool canceled, bool wanted,
                                  bool phase_connecting, bool phase_dhcp)
{
    if (canceled || !wanted) {
        return false;
    }
    return phase_connecting || phase_dhcp;
}

bool wifi_scan_radio_released(bool admin_up, bool rpu_active)
{
    return !admin_up && !rpu_active;
}

bool wifi_off_completion_ok(bool event_ok, int wait_ret, int op_rc,
                            bool wifi_running, bool radio_pending)
{
    if (!event_ok) {
        return false;
    }
    if (wait_ret == 0) {
        return op_rc == 0 && !wifi_running && !radio_pending;
    }
    /* No request generation was issued (already quiescent) or wait was
     * skipped: only accept a completely idle radio. */
    return !wifi_running && !radio_pending;
}

bool wifi_after_reply_off_allowed(bool delivered, bool owner_ok,
                                  uint32_t captured_session,
                                  uint32_t current_session,
                                  bool operational, bool mode_matches)
{
    if (!delivered || !owner_ok || !mode_matches || !operational) {
        return false;
    }
    if (captured_session == 0U) {
        return false;
    }
    return captured_session == current_session;
}
