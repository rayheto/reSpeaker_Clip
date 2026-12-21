/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C owner-handoff gate lifecycle. The persisted marker must be written
 * before a new bond is saved so a reboot at any point between pairing and
 * cleanup re-enters the handoff, keeps old STA credentials unusable/queryable,
 * and re-runs the cleanup until the marker is safely deleted.
 */

#ifndef CLIP_OWNER_RESET_POLICY_H
#define CLIP_OWNER_RESET_POLICY_H

#include <stdbool.h>

struct owner_reset_state {
    bool persist_marker; /* marker stored in settings (survives reboot) */
    bool ram_pending;    /* cleanup/gate active in current boot */
    bool clear_needed;   /* clear STA credentials still required */
    bool regen_needed;   /* regenerate AP password still required */
};

/* Fresh boot (no marker) or boot after loading the persisted marker. */
static inline void owner_reset_state_boot(struct owner_reset_state *s,
                                          bool persisted)
{
    if (s == NULL) {
        return;
    }
    s->persist_marker = persisted;
    s->ram_pending = persisted;
    s->clear_needed = persisted;
    s->regen_needed = persisted;
}

/* New owner pairing: gate immediately and require full cleanup. */
static inline void owner_reset_state_begin(struct owner_reset_state *s)
{
    if (s == NULL) {
        return;
    }
    s->persist_marker = true;
    s->ram_pending = true;
    s->clear_needed = true;
    s->regen_needed = true;
}

/* Pre-pairing marker was cancelled before a new bond was accepted. */
static inline void owner_reset_state_cancel(struct owner_reset_state *s)
{
    if (s == NULL) {
        return;
    }
    s->persist_marker = false;
    s->ram_pending = false;
    s->clear_needed = false;
    s->regen_needed = false;
}

/* Persist-before-pairing gate: only arm when the marker write succeeded.
 * Returns false on write failure so pairing_accept can reject the pairing. */
static inline bool owner_reset_state_prearm(struct owner_reset_state *s,
                                            bool marker_written)
{
    if (s == NULL || !marker_written) {
        return false;
    }
    owner_reset_state_begin(s);
    return true;
}

/* Cancel a prearmed marker only when its deletion succeeded. */
static inline void owner_reset_state_disarm(struct owner_reset_state *s,
                                            bool marker_deleted)
{
    if (s != NULL && marker_deleted) {
        owner_reset_state_cancel(s);
    }
}

static inline bool owner_reset_wifi_allowed(const struct owner_reset_state *s)
{
    return s != NULL && !s->ram_pending;
}

static inline bool owner_reset_query_allowed(const struct owner_reset_state *s)
{
    return s != NULL && !s->ram_pending && !s->persist_marker;
}

static inline bool owner_reset_clear_needed(const struct owner_reset_state *s)
{
    return s != NULL && s->ram_pending && s->clear_needed;
}

static inline bool owner_reset_regen_needed(const struct owner_reset_state *s)
{
    return s != NULL && s->ram_pending && s->regen_needed;
}

static inline void owner_reset_mark_clear_done(struct owner_reset_state *s)
{
    if (s != NULL) {
        s->clear_needed = false;
        if (!s->persist_marker && !s->regen_needed) {
            s->ram_pending = false;
        }
    }
}

static inline void owner_reset_mark_regen_done(struct owner_reset_state *s)
{
    if (s != NULL) {
        s->regen_needed = false;
        if (!s->persist_marker && !s->clear_needed) {
            s->ram_pending = false;
        }
    }
}

/* Persisted marker deletion succeeded: release the gate only when both
 * cleanup steps are also complete. */
static inline void owner_reset_marker_cleared(struct owner_reset_state *s)
{
    if (s == NULL) {
        return;
    }
    s->persist_marker = false;
    if (!s->clear_needed && !s->regen_needed) {
        s->ram_pending = false;
    }
}

/* Both BLE auth callback registrations must succeed before BLE may start;
 * otherwise pairing could proceed unprotected or skip the owner handoff. */
static inline bool owner_auth_registration_ready(int auth_cb_rc,
                                                 int auth_info_rc)
{
    return auth_cb_rc == 0 && auth_info_rc == 0;
}

#endif /* CLIP_OWNER_RESET_POLICY_H */
