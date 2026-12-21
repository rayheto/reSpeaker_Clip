/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "storage_probe_policy.h"

enum storage_probe_init_result storage_probe_classify_init(int rc)
{
    if (rc == 0 || rc == -ENOTSUP) {
        return STORAGE_PROBE_INIT_READY;
    }
    if (rc == STORAGE_PROBE_DISK_STATUS_NOMEDIA || rc == -ENODEV) {
        return STORAGE_PROBE_INIT_ABSENT;
    }
    return STORAGE_PROBE_INIT_ERROR;
}

int storage_probe_normalize_error(int rc)
{
    return rc < 0 ? rc : -EIO;
}
