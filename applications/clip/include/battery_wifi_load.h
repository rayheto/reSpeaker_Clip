/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C estimate of nRF7002 current the NPM1300 IBAT sense cannot see.
 *
 * The nRF7002 main VDD (BUCKVBAT) taps VBAT upstream of the NPM1300, so
 * the radio current never passes through the PMIC's IBAT sense resistor.
 * This helper maps the active radio state to the calibrated unseen load
 * (in mA) so battery.c can fold it into the current fed to the fuel gauge.
 */

#ifndef CLIP_BATTERY_WIFI_LOAD_H
#define CLIP_BATTERY_WIFI_LOAD_H

#include <stdbool.h>

/* Calibrated defaults (Kconfig mirrors these in applications/clip/Kconfig;
 * CLIP_BATTERY_WIFI_STA_LOAD_MA=50 is the new STA tier from the PLAN). */
#define CLIP_BATTERY_WIFI_AP_IDLE_MA_DEFAULT  59
#define CLIP_BATTERY_WIFI_STA_IDLE_MA_DEFAULT 50
#define CLIP_BATTERY_WIFI_TX_MA_DEFAULT       99

struct battery_wifi_load_config {
    bool compensation_enabled;
    int ap_idle_ma;
    int tx_ma;
    int sta_idle_ma;
};

struct battery_wifi_load_inputs {
    bool ap_running;      /* AP serving (wifi_ap_is_running) */
    bool sta_active;      /* STA pending/connecting/connected/stopping */
    bool transfer_active; /* active file transfer (UDP or BLE) */
};

/* Select the unseen WiFi load for the current radio state.
 *
 * Precedence: AP serving > STA active > off. An active transfer uses the
 * shared TX tier in either radio mode (same nRF7002 TX draw). When load
 * compensation is disabled the estimate is always zero.
 */
static inline int battery_wifi_load_ma(const struct battery_wifi_load_config *cfg,
                                       const struct battery_wifi_load_inputs *in)
{
    if (cfg == NULL || in == NULL || !cfg->compensation_enabled) {
        return 0;
    }
    if (in->ap_running) {
        return in->transfer_active ? cfg->tx_ma : cfg->ap_idle_ma;
    }
    if (in->sta_active) {
        return in->transfer_active ? cfg->tx_ma : cfg->sta_idle_ma;
    }
    return 0;
}

#endif /* CLIP_BATTERY_WIFI_LOAD_H */