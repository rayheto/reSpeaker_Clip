/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure classification of disk-layer results for storage_probe_media():
 * probe never mounts a filesystem, so an unformatted/unknown-FS card is
 * still PRESENT; only DISK_STATUS_NOMEDIA / -ENODEV from disk_access_init
 * proves the slot empty.
 */

#ifndef STORAGE_PROBE_POLICY_H
#define STORAGE_PROBE_POLICY_H

#include <stdint.h>
#include <errno.h>

/* Mirrors Zephyr's DISK_STATUS_NOMEDIA (zephyr/drivers/disk.h): kept local so
 * the policy compiles in host tests without the Zephyr tree. storage.c has a
 * BUILD_ASSERT tying it to the real value. */
#define STORAGE_PROBE_DISK_STATUS_NOMEDIA 0x02

enum storage_probe_init_result {
    STORAGE_PROBE_INIT_READY = 0, /* initialised (or already: -ENOTSUP) */
    STORAGE_PROBE_INIT_ABSENT,    /* DISK_STATUS_NOMEDIA / -ENODEV */
    STORAGE_PROBE_INIT_ERROR,     /* timeout/EIO/other: not "no card" */
};

enum storage_probe_init_result storage_probe_classify_init(int rc);
/* Normalize a non-zero disk error to a negative errno (positive status -> -EIO). */
int storage_probe_normalize_error(int rc);

#endif /* STORAGE_PROBE_POLICY_H */
