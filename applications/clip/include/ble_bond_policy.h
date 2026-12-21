/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C BLE bond ownership policy (address-based, not bond-count based).
 *
 * The old check compared the bond count before/after pairing, which never
 * fired when CONFIG_BT_MAX_PAIRED=1 + CONFIG_BT_KEYS_OVERWRITE_OLDEST=y let
 * a new phone replace the single stored bond (count stayed 1 -> 1). The
 * snapshot below records the bonded peers observed at connect time; a
 * completed pairing for a peer not in that snapshot is a new owner and must
 * clear the previous owner's WiFi STA credentials and regenerate the AP
 * password.
 */

#ifndef CLIP_BLE_BOND_POLICY_H
#define CLIP_BLE_BOND_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#define BLE_BOND_ADDR_LEN     7U /* 6-byte address + address type */
#define BLE_BOND_SNAPSHOT_MAX 4U

struct ble_bond_snapshot {
    uint8_t count;
    uint8_t ids[BLE_BOND_SNAPSHOT_MAX][BLE_BOND_ADDR_LEN];
};

struct ble_pairing_action {
    bool clear_sta_credentials;
    bool regenerate_ap_password;
};

static inline void ble_bond_snapshot_reset(struct ble_bond_snapshot *s)
{
    if (s != NULL) {
        memset(s, 0, sizeof(*s));
    }
}

static inline bool ble_bond_snapshot_contains(const struct ble_bond_snapshot *s,
                                              const uint8_t addr[BLE_BOND_ADDR_LEN])
{
    if (s == NULL || addr == NULL) {
        return false;
    }
    for (uint8_t i = 0; i < s->count && i < BLE_BOND_SNAPSHOT_MAX; i++) {
        if (memcmp(s->ids[i], addr, BLE_BOND_ADDR_LEN) == 0) {
            return true;
        }
    }
    return false;
}

static inline void ble_bond_snapshot_add(struct ble_bond_snapshot *s,
                                         const uint8_t addr[BLE_BOND_ADDR_LEN])
{
    if (s == NULL || addr == NULL) {
        return;
    }
    if (ble_bond_snapshot_contains(s, addr)) {
        return;
    }
    if (s->count >= BLE_BOND_SNAPSHOT_MAX) {
        return;
    }
    memcpy(s->ids[s->count], addr, BLE_BOND_ADDR_LEN);
    s->count++;
}

static inline void ble_bond_pairing_action(
    const struct ble_bond_snapshot *before,
    const uint8_t peer_addr[BLE_BOND_ADDR_LEN], bool bonded,
    struct ble_pairing_action *out)
{
    if (out == NULL) {
        return;
    }
    out->clear_sta_credentials = false;
    out->regenerate_ap_password = false;
    if (before == NULL || peer_addr == NULL || !bonded) {
        return;
    }
    if (!ble_bond_snapshot_contains(before, peer_addr)) {
        out->clear_sta_credentials = true;
        out->regenerate_ap_password = true;
    }
}


/* Pairing-complete / access policy (pure, mirrors ble.c wiring).
 *
 * A pairing that completes without a bond (SMP bonded=false) must never be
 * treated as a new owner: it cannot withdraw a pre-armed owner-reset marker,
 * cannot resume UDP and must not be allowed to send management commands; the
 * connection is rejected/disconnected and any armed marker is finished by
 * the fail-closed owner handoff. */
struct ble_pair_complete_plan {
    bool accept_connection; /* false -> unpair/disconnect the peer */
    bool schedule_handoff;  /* run owner credential cleanup */
    bool keep_marker;       /* do not disarm a pre-armed marker */
    bool owner_conn_valid;  /* commands may proceed from this connection */
    bool clear_sta_credentials;
    bool regenerate_ap_password;
};

static inline void ble_pair_complete_policy(
    bool bonded, bool new_peer, bool marker_write_ok, bool prearmed,
    struct ble_pair_complete_plan *out)
{
    if (out == NULL) {
        return;
    }
    out->accept_connection = false;
    out->schedule_handoff = false;
    out->keep_marker = false;
    out->owner_conn_valid = false;
    out->clear_sta_credentials = false;
    out->regenerate_ap_password = false;

    if (!bonded) {
        /* Encrypted but not bonded: no owner identity. Reject the link and
         * keep/finish any prearmed marker (fail closed). */
        out->keep_marker = true;
        out->schedule_handoff = prearmed;
        out->clear_sta_credentials = prearmed;
        out->regenerate_ap_password = prearmed;
        return;
    }
    if (new_peer) {
        if (!marker_write_ok) {
            /* A new bond may not be stored without the persisted intent. */
            out->keep_marker = prearmed;
            return;
        }
        out->accept_connection = true;
        out->schedule_handoff = true;
        out->keep_marker = false;
        out->owner_conn_valid = true;
        out->clear_sta_credentials = true;
        out->regenerate_ap_password = true;
        return;
    }
    /* Known bonded peer: normal reconnection, no owner handoff. */
    out->accept_connection = true;
    out->keep_marker = prearmed;
    out->owner_conn_valid = true;
}

/* Management command admission: the writing connection must be the current
 * owner connection, carry a stored bond at security L2, and no owner-reset
 * handoff may be pending. */
static inline bool ble_owner_cmd_allowed(bool conn_is_current,
                                         bool owner_conn_bonded,
                                         bool security_l2,
                                         bool owner_reset_pending)
{
    return conn_is_current && owner_conn_bonded && security_l2 &&
           !owner_reset_pending;
}

/* SMP pairing-accept check: a bond must be negotiated. */
static inline bool ble_pairing_accept_allowed(bool peer_wants_bond)
{
    return peer_wants_bond;
}

/* What to do when bt_conn_set_security() fails with -ENOMEM (the single
 * RAM key slot is occupied by the stored owner). Clearing bonds is allowed
 * only for a peer that is itself a bonded owner (load anomaly), or when
 * CONFIG_BT_KEYS_OVERWRITE_OLDEST allows replacing the old bond. In the
 * locked Production build a stranger must never evict the owner: just
 * disconnect with AUTH_FAIL and keep the owner's bond. */
enum ble_bond_full_action {
    BLE_BOND_FULL_CLEAR = 0,
    BLE_BOND_FULL_DISCONNECT_ONLY,
};

static inline enum ble_bond_full_action ble_bond_pool_full_action(
    bool owner_conn_bonded, bool overwrite_oldest_enabled)
{
    if (owner_conn_bonded || overwrite_oldest_enabled) {
        return BLE_BOND_FULL_CLEAR;
    }
    return BLE_BOND_FULL_DISCONNECT_ONLY;
}

/* Persistent ownership verification (SMP ignores bt_keys_store's return):
 * a pairing is only accepted as an owner bond when the generic save
 * succeeded AND the peer's persisted key record can actually be read. */
static inline bool ble_pairing_persist_ok(bool bonded, int settings_save_rc,
                                          bool peer_key_persisted)
{
    if (!bonded) {
        return false;
    }
    return settings_save_rc == 0 && peer_key_persisted;
}

/* Distinguish proven-absent / present / read-error for a persisted key
 * record. A negative length or a load failure is NEVER treated as absent. */
static inline bool ble_key_state_absent(ssize_t state)
{
    return state == 0;
}

static inline bool ble_key_state_present(ssize_t state)
{
    return state > 0;
}

static inline bool ble_key_state_error(ssize_t state)
{
    return state < 0;
}

/* Prove that THIS pairing wrote a fresh key record: the record must exist
 * and either not have existed before SMP stored keys, or its length/content
 * fingerprint must differ from the pre-pairing snapshot (a stale record for
 * the same address surviving a failed write is rejected). */
static inline bool ble_key_write_proved(ssize_t post_state,
                                        uint32_t post_len, uint32_t post_hash,
                                        bool pre_present, uint32_t pre_len,
                                        uint32_t pre_hash)
{
    if (!ble_key_state_present(post_state)) {
        return false;
    }
    if (!pre_present) {
        return true;
    }
    return post_len != pre_len || post_hash != pre_hash;
}

/* A persisted deletion is proven only when the key is verifiably absent
 * (settings_delete return is checked separately by the caller). */
static inline bool ble_key_delete_proved(ssize_t state)
{
    return state == 0;
}

/* An unpair/clear only counts as done when both the RAM bond list and the
 * persisted key records are confirmed gone (upstream bt_unpair ignores the
 * settings delete error and clears RAM anyway). */
static inline bool ble_unpair_persist_ok(bool ram_bond_gone,
                                         bool persist_keys_gone)
{
    return ram_bond_gone && persist_keys_gone;
}

#endif /* CLIP_BLE_BOND_POLICY_H */