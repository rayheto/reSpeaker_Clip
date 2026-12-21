/*
 * FIX4 host tests: OWNER resume phase skip, boot-scoped SD reset
 * authorization park, UDP transfer completion/error stream generation,
 * RTC duplicate-start conflict helper.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "at_cmd_policy.h"
#include "ble_bond_policy.h"
#include "config_store_policy.h"
#include "reset_txn_policy.h"
#include "transfer_busy_policy.h"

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

static void test_owner_resume_phase_skip(void)
{
    struct clip_reset_txn t;

    /* PREPARED -> clear credentials + advance CONFIG. */
    clip_reset_txn_init(&t, CLIP_RESET_OWNER, 7U, CLIP_RESET_PHASE_PREPARED);
    CHECK(clip_reset_txn_owner_resume_step(t.op, t.phase) ==
          CLIP_OWNER_STEP_CLEAR_AND_ADVANCE);

    /* CONFIG persisted: credentials already cleared, only advance DONE. */
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(clip_reset_txn_owner_resume_step(t.op, t.phase) ==
          CLIP_OWNER_STEP_ADVANCE_DONE);

    /* DONE persisted then power cut/delete failure: finish ONLY; never
     * regress to advance(CONFIG) (strict adjacent chain rejects it). */
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(clip_reset_txn_owner_resume_step(t.op, t.phase) ==
          CLIP_OWNER_STEP_FINISH);
    CHECK(clip_reset_txn_can_finish(&t));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(t.phase == CLIP_RESET_PHASE_DONE);
    /* Still finishable after the rejected regression attempt. */
    CHECK(clip_reset_txn_can_finish(&t));

    /* Invalid op/phase fails closed. */
    CHECK(clip_reset_txn_owner_resume_step(CLIP_RESET_PAIR,
                                           CLIP_RESET_PHASE_PREPARED) ==
          CLIP_OWNER_STEP_INVALID);
    CHECK(clip_reset_txn_owner_resume_step(CLIP_RESET_OWNER,
                                           CLIP_RESET_PHASE_SD) ==
          CLIP_OWNER_STEP_INVALID);
}

static void test_reset_sd_boot_park(void)
{
    struct clip_reset_txn t;

    /* Unstarted PAIR transaction resumes as MISMATCH (needs re-confirm). */
    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 11U, CLIP_RESET_PHASE_PREPARED);
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);
    CHECK(clip_reset_txn_park_sd_for_boot(&t));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);
    CHECK(t.sd_media_fp == 0U);
    CHECK(clip_reset_txn_validate(&t));
    /* Already parked is a no-op. */
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));

    /* Even an already fingerprinted card (PRESENT + matching fp) must be
     * parked after a reboot: same-content card swap is indistinguishable. */
    clip_reset_txn_init(&t, CLIP_RESET_FACTORY, 12U,
                        CLIP_RESET_PHASE_CONFIG);
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_PRESENT,
                                      0x12345678U));
    CHECK(clip_reset_txn_park_sd_for_boot(&t));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);
    CHECK(t.sd_media_fp == 0U);

    /* REAUTH from a previous boot is parked too. */
    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 13U, CLIP_RESET_PHASE_CONFIG);
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_REAUTH, 0U));
    CHECK(clip_reset_txn_park_sd_for_boot(&t));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);

    /* SD phase already completed (formatted or explicitly no-card): never
     * park and never re-format. */
    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 14U, CLIP_RESET_PHASE_SD);
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);
    clip_reset_txn_init(&t, CLIP_RESET_FACTORY, 15U,
                        CLIP_RESET_PHASE_BONDS);
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));
    clip_reset_txn_init(&t, CLIP_RESET_FACTORY, 16U,
                        CLIP_RESET_PHASE_DONE);
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));

    /* OWNER has no SD phase and is never parked by this helper. */
    clip_reset_txn_init(&t, CLIP_RESET_OWNER, 17U,
                        CLIP_RESET_PHASE_PREPARED);
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);

    /* Corrupt record is rejected. */
    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 18U, CLIP_RESET_PHASE_CONFIG);
    t.crc ^= 1U;
    CHECK(!clip_reset_txn_park_sd_for_boot(&t));
}

/* Model of transport_udp.c's stream gating with the SAME pure helper the
 * firmware uses. Covers FILE_START -> FILE_END -> ACK(NACK) -> repair ->
 * FILE_END -> ACK(OK) -> TRANSFER_DONE and the ERROR path. */
static void test_udp_transfer_done_and_error_frames(void)
{
    enum { ST_IDLE, ST_TX, ST_PAUSED, ST_COMPLETED, ST_ERROR };
    int state = ST_TX;
    uint32_t gen = 1U;
    bool stream_bound = true;
    uint32_t stream_gen = 1U;
    uint32_t stream_epoch = 2U;
    uint32_t client_epoch = 2U;
    uint32_t stream_socket = 5U;
    uint32_t socket_gen = 5U;
    uint16_t peer_port = 0x1F99U;
    uint16_t ack_port = 0x1F99U;
    uint32_t peer_ip = 0x010000A8U;

    bool active = (state == ST_TX || state == ST_PAUSED);
    bool finishing = (state == ST_COMPLETED || state == ST_ERROR);
    CHECK(active);
    CHECK(udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                              stream_socket, socket_gen));
    CHECK(udp_stream_transfer_gen_ok(stream_gen, gen, active, finishing));

    /* FILE_END opens the ACK window for this peer/transfer generation. */
    CHECK(udp_ack_window_matches(true, active, gen, gen, peer_ip, peer_ip,
                                 peer_port, ack_port));

    /* ACK(NACK) -> selective repair still sends on the active stream. */
    CHECK(udp_stream_transfer_gen_ok(stream_gen, gen, active, finishing));

    /* ACK(OK), then completion: state COMPLETED before TRANSFER_DONE. */
    state = ST_COMPLETED;
    active = (state == ST_TX || state == ST_PAUSED);
    finishing = (state == ST_COMPLETED || state == ST_ERROR);
    CHECK(udp_stream_transfer_gen_ok(stream_gen, gen, active, finishing));
    int done_rc = udp_stream_transfer_gen_ok(stream_gen, gen, active,
                                             finishing) ? 27 : -ESTALE;
    CHECK(done_rc > 0);
    /* No FILE_ACK window may be consumed after completion. */
    CHECK(!udp_ack_window_matches(true, active, gen, gen, peer_ip, peer_ip,
                                  peer_port, ack_port));

    /* transfer_cleanup() resets IDLE: the old bound stream is refused. */
    state = ST_IDLE;
    active = (state == ST_TX || state == ST_PAUSED);
    finishing = (state == ST_COMPLETED || state == ST_ERROR);
    CHECK(!udp_stream_transfer_gen_ok(stream_gen, gen, active, finishing));

    /* A new transfer bumps the generation: the old stream is refused even
     * while the new transfer is active (stale-stream protection). */
    gen = 2U;
    state = ST_TX;
    active = true;
    finishing = false;
    CHECK(!udp_stream_transfer_gen_ok(stream_gen, gen, active, finishing));

    /* ERROR path: cancelled/error completion frame is allowed in the same
     * generation and refused after cleanup / new generation. */
    uint32_t err_gen = 3U;
    uint32_t err_stream_gen = 3U;
    state = ST_TX;
    active = true;
    finishing = false;
    CHECK(udp_stream_transfer_gen_ok(err_stream_gen, err_gen, active,
                                     finishing));
    state = ST_ERROR;
    active = false;
    finishing = true;
    CHECK(udp_stream_transfer_gen_ok(err_stream_gen, err_gen, active,
                                     finishing));
    int err_done_rc = udp_stream_transfer_gen_ok(err_stream_gen, err_gen,
                                                 active, finishing) ? 27
                                                                    : -ESTALE;
    CHECK(err_done_rc > 0);
    state = ST_IDLE;
    finishing = false;
    CHECK(!udp_stream_transfer_gen_ok(err_stream_gen, err_gen, active,
                                      finishing));
    err_gen = 4U;
    state = ST_ERROR;
    finishing = true;
    CHECK(!udp_stream_transfer_gen_ok(err_stream_gen, err_gen, active,
                                      finishing));

    /* A non-file (RTC) stream has stream_gen 0 and is not gated by transfer
     * state/generation. */
    CHECK(udp_stream_transfer_gen_ok(0U, 99U, false, false));
}

static void test_rtc_start_conflict_and_key_delete(void)
{
    CHECK(!at_cmd_rtc_start_conflict(false, false, false));
    CHECK(at_cmd_rtc_start_conflict(true, false, false));
    CHECK(at_cmd_rtc_start_conflict(false, true, false));
    CHECK(at_cmd_rtc_start_conflict(false, false, true));

    /* A failed settings_delete is never reported as success. */
    CHECK(ble_key_delete_proved(0));
    CHECK(!ble_key_delete_proved(-EIO));
    CHECK(!ble_key_delete_proved(-EACCES));
}

int main(void)
{
    test_owner_resume_phase_skip();
    test_reset_sd_boot_park();
    test_udp_transfer_done_and_error_frames();
    test_rtc_start_conflict_and_key_delete();
    printf("test_fix4: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}