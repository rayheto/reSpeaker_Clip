/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C persistent reset transaction record.
 *
 * PAIR=reset, FACTORY=confirm and the BLE new-owner handoff all use one
 * crash-recoverable record (operation, generation, completed phase, CRC).
 * The generation is the transaction identity: callbacks may only advance or
 * finish the transaction they own, so a late new-bond handoff can never
 * delete a PAIR/FACTORY marker and vice versa.
 *
 * Phases are "last completed step", so a power cut before a phase update
 * simply replays the idempotent step (credentials wipe, bond clear, SD
 * format) on the next boot.
 */

#ifndef CLIP_RESET_TXN_POLICY_H
#define CLIP_RESET_TXN_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define CLIP_RESET_TXN_MAGIC    0x52545831u /* "RTX1" */
#define CLIP_RESET_TXN_VERSION  1u

enum clip_reset_op {
    CLIP_RESET_NONE = 0,
    CLIP_RESET_OWNER = 1,   /* BLE new-owner handoff */
    CLIP_RESET_PAIR = 2,    /* AT+PAIR=reset */
    CLIP_RESET_FACTORY = 3, /* AT+FACTORY=confirm */
};

enum clip_reset_phase {
    CLIP_RESET_PHASE_PREPARED = 0, /* gate armed, nothing destructive yet */
    CLIP_RESET_PHASE_CONFIG = 1,   /* credentials / defaults / settings done */
    CLIP_RESET_PHASE_SD = 2,       /* SD formatted or no-card recorded */
    CLIP_RESET_PHASE_BONDS = 3,    /* bonds cleared and persisted */
    CLIP_RESET_PHASE_DONE = 4,     /* all steps confirmed, marker can go */
};

/* Media identity of the card this reset is authorized to erase:
 * UNRECORDED before the worker first probes; ABSENT when no card was in the
 * slot; PRESENT with the pre-format sector fingerprint; MISMATCH when the
 * card in the slot differs (or appeared/appeared replaced) and the reset
 * refuses to format until re-authorized; REAUTH when the user explicitly
 * re-issued the reset command to authorize the current card. */
enum clip_reset_sd_media {
    CLIP_RESET_SD_MEDIA_UNRECORDED = 0,
    CLIP_RESET_SD_MEDIA_ABSENT = 1,
    CLIP_RESET_SD_MEDIA_PRESENT = 2,
    CLIP_RESET_SD_MEDIA_MISMATCH = 3,
    CLIP_RESET_SD_MEDIA_REAUTH = 4,
};

struct clip_reset_txn {
    uint32_t magic;
    uint32_t crc; /* CRC32 of magic + bytes after crc */
    uint32_t gen; /* transaction identity (non-zero) */
    uint8_t op;
    uint8_t phase;
    uint8_t sd_no_card; /* SD step completed without a card: not erased */
    uint8_t sd_media;   /* enum clip_reset_sd_media */
    uint32_t sd_media_fp; /* sector fingerprint of the authorized card */
    uint8_t reserved[4];
};

typedef char clip_reset_txn_size_assert[
    (sizeof(struct clip_reset_txn) == 24U) ? 1 : -1];

void clip_reset_txn_init(struct clip_reset_txn *t, uint8_t op,
                         uint32_t gen, uint8_t phase);
bool clip_reset_txn_validate(const struct clip_reset_txn *t);
bool clip_reset_txn_op_valid(uint8_t op);
bool clip_reset_txn_phase_valid_for_op(uint8_t op, uint8_t phase);

/* Advance only to the legal NEXT phase for this op's chain
 * (OWNER: PREPARED->CONFIG->DONE; PAIR/FACTORY:
 * PREPARED->CONFIG->SD->BONDS->DONE). Same-phase, skipped, backward and
 * invalid transitions return false. */
bool clip_reset_txn_advance(struct clip_reset_txn *t, uint8_t next_phase);
void clip_reset_txn_set_sd_no_card(struct clip_reset_txn *t, bool no_card);
/* Persist the authorized media identity / state (validates media value). */
bool clip_reset_txn_set_sd_media(struct clip_reset_txn *t, uint8_t media,
                                 uint32_t fingerprint);

/* OWNER handoff resume action derived from the persisted phase: never
 * re-run a completed step and never regress the strict adjacent chain
 * (PREPARED -> CONFIG -> DONE). */
enum clip_owner_resume_step {
    CLIP_OWNER_STEP_CLEAR_AND_ADVANCE = 0, /* phase PREPARED */
    CLIP_OWNER_STEP_ADVANCE_DONE,          /* phase CONFIG */
    CLIP_OWNER_STEP_FINISH,                /* phase DONE */
    CLIP_OWNER_STEP_INVALID = 0xFF,
};

enum clip_owner_resume_step clip_reset_txn_owner_resume_step(uint8_t op,
                                                              uint8_t phase);

/* Boot resume for PAIR/FACTORY: a transaction whose SD phase did not complete
 * must not carry a same-boot media authorization across a reboot. Park it as
 * MISMATCH so an explicit user command re-confirms the card now present
 * (even when the media fingerprint would match). Returns true when the
 * record was changed. */
bool clip_reset_txn_park_sd_for_boot(struct clip_reset_txn *t);

/* A transaction may be rolled back (disarmed) only while nothing destructive
 * has started (phase PREPARED). */
bool clip_reset_txn_can_disarm(const struct clip_reset_txn *t);

/* A transaction may be finished only after reaching its terminal phase for
 * the op (DONE). */
bool clip_reset_txn_can_finish(const struct clip_reset_txn *t);

/* Transaction identity check used by every callback that wants to advance,
 * finish or disarm the transaction it started. */
bool clip_reset_txn_owned_by(const struct clip_reset_txn *t, uint8_t op,
                             uint32_t gen);

/* Boot resume helper: which operation must be driven to completion. */
bool clip_reset_txn_resume_needed(const struct clip_reset_txn *t);

/* Injectable backend for the reset SD authorization/format step. The
 * firmware wires the real storage/config/atomic helpers; host tests wire
 * fakes to drive the complete chain with injected probe/persist errors.
 * auth_ok/auth_revoke expose the boot-scoped RAM authorization (gen). */
struct reset_sd_step_ops {
    int (*probe)(void *user, bool *present, uint32_t *fp);
    int (*set_media)(void *user, uint8_t media, uint32_t fp);
    int (*set_no_card)(void *user, bool no_card);
    int (*format)(void *user);
    void (*notify_mismatch)(void *user);
    bool (*auth_ok)(void *user, uint32_t gen);
    void (*auth_revoke)(void *user, uint32_t gen);
};

/* Run the reset SD step:
 *  - requires the boot-scoped RAM authorization (else park MISMATCH);
 *  - UNRECORDED/REAUTH: probe, persist the binding (PRESENT+fp / ABSENT);
 *  - PRESENT/ABSENT: verify the same media (fingerprint) before formatting;
 *  - only -ENODEV / DISK_STATUS_NOMEDIA from probe is "no card";
 *  - any mismatch, probe error, auth failure or binding-write failure
 *    revokes the RAM authorization BEFORE returning so automatic retries can
 *    only persist the MISMATCH park and can never select/format another card
 *    until the user explicitly re-confirms.
 * Returns 0 when the SD step completed (*no_card_out set when absent),
 * -EAGAIN when parked on mismatch, or a negative error to retry fail-closed. */
int reset_sd_authorize_and_format_policy(struct clip_reset_txn *txn,
                                         uint32_t gen, uint8_t op,
                                         bool *no_card_out,
                                         const struct reset_sd_step_ops *ops,
                                         void *user);

#endif /* CLIP_RESET_TXN_POLICY_H */