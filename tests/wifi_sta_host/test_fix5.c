/*
 * FIX5 host tests: SD media probe classification (disk-layer, no mount) and
 * the reset SD authorization/format policy with injectable backends
 * (Astra R5-1/R5-3, Neon B1/B2 statics checked by check_static.py).
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "reset_txn_policy.h"
#include "storage_probe_policy.h"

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

/* ---- disk-layer probe policy (R5-1 / Neon B1) -------------------------- */
static void test_storage_probe_classification(void)
{
    /* Only DISK_STATUS_NOMEDIA / -ENODEV from the disk layer is "no card". */
    CHECK(storage_probe_classify_init(STORAGE_PROBE_DISK_STATUS_NOMEDIA) ==
          STORAGE_PROBE_INIT_ABSENT);
    CHECK(storage_probe_classify_init(-ENODEV) ==
          STORAGE_PROBE_INIT_ABSENT);
    /* EIO/timeout/unknown positive status is an error, never "no card". */
    CHECK(storage_probe_classify_init(-EIO) == STORAGE_PROBE_INIT_ERROR);
    CHECK(storage_probe_classify_init(-ETIMEDOUT) ==
          STORAGE_PROBE_INIT_ERROR);
    CHECK(storage_probe_classify_init(7) == STORAGE_PROBE_INIT_ERROR);
    CHECK(storage_probe_classify_init(0) == STORAGE_PROBE_INIT_READY);
    CHECK(storage_probe_classify_init(-ENOTSUP) ==
          STORAGE_PROBE_INIT_READY);

    CHECK(storage_probe_normalize_error(-EIO) == -EIO);
    CHECK(storage_probe_normalize_error(STORAGE_PROBE_DISK_STATUS_NOMEDIA) ==
          -EIO);
    CHECK(storage_probe_normalize_error(7) == -EIO);

    /* Model of storage_probe_media(): mount is never called, so a card with
     * an unformatted/unknown filesystem (what fs_mount would map from
     * FR_NO_FILESYSTEM to -ENODEV) is still PRESENT if disk init and the
     * sector-0 read succeed. */
    int init_rc = 0;
    int read_rc = 0;
    bool present = false;
    bool absent = false;
    if (storage_probe_classify_init(init_rc) == STORAGE_PROBE_INIT_READY) {
        if (read_rc == 0) {
            present = true;
        }
    }
    CHECK(present && !absent);

    /* DISK_STATUS_NOMEDIA -> proven absent, no read attempted. */
    init_rc = STORAGE_PROBE_DISK_STATUS_NOMEDIA;
    present = false;
    absent = (storage_probe_classify_init(init_rc) ==
              STORAGE_PROBE_INIT_ABSENT);
    CHECK(!present && absent);

    /* -ENODEV -> proven absent. */
    init_rc = -ENODEV;
    absent = (storage_probe_classify_init(init_rc) ==
              STORAGE_PROBE_INIT_ABSENT);
    CHECK(absent);

    /* -EIO on init -> negative error, not absent. */
    init_rc = -EIO;
    enum storage_probe_init_result r =
        storage_probe_classify_init(init_rc);
    CHECK(r == STORAGE_PROBE_INIT_ERROR);
    CHECK(storage_probe_normalize_error(init_rc) < 0);
    CHECK(!(r == STORAGE_PROBE_INIT_ABSENT));

    /* Init OK but sector 0 read -EIO -> negative error, not "no card". */
    init_rc = 0;
    read_rc = -EIO;
    present = false;
    absent = false;
    if (storage_probe_classify_init(init_rc) == STORAGE_PROBE_INIT_READY) {
        if (read_rc == 0) {
            present = true;
        }
    }
    CHECK(!present && !absent);
    CHECK(storage_probe_normalize_error(read_rc) == -EIO);
}

/* ---- reset SD step with injectable fake backend (R5-3) ----------------- */
struct fake_backend {
    struct clip_reset_txn persisted; /* config RAM/Flash transaction record */
    uint32_t auth_gen;               /* RAM boot/command authorization */
    int probe_rc;
    bool probe_present;
    uint32_t probe_fp;
    int probe_calls;
    bool fail_set_media;
    bool fail_set_no_card;
    int format_rc;
    int format_calls;
    int notify_calls;
};

static int fb_probe(void *user, bool *present, uint32_t *fp)
{
    struct fake_backend *fb = user;

    fb->probe_calls++;
    if (fb->probe_rc != 0) {
        return fb->probe_rc;
    }
    *present = fb->probe_present;
    *fp = fb->probe_fp;
    return 0;
}

static int fb_set_media(void *user, uint8_t media, uint32_t fp)
{
    struct fake_backend *fb = user;

    if (fb->fail_set_media) {
        return -EIO; /* persistence failed: persisted RAM record unchanged */
    }
    if (!clip_reset_txn_set_sd_media(&fb->persisted, media, fp)) {
        return -EINVAL;
    }
    return 0;
}

static int fb_set_no_card(void *user, bool no_card)
{
    struct fake_backend *fb = user;

    if (fb->fail_set_no_card) {
        return -EIO;
    }
    clip_reset_txn_set_sd_no_card(&fb->persisted, no_card);
    return 0;
}

static int fb_format(void *user)
{
    struct fake_backend *fb = user;

    fb->format_calls++;
    return fb->format_rc;
}

static void fb_notify_mismatch(void *user)
{
    struct fake_backend *fb = user;

    fb->notify_calls++;
}

static bool fb_auth_ok(void *user, uint32_t gen)
{
    struct fake_backend *fb = user;

    return gen != 0U && fb->auth_gen == gen;
}

static void fb_auth_revoke(void *user, uint32_t gen)
{
    struct fake_backend *fb = user;

    if (fb->auth_gen == gen) {
        fb->auth_gen = 0U;
    }
}

/* One worker run, mirroring pair_reset_work_handler: load the persisted
 * transaction, run the step on the local copy, keep the persisted record
 * updated only by successful callbacks. */
static int run_worker_step(struct fake_backend *fb, uint32_t gen)
{
    struct clip_reset_txn txn = fb->persisted;
    bool no_card = false;
    const struct reset_sd_step_ops ops = {
        .probe = fb_probe,
        .set_media = fb_set_media,
        .set_no_card = fb_set_no_card,
        .format = fb_format,
        .notify_mismatch = fb_notify_mismatch,
        .auth_ok = fb_auth_ok,
        .auth_revoke = fb_auth_revoke,
    };
    int rc = reset_sd_authorize_and_format_policy(
        &txn, gen, CLIP_RESET_PAIR, &no_card, &ops, fb);

    return rc;
}

static void fb_init(struct fake_backend *fb, uint32_t gen)
{
    memset(fb, 0, sizeof(*fb));
    clip_reset_txn_init(&fb->persisted, CLIP_RESET_PAIR, gen,
                        CLIP_RESET_PHASE_CONFIG);
}

static void test_confirm_bind_failure_then_other_card(void)
{
    struct fake_backend fb;
    const uint32_t gen = 21U;

    fb_init(&fb, gen);
    /* Explicit confirmation arms the boot/command authorization. */
    fb.auth_gen = gen;
    fb.probe_present = true;
    fb.probe_fp = 0xAAAAAAAAU;

    /* probe A succeeds, but persisting PRESENT fails. */
    fb.fail_set_media = true;
    int rc = run_worker_step(&fb, gen);
    CHECK(rc == -EIO);
    CHECK(fb.format_calls == 0);
    CHECK(fb.auth_gen == 0U); /* authorization revoked on bind failure */
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);

    /* Automatic retry with a DIFFERENT card B in the slot: must only park,
     * never format B (no re-confirmation). */
    fb.fail_set_media = false;
    fb.probe_fp = 0xBBBBBBBBU;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);
    CHECK(fb.notify_calls >= 1);

    /* Further automatic retries stay parked. */
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);

    /* Explicit re-confirmation: persisted REAUTH + RAM auth, then B may be
     * formatted. */
    CHECK(clip_reset_txn_set_sd_media(&fb.persisted,
                                      CLIP_RESET_SD_MEDIA_REAUTH, 0U));
    fb.auth_gen = gen;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == 0);
    CHECK(fb.format_calls == 1);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_PRESENT);
    CHECK(fb.persisted.sd_media_fp == 0xBBBBBBBBU);
}

static void test_confirm_probe_error_mismatch_write_fails(void)
{
    struct fake_backend fb;
    const uint32_t gen = 22U;

    fb_init(&fb, gen);
    fb.auth_gen = gen;
    fb.probe_rc = -EIO;
    fb.fail_set_media = true; /* mismatch park write also fails */

    int rc = run_worker_step(&fb, gen);
    CHECK(rc == -EIO);
    CHECK(fb.format_calls == 0);
    CHECK(fb.auth_gen == 0U);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);

    /* Retry with a different card B now readable: auth is revoked, the
     * retry only tries to persist the MISMATCH park -> no format. */
    fb.probe_rc = 0;
    fb.probe_present = true;
    fb.probe_fp = 0xCCCCCCCCU;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EIO); /* park persist still failing */
    CHECK(fb.format_calls == 0);
    CHECK(fb.auth_gen == 0U);

    /* Persist recovers: retry persists MISMATCH and parks. */
    fb.fail_set_media = false;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);

    /* Still no format on successive automatic retries. */
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);

    /* Re-confirm with the persisted REAUTH write failing: fail-closed, do
     * not arm the RAM authorization, no format. */
    fb.fail_set_media = true;
    bool reauth_ok = !fb.fail_set_media &&
                     clip_reset_txn_set_sd_media(&fb.persisted,
                                                 CLIP_RESET_SD_MEDIA_REAUTH,
                                                 0U);
    if (reauth_ok) {
        fb.auth_gen = gen;
    }
    CHECK(!reauth_ok);
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);
    CHECK(fb.auth_gen == 0U);

    /* Persist recovers and the user re-confirms again: REAUTH persists, RAM
     * auth is armed, and card B is formatted exactly once. */
    fb.fail_set_media = false;
    reauth_ok = clip_reset_txn_set_sd_media(&fb.persisted,
                                            CLIP_RESET_SD_MEDIA_REAUTH, 0U);
    if (reauth_ok) {
        fb.auth_gen = gen;
    }
    CHECK(reauth_ok);
    fb.probe_fp = 0xCCCCCCCCU;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == 0);
    CHECK(fb.format_calls == 1);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_PRESENT);
    CHECK(fb.persisted.sd_media_fp == 0xCCCCCCCCU);
}

static void test_reconfirm_allows_format_and_basic_paths(void)
{
    struct fake_backend fb;
    const uint32_t gen = 23U;

    /* Happy path: confirm -> probe A -> persist PRESENT -> format once. */
    fb_init(&fb, gen);
    fb.auth_gen = gen;
    fb.probe_present = true;
    fb.probe_fp = 0x12345678U;
    int rc = run_worker_step(&fb, gen);
    CHECK(rc == 0);
    CHECK(fb.format_calls == 1);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_PRESENT);
    CHECK(fb.persisted.sd_media_fp == 0x12345678U);

    /* Persisted PRESENT with a different card B -> mismatch, no format. */
    fb_init(&fb, gen);
    CHECK(clip_reset_txn_set_sd_media(&fb.persisted,
                                      CLIP_RESET_SD_MEDIA_PRESENT,
                                      0x11111111U));
    fb.auth_gen = gen;
    fb.probe_present = true;
    fb.probe_fp = 0x22222222U;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EAGAIN);
    CHECK(fb.format_calls == 0);
    CHECK(fb.auth_gen == 0U);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_MISMATCH);

    /* Absent slot: proven empty, records ABSENT/no-card, never formats. */
    fb_init(&fb, gen);
    fb.auth_gen = gen;
    fb.probe_rc = 0;
    fb.probe_present = false;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == 0);
    CHECK(fb.format_calls == 0);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_ABSENT);
    CHECK(fb.persisted.sd_no_card == 1U);

    /* Preseeded PRESENT, card unreadable (-EIO): error for retry, no format,
     * not "no card". */
    fb_init(&fb, gen);
    CHECK(clip_reset_txn_set_sd_media(&fb.persisted,
                                      CLIP_RESET_SD_MEDIA_PRESENT,
                                      0x33333333U));
    fb.auth_gen = gen;
    fb.probe_rc = -EIO;
    rc = run_worker_step(&fb, gen);
    CHECK(rc == -EIO);
    CHECK(fb.format_calls == 0);
    CHECK(fb.persisted.sd_media == CLIP_RESET_SD_MEDIA_PRESENT);
}

int main(void)
{
    test_storage_probe_classification();
    test_confirm_bind_failure_then_other_card();
    test_confirm_probe_error_mismatch_write_fails();
    test_reconfirm_allows_format_and_basic_paths();
    printf("test_fix5: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
