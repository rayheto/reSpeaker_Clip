/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/atomic.h>
#include <time.h>

#include "clip.h"
#include "config.h"
#include "clip_sn.h"
#include "owner_reset_policy.h"
#include "config_store_policy.h"
#include "ble_bond_policy.h"
#include "wifi_udp_auth.h"
#include "udp_push.h"
#include "reset_txn_policy.h"

LOG_MODULE_REGISTER(config, LOG_LEVEL_ERR); /* flash budget: INF kept for battery/wifi/storage/button/audio/main */

/* Settings keys */
#define SETTING_MODE            "config/mode"
#define SETTING_NOISE_SUPPRESS  "config/noise_suppress"
#define SETTING_DEREVERB        "config/dereverb_enabled"
#define SETTING_BRIGHTNESS      "config/oled_brightness"
#define SETTING_WIFI_PASSWORD   "config/wifi_password"
#define SETTING_DEVICE_NAME     "config/device_name"
#define SETTING_WIFI_CHANNEL    "config/wifi_channel"
#define SETTING_WIFI_REG_DOMAIN "config/wifi_reg_domain"
#define SETTING_TIME_UNIX       "time/unix_timestamp"
#define SETTING_SN              "sn/value"
#define SETTING_WIFI_STA_SSID   "config/wifi_sta_ssid"
#define SETTING_WIFI_STA_PSK   "config/wifi_sta_psk"
#define SETTING_UDP_HOST        "config/udp_host"
#define SETTING_UDP_PORT        "config/udp_port"
#define SETTING_WIFI_AUTO       "config/wifi_auto"
#define SETTING_UDP_SYNC_TOKEN  "config/udp_sync_token"
#define SETTING_OWNER_RESET     "config/owner_reset"
#define SETTING_UDP_RECORD      "config/udp_record"
#define SETTING_STA_RECORD      "config/sta_record"
#define SETTING_RESET_TXN       "config/reset_txn"
#define SETTING_AUTODEL        "config/auto_delete_days"

/* Persistent new-owner handoff gate (see owner_reset_policy.h) plus the
 * crash-recoverable reset transaction record (reset_txn_policy.h). */
static struct owner_reset_state g_owner_reset;
static bool g_owner_marker_saved;
static struct clip_reset_txn g_reset_txn;
static bool g_reset_txn_valid;
static bool g_reset_txn_corrupt;
/* A persisted reset transaction record was present but corrupt/unreadable.
 * The gate stays closed (no credentials/business) but the unknown op is
 * NEVER guessed/downgraded to OWNER: only an explicit owner-issued
 * AT+FACTORY=confirm / AT+PAIR=reset creates a new transaction. */
static bool g_reset_txn_quarantine;
static uint32_t g_reset_txn_gen_seq;
static K_MUTEX_DEFINE(owner_reset_mu);

/* Legacy per-key STA credentials (pre-record firmware): staged on load and
 * migrated into one atomic record; ignored once a record key exists. */
struct sta_legacy_stage {
    char ssid[33];
    char psk[65];
    bool seen;
};
static struct sta_legacy_stage g_sta_legacy;
static bool g_sta_record_present;
static bool g_sta_record_corrupt;

/* UDP sync-server configuration generation: bumped on every published or
 * disabled record so a server started with an older config is detected and
 * restarted/revoked instead of being reused. */
static atomic_t g_udp_cfg_gen = ATOMIC_INIT(1);

/* Dedicated low-priority maintenance work queue for slow flash/SD I/O
 * (settings saves, reset workers, owner handoff), so k_sys_work_q is never
 * blocked for seconds behind a LittleFS compaction or SD format. */
#define CLIP_MAINT_STACK_SIZE 3072U
static K_THREAD_STACK_DEFINE(clip_maint_stack, CLIP_MAINT_STACK_SIZE);
static struct k_work_q clip_maint_wq;
static bool clip_maint_started;

struct k_work_q *clip_maintenance_workq(void)
{
    if (!clip_maint_started) {
        k_work_queue_init(&clip_maint_wq);
        k_work_queue_start(&clip_maint_wq, clip_maint_stack,
                           K_THREAD_STACK_SIZEOF(clip_maint_stack), 10,
                           NULL);
        k_thread_name_set(&clip_maint_wq.thread, "maint");
        clip_maint_started = true;
    }
    return &clip_maint_wq;
}

/* Legacy UDP settings staging (pre-record firmware): loaded key by key, then
 * migrated into one record after settings_load finishes. Once a record key
 * has been seen (valid or corrupt) legacy keys are ignored and a corrupt
 * record fails closed (no target/token). */
struct udp_legacy_stage {
    char host[16];
    uint16_t port;
    uint8_t auto_join;
    char token[17];
    bool port_seen;
};
static struct udp_legacy_stage g_udp_legacy;
static bool g_udp_record_present;
static bool g_udp_record_corrupt;

/* Serializes credential mutations, the delayed settings save and the
 * synchronous erase paths so a delayed save can never write old credentials
 * back after a clear/reset. */
static K_MUTEX_DEFINE(config_mu);
static int config_generate_wifi_password_locked(void);
static void vol_wipe(void *p, size_t n);

/* Product serial number (written once at the factory; lives in its own
 * settings subtree so AT+FACTORY — which only resets config/ keys —
 * preserves it). ASCII [A-Za-z0-9._-], 1..CLIP_SN_MAX_LEN chars. */
#define CLIP_SN_MAX_LEN 32
static char g_serial_number[CLIP_SN_MAX_LEN + 1];

/* ---- Factory SN dual backup (fixed linker section, outside the image) ----
 *
 * The settings file is a high-churn area: BLE pair/unpair writes, power
 * cuts mid-save, and the corrupt-file watchdog wipe (fs_unlink) all
 * regularly destroy it — and the SN went down with it. The SN is
 * one-time factory data, so it now also lives in the internal-flash
 * page at 0xFE000 (the app-slot tail), outside the linked image:
 *  - OTA / MCUboot copy only the image, never this far
 *  - the watchdog wipe, erase-settings and LittleFS live in external
 *    flash and cannot reach it
 *  - J-Link app flashing only writes the image area
 *  - the page must stay above the signed image (budget: signed.bin
 *    <= 0xE8000 bytes). linker/sn_reserve.ld bounds the link at build
 *    time — the bound must include the .data load images and the MCUboot
 *    TLV, because erasing this page while the image reaches into it
 *    wipes the TLV and slot 0 no longer validates — and sn_write_both()
 *    re-checks the running image's extent before every erase.
 * Two records with per-record CRC32 and a write sequence number share
 * the one reserved sector; a write erases the sector and programs both.
 * Boot picks the valid record with the highest seq and rewrites the
 * pair if they disagree. The settings-file copy stays as a tertiary
 * mirror and migration source for units upgraded from older firmware.
 * The record format is shared with the factory tool (tests/clip
 * sn_prog.c) via clip_sn.h. */
BUILD_ASSERT(sizeof(struct clip_sn_record) == 48);

static int sn_file_write(const struct clip_sn_record *rec);

extern uint8_t __sn_backup_start[]; /* linker: 0xFE000, one 4KB sector */
#define SN_SECTOR_ADDR   ((uintptr_t)__sn_backup_start)
#define SN_SLOT_OFF_A    0
#define SN_SLOT_OFF_B    0x100

static uint32_t g_sn_seq; /* seq of the newest valid on-flash record */

static const struct device *sn_flash_dev(void)
{
    const struct device *dev =
        DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));

    if (!device_is_ready(dev)) {
        return NULL;
    }
    return dev;
}

static int sn_read_slot(struct clip_sn_record *rec, uint32_t off)
{
    memcpy(rec, (const void *)(SN_SECTOR_ADDR + off), sizeof(*rec));
    if (rec->magic != CLIP_SN_MAGIC || rec->len == 0 ||
        rec->len > CLIP_SN_MAX_LEN || rec->sn[rec->len] != '\0' ||
        rec->crc != crc32_ieee((const uint8_t *)rec,
                                offsetof(struct clip_sn_record, crc))) {
        return -EINVAL;
    }
    return 0;
}

/* No byte of the running signed image (MCUboot header + payload + TLV)
 * may lie inside the SN sector. The linker bound in linker/sn_reserve.ld
 * is the primary guard; this is its runtime twin. */
static bool sn_sector_clear_of_image(void)
{
    struct mcuboot_img_header hdr;
    const size_t slot = FIXED_PARTITION_ADDRESS(mcuboot_primary);
    /* MCUboot image header: mcuboot_primary is 0x16000, the app is linked
     * at 0x16200. image_size counts payload + TLV, not the header. */
    const size_t hdr_size = 0x200;

    if (slot == 0 ||
        boot_read_bank_header(FIXED_PARTITION_ID(mcuboot_primary), &hdr,
                              sizeof(hdr)) != 0) {
        return false;
    }
    return slot + hdr_size + hdr.h.v1.image_size <= SN_SECTOR_ADDR;
}

/* Erase the sector and program both records. */
static int sn_write_both(const struct clip_sn_record *rec)
{
    const struct device *dev = sn_flash_dev();
    int rc;

    if (dev == NULL) {
        return -ENODEV;
    }
    /* Erasing a page the image reaches into would wipe its MCUboot TLV;
     * slot 0 then fails validation on the next boot (BOOT_VALIDATE_SLOT0)
     * and the unit no longer starts. sn.bin and the settings copy keep
     * the SN meanwhile. */
    if (!sn_sector_clear_of_image()) {
        (void)0;
        return -EACCES;
    }
    rc = flash_erase(dev, SN_SECTOR_ADDR, 0x1000);
    if (rc != 0) {
        return rc;
    }
    rc = flash_write(dev, SN_SECTOR_ADDR + SN_SLOT_OFF_A, rec, sizeof(*rec));
    if (rc != 0) {
        return rc;
    }
    return flash_write(dev, SN_SECTOR_ADDR + SN_SLOT_OFF_B, rec, sizeof(*rec));
}

static int sn_ab_write(const char *sn, size_t len)
{
    struct clip_sn_record rec = {0};

    rec.magic = CLIP_SN_MAGIC;
    rec.seq = g_sn_seq + 1;
    rec.len = len;
    memcpy(rec.sn, sn, len);
    rec.crc = crc32_ieee((const uint8_t *)&rec,
                          offsetof(struct clip_sn_record, crc));

    int rc = sn_write_both(&rec);

    if (rc == -EACCES) {
        /* The running image reaches into the SN sector — impossible in a
         * correctly linked image (sn_reserve.ld). The SN still gets its
         * other two copies below, so do not fail the write. */
        rc = 0;
    } else if (rc != 0) {
        return rc;
    }
    g_sn_seq = rec.seq;

    /* The sn.bin mirror is best-effort: a failure here is logged and
     * healed at the next boot (the internal pair is authoritative this
     * session). */
    if (sn_file_write(&rec) != 0) {
        LOG_WRN("SN file copy write failed, will heal at next boot");
    }
    return 0;
}

/* Second/third insurance: an independent LittleFS file (/lfs/sn.bin)
 * written through the normal filesystem API — no raw flash access, no
 * partition/geometry change (paired devices and the frozen MCUboot
 * never see a difference). A separate inode from the settings file, so
 * settings-file corruption and the watchdog's file-scoped unlink leave
 * it alone. The settings key (sn/value) stays as the migration source
 * for units upgraded from older firmware. */
#define SN_FILE_PATH "/lfs/sn.bin"

static int sn_file_read(struct clip_sn_record *rec)
{
    struct fs_file_t f;
    int rc;

    fs_file_t_init(&f);
    rc = fs_open(&f, SN_FILE_PATH, FS_O_READ);
    if (rc != 0) {
        return rc;
    }
    rc = fs_read(&f, rec, sizeof(*rec));
    fs_close(&f);
    if (rc != (ssize_t)sizeof(*rec)) {
        return -EINVAL;
    }
    if (rec->magic != CLIP_SN_MAGIC || rec->len == 0 ||
        rec->len > CLIP_SN_MAX_LEN || rec->sn[rec->len] != '\0' ||
        rec->crc != crc32_ieee((const uint8_t *)rec,
                                offsetof(struct clip_sn_record, crc))) {
        return -EINVAL;
    }
    return 0;
}

static int sn_file_write(const struct clip_sn_record *rec)
{
    struct fs_file_t f;
    int rc;

    fs_file_t_init(&f);
    rc = fs_open(&f, SN_FILE_PATH, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
    if (rc != 0) {
        return rc;
    }
    rc = fs_write(&f, rec, sizeof(*rec));
    if (rc != (ssize_t)sizeof(*rec)) {
        rc = -EIO;
    } else {
        rc = 0;
    }
    fs_close(&f);
    return rc;
}

/* Boot: pick the best record across all copies (internal fixed-section
 * pair, sn.bin; the settings value is the seq-less migration fallback),
 * adopt it, and rewrite every stale copy so all agree. */
static void sn_ab_init(void)
{
    struct clip_sn_record int_a, int_b, file_rec;
    int rc_ia = sn_read_slot(&int_a, SN_SLOT_OFF_A);
    int rc_ib = sn_read_slot(&int_b, SN_SLOT_OFF_B);
    int rc_f = sn_file_read(&file_rec);

    struct clip_sn_record *best = NULL;
    struct clip_sn_record *cands[] = {NULL, NULL, NULL};
    int n = 0;
    if (rc_ia == 0) {
        cands[n++] = &int_a;
    }
    if (rc_ib == 0) {
        cands[n++] = &int_b;
    }
    if (rc_f == 0) {
        cands[n++] = &file_rec;
    }
    for (int i = 0; i < n; i++) {
        if (best == NULL || cands[i]->seq > best->seq) {
            best = cands[i];
        }
    }

    if (best == NULL) {
        if (g_serial_number[0] != '\0') {
            int rc = sn_ab_write(g_serial_number, strlen(g_serial_number));
            LOG_WRN("SN migrated to backup copies: %d", rc);
        }
        return;
    }

    g_sn_seq = best->seq;
    if (strcmp(g_serial_number, best->sn) != 0) {
        /* The fixed-section/file copies win over the settings mirror:
         * they are the copies the watchdog wipe / reformat can only
         * partially reach. */
        size_t len = best->len;
        memcpy(g_serial_number, best->sn, len);
        g_serial_number[len] = '\0';
        if (g_serial_number[0] != '\0') {
            (void)settings_save_one(SETTING_SN, g_serial_number, len);
        }
        (void)0;
    }

    /* Bring every copy up to the winning record. */
    bool int_ok = (rc_ia == 0 && int_a.seq == best->seq &&
                   memcmp(int_a.sn, best->sn, CLIP_SN_MAX_LEN) == 0) &&
                  (rc_ib == 0 && int_b.seq == best->seq &&
                   memcmp(int_b.sn, best->sn, CLIP_SN_MAX_LEN) == 0);
    if (!int_ok && sn_write_both(best) == 0) {
        (void)0;
    }
    if (!(rc_f == 0 && file_rec.seq == best->seq &&
          memcmp(file_rec.sn, best->sn, CLIP_SN_MAX_LEN) == 0)) {
        if (sn_file_write(best) == 0) {
            (void)0;
        }
    }
}

/* settings_load is normally <100 ms. A corrupt settings file (typically
 * from repeated BLE pair/unpair churning bond records) makes it block for
 * ~40 seconds, and it cannot be interrupted — so a watchdog on a separate
 * thread wipes the file and reboots at this timeout; the next boot loads
 * clean. Wipe loses bonds + app config + time. */
#define SETTINGS_LOAD_TIMEOUT_MS        CONFIG_CLIP_SETTINGS_LOAD_TIMEOUT_MS

/* Config entry for settings handler */
struct config_entry {
    const char *name;
    size_t offset;
    size_t size;
    bool is_string;
};

/* Config entries table. The UDP sync-server fields (host, port, auto, sync
 * token) are NOT independent keys any more: they live in the single
 * SETTING_UDP_RECORD snapshot so a change is atomic (see udp_record_*). */
static const struct config_entry config_table[] = {
    { SETTING_MODE,           offsetof(struct clip_config, mode),           sizeof(uint8_t), false },
    { SETTING_NOISE_SUPPRESS, offsetof(struct clip_config, noise_suppress), sizeof(uint8_t), false },
    { SETTING_DEREVERB,       offsetof(struct clip_config, dereverb_enabled), sizeof(bool), false },
    { SETTING_BRIGHTNESS,       offsetof(struct clip_config, oled_brightness),  sizeof(uint8_t), false },
    { SETTING_WIFI_PASSWORD,    offsetof(struct clip_config, wifi_password),    sizeof(char[9]), true },
    { SETTING_DEVICE_NAME,      offsetof(struct clip_config, device_name),      sizeof(char[257]), true },
    { SETTING_WIFI_CHANNEL,     offsetof(struct clip_config, wifi_channel),     sizeof(uint8_t), false },
    { SETTING_WIFI_REG_DOMAIN,  offsetof(struct clip_config, wifi_reg_domain), sizeof(char[3]), true },
    { SETTING_WIFI_STA_SSID,    offsetof(struct clip_config, wifi_sta_ssid), sizeof(char[33]), true },
    { SETTING_WIFI_STA_PSK,     offsetof(struct clip_config, wifi_sta_psk), sizeof(char[65]), true },
    { SETTING_AUTODEL,         offsetof(struct clip_config, auto_delete_days), sizeof(int8_t), false },
};

#define CONFIG_TABLE_SIZE (sizeof(config_table) / sizeof(config_table[0]))

/* ---- Writing a setting that a client has just set ----
 *
 * settings_save_one() holds its caller for about 1 s (the external flash),
 * and for about 5 s whenever the settings file is compacted -- about one
 * save in forty. The setters used to hold their reply for all of that:
 * AT+TIME=, AT+NAME=, AT+BRIGHTNESS=, ... took 1 s to answer, and 5 s on a
 * compaction (3.5-4.8 s before CONFIG_SETTINGS_FILE_MAX_LINES was raised).
 *
 * A setter now returns as soon as the value is in RAM. The write follows on
 * the system workqueue, CONFIG_SAVE_DELAY later -- behind the reply, which
 * is handed to the BLE controller at once. What is written does not change:
 * same key, same bytes. A write that fails is logged instead of answered;
 * until the next reboot the device runs with the value in RAM.
 * config_flush() writes what is still pending before a reboot or a power-off
 * the device decides on itself. */
#define CONFIG_SAVE_DELAY      K_MSEC(100)
#define CONFIG_DIRTY_TIME_BIT  31   /* config_dirty: the clock, not a table entry */
#define CONFIG_DIRTY_WHOLE     0    /* config_dirty_len: write the whole field */

static atomic_t config_dirty;
static uint16_t config_dirty_len[CONFIG_TABLE_SIZE];
static void config_save_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(config_save_work, config_save_work_handler);

static void config_save_work_handler(struct k_work *work)
{
    struct clip_context *ctx = clip_get_context();

    ARG_UNUSED(work);

    k_mutex_lock(&config_mu, K_FOREVER);
    for (size_t i = 0; i < CONFIG_TABLE_SIZE; i++) {
        const struct config_entry *entry = &config_table[i];
        size_t len;
        int err;

        /* Clear first, then read the length: a setter that arrives in
         * between sets the bit again and is written by the next run. */
        if (!atomic_test_and_clear_bit(&config_dirty, i)) {
            continue;
        }
        len = config_dirty_len[i] ? config_dirty_len[i] : entry->size;
        err = settings_save_one(entry->name,
                                (const uint8_t *)&ctx->config + entry->offset, len);
        if (err) {
            (void)0;
        }
    }

    if (atomic_test_and_clear_bit(&config_dirty, CONFIG_DIRTY_TIME_BIT)) {
        int64_t now;

        if (config_get_time(&now) == 0) {
            (void)settings_save_one(SETTING_TIME_UNIX, &now, sizeof(now));
        }
    }
    k_mutex_unlock(&config_mu);
}

static int setting_index(const char *name)
{
    for (size_t i = 0; i < CONFIG_TABLE_SIZE; i++) {
        if (strcmp(config_table[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Write table entry `index` (or the clock, CONFIG_DIRTY_TIME_BIT) shortly.
 * `len` is what a synchronous save would have written: CONFIG_DIRTY_WHOLE
 * writes the whole field. */
static int config_save_later_locked(int index, size_t len)
{
    int err;

    if (index >= 0 && index < (int)CONFIG_TABLE_SIZE) {
        config_dirty_len[index] = (uint16_t)len;
    }
    atomic_set_bit(&config_dirty, index);
    err = k_work_schedule_for_queue(clip_maintenance_workq(),
                                    &config_save_work, CONFIG_SAVE_DELAY);

    return (err < 0 && err != -EALREADY) ? err : 0;
}

static int config_save_later(int index, size_t len)
{
    int err;

    k_mutex_lock(&config_mu, K_FOREVER);
    err = config_save_later_locked(index, len);
    k_mutex_unlock(&config_mu);
    return err;
}

void config_flush(void)
{
    /* Also safe on the system workqueue itself, where the pending work
     * could not run: the handler is called directly. */
    (void)k_work_cancel_delayable(&config_save_work);
    config_save_work_handler(NULL);
}

/* Decode a stored slice into a fixed-size RAM field (zero tail + NUL). */
static int config_read_field(const struct config_entry *entry,
                             settings_read_cb read_cb, void *cb_arg,
                             struct clip_context *ctx)
{
    uint8_t tmp[257];

    if (entry->size > sizeof(tmp)) {
        return -EINVAL;
    }
    ssize_t rc = read_cb(cb_arg, tmp, entry->size);

    if (rc < 0) {
        return (int)rc;
    }
    (void)config_setting_decode((uint8_t *)&ctx->config + entry->offset,
                                entry->size, entry->is_string, tmp,
                                (size_t)rc);
    return 0;
}

static int config_read_legacy_udp(const char *name, size_t len,
                                  settings_read_cb read_cb, void *cb_arg)
{
    uint8_t tmp[33];

    if (len > sizeof(tmp)) {
        len = sizeof(tmp);
    }
    ssize_t rc = read_cb(cb_arg, tmp, len);

    if (rc < 0) {
        return (int)rc;
    }
    if (strcmp(name, "udp_host") == 0) {
        (void)config_setting_decode(g_udp_legacy.host,
                                    sizeof(g_udp_legacy.host), true, tmp,
                                    (size_t)rc);
    } else if (strcmp(name, "udp_port") == 0) {
        uint16_t port = 0U;

        (void)config_setting_decode(&port, sizeof(port), false, tmp,
                                    (size_t)rc < sizeof(port) ?
                                        (size_t)rc : sizeof(port));
        g_udp_legacy.port = port;
        g_udp_legacy.port_seen = true;
    } else if (strcmp(name, "wifi_auto") == 0) {
        (void)config_setting_decode(&g_udp_legacy.auto_join,
                                    sizeof(g_udp_legacy.auto_join), false,
                                    tmp, (size_t)rc < 1U ? (size_t)rc : 1U);
    } else if (strcmp(name, "udp_sync_token") == 0) {
        (void)config_setting_decode(g_udp_legacy.token,
                                    sizeof(g_udp_legacy.token), true, tmp,
                                    (size_t)rc);
    } else {
        return -ENOENT;
    }
    return 0;
}

static int config_read_legacy_sta(const char *name, size_t len,
                                  settings_read_cb read_cb, void *cb_arg)
{
    uint8_t tmp[65];

    if (len > sizeof(tmp)) {
        len = sizeof(tmp);
    }
    ssize_t rc = read_cb(cb_arg, tmp, len);

    if (rc < 0) {
        return (int)rc;
    }
    g_sta_legacy.seen = true;
    if (strcmp(name, "wifi_sta_ssid") == 0) {
        (void)config_setting_decode(g_sta_legacy.ssid,
                                    sizeof(g_sta_legacy.ssid), true, tmp,
                                    (size_t)rc);
    } else if (strcmp(name, "wifi_sta_psk") == 0) {
        (void)config_setting_decode(g_sta_legacy.psk,
                                    sizeof(g_sta_legacy.psk), true, tmp,
                                    (size_t)rc);
    } else {
        return -ENOENT;
    }
    return 0;
}

/* Settings handler for config */
static int config_settings_set(const char *name, size_t len,
                               settings_read_cb read_cb, void *cb_arg)
{
    struct clip_context *ctx = clip_get_context();

    if (!name) {
        return -ENOENT;
    }

    if (strcmp(name, "owner_reset") == 0) {
        uint8_t v = 0U;
        bool fail_safe = true;

        if (len >= 1U) {
            uint8_t b = 0U;

            if (read_cb(cb_arg, &b, 1) == 1) {
                v = b;
                fail_safe = false;
            }
        }
        /* A marker that exists but cannot be read is treated as pending
         * (fail closed): credentials stay gated until cleanup completes. */
        bool persisted = (v != 0U) || fail_safe;
        k_mutex_lock(&owner_reset_mu, K_FOREVER);
        g_owner_marker_saved = persisted;
        owner_reset_state_boot(&g_owner_reset, persisted);
        k_mutex_unlock(&owner_reset_mu);
        return 0;
    }

    if (strcmp(name, "reset_txn") == 0) {
        struct clip_reset_txn txn;
        ssize_t rc;

        memset(&txn, 0, sizeof(txn));
        rc = read_cb(cb_arg, &txn, sizeof(txn));
        k_mutex_lock(&owner_reset_mu, K_FOREVER);
        if (rc == (ssize_t)sizeof(txn) && clip_reset_txn_validate(&txn)) {
            g_reset_txn = txn;
            g_reset_txn_valid = true;
            g_reset_txn_corrupt = false;
            if (txn.gen > g_reset_txn_gen_seq) {
                g_reset_txn_gen_seq = txn.gen;
            }
        } else {
            /* Present but damaged: fail closed as a pending owner handoff
             * (never silently drop the gate). */
            g_reset_txn_valid = false;
            g_reset_txn_corrupt = true;
        }
        k_mutex_unlock(&owner_reset_mu);
        return 0;
    }

    if (strcmp(name, "sta_record") == 0) {
        struct clip_sta_record rec;
        ssize_t rc;

        g_sta_record_present = true;
        memset(&rec, 0, sizeof(rec));
        rc = read_cb(cb_arg, &rec, sizeof(rec));
        k_mutex_lock(&config_mu, K_FOREVER);
        vol_wipe(ctx->config.wifi_sta_ssid,
                 sizeof(ctx->config.wifi_sta_ssid));
        vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
        if (rc == (ssize_t)sizeof(rec) && clip_sta_record_validate(&rec) &&
            !clip_sta_record_disabled(&rec)) {
            g_sta_record_corrupt = false;
            memcpy(ctx->config.wifi_sta_ssid, rec.ssid,
                   sizeof(rec.ssid));
            ctx->config.wifi_sta_ssid[
                sizeof(ctx->config.wifi_sta_ssid) - 1U] = '\0';
            memcpy(ctx->config.wifi_sta_psk, rec.psk, sizeof(rec.psk));
            ctx->config.wifi_sta_psk[
                sizeof(ctx->config.wifi_sta_psk) - 1U] = '\0';
        } else {
            g_sta_record_corrupt = !(rc == (ssize_t)sizeof(rec) &&
                                     clip_sta_record_validate(&rec));
            if (g_sta_record_corrupt) {
                (void)0;
            }
        }
        k_mutex_unlock(&config_mu);
        return 0;
    }

    if (strcmp(name, "udp_record") == 0) {
        struct clip_udp_record rec;
        ssize_t rc;

        g_udp_record_present = true;
        memset(&rec, 0, sizeof(rec));
        rc = read_cb(cb_arg, &rec, sizeof(rec));
        k_mutex_lock(&config_mu, K_FOREVER);
        if (rc == (ssize_t)sizeof(rec) && clip_udp_record_validate(&rec) &&
            !clip_udp_record_disabled(&rec)) {
            g_udp_record_corrupt = false;
            vol_wipe(ctx->config.udp_host, sizeof(ctx->config.udp_host));
            vol_wipe(ctx->config.udp_sync_token,
                     sizeof(ctx->config.udp_sync_token));
            memcpy(ctx->config.udp_host, rec.host, sizeof(rec.host));
            ctx->config.udp_host[sizeof(ctx->config.udp_host) - 1U] = '\0';
            ctx->config.udp_port = rec.port;
            ctx->config.wifi_auto = rec.auto_join;
            memcpy(ctx->config.udp_sync_token, rec.token, sizeof(rec.token));
            ctx->config.udp_sync_token[
                sizeof(ctx->config.udp_sync_token) - 1U] = '\0';
        } else {
            /* Blank tombstone (valid disabled record) or damaged data:
             * fail closed - no target, no token, auto off. */
            g_udp_record_corrupt = !(rc == (ssize_t)sizeof(rec) &&
                                     clip_udp_record_validate(&rec));
            if (g_udp_record_corrupt) {
                (void)0;
            }
            vol_wipe(ctx->config.udp_host, sizeof(ctx->config.udp_host));
            vol_wipe(ctx->config.udp_sync_token,
                     sizeof(ctx->config.udp_sync_token));
            ctx->config.udp_port = 0U;
            ctx->config.wifi_auto = 0U;
        }
        k_mutex_unlock(&config_mu);
        atomic_inc(&g_udp_cfg_gen);
        return 0;
    }

    /* Legacy per-key STA credentials: staged, used only when no record
     * exists (never applied directly over a record). */
    if (strcmp(name, "wifi_sta_ssid") == 0 ||
        strcmp(name, "wifi_sta_psk") == 0) {
        return config_read_legacy_sta(name, len, read_cb, cb_arg);
    }

    /* Legacy per-key UDP settings: staged, used only when no record exists. */
    if (strcmp(name, "udp_host") == 0 || strcmp(name, "udp_port") == 0 ||
        strcmp(name, "wifi_auto") == 0 ||
        strcmp(name, "udp_sync_token") == 0) {
        return config_read_legacy_udp(name, len, read_cb, cb_arg);
    }

    for (size_t i = 0; i < CONFIG_TABLE_SIZE; i++) {
        const struct config_entry *entry = &config_table[i];
        const char *key = entry->name + 7;  /* Skip "config/" */

        if (strcmp(name, key) == 0) {
            return config_read_field(entry, read_cb, cb_arg, ctx);
        }
    }

    return -ENOENT;
}

static struct settings_handler config_handler = {
    .name = "config",
    .h_set = config_settings_set,
};

/* Settings handler for time */
static int time_settings_set(const char *name, size_t len,
                             settings_read_cb read_cb, void *cb_arg)
{
    struct clip_context *ctx = clip_get_context();

    if (!name || strcmp(name, "unix_timestamp") != 0) {
        return -ENOENT;
    }

    int64_t saved_unix_time;
    int rc = read_cb(cb_arg, &saved_unix_time, sizeof(saved_unix_time));
    if (rc != sizeof(saved_unix_time)) {
        return -EINVAL;
    }

    /* Restore time from storage */
    time_t unix_time = (time_t)saved_unix_time;
    struct tm tm;
    gmtime_r(&unix_time, &tm);

    ctx->time.year = tm.tm_year + 1900;
    ctx->time.month = tm.tm_mon + 1;
    ctx->time.day = tm.tm_mday;
    ctx->time.hour = tm.tm_hour;
    ctx->time.min = tm.tm_min;
    ctx->time.sec = tm.tm_sec;
    ctx->time.base_uptime_ms = k_uptime_get();
    ctx->time.valid = true;
    /* Restored, not synced: the power-off gap is unknowable (no RTC).
     * Stays true until a live AT+TIME sync arrives. */
    ctx->time.restored = true;

    return 0;
}

static struct settings_handler time_handler = {
    .name = "time",
    .h_set = time_settings_set,
};

/* Settings handler for the factory SN */
static int sn_settings_set(const char *name, size_t len,
                           settings_read_cb read_cb, void *cb_arg)
{
    if (!name || strcmp(name, "value") != 0) {
        return -ENOENT;
    }

    /* LittleFS settings may hand us more than the buffer holds: read into
     * a bounded stack copy, then validate the length. */
    char buf[sizeof(g_serial_number)];
    ssize_t rc = read_cb(cb_arg, buf, sizeof(buf) - 1);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0 || (size_t)rc >= sizeof(g_serial_number)) {
        return -EINVAL;
    }
    buf[rc] = '\0';

    memcpy(g_serial_number, buf, (size_t)rc + 1);
    return 0;
}

static struct settings_handler sn_handler = {
    .name = "sn",
    .h_set = sn_settings_set,
};

/* LittleFS mount configuration */
FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(lfs_storage_cfg);

static struct fs_mount_t lfs_mnt = {
    .type = FS_LITTLEFS,
    .fs_data = &lfs_storage_cfg,
    .mnt_point = "/lfs",
    .storage_dev = (void *)FIXED_PARTITION_ID(lfs_storage),
};

static int mount_littlefs(void)
{
    int rc = fs_mount(&lfs_mnt);
    if (rc != 0 && rc != -EBUSY) {
        return rc;
    }
    LOG_INF("LittleFS mounted at %s", lfs_mnt.mnt_point);
    return 0;
}

/* Set default configuration values */
static void config_set_defaults(struct clip_context *ctx)
{
    ctx->config.mode = MODE_NORMAL;
    ctx->config.noise_suppress = CONFIG_CLIP_DEFAULT_NOISE;
    ctx->config.dereverb_enabled = IS_ENABLED(CONFIG_CLIP_DEFAULT_DEREVERB);
    ctx->config.oled_brightness = CONFIG_CLIP_DEFAULT_BRIGHTNESS;
    ctx->config.wifi_password[0] = '\0';
    ctx->config.device_name[0] = '\0';
    ctx->config.wifi_channel = CONFIG_CLIP_WIFI_AP_CHANNEL;
    strncpy(ctx->config.wifi_reg_domain, CONFIG_CLIP_WIFI_AP_REG_DOMAIN, 3);
    ctx->config.wifi_sta_ssid[0] = '\0';
    ctx->config.wifi_sta_psk[0] = '\0';
    ctx->config.udp_host[0] = '\0';
    ctx->config.udp_port = 8089;   /* the device's own UDP port (WIFI_AP_UDP_PORT) */
    ctx->config.wifi_auto = 0;
    ctx->config.udp_sync_token[0] = '\0';
    ctx->config.auto_delete_days = -1;   /* off */
}

static void vol_wipe(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;

    for (size_t i = 0; i < n; i++) {
        v[i] = 0U;
    }
}

const char *config_get_wifi_sta_ssid(void)
{
    return clip_get_context()->config.wifi_sta_ssid;
}

const char *config_get_wifi_sta_psk(void)
{
    return clip_get_context()->config.wifi_sta_psk;
}

int config_set_wifi_sta_creds(const char *ssid, const char *psk)
{
    struct clip_context *ctx = clip_get_context();
    struct clip_sta_record rec;
    struct clip_sta_record blank;
    int rc;

    if (!ssid || !psk || !ssid[0] ||
        strlen(ssid) >= sizeof(ctx->config.wifi_sta_ssid) ||
        strlen(psk) >= sizeof(ctx->config.wifi_sta_psk)) {
        return -EINVAL;
    }
    if (config_owner_reset_active()) {
        return -EBUSY;
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (config_owner_reset_active()) {
        k_mutex_unlock(&config_mu);
        return -EBUSY;
    }
    /* SSID + PSK commit as one CRC-protected record: no mixed pair can be
     * loaded after a power cut. On write failure the RAM credentials are
     * disabled (fail closed); a blank overwrite removes any older record. */
    clip_sta_record_init(&rec, ssid, psk);
    rc = settings_save_one(SETTING_STA_RECORD, &rec, sizeof(rec));
    if (rc != 0) {
        clip_sta_record_clear(&blank);
        (void)settings_save_one(SETTING_STA_RECORD, &blank, sizeof(blank));
        vol_wipe(ctx->config.wifi_sta_ssid,
                 sizeof(ctx->config.wifi_sta_ssid));
        vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
        g_sta_record_present = true;
        g_sta_record_corrupt = false;
        k_mutex_unlock(&config_mu);
        return rc;
    }
    g_sta_record_present = true;
    g_sta_record_corrupt = false;
    vol_wipe(ctx->config.wifi_sta_ssid, sizeof(ctx->config.wifi_sta_ssid));
    vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
    memcpy(ctx->config.wifi_sta_ssid, rec.ssid, sizeof(rec.ssid));
    ctx->config.wifi_sta_ssid[sizeof(ctx->config.wifi_sta_ssid) - 1U] = '\0';
    memcpy(ctx->config.wifi_sta_psk, rec.psk, sizeof(rec.psk));
    ctx->config.wifi_sta_psk[sizeof(ctx->config.wifi_sta_psk) - 1U] = '\0';
    k_mutex_unlock(&config_mu);
    return 0;
}

const char *config_get_udp_host(void)
{
    return clip_get_context()->config.udp_host;
}

uint16_t config_get_udp_port(void)
{
    return clip_get_context()->config.udp_port;
}

const char *config_get_udp_sync_token(void)
{
    return clip_get_context()->config.udp_sync_token;
}

void config_get_udp_snapshot_gen(struct clip_udp_config_snapshot *out,
                                 uint32_t *gen_out)
{
    struct clip_context *ctx = clip_get_context();

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (out != NULL) {
        memcpy(out->host, ctx->config.udp_host, sizeof(out->host));
        out->host[sizeof(out->host) - 1U] = '\0';
        out->port = ctx->config.udp_port;
        out->auto_join = ctx->config.wifi_auto != 0U;
        memcpy(out->token, ctx->config.udp_sync_token, sizeof(out->token));
        out->token[sizeof(out->token) - 1U] = '\0';
    }
    if (gen_out != NULL) {
        *gen_out = (uint32_t)atomic_get(&g_udp_cfg_gen);
    }
    k_mutex_unlock(&config_mu);
}

void config_get_udp_snapshot(struct clip_udp_config_snapshot *out)
{
    config_get_udp_snapshot_gen(out, NULL);
}

/* Write one UDP record synchronously. Caller holds config_mu. */
static int udp_record_write_locked(const struct clip_udp_record *rec)
{
    int rc = settings_save_one(SETTING_UDP_RECORD, rec, sizeof(*rec));

    if (rc) {
        (void)0;
    }
    return rc;
}

/* Apply a record to the RAM config fields. Caller holds config_mu.
 * Authorization generation is bumped only when host/port/token (the auth
 * material) actually changes: the auto_join scheduling flag is not
 * authorization, so toggling AT+UDP=auto must not invalidate an online
 * UDP session or a live server's active-peer state. */
static void udp_record_apply_locked(const struct clip_udp_record *rec,
                                    bool bump_auth)
{
    struct clip_context *ctx = clip_get_context();

    if (bump_auth) {
        atomic_inc(&g_udp_cfg_gen);
        if (atomic_get(&g_udp_cfg_gen) < 1) {
            atomic_set(&g_udp_cfg_gen, 1);
        }
    }
    vol_wipe(ctx->config.udp_host, sizeof(ctx->config.udp_host));
    vol_wipe(ctx->config.udp_sync_token, sizeof(ctx->config.udp_sync_token));
    if (clip_udp_record_disabled(rec)) {
        ctx->config.udp_port = 0U;
        ctx->config.wifi_auto = 0U;
        return;
    }
    memcpy(ctx->config.udp_host, rec->host, sizeof(rec->host));
    ctx->config.udp_host[sizeof(ctx->config.udp_host) - 1U] = '\0';
    ctx->config.udp_port = rec->port;
    ctx->config.wifi_auto = rec->auto_join;
    memcpy(ctx->config.udp_sync_token, rec->token, sizeof(rec->token));
    ctx->config.udp_sync_token[sizeof(ctx->config.udp_sync_token) - 1U] = '\0';
}

/* Disable the UDP config in RAM (fail-closed path after a write error).
 * Caller holds config_mu. */
static void udp_record_disable_ram_locked(void)
{
    struct clip_udp_record blank;

    clip_udp_record_clear(&blank);
    udp_record_apply_locked(&blank, true);
}

static bool udp_record_is_blank_from_ram(void)
{
    struct clip_context *ctx = clip_get_context();

    return ctx->config.udp_host[0] == '\0' &&
           ctx->config.udp_port == 0U &&
           ctx->config.wifi_auto == 0U &&
           ctx->config.udp_sync_token[0] == '\0';
}

static int config_set_udp_record_locked(const char *host, uint16_t port,
                                        bool auto_on, const char *token)
{
    struct clip_udp_record rec;
    struct clip_udp_record blank;
    int rc;

    if (host != NULL && host[0] != '\0') {
        if (strlen(host) >= CLIP_UDP_HOST_MAX || port == 0U) {
            return -EINVAL;
        }
    } else {
        host = "";
        port = 0U;
        auto_on = false;
        token = "";
    }
    if (token != NULL && token[0] != '\0' &&
        !wifi_udp_token_is_wellformed(token, strlen(token))) {
        return -EINVAL;
    }
    clip_udp_record_init(&rec, host, port, auto_on, token);
    if (!clip_udp_record_validate(&rec)) {
        return -EINVAL;
    }
    clip_udp_record_clear(&blank);

    /* Compare with the live RAM record: idempotent writes (same value,
     * e.g. AT+UDP=auto,1 twice) do nothing and never bump the generation. */
    {
        struct clip_udp_record cur;
        struct clip_context *ctx = clip_get_context();

        if (udp_record_is_blank_from_ram()) {
            clip_udp_record_clear(&cur);
        } else {
            clip_udp_record_init(&cur, ctx->config.udp_host,
                                 ctx->config.udp_port,
                                 ctx->config.wifi_auto != 0U,
                                 ctx->config.udp_sync_token);
        }
        if (clip_udp_record_equal(&cur, &rec) && g_udp_record_present &&
            !g_udp_record_corrupt) {
            return 0;
        }
        if (clip_udp_record_equal(&cur, &rec)) {
            /* RAM already has it (legacy load): persist without bumping. */
            rc = udp_record_write_locked(&rec);
            if (rc != 0) {
                udp_record_disable_ram_locked();
                return rc;
            }
            g_udp_record_present = true;
            g_udp_record_corrupt = false;
            return 0;
        }
        /* Same authorization material, only the scheduling flag changes:
         * write the record without the tombstone and keep the auth
         * generation so an online UDP session keeps working. */
        if (clip_udp_record_same_auth(&cur, &rec)) {
            rc = udp_record_write_locked(&rec);
            if (rc != 0) {
                udp_record_disable_ram_locked();
                return rc;
            }
            g_udp_record_present = true;
            g_udp_record_corrupt = false;
            udp_record_apply_locked(&rec, false);
            return 0;
        }
    }

    /* Replace: write the disabled tombstone first so a power cut between
     * the two writes loads the safe (no target, no token) state, never a
     * mix of the old and new records. */
    if (!udp_record_is_blank_from_ram() && !clip_udp_record_disabled(&rec)) {
        rc = udp_record_write_locked(&blank);
        if (rc != 0) {
            udp_record_disable_ram_locked();
            return rc;
        }
    }
    rc = udp_record_write_locked(&rec);
    if (rc != 0) {
        udp_record_disable_ram_locked();
        return rc;
    }
    g_udp_record_present = true;
    g_udp_record_corrupt = false;
    udp_record_apply_locked(&rec, true);
    return 0;
}

int config_set_udp_record(const char *host, uint16_t port, bool auto_on,
                          const char *token)
{
    int rc;

    if (config_owner_reset_active()) {
        return -EBUSY;
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (config_owner_reset_active()) {
        k_mutex_unlock(&config_mu);
        return -EBUSY;
    }
    rc = config_set_udp_record_locked(host, port, auto_on, token);
    k_mutex_unlock(&config_mu);
    return rc;
}

int config_clear_udp_record(void)
{
    return config_set_udp_record("", 0U, false, "");
}

int config_set_udp_sync_token(const char *token)
{
    struct clip_context *ctx = clip_get_context();
    size_t len = token ? strlen(token) : 0U;
    int rc;

    if (len == 0U) {
        return config_set_udp_record("", 0U, false, "");
    }
    if (!wifi_udp_token_is_wellformed(token, len) || len > 16U) {
        return -EINVAL;
    }
    if (config_owner_reset_active()) {
        return -EBUSY;
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (config_owner_reset_active()) {
        k_mutex_unlock(&config_mu);
        return -EBUSY;
    }
    if (ctx->config.udp_host[0] == '\0') {
        k_mutex_unlock(&config_mu);
        return -EINVAL;
    }
    rc = config_set_udp_record_locked(ctx->config.udp_host,
                                      ctx->config.udp_port,
                                      ctx->config.wifi_auto != 0U, token);
    k_mutex_unlock(&config_mu);
    return rc;
}

bool config_get_wifi_auto(void)
{
    return clip_get_context()->config.wifi_auto != 0;
}

int config_set_udp_target(const char *host, uint16_t port)
{
    /* Legacy helper: replaces the target with no token (callers that need
     * the token use config_set_udp_record()). */
    return config_set_udp_record(host, port, false, "");
}

int config_set_wifi_auto(bool on)
{
    struct clip_context *ctx = clip_get_context();
    int rc;

    if (config_owner_reset_active()) {
        return -EBUSY;
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (config_owner_reset_active()) {
        k_mutex_unlock(&config_mu);
        return -EBUSY;
    }
    if (ctx->config.udp_host[0] == '\0') {
        k_mutex_unlock(&config_mu);
        return on ? -ENOENT : 0;
    }
    if ((ctx->config.wifi_auto != 0U) == on &&
        g_udp_record_present && !g_udp_record_corrupt) {
        /* Same value: idempotent, no write and no generation change. */
        k_mutex_unlock(&config_mu);
        return 0;
    }
    rc = config_set_udp_record_locked(ctx->config.udp_host,
                                      ctx->config.udp_port, on,
                                      ctx->config.udp_sync_token[0] ?
                                          ctx->config.udp_sync_token : NULL);
    k_mutex_unlock(&config_mu);
    return rc;
}

int8_t config_get_auto_delete_days(void)
{
    return clip_get_context()->config.auto_delete_days;
}

int config_set_auto_delete_days(int8_t days)
{
    struct clip_context *ctx = clip_get_context();

    ctx->config.auto_delete_days = days;
    return config_save_later(setting_index(SETTING_AUTODEL), sizeof(days));
}

/* settings_load watchdog. `done` is published by the thread that called
 * settings_load once it returns; the watchdog (on the system workqueue)
 * checks it under settings_load_mu. The lock closes a TOCTOU where the
 * handler had already read false and would unlink+reboot even though the
 * load had just completed successfully. */
static K_MUTEX_DEFINE(settings_load_mu);
static bool settings_load_done;

static void settings_load_watchdog_handler(struct k_work *work)
{
    (void)work;

    k_mutex_lock(&settings_load_mu, K_FOREVER);

    if (settings_load_done) {
        k_mutex_unlock(&settings_load_mu);
        return;
    }

    /* settings_load is still blocked past the timeout: the settings file
     * is corrupt and the load can't be interrupted. Wipe and reboot so
     * the next boot loads clean defaults in <100 ms. */
    LOG_ERR("settings_load stuck %d", SETTINGS_LOAD_TIMEOUT_MS);
    fs_unlink(CONFIG_SETTINGS_FILE_PATH);

    k_mutex_unlock(&settings_load_mu);
    sys_reboot(SYS_REBOOT_COLD);
}

K_WORK_DELAYABLE_DEFINE(settings_load_watchdog, settings_load_watchdog_handler);

/* Public arm/disarm so other modules (e.g. ble.c loading BT bonds) can
 * guard their own settings_load_subtree() calls against a corrupt file. */
void settings_load_watchdog_arm(void)
{
    k_mutex_lock(&settings_load_mu, K_FOREVER);
    settings_load_done = false;
    k_mutex_unlock(&settings_load_mu);
    k_work_schedule(&settings_load_watchdog, K_MSEC(SETTINGS_LOAD_TIMEOUT_MS));
}

void settings_load_watchdog_disarm(void)
{
    /* Publish completion before cancelling: if the handler already started,
     * it blocks on settings_load_mu until we release, then sees done=true
     * and returns without touching the file. */
    k_mutex_lock(&settings_load_mu, K_FOREVER);
    settings_load_done = true;
    k_mutex_unlock(&settings_load_mu);

    struct k_work_sync sync;
    k_work_cancel_delayable_sync(&settings_load_watchdog, &sync);
}

/* Migrate legacy per-key UDP settings into the single record once. If the
 * record is absent and no legacy UDP key existed, nothing to do. */
static void udp_legacy_migrate(void)
{
    struct clip_context *ctx = clip_get_context();
    struct clip_udp_record rec;
    bool any = g_udp_legacy.host[0] != '\0' ||
               g_udp_legacy.token[0] != '\0' ||
               g_udp_legacy.auto_join != 0U || g_udp_legacy.port_seen;

    if (g_udp_record_present) {
        if (g_udp_record_corrupt) {
            (void)0;
        }
        return;
    }
    if (!any) {
        return;
    }
    if (g_udp_legacy.host[0] != '\0') {
        uint16_t port = g_udp_legacy.port_seen ? g_udp_legacy.port : 8089U;

        clip_udp_record_init(&rec, g_udp_legacy.host, port,
                             g_udp_legacy.auto_join != 0U,
                             g_udp_legacy.token);
    } else {
        clip_udp_record_clear(&rec);
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    int rc = udp_record_write_locked(&rec);
    if (rc == 0) {
        g_udp_record_present = true;
        g_udp_record_corrupt = false;
        udp_record_apply_locked(&rec, true);
    } else {
        /* Keep running with the legacy values that were persisted; the
         * next boot tries the migration again. */
        LOG_WRN("udp legacy migration deferred: %d", rc);
        vol_wipe(ctx->config.udp_host, sizeof(ctx->config.udp_host));
        vol_wipe(ctx->config.udp_sync_token,
                 sizeof(ctx->config.udp_sync_token));
        if (g_udp_legacy.host[0] != '\0') {
            memcpy(ctx->config.udp_host, g_udp_legacy.host,
                   sizeof(g_udp_legacy.host));
            ctx->config.udp_host[sizeof(ctx->config.udp_host) - 1U] = '\0';
            ctx->config.udp_port = g_udp_legacy.port_seen ?
                                   g_udp_legacy.port : 8089U;
            ctx->config.wifi_auto = g_udp_legacy.auto_join ? 1U : 0U;
            memcpy(ctx->config.udp_sync_token, g_udp_legacy.token,
                   sizeof(g_udp_legacy.token));
            ctx->config.udp_sync_token[
                sizeof(ctx->config.udp_sync_token) - 1U] = '\0';
        } else {
            ctx->config.udp_port = 0U;
            ctx->config.wifi_auto = 0U;
        }
    }
    k_mutex_unlock(&config_mu);
}

/* Migrate legacy per-key STA credentials into the atomic record once. A
 * present record (valid, blank or corrupt) wins; legacy keys are ignored. */
static void sta_legacy_migrate(void)
{
    struct clip_context *ctx = clip_get_context();
    struct clip_sta_record rec;

    if (g_sta_record_present) {
        if (g_sta_record_corrupt) {
            (void)0;
        }
        return;
    }
    if (!g_sta_legacy.seen && g_sta_legacy.ssid[0] == '\0' &&
        g_sta_legacy.psk[0] == '\0') {
        return;
    }
    k_mutex_lock(&config_mu, K_FOREVER);
    if (g_sta_legacy.ssid[0] != '\0') {
        clip_sta_record_init(&rec, g_sta_legacy.ssid, g_sta_legacy.psk);
    } else {
        clip_sta_record_clear(&rec);
    }
    int rc = settings_save_one(SETTING_STA_RECORD, &rec, sizeof(rec));
    if (rc == 0) {
        g_sta_record_present = true;
        g_sta_record_corrupt = false;
        vol_wipe(ctx->config.wifi_sta_ssid,
                 sizeof(ctx->config.wifi_sta_ssid));
        vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
        memcpy(ctx->config.wifi_sta_ssid, rec.ssid, sizeof(rec.ssid));
        ctx->config.wifi_sta_ssid[
            sizeof(ctx->config.wifi_sta_ssid) - 1U] = '\0';
        memcpy(ctx->config.wifi_sta_psk, rec.psk, sizeof(rec.psk));
        ctx->config.wifi_sta_psk[
            sizeof(ctx->config.wifi_sta_psk) - 1U] = '\0';
    } else {
        /* Keep the legacy values for this boot; retry next boot. */
        LOG_WRN("sta legacy migration deferred: %d", rc);
        vol_wipe(ctx->config.wifi_sta_ssid,
                 sizeof(ctx->config.wifi_sta_ssid));
        vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
        memcpy(ctx->config.wifi_sta_ssid, g_sta_legacy.ssid,
               sizeof(g_sta_legacy.ssid));
        ctx->config.wifi_sta_ssid[
            sizeof(ctx->config.wifi_sta_ssid) - 1U] = '\0';
        memcpy(ctx->config.wifi_sta_psk, g_sta_legacy.psk,
               sizeof(g_sta_legacy.psk));
        ctx->config.wifi_sta_psk[
            sizeof(ctx->config.wifi_sta_psk) - 1U] = '\0';
    }
    k_mutex_unlock(&config_mu);
    vol_wipe(g_sta_legacy.ssid, sizeof(g_sta_legacy.ssid));
    vol_wipe(g_sta_legacy.psk, sizeof(g_sta_legacy.psk));
}

static int reset_txn_persist_locked(const struct clip_reset_txn *txn)
{
    return settings_save_one(SETTING_RESET_TXN, txn, sizeof(*txn));
}

/* Boot: make the gate consistent with the persisted transaction record.
 * A valid txn gates even if the marker was lost; a present marker without
 * a txn becomes an OWNER transaction; a damaged txn fails closed. */
static void reset_txn_boot_prepare(void)
{
    uint8_t one = 1U;
    bool marker = false;
    bool valid = false;
    bool corrupt = false;
    struct clip_reset_txn txn;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    marker = g_owner_reset.persist_marker || g_owner_reset.ram_pending;
    valid = g_reset_txn_valid;
    corrupt = g_reset_txn_corrupt;
    txn = g_reset_txn;
    if (!valid && !corrupt && marker) {
        uint32_t gen = ++g_reset_txn_gen_seq;

        if (gen == 0U) {
            gen = ++g_reset_txn_gen_seq;
        }
        clip_reset_txn_init(&txn, CLIP_RESET_OWNER, gen,
                            CLIP_RESET_PHASE_PREPARED);
        g_reset_txn = txn;
        g_reset_txn_valid = true;
        valid = true;
        (void)reset_txn_persist_locked(&txn);
    } else if (corrupt) {
        /* Damaged transaction: keep the gate closed WITHOUT guessing the
         * operation (never downgrade an unknown op to OWNER). No
         * credentials are served while quarantined; recovery requires an
         * explicit AT+FACTORY=confirm or AT+PAIR=reset from the owner. */
        g_reset_txn_quarantine = true;
        g_reset_txn_corrupt = false;
        (void)0;
        owner_reset_state_begin(&g_owner_reset);
        k_mutex_unlock(&owner_reset_mu);
        return;
    }
    if (valid) {
        owner_reset_state_begin(&g_owner_reset);
        g_owner_reset.persist_marker = true;
    }
    k_mutex_unlock(&owner_reset_mu);
    if (valid && !g_owner_marker_saved) {
        if (settings_save_one(SETTING_OWNER_RESET, &one, sizeof(one)) == 0) {
            k_mutex_lock(&owner_reset_mu, K_FOREVER);
            g_owner_marker_saved = true;
            k_mutex_unlock(&owner_reset_mu);
        } else {
            (void)0;
        }
    }
}

int config_init(void)
{
    struct clip_context *ctx = clip_get_context();
    int err;

    /* Dedicated maintenance work queue must exist before any delayed save. */
    (void)clip_maintenance_workq();

    /* Set defaults first */
    config_set_defaults(ctx);

    /* Mount LittleFS */
    err = mount_littlefs();
    if (err) {
        LOG_WRN("LittleFS mount failed: %d", err);
        return 0;  /* Continue with defaults */
    }

    // /* TEMPORARY: Clear all settings to fix pairing issues */
    // LOG_WRN("=== CLEARING ALL SETTINGS ===");

    // /* Delete the settings file to clear all data */
    // int rc = fs_unlink(CONFIG_SETTINGS_FILE_PATH);
    // if (rc == 0) {
    //     LOG_INF("settings deleted, data cleared");
    // } else {
    //     LOG_WRN("settings unlink %d (may not exist)", rc);
    // }

    /* Initialize settings subsystem */
    err = settings_subsys_init();
    if (err) {
        LOG_WRN("Settings init failed: %d", err);
        return 0;
    }

    /* Register handlers */
    err = settings_register(&config_handler);
    if (err && err != -EEXIST) {
        LOG_WRN("Config handler register failed: %d", err);
    }

    err = settings_register(&time_handler);
    if (err && err != -EEXIST) {
        LOG_WRN("Time handler register failed: %d", err);
    }

    err = settings_register(&sn_handler);
    if (err && err != -EEXIST) {
        LOG_WRN("SN handler register failed: %d", err);
    }

    /* Arm the settings-load watchdog before the blocking load. */
    settings_load_watchdog_arm();

    /* Load config settings */
    err = settings_load_subtree("config");

    /* Factory SN lives in the same settings file — load it under the same
     * watchdog guard. config_init used to end with a full settings_load()
     * which restored every subtree; the boot hardening replaced that with
     * per-subtree loads, and the SN subtree was never added to the list —
     * AT+SN wrote the value but every reboot loaded nothing back. */
    settings_load_subtree("sn");

    settings_load_watchdog_disarm();

    if (err) {
        LOG_WRN("config load %d, save defaults", err);
        config_save();
    } else {
        LOG_INF("Config loaded: mode=%d", ctx->config.mode);
    }

    /* Load time settings (optional) */
    settings_load_subtree("time");

    /* Collapse the legacy per-key UDP/STA settings into atomic records. */
    udp_legacy_migrate();
    sta_legacy_migrate();
    reset_txn_boot_prepare();

    /* Adopt / migrate / heal the raw dual-backup SN copies (settings
     * value, if any, is the migration source). */
    sn_ab_init();

    LOG_INF("Configuration initialized");

    /* Generate WiFi password if not set */
    if (ctx->config.wifi_password[0] == '\0') {
        config_generate_wifi_password();
    }

    return 0;
}

int config_load(void)
{
    return settings_load();
}

static int config_save_locked(void)
{
    struct clip_context *ctx = clip_get_context();
    struct clip_sta_record srec;
    int err;

    /* Every key is written here; a save still queued would only repeat it. */
    (void)k_work_cancel_delayable(&config_save_work);
    atomic_set(&config_dirty, 0);

    for (size_t i = 0; i < CONFIG_TABLE_SIZE; i++) {
        const struct config_entry *entry = &config_table[i];
        err = settings_save_one(entry->name,
                               (const uint8_t *)&ctx->config + entry->offset,
                               entry->size);
        if (err) {
            return err;
        }
    }
    if (ctx->config.wifi_sta_ssid[0] != '\0') {
        clip_sta_record_init(&srec, ctx->config.wifi_sta_ssid,
                             ctx->config.wifi_sta_psk);
    } else {
        clip_sta_record_clear(&srec);
    }
    err = settings_save_one(SETTING_STA_RECORD, &srec, sizeof(srec));
    if (err) {
        return err;
    }
    g_sta_record_present = true;
    g_sta_record_corrupt = false;
    return 0;
}

int config_save(void)
{
    int err;

    k_mutex_lock(&config_mu, K_FOREVER);
    err = config_save_locked();
    k_mutex_unlock(&config_mu);
    return err;
}

/* Synchronously overwrite the settings keys of the erased credential
 * fields with full-size zeroed RAM values, clear their pending dirty bits
 * and rotate the AP password. Caller holds config_mu, so no setter can
 * write a non-zero value between the RAM wipe and the zero overwrite; the
 * owner-reset gate also rejects setters until the transaction finishes.
 * Every write is checked; the first error is returned (RAM stays zeroed). */
static int config_clear_owner_credentials_locked(void)
{
    struct clip_context *ctx = clip_get_context();
    struct clip_udp_record blank;
    uint8_t zeros_ssid[sizeof(ctx->config.wifi_sta_ssid)];
    uint8_t zeros_psk[sizeof(ctx->config.wifi_sta_psk)];
    int rc = 0;

    memset(zeros_ssid, 0, sizeof(zeros_ssid));
    memset(zeros_psk, 0, sizeof(zeros_psk));

    vol_wipe(ctx->config.wifi_sta_ssid, sizeof(ctx->config.wifi_sta_ssid));
    vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
    vol_wipe(ctx->config.udp_host, sizeof(ctx->config.udp_host));
    vol_wipe(&ctx->config.udp_port, sizeof(ctx->config.udp_port));
    vol_wipe(&ctx->config.wifi_auto, sizeof(ctx->config.wifi_auto));
    vol_wipe(ctx->config.udp_sync_token, sizeof(ctx->config.udp_sync_token));
    /* All six fields are zero, including udp_port (no default write-back). */
    ctx->config.udp_port = 0U;

    int idx_ssid = setting_index(SETTING_WIFI_STA_SSID);
    int idx_psk = setting_index(SETTING_WIFI_STA_PSK);
    if (idx_ssid >= 0) {
        atomic_clear_bit(&config_dirty, idx_ssid);
        config_dirty_len[idx_ssid] = 0U;
    }
    if (idx_psk >= 0) {
        atomic_clear_bit(&config_dirty, idx_psk);
        config_dirty_len[idx_psk] = 0U;
    }
    /* A pending delayed save runs under config_mu and reads current RAM
     * (already zeroed), so it can never restore the old credentials. */

    int err = settings_save_one(SETTING_WIFI_STA_SSID, zeros_ssid,
                                sizeof(zeros_ssid));
    if (err) {
        rc = rc ? rc : err;
    }
    err = settings_save_one(SETTING_WIFI_STA_PSK, zeros_psk,
                            sizeof(zeros_psk));
    if (err) {
        rc = rc ? rc : err;
    }
    {
        struct clip_sta_record sta_blank;

        clip_sta_record_clear(&sta_blank);
        err = settings_save_one(SETTING_STA_RECORD, &sta_blank,
                                sizeof(sta_blank));
        if (err) {
            rc = rc ? rc : err;
        } else {
            g_sta_record_present = true;
            g_sta_record_corrupt = false;
        }
    }
    clip_udp_record_clear(&blank);
    err = udp_record_write_locked(&blank);
    if (err) {
        rc = rc ? rc : err;
    } else {
        g_udp_record_present = true;
        g_udp_record_corrupt = false;
    }
    err = config_generate_wifi_password_locked();
    if (err) {
        rc = rc ? rc : err;
    }
    if (rc) {
        (void)0;
    }
    return rc;
}

static int config_clear_owner_credentials_unlocked(void)
{
    int rc;

    k_mutex_lock(&config_mu, K_FOREVER);
    rc = config_clear_owner_credentials_locked();
    k_mutex_unlock(&config_mu);
    /* Flush any other pending setter value now that the credential keys are
     * already zeroed and synchronous; the delayed work can never resurrect
     * the old credentials (cleared bits / current RAM). */
    config_flush();
    udp_push_refresh();
    return rc;
}

int config_clear_wifi_sta(void)
{
    struct clip_context *ctx = clip_get_context();
    uint8_t zeros_ssid[sizeof(ctx->config.wifi_sta_ssid)];
    uint8_t zeros_psk[sizeof(ctx->config.wifi_sta_psk)];
    struct clip_sta_record blank;
    int rc = 0;
    int err;

    memset(zeros_ssid, 0, sizeof(zeros_ssid));
    memset(zeros_psk, 0, sizeof(zeros_psk));

    k_mutex_lock(&config_mu, K_FOREVER);
    vol_wipe(ctx->config.wifi_sta_ssid, sizeof(ctx->config.wifi_sta_ssid));
    vol_wipe(ctx->config.wifi_sta_psk, sizeof(ctx->config.wifi_sta_psk));
    int idx_ssid = setting_index(SETTING_WIFI_STA_SSID);
    int idx_psk = setting_index(SETTING_WIFI_STA_PSK);
    if (idx_ssid >= 0) {
        atomic_clear_bit(&config_dirty, idx_ssid);
        config_dirty_len[idx_ssid] = 0U;
    }
    if (idx_psk >= 0) {
        atomic_clear_bit(&config_dirty, idx_psk);
        config_dirty_len[idx_psk] = 0U;
    }
    /* Blank the atomic record first (authoritative), then the legacy keys. */
    clip_sta_record_clear(&blank);
    err = settings_save_one(SETTING_STA_RECORD, &blank, sizeof(blank));
    if (err) {
        rc = rc ? rc : err;
    } else {
        g_sta_record_present = true;
        g_sta_record_corrupt = false;
    }
    err = settings_save_one(SETTING_WIFI_STA_SSID, zeros_ssid,
                            sizeof(zeros_ssid));
    if (err) {
        rc = rc ? rc : err;
    }
    err = settings_save_one(SETTING_WIFI_STA_PSK, zeros_psk,
                            sizeof(zeros_psk));
    if (err) {
        rc = rc ? rc : err;
    }
    /* AT+WSTA=clear also turns unattended auto-sync off, without touching
     * the sync server target/token itself. */
    if (ctx->config.udp_host[0] != '\0') {
        err = config_set_udp_record_locked(ctx->config.udp_host,
                                           ctx->config.udp_port, false,
                                           ctx->config.udp_sync_token);
        if (err) {
            rc = rc ? rc : err;
        }
    }
    k_mutex_unlock(&config_mu);
    udp_push_refresh();
    return rc;
}

int config_clear_owner_credentials(void)
{
    return config_clear_owner_credentials_unlocked();
}

int config_factory_reset(void)
{
    struct clip_context *ctx = clip_get_context();
    int err;
    int rc = 0;

    /* One locked transaction: zero all owner credentials + persist, reset
     * the remaining keys to defaults, re-save every key, regenerate the AP
     * password. Any failure leaves RAM cleared and returns the error. */
    k_mutex_lock(&config_mu, K_FOREVER);
    err = config_clear_owner_credentials_locked();
    if (err) {
        rc = err;
    }
    config_set_defaults(ctx);
    /* Keep the credential/udp fields all-zero (defaults set udp_port 8089). */
    ctx->config.udp_port = 0U;
    err = config_save_locked();
    if (err) {
        rc = rc ? rc : err;
    }
    err = config_generate_wifi_password_locked();
    if (err) {
        rc = rc ? rc : err;
    }
    struct clip_udp_record blank;

    clip_udp_record_clear(&blank);
    err = udp_record_write_locked(&blank);
    if (err) {
        rc = rc ? rc : err;
    } else {
        g_udp_record_present = true;
        g_udp_record_corrupt = false;
    }
    k_mutex_unlock(&config_mu);
    if (rc) {
        (void)0;
    }
    udp_push_refresh();
    return rc;
}

static const char *key_to_setting(uint16_t key)
{
    switch (key) {
    case CONFIG_KEY_MODE:       return SETTING_MODE;
    case CONFIG_KEY_NOISE:      return SETTING_NOISE_SUPPRESS;
    case CONFIG_KEY_DEREVERB:   return SETTING_DEREVERB;
    case CONFIG_KEY_BRIGHTNESS: return SETTING_BRIGHTNESS;
    case CONFIG_KEY_WIFI_PASSWORD: return SETTING_WIFI_PASSWORD;
    case CONFIG_KEY_DEVICE_NAME:   return SETTING_DEVICE_NAME;
    case CONFIG_KEY_WIFI_CHANNEL:    return SETTING_WIFI_CHANNEL;
    case CONFIG_KEY_WIFI_REG_DOMAIN: return SETTING_WIFI_REG_DOMAIN;
    default:                    return NULL;
    }
}

int config_set(uint16_t key, const void *value, size_t len)
{
    struct clip_context *ctx = clip_get_context();
    int ret = 0;

    /* Update in-memory config */
    switch (key) {
    case CONFIG_KEY_MODE:
        if (len == sizeof(uint8_t)) {
            ctx->config.mode = *(const uint8_t *)value;
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_NOISE:
        if (len == sizeof(uint8_t)) {
            ctx->config.noise_suppress = *(const uint8_t *)value;
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_DEREVERB:
        if (len == sizeof(bool)) {
            ctx->config.dereverb_enabled = *(const bool *)value;
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_BRIGHTNESS:
        if (len == sizeof(uint8_t)) {
            ctx->config.oled_brightness = *(const uint8_t *)value;
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_WIFI_PASSWORD:
        if (len <= 8) {
            strncpy(ctx->config.wifi_password, value, len);
            ctx->config.wifi_password[len] = '\0';
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_DEVICE_NAME:
        if (len <= 256) {
            strncpy(ctx->config.device_name, value, len);
            ctx->config.device_name[len] = '\0';
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_WIFI_CHANNEL:
        if (len == sizeof(uint8_t)) {
            ctx->config.wifi_channel = *(const uint8_t *)value;
        } else {
            ret = -EINVAL;
        }
        break;
    case CONFIG_KEY_WIFI_REG_DOMAIN:
        if (len == 2 && value) {
            memcpy(ctx->config.wifi_reg_domain, value, 2);
            ctx->config.wifi_reg_domain[2] = '\0';
        } else {
            ret = -EINVAL;
        }
        break;
    default:
        return -EINVAL;
    }

    if (ret) {
        return ret;
    }

    /* Write it after the reply */
    const char *setting = key_to_setting(key);
    if (setting) {
        return config_save_later(setting_index(setting), len);
    }

    return 0;
}

int config_get(uint16_t key, void *value, size_t len)
{
    struct clip_context *ctx = clip_get_context();

    switch (key) {
    case CONFIG_KEY_MODE:
        if (len == sizeof(uint8_t)) {
            *(uint8_t *)value = ctx->config.mode;
            return 0;
        }
        break;
    case CONFIG_KEY_NOISE:
        if (len == sizeof(uint8_t)) {
            *(uint8_t *)value = ctx->config.noise_suppress;
            return 0;
        }
        break;
    case CONFIG_KEY_DEREVERB:
        if (len == sizeof(bool)) {
            *(bool *)value = ctx->config.dereverb_enabled;
            return 0;
        }
        break;
    case CONFIG_KEY_BRIGHTNESS:
        if (len == sizeof(uint8_t)) {
            *(uint8_t *)value = ctx->config.oled_brightness;
            return 0;
        }
        break;
    case CONFIG_KEY_WIFI_PASSWORD:
        if (len >= 9) {
            strncpy(value, ctx->config.wifi_password, 9);
            return 0;
        }
        break;
    case CONFIG_KEY_DEVICE_NAME:
        if (len > 0) {
            char *dst = (char *)value;
            strncpy(dst, ctx->config.device_name, len);
            dst[len - 1] = '\0';
            return 0;
        }
        break;
    case CONFIG_KEY_WIFI_CHANNEL:
        if (len == sizeof(uint8_t)) {
            *(uint8_t *)value = ctx->config.wifi_channel;
            return 0;
        }
        break;
    case CONFIG_KEY_WIFI_REG_DOMAIN:
        if (len >= 3) {
            strncpy(value, ctx->config.wifi_reg_domain, 3);
            return 0;
        }
        break;
    default:
        return -EINVAL;
    }

    return -EINVAL;
}

int config_set_time(int64_t unix_time)
{
    struct clip_context *ctx = clip_get_context();

    /* Update in-memory time */
    time_t t = (time_t)unix_time;
    struct tm tm;
    gmtime_r(&t, &tm);

    ctx->time.year = tm.tm_year + 1900;
    ctx->time.month = tm.tm_mon + 1;
    ctx->time.day = tm.tm_mday;
    ctx->time.hour = tm.tm_hour;
    ctx->time.min = tm.tm_min;
    ctx->time.sec = tm.tm_sec;
    ctx->time.base_uptime_ms = k_uptime_get();
    ctx->time.valid = true;
    ctx->time.restored = false;   /* live sync */

    /* Written after the reply: the clock as it stands then */
    return config_save_later(CONFIG_DIRTY_TIME_BIT, CONFIG_DIRTY_WHOLE);
}

int config_get_time(int64_t *unix_time)
{
    struct clip_context *ctx = clip_get_context();

    if (!unix_time) {
        return -EINVAL;
    }

    if (!ctx->time.valid) {
        return -ENODATA;
    }

    /* Calculate current Unix time */
    int64_t elapsed_ms = k_uptime_get() - ctx->time.base_uptime_ms;
    int64_t elapsed_sec = elapsed_ms / 1000;

    /* Convert to Unix timestamp */
    struct tm tm = {
        .tm_year = ctx->time.year - 1900,
        .tm_mon = ctx->time.month - 1,
        .tm_mday = ctx->time.day,
        .tm_hour = ctx->time.hour,
        .tm_min = ctx->time.min,
        .tm_sec = ctx->time.sec,
    };
    *unix_time = (int64_t)mktime(&tm) + elapsed_sec;

    return 0;
}

/* Convenience functions for individual config items */
int config_set_time_ymd(uint16_t year, uint8_t month, uint8_t day,
                        uint8_t hour, uint8_t min, uint8_t sec)
{
    struct clip_context *ctx = clip_get_context();

    /* Convert to Unix timestamp */
    struct tm tm = {
        .tm_year = year - 1900,
        .tm_mon = month - 1,
        .tm_mday = day,
        .tm_hour = hour,
        .tm_min = min,
        .tm_sec = sec,
    };
    time_t unix_time = mktime(&tm);
    if (unix_time == -1) {
        return -EINVAL;
    }

    ctx->time.year = year;
    ctx->time.month = month;
    ctx->time.day = day;
    ctx->time.hour = hour;
    ctx->time.min = min;
    ctx->time.sec = sec;
    ctx->time.base_uptime_ms = k_uptime_get();
    ctx->time.valid = true;
    ctx->time.restored = false;   /* live sync */

    return config_save_later(CONFIG_DIRTY_TIME_BIT, CONFIG_DIRTY_WHOLE);
}

/* Rebuild the settings file system from the values already in RAM.
 *
 * The settings file accumulates unparseable lines over its life (pair/
 * unpair churn rewriting bond records, power cuts mid-write); past some
 * point every save becomes a full-file rewrite on the external flash —
 * seconds per save, which stretches shutdown past any sane budget (the
 * slow-poweroff / self-reboot field issue). Erasing the LittleFS
 * superblock pair forces a fresh format on the next mount; everything
 * the app owns is then re-saved from RAM.
 *
 * Callers: the AT+PAIR=reset path — unpair already clears bonds and
 * formats the SD card, so the user-visible cost of the rebuild is zero;
 * bonds would have been lost anyway, and the unsynced-audio flag
 * correctly resets to false (the card was just wiped). This is why the
 * heal lives at unpair and not at boot: it is invisible here.
 *
 * BLE bonds are NOT preserved (cleared by the caller before or by this
 * wipe). SN, config, time and the fuel-gauge state survive via RAM +
 * the re-saves below. */
int config_reformat_settings(void)
{
    const struct flash_area *fa;
    const struct device *flash_dev;
    int rc;

    /* Serialize the whole unmount/erase/remount/re-save against config
     * mutations (the owner reset gate is closed, but setters and the
     * delayed save work also take config_mu). */
    k_mutex_lock(&config_mu, K_FOREVER);
    rc = fs_unmount(&lfs_mnt);
    if (rc != 0 && rc != -EINVAL) {
        (void)0;
        k_mutex_unlock(&config_mu);
        return rc;
    }

    rc = flash_area_open(FIXED_PARTITION_ID(lfs_storage), &fa);
    if (rc != 0) {
        (void)0;
        (void)mount_littlefs();
        k_mutex_unlock(&config_mu);
        return rc;
    }
    flash_dev = flash_area_get_device(fa);
    if (!device_is_ready(flash_dev)) {
        (void)0;
        flash_area_close(fa);
        (void)mount_littlefs();
        k_mutex_unlock(&config_mu);
        return -ENODEV;
    }
    rc = flash_erase(flash_dev, fa->fa_off, 0x20000); /* superblock pair */
    flash_area_close(fa);
    if (rc != 0) {
        (void)0;
        (void)mount_littlefs();
        k_mutex_unlock(&config_mu);
        return rc;
    }

    rc = mount_littlefs();
    if (rc != 0) {
        k_mutex_unlock(&config_mu);
        return rc;
    }

    /* The settings file backend only creates its directory during
     * settings_backend_init() at boot (mkdir_for_file); recreate it. */
    rc = fs_mkdir("/lfs/settings");
    if (rc != 0 && rc != -EEXIST) {
        (void)0;
    }

    (void)0;

    /* Re-persist the reset transaction gate FIRST after the superblock
     * wipe: if power is cut before the marker/txn are rewritten, the
     * record is lost (documented residual window); writing it before any
     * other key minimizes it to the rebuild itself. */
    int err = 0;
    {
        struct clip_reset_txn txn;
        bool have_txn;

        k_mutex_lock(&owner_reset_mu, K_FOREVER);
        have_txn = g_reset_txn_valid;
        txn = g_reset_txn;
        k_mutex_unlock(&owner_reset_mu);
        if (have_txn) {
            uint8_t one = 1U;

            err = settings_save_one(SETTING_OWNER_RESET, &one, sizeof(one));
            if (err == 0) {
                err = settings_save_one(SETTING_RESET_TXN, &txn,
                                        sizeof(txn));
            }
            if (err == 0) {
                k_mutex_lock(&owner_reset_mu, K_FOREVER);
                g_owner_marker_saved = true;
                k_mutex_unlock(&owner_reset_mu);
            } else {
                (void)0;
            }
        }
    }
    int cr = config_save_locked();
    if (cr != 0) {
        err = err ? err : cr;
    }
    int64_t now;
    if (config_get_time(&now) == 0) {
        int tr = settings_save_one(SETTING_TIME_UNIX, &now, sizeof(now));
        if (tr != 0) {
            err = err ? err : tr;
        }
    }
    {
        struct clip_context *ctx = clip_get_context();
        struct clip_udp_record urec;

        /* Direct RAM read: config_mu is already held here. */
        if (ctx->config.udp_host[0] != '\0') {
            clip_udp_record_init(&urec, ctx->config.udp_host,
                                 ctx->config.udp_port,
                                 ctx->config.wifi_auto != 0U,
                                 ctx->config.udp_sync_token);
        } else {
            clip_udp_record_clear(&urec);
        }
        int ur = settings_save_one(SETTING_UDP_RECORD, &urec,
                                   sizeof(urec));
        if (ur != 0) {
            (void)0;
            err = err ? err : ur;
        } else {
            g_udp_record_present = true;
            g_udp_record_corrupt = false;
        }
    }
    if (g_serial_number[0] != '\0') {          /* sn/value (factory SN) */
        int sn_err = settings_save_one(SETTING_SN, g_serial_number,
                                       strlen(g_serial_number));
        if (sn_err != 0) {
            (void)0;
            err = err ? err : sn_err;
        }
    }
    k_mutex_unlock(&config_mu);
    if (err != 0) {
        (void)0;
    }
    return err;
}

void config_sync_time(void)
{
    struct clip_context *ctx = clip_get_context();

    if (!ctx->time.valid) {
        return;
    }

    int64_t unix_time;
    if (config_get_time(&unix_time) != 0) {
        return;
    }

    time_t t = (time_t)unix_time;
    struct tm tm;
    gmtime_r(&t, &tm);

    ctx->time.year = tm.tm_year + 1900;
    ctx->time.month = tm.tm_mon + 1;
    ctx->time.day = tm.tm_mday;
    ctx->time.hour = tm.tm_hour;
    ctx->time.min = tm.tm_min;
    ctx->time.sec = tm.tm_sec;
    ctx->time.base_uptime_ms = k_uptime_get();

    settings_save_one(SETTING_TIME_UNIX, &unix_time, sizeof(unix_time));
}

const char *config_get_sn(void)
{
    return g_serial_number;
}

bool config_sn_is_set(void)
{
    return g_serial_number[0] != '\0';
}

/* At least one raw SN copy (internal A/B or sn.bin) must be readable and
 * match @p sn (all copies when sn is empty). Destructive reset paths call
 * ensure_backup() before/after the wipe so a missing backup is rewritten
 * from RAM instead of being silently lost. */
bool config_sn_backup_matches(const char *sn)
{
    struct clip_sn_record rec_a, rec_b;
    const char *want = (sn != NULL && sn[0] != '\0') ? sn : g_serial_number;

    if (want == NULL || want[0] == '\0') {
        /* An unprogrammed (empty) SN is a valid state to keep across a
         * reset: there is nothing to preserve and no backup is required. */
        return true;
    }
    /* The independent fixed-section A/B pair is authoritative. The /lfs
     * sn.bin mirror lives in the same LittleFS volume as the settings file
     * (which PAIR=reset rebuilds), so it alone does NOT prove preservation. */
    if (sn_read_slot(&rec_a, SN_SLOT_OFF_A) == 0 &&
        strcmp(rec_a.sn, want) == 0) {
        return true;
    }
    if (sn_read_slot(&rec_b, SN_SLOT_OFF_B) == 0 &&
        strcmp(rec_b.sn, want) == 0) {
        return true;
    }
    return false;
}

int config_sn_ensure_backup(const char *sn)
{
    const char *want = (sn != NULL && sn[0] != '\0') ? sn : g_serial_number;

    if (want == NULL || want[0] == '\0') {
        /* Factory-fresh unit without an SN: keep it unprogrammed. */
        return 0;
    }
    if (config_sn_backup_matches(want)) {
        return 0;
    }
    int rc = sn_ab_write(want, strlen(want));

    if (config_sn_backup_matches(want)) {
        return 0;
    }
    return rc != 0 ? rc : -EIO;
}

/* Charset/length validation shared by both SN writers (single source:
 * clip_sn.h, enforced identically by the factory tool). */
static int sn_validate(const char *sn)
{
    return clip_sn_validate(sn) != 0 ? -EINVAL : 0;
}

static int sn_write(const char *sn, bool allow_overwrite)
{
    int ret = sn_validate(sn);
    if (ret != 0) {
        return ret;
    }

    /* Write-once unless the caller verified the rewrite proof. Validation
     * happens BEFORE this check and before settings_save_one(), so a bad
     * new value can never destroy an existing SN. */
    if (!allow_overwrite && config_sn_is_set()) {
        return -EALREADY;
    }

    size_t len = strlen(sn);
    ret = sn_ab_write(sn, len);
    int ret_s = settings_save_one(SETTING_SN, sn, len);
    if (ret == 0) {
        memcpy(g_serial_number, sn, len + 1);
        if (ret_s != 0) {
            LOG_WRN("SN settings mirror failed: %d", ret_s);
        }
        return 0;
    }
    /* Raw copies both failed — fall back to the settings-only write of
     * the original implementation. */
    if (ret_s == 0) {
        memcpy(g_serial_number, sn, len + 1);
        LOG_WRN("SN raw backup failed (%d), settings only", ret);
        return 0;
    }
    return ret;
}

int config_set_sn(const char *sn)
{
    return sn_write(sn, false);
}

int config_set_sn_force(const char *sn)
{
    return sn_write(sn, true);
}

int config_clear_sn(void)
{
    const struct device *dev = sn_flash_dev();
    int ret = settings_delete(SETTING_SN);

    /* Also invalidate the fixed-section pair and the sn.bin mirror. */
    if (dev != NULL) {
        (void)flash_erase(dev, SN_SECTOR_ADDR, 0x1000);
    }
    (void)fs_unlink(SN_FILE_PATH);
    g_sn_seq = 0;
    if (ret == 0) {
        g_serial_number[0] = '\0';
    }
    return ret;
}

int config_set_mode(enum recording_mode mode)
{
    return config_set(CONFIG_KEY_MODE, &mode, sizeof(mode));
}

int config_set_noise_suppress(uint8_t noise)
{
    return config_set(CONFIG_KEY_NOISE, &noise, sizeof(noise));
}


int config_set_dereverb_enabled(bool enabled)
{
    return config_set(CONFIG_KEY_DEREVERB, &enabled, sizeof(enabled));
}

int config_set_oled_brightness(uint8_t brightness)
{
    return config_set(CONFIG_KEY_BRIGHTNESS, &brightness, sizeof(brightness));
}

/* ========================================================================== */
/* WiFi Password Management                                                     */
/* ========================================================================== */

/* Character set: alphanumeric, excluding easily confused 0/O/l/1/I */
static const char password_chars[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
#define PASSWORD_CHAR_COUNT (sizeof(password_chars) - 1)

static int config_generate_wifi_password_locked(void)
{
    struct clip_context *ctx = clip_get_context();
    uint8_t rand_bytes[8];
    char pw[9];
    int err;

    err = sys_csrand_get(rand_bytes, sizeof(rand_bytes));
    if (err != 0) {
        vol_wipe(rand_bytes, sizeof(rand_bytes));
        (void)0;
        return -EIO;
    }
    for (int i = 0; i < 8; i++) {
        pw[i] = password_chars[rand_bytes[i] % PASSWORD_CHAR_COUNT];
    }
    pw[8] = '\0';
    vol_wipe(rand_bytes, sizeof(rand_bytes));

    err = settings_save_one(SETTING_WIFI_PASSWORD, (const uint8_t *)pw, 9);
    if (err) {
        vol_wipe(pw, sizeof(pw));
        return err;
    }
    memcpy(ctx->config.wifi_password, pw, sizeof(pw));
    vol_wipe(pw, sizeof(pw));

    /* Do NOT log the password itself: debug builds mirror logs to the SD
     * card and the UART console, and the AP credential must not persist
     * there (CRA / EN 18031 finding). */
    LOG_DBG("WiFi password generated");
    return 0;
}

int config_generate_wifi_password(void)
{
    int err;

    k_mutex_lock(&config_mu, K_FOREVER);
    err = config_generate_wifi_password_locked();
    k_mutex_unlock(&config_mu);
    return err;
}

int config_set_wifi_password(const char *password)
{
    return config_set(CONFIG_KEY_WIFI_PASSWORD, password, strlen(password));
}

const char *config_get_wifi_password(void)
{
    struct clip_context *ctx = clip_get_context();

    if (ctx->config.wifi_password[0] == '\0') {
        /* Never fall back to a fixed universal password ("12345678" was
         * a public default credential — CRA / EN 18031 finding): a
         * missing password means first boot after settings loss; fill a
         * fresh per-device one from the cryptographic RNG. */
        for (int i = 0; i < 3 && ctx->config.wifi_password[0] == '\0'; i++) {
            if (config_generate_wifi_password() == 0) {
                break;
            }
        }
        if (ctx->config.wifi_password[0] == '\0') {
            (void)0;
        }
    }

    return ctx->config.wifi_password;
}

int config_set_device_name(const char *name)
{
    return config_set(CONFIG_KEY_DEVICE_NAME, name, strlen(name));
}

const char *config_get_device_name(void)
{
    struct clip_context *ctx = clip_get_context();

    if (ctx->config.device_name[0] == '\0') {
        return "";
    }

    return ctx->config.device_name;
}

int config_set_wifi_channel(uint8_t channel)
{
    return config_set(CONFIG_KEY_WIFI_CHANNEL, &channel, sizeof(channel));
}

uint8_t config_get_wifi_channel(void)
{
    struct clip_context *ctx = clip_get_context();
    return ctx->config.wifi_channel;
}

int config_set_wifi_reg_domain(const char *reg_domain)
{
    return config_set(CONFIG_KEY_WIFI_REG_DOMAIN, reg_domain, 2);
}

const char *config_get_wifi_reg_domain(void)
{
    struct clip_context *ctx = clip_get_context();
    return ctx->config.wifi_reg_domain;
}

/* ---- New-owner handoff gate + persistent reset transactions ----------- */

static int reset_txn_begin_locked(uint8_t op, uint32_t *gen_out)
{
    struct clip_reset_txn txn;
    uint32_t gen;

    if (!clip_reset_txn_op_valid(op)) {
        return -EINVAL;
    }
    gen = ++g_reset_txn_gen_seq;
    if (gen == 0U) {
        gen = ++g_reset_txn_gen_seq;
    }
    clip_reset_txn_init(&txn, op, gen, CLIP_RESET_PHASE_PREPARED);
    int rc = reset_txn_persist_locked(&txn);

    if (rc != 0) {
        (void)0;
        return rc;
    }
    g_reset_txn = txn;
    g_reset_txn_valid = true;
    g_reset_txn_corrupt = false;
    g_reset_txn_quarantine = false;
    owner_reset_state_begin(&g_owner_reset);
    if (gen_out != NULL) {
        *gen_out = gen;
    }
    return 0;
}

static int owner_reset_ensure_marker(void)
{
    bool saved;
    int err;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    saved = g_owner_marker_saved;
    k_mutex_unlock(&owner_reset_mu);
    if (saved) {
        return 0;
    }
    uint8_t one = 1U;

    err = settings_save_one(SETTING_OWNER_RESET, &one, sizeof(one));
    if (err) {
        (void)0;
        return err;
    }
    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    g_owner_marker_saved = true;
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

int config_reset_txn_begin(uint8_t op, uint32_t *gen_out)
{
    int rc;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (g_reset_txn_valid) {
        k_mutex_unlock(&owner_reset_mu);
        return -EBUSY;
    }
    rc = reset_txn_begin_locked(op, gen_out);
    k_mutex_unlock(&owner_reset_mu);
    if (rc == 0) {
        /* The txn record is authoritative; the marker is belt-and-braces.
         * A marker write failure is logged but does not disarm the gate. */
        if (owner_reset_ensure_marker() != 0) {
            (void)0;
        }
    }
    return rc;
}

int config_owner_reset_prearm_gen(uint32_t *gen_out)
{
    int rc = 0;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (g_reset_txn_quarantine) {
        k_mutex_unlock(&owner_reset_mu);
        return -EBUSY;
    }
    if (g_reset_txn_valid) {
        if (g_reset_txn.op != CLIP_RESET_OWNER) {
            k_mutex_unlock(&owner_reset_mu);
            return -EBUSY;
        }
        if (gen_out != NULL) {
            *gen_out = g_reset_txn.gen;
        }
        owner_reset_state_begin(&g_owner_reset);
        k_mutex_unlock(&owner_reset_mu);
        return 0;
    }
    rc = reset_txn_begin_locked(CLIP_RESET_OWNER, gen_out);
    k_mutex_unlock(&owner_reset_mu);
    if (rc == 0 && owner_reset_ensure_marker() != 0) {
        (void)0;
    }
    return rc == 0 ? 0 : -EIO;
}

int config_owner_reset_prearm(void)
{
    return config_owner_reset_prearm_gen(NULL);
}

int config_owner_reset_begin_gen(uint32_t *gen_out)
{
    int rc = 0;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (g_reset_txn_quarantine) {
        k_mutex_unlock(&owner_reset_mu);
        return -EBUSY;
    }
    if (g_reset_txn_valid) {
        if (g_reset_txn.op != CLIP_RESET_OWNER) {
            k_mutex_unlock(&owner_reset_mu);
            return -EBUSY;
        }
        owner_reset_state_begin(&g_owner_reset);
        if (gen_out != NULL) {
            *gen_out = g_reset_txn.gen;
        }
        k_mutex_unlock(&owner_reset_mu);
        return 0;
    }
    rc = reset_txn_begin_locked(CLIP_RESET_OWNER, gen_out);
    k_mutex_unlock(&owner_reset_mu);
    if (rc == 0 && owner_reset_ensure_marker() != 0) {
        (void)0;
    }
    return rc == 0 ? 0 : -EIO;
}

int config_owner_reset_begin(void)
{
    return config_owner_reset_begin_gen(NULL);
}

int config_owner_reset_persist_marker(void)
{
    int rc = 0;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (g_reset_txn_quarantine) {
        k_mutex_unlock(&owner_reset_mu);
        return -EBUSY;
    }
    if (g_reset_txn_valid) {
        if (g_reset_txn.op != CLIP_RESET_OWNER) {
            k_mutex_unlock(&owner_reset_mu);
            return -EBUSY;
        }
        owner_reset_state_begin(&g_owner_reset);
    } else {
        rc = reset_txn_begin_locked(CLIP_RESET_OWNER, NULL);
    }
    k_mutex_unlock(&owner_reset_mu);
    if (rc != 0) {
        return rc;
    }
    return owner_reset_ensure_marker();
}

int config_reset_txn_advance(uint32_t gen, uint8_t op, uint8_t phase)
{
    struct clip_reset_txn txn;
    int rc;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (!g_reset_txn_valid ||
        !clip_reset_txn_owned_by(&g_reset_txn, op, gen)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    if (g_reset_txn.phase == phase) {
        k_mutex_unlock(&owner_reset_mu);
        return 0;
    }
    txn = g_reset_txn;
    if (!clip_reset_txn_advance(&txn, phase)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    rc = reset_txn_persist_locked(&txn);
    if (rc == 0) {
        g_reset_txn = txn;
    }
    k_mutex_unlock(&owner_reset_mu);
    return rc;
}

int config_reset_txn_set_sd_no_card(uint32_t gen, uint8_t op, bool no_card)
{
    struct clip_reset_txn txn;
    int rc;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (!g_reset_txn_valid ||
        !clip_reset_txn_owned_by(&g_reset_txn, op, gen)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    txn = g_reset_txn;
    clip_reset_txn_set_sd_no_card(&txn, no_card);
    rc = reset_txn_persist_locked(&txn);
    if (rc == 0) {
        g_reset_txn = txn;
    }
    k_mutex_unlock(&owner_reset_mu);
    return rc;
}

int config_reset_txn_set_sd_media(uint32_t gen, uint8_t op, uint8_t media,
                                  uint32_t fingerprint)
{
    struct clip_reset_txn txn;
    int rc;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (!g_reset_txn_valid ||
        !clip_reset_txn_owned_by(&g_reset_txn, op, gen)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    if (g_reset_txn.phase >= CLIP_RESET_PHASE_SD) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    txn = g_reset_txn;
    if (!clip_reset_txn_set_sd_media(&txn, media, fingerprint)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    rc = reset_txn_persist_locked(&txn);
    if (rc == 0) {
        g_reset_txn = txn;
    }
    k_mutex_unlock(&owner_reset_mu);
    return rc;
}

int config_reset_txn_sd_reauthorize(uint32_t gen, uint8_t op)
{
    return config_reset_txn_set_sd_media(gen, op,
                                         CLIP_RESET_SD_MEDIA_REAUTH, 0U);
}

bool config_reset_txn_is_quarantined(void)
{
    bool q;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    q = g_reset_txn_quarantine;
    k_mutex_unlock(&owner_reset_mu);
    return q;
}

int config_reset_txn_finish(uint32_t gen, uint8_t op)
{
    int err;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (!g_reset_txn_valid ||
        !clip_reset_txn_owned_by(&g_reset_txn, op, gen)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    if (!clip_reset_txn_can_finish(&g_reset_txn)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    /* Delete the marker first: a power cut between the deletes leaves the
     * txn record, so the boot resumes the same operation idempotently. */
    err = settings_delete(SETTING_OWNER_RESET);
    if (err == -ENOENT) {
        err = 0;
    }
    if (err == 0) {
        err = settings_delete(SETTING_RESET_TXN);
        if (err == -ENOENT) {
            err = 0;
        }
    }
    if (err != 0) {
        (void)0;
        k_mutex_unlock(&owner_reset_mu);
        return err;
    }
    g_owner_marker_saved = false;
    g_reset_txn_valid = false;
    memset(&g_reset_txn, 0, sizeof(g_reset_txn));
    owner_reset_mark_clear_done(&g_owner_reset);
    owner_reset_mark_regen_done(&g_owner_reset);
    owner_reset_marker_cleared(&g_owner_reset);
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

int config_reset_txn_disarm(uint32_t gen, uint8_t op)
{
    int err;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    if (!g_reset_txn_valid ||
        !clip_reset_txn_owned_by(&g_reset_txn, op, gen) ||
        !clip_reset_txn_can_disarm(&g_reset_txn)) {
        k_mutex_unlock(&owner_reset_mu);
        return -EINVAL;
    }
    err = settings_delete(SETTING_OWNER_RESET);
    if (err == -ENOENT) {
        err = 0;
    }
    if (err == 0) {
        err = settings_delete(SETTING_RESET_TXN);
        if (err == -ENOENT) {
            err = 0;
        }
    }
    if (err != 0) {
        (void)0;
        k_mutex_unlock(&owner_reset_mu);
        return err;
    }
    g_owner_marker_saved = false;
    g_reset_txn_valid = false;
    memset(&g_reset_txn, 0, sizeof(g_reset_txn));
    owner_reset_state_disarm(&g_owner_reset, true);
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

bool config_reset_txn_get(struct clip_reset_txn *out)
{
    bool valid;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    valid = g_reset_txn_valid;
    if (valid && out != NULL) {
        *out = g_reset_txn;
    }
    k_mutex_unlock(&owner_reset_mu);
    return valid;
}

bool config_reset_txn_owned(uint8_t op, uint32_t gen)
{
    bool ok;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    ok = g_reset_txn_valid &&
         clip_reset_txn_owned_by(&g_reset_txn, op, gen);
    k_mutex_unlock(&owner_reset_mu);
    return ok;
}

int config_owner_reset_finish(void)
{
    uint32_t gen = 0U;
    bool have = false;
    bool foreign = false;
    bool quarantined = false;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    quarantined = g_reset_txn_quarantine;
    if (g_reset_txn_valid) {
        gen = g_reset_txn.gen;
        have = (g_reset_txn.op == CLIP_RESET_OWNER);
        foreign = !have;
    }
    k_mutex_unlock(&owner_reset_mu);
    if (quarantined) {
        return -EBUSY;
    }
    if (foreign) {
        /* An active PAIR/FACTORY transaction owns the gate: the owner
         * handoff must never delete its marker or end it. */
        return -EBUSY;
    }
    if (have) {
        return config_reset_txn_finish(gen, CLIP_RESET_OWNER);
    }
    int err = settings_delete(SETTING_OWNER_RESET);

    if (err == -ENOENT) {
        err = 0;
    }
    if (err) {
        return err;
    }
    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    g_owner_marker_saved = false;
    owner_reset_mark_clear_done(&g_owner_reset);
    owner_reset_mark_regen_done(&g_owner_reset);
    owner_reset_marker_cleared(&g_owner_reset);
    g_reset_txn_valid = false;
    memset(&g_reset_txn, 0, sizeof(g_reset_txn));
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

int config_owner_reset_rewrite_marker(void)
{
    uint8_t one = 1U;
    int err;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    bool quarantined = g_reset_txn_quarantine;

    k_mutex_unlock(&owner_reset_mu);
    if (quarantined) {
        return -EBUSY;
    }
    err = settings_save_one(SETTING_OWNER_RESET, &one, sizeof(one));
    if (err) {
        (void)0;
        return err;
    }
    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    g_owner_marker_saved = true;
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

int config_owner_reset_disarm(void)
{
    uint32_t gen = 0U;
    bool have = false;
    bool foreign = false;
    bool quarantined = false;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    quarantined = g_reset_txn_quarantine;
    if (g_reset_txn_valid) {
        gen = g_reset_txn.gen;
        have = (g_reset_txn.op == CLIP_RESET_OWNER);
        foreign = !have;
    }
    k_mutex_unlock(&owner_reset_mu);
    if (quarantined || foreign) {
        return -EBUSY;
    }
    if (have) {
        return config_reset_txn_disarm(gen, CLIP_RESET_OWNER);
    }
    int err = settings_delete(SETTING_OWNER_RESET);

    if (err == -ENOENT) {
        err = 0;
    }
    if (err) {
        return err;
    }
    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    g_owner_marker_saved = false;
    owner_reset_state_disarm(&g_owner_reset, true);
    k_mutex_unlock(&owner_reset_mu);
    return 0;
}

bool config_owner_reset_active(void)
{
    bool active;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    active = g_reset_txn_valid || g_owner_reset.ram_pending ||
             g_owner_reset.persist_marker;
    k_mutex_unlock(&owner_reset_mu);
    return active;
}

bool config_owner_reset_pending(void)
{
    bool pending;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    pending = g_reset_txn_valid || !owner_reset_wifi_allowed(&g_owner_reset);
    k_mutex_unlock(&owner_reset_mu);
    return pending;
}

bool config_owner_reset_query_allowed(void)
{
    bool allowed;

    k_mutex_lock(&owner_reset_mu, K_FOREVER);
    allowed = !g_reset_txn_valid && owner_reset_query_allowed(&g_owner_reset);
    k_mutex_unlock(&owner_reset_mu);
    return allowed;
}

uint32_t config_udp_cfg_generation(void)
{
    return (uint32_t)atomic_get(&g_udp_cfg_gen);
}
