/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include "reset_txn_policy.h"
#include "config_store_policy.h"

static uint32_t txn_crc(const struct clip_reset_txn *t)
{
    uint32_t crc = clip_udp_crc32(0U, (const uint8_t *)&t->magic,
                                  sizeof(t->magic));

    return clip_udp_crc32(crc,
                          (const uint8_t *)t +
                              offsetof(struct clip_reset_txn, gen),
                          sizeof(*t) - offsetof(struct clip_reset_txn, gen));
}

void clip_reset_txn_init(struct clip_reset_txn *t, uint8_t op,
                         uint32_t gen, uint8_t phase)
{
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
    t->magic = CLIP_RESET_TXN_MAGIC;
    t->gen = gen;
    t->op = op;
    t->phase = phase;
    t->sd_media = CLIP_RESET_SD_MEDIA_UNRECORDED;
    t->crc = txn_crc(t);
}

bool clip_reset_txn_op_valid(uint8_t op)
{
    return op == CLIP_RESET_OWNER || op == CLIP_RESET_PAIR ||
           op == CLIP_RESET_FACTORY;
}

static bool reset_txn_next_phase_valid(uint8_t op, uint8_t phase)
{
    if (op == CLIP_RESET_OWNER) {
        return phase == CLIP_RESET_PHASE_PREPARED ||
               phase == CLIP_RESET_PHASE_CONFIG ||
               phase == CLIP_RESET_PHASE_DONE;
    }
    if (!clip_reset_txn_op_valid(op)) {
        return false;
    }
    return phase <= CLIP_RESET_PHASE_DONE;
}

static uint8_t reset_txn_next_phase(uint8_t op, uint8_t phase)
{
    if (op == CLIP_RESET_OWNER) {
        if (phase == CLIP_RESET_PHASE_PREPARED) {
            return CLIP_RESET_PHASE_CONFIG;
        }
        if (phase == CLIP_RESET_PHASE_CONFIG) {
            return CLIP_RESET_PHASE_DONE;
        }
        return UINT8_MAX;
    }
    if (phase < CLIP_RESET_PHASE_DONE) {
        return (uint8_t)(phase + 1U);
    }
    return UINT8_MAX;
}

bool clip_reset_txn_phase_valid_for_op(uint8_t op, uint8_t phase)
{
    return reset_txn_next_phase_valid(op, phase);
}

bool clip_reset_txn_validate(const struct clip_reset_txn *t)
{
    if (t == NULL || t->magic != CLIP_RESET_TXN_MAGIC ||
        t->reserved[0] != 0U || t->reserved[1] != 0U ||
        t->reserved[2] != 0U || t->reserved[3] != 0U || t->gen == 0U ||
        t->sd_no_card > 1U ||
        t->sd_media > CLIP_RESET_SD_MEDIA_REAUTH ||
        !clip_reset_txn_phase_valid_for_op(t->op, t->phase)) {
        return false;
    }
    return t->crc == txn_crc(t);
}

bool clip_reset_txn_advance(struct clip_reset_txn *t, uint8_t next_phase)
{
    if (t == NULL || !clip_reset_txn_validate(t) ||
        !clip_reset_txn_phase_valid_for_op(t->op, next_phase)) {
        return false;
    }
    uint8_t allowed = reset_txn_next_phase(t->op, t->phase);

    if (allowed == UINT8_MAX || next_phase != allowed) {
        return false;
    }
    t->phase = next_phase;
    t->crc = txn_crc(t);
    return true;
}

void clip_reset_txn_set_sd_no_card(struct clip_reset_txn *t, bool no_card)
{
    if (t == NULL || !clip_reset_txn_validate(t)) {
        return;
    }
    t->sd_no_card = no_card ? 1U : 0U;
    t->crc = txn_crc(t);
}

bool clip_reset_txn_set_sd_media(struct clip_reset_txn *t, uint8_t media,
                                 uint32_t fingerprint)
{
    if (t == NULL || !clip_reset_txn_validate(t) ||
        media > CLIP_RESET_SD_MEDIA_REAUTH) {
        return false;
    }
    t->sd_media = media;
    t->sd_media_fp = (media == CLIP_RESET_SD_MEDIA_PRESENT) ? fingerprint : 0U;
    t->crc = txn_crc(t);
    return true;
}

enum clip_owner_resume_step clip_reset_txn_owner_resume_step(uint8_t op,
                                                              uint8_t phase)
{
    if (op != CLIP_RESET_OWNER ||
        !clip_reset_txn_phase_valid_for_op(op, phase)) {
        return CLIP_OWNER_STEP_INVALID;
    }
    if (phase == CLIP_RESET_PHASE_PREPARED) {
        return CLIP_OWNER_STEP_CLEAR_AND_ADVANCE;
    }
    if (phase == CLIP_RESET_PHASE_CONFIG) {
        return CLIP_OWNER_STEP_ADVANCE_DONE;
    }
    if (phase == CLIP_RESET_PHASE_DONE) {
        return CLIP_OWNER_STEP_FINISH;
    }
    return CLIP_OWNER_STEP_INVALID;
}

bool clip_reset_txn_park_sd_for_boot(struct clip_reset_txn *t)
{
    if (t == NULL || !clip_reset_txn_validate(t) ||
        (t->op != CLIP_RESET_PAIR && t->op != CLIP_RESET_FACTORY) ||
        t->phase >= CLIP_RESET_PHASE_SD ||
        t->sd_media == CLIP_RESET_SD_MEDIA_MISMATCH) {
        return false;
    }
    return clip_reset_txn_set_sd_media(t, CLIP_RESET_SD_MEDIA_MISMATCH, 0U);
}

bool clip_reset_txn_can_disarm(const struct clip_reset_txn *t)
{
    return clip_reset_txn_validate(t) &&
           t->phase == CLIP_RESET_PHASE_PREPARED;
}

bool clip_reset_txn_can_finish(const struct clip_reset_txn *t)
{
    return clip_reset_txn_validate(t) &&
           t->phase == CLIP_RESET_PHASE_DONE;
}

bool clip_reset_txn_owned_by(const struct clip_reset_txn *t, uint8_t op,
                             uint32_t gen)
{
    return clip_reset_txn_validate(t) && clip_reset_txn_op_valid(op) &&
           t->op == op && t->gen == gen && gen != 0U;
}

bool clip_reset_txn_resume_needed(const struct clip_reset_txn *t)
{
    return clip_reset_txn_validate(t);
}
static void reset_sd_auth_revoke(const struct reset_sd_step_ops *ops,
                                 void *user, uint32_t gen)
{
    ops->auth_revoke(user, gen);
}

static int reset_sd_park_mismatch(struct clip_reset_txn *txn, uint32_t gen,
                                  const struct reset_sd_step_ops *ops,
                                  void *user)
{
    int rc = 0;

    /* Parking always revokes the boot/command RAM authorization first so an
     * automatic retry can only re-persist the park, never probe/format. */
    reset_sd_auth_revoke(ops, user, gen);
    if (txn->sd_media != CLIP_RESET_SD_MEDIA_MISMATCH) {
        rc = ops->set_media(user, CLIP_RESET_SD_MEDIA_MISMATCH, 0U);
        if (rc == 0) {
            (void)clip_reset_txn_set_sd_media(
                txn, CLIP_RESET_SD_MEDIA_MISMATCH, 0U);
        }
    }
    ops->notify_mismatch(user);
    /* Keep a persist failure fail-closed: the caller retries, and the
     * boot-scoped authorization has already been revoked. */
    return rc != 0 ? rc : -EAGAIN;
}

int reset_sd_authorize_and_format_policy(struct clip_reset_txn *txn,
                                         uint32_t gen, uint8_t op,
                                         bool *no_card_out,
                                         const struct reset_sd_step_ops *ops,
                                         void *user)
{
    bool present = false;
    uint32_t fp = 0U;
    uint8_t media;
    int rc;

    if (txn == NULL || no_card_out == NULL || ops == NULL ||
        (op != CLIP_RESET_PAIR && op != CLIP_RESET_FACTORY) ||
        ops->probe == NULL || ops->set_media == NULL ||
        ops->set_no_card == NULL || ops->format == NULL ||
        ops->notify_mismatch == NULL || ops->auth_ok == NULL ||
        ops->auth_revoke == NULL) {
        return -EINVAL;
    }
    *no_card_out = false;
    media = txn->sd_media;
    if (media == CLIP_RESET_SD_MEDIA_MISMATCH) {
        return -EAGAIN;
    }
    if (!ops->auth_ok(user, gen)) {
        /* No explicit user confirmation in THIS boot (resumed after a power
         * cut, a retry after revocation, or a late worker): park before any
         * probe/format. */
        return reset_sd_park_mismatch(txn, gen, ops, user);
    }
    rc = ops->probe(user, &present, &fp);
    if (media == CLIP_RESET_SD_MEDIA_REAUTH ||
        media == CLIP_RESET_SD_MEDIA_UNRECORDED) {
        if (rc != 0) {
            /* Timeout/EIO is not "no card": never leave the reset able to
             * auto-format a card inserted later; revoke authorization and
             * park until the user re-confirms. */
            return reset_sd_park_mismatch(txn, gen, ops, user);
        }
        media = present ? CLIP_RESET_SD_MEDIA_PRESENT
                        : CLIP_RESET_SD_MEDIA_ABSENT;
        rc = ops->set_media(user, media, fp);
        if (rc != 0) {
            /* First media binding write failed: revoke the RAM authorization
             * so a later automatic retry can only persist the park and can
             * never select/format a different card without re-confirmation. */
            reset_sd_auth_revoke(ops, user, gen);
            return rc;
        }
        (void)clip_reset_txn_set_sd_media(txn, media, fp);
    } else {
        if (rc != 0) {
            return rc; /* unreadable card, not "no card" */
        }
        bool bad = (media == CLIP_RESET_SD_MEDIA_ABSENT)
                       ? present
                       : (!present || fp != txn->sd_media_fp);

        if (bad) {
            return reset_sd_park_mismatch(txn, gen, ops, user);
        }
        rc = 0;
    }
    if (media == CLIP_RESET_SD_MEDIA_ABSENT) {
        rc = ops->set_no_card(user, true);
        if (rc == 0) {
            clip_reset_txn_set_sd_no_card(txn, true);
            *no_card_out = true;
        }
        return rc;
    }
    rc = ops->format(user);
    if (rc == -ENODEV) {
        /* The card vanished between probe and format: treat as mismatch,
         * never as "no card" (a card was authorized). */
        return reset_sd_park_mismatch(txn, gen, ops, user);
    }
    if (rc != 0) {
        return rc;
    }
    rc = ops->set_no_card(user, false);
    if (rc == 0) {
        clip_reset_txn_set_sd_no_card(txn, false);
    }
    return rc;
}
