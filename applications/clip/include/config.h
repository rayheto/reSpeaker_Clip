/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CLIP_CONFIG_H
#define CLIP_CONFIG_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "clip.h"
#include "reset_txn_policy.h"

struct k_work_q;

/* Configuration keys */
#define CONFIG_KEY_MODE          0x03
#define CONFIG_KEY_NOISE         0x04
#define CONFIG_KEY_DEREVERB      0x09
#define CONFIG_KEY_BRIGHTNESS    0x0A
#define CONFIG_KEY_WIFI_PASSWORD 0x0B
#define CONFIG_KEY_DEVICE_NAME   0x0C
#define CONFIG_KEY_WIFI_CHANNEL  0x0D
#define CONFIG_KEY_WIFI_REG_DOMAIN 0x0E


/**
 * @brief Initialize configuration system
 *
 * @return 0 on success, negative error code on failure
 */
int config_init(void);

/**
 * @brief Load configuration from storage
 *
 * @return 0 on success, negative error code on failure
 */
int config_load(void);

/**
 * @brief Save configuration to storage
 *
 * @return 0 on success, negative error code on failure
 */
int config_save(void);

/**
 * @brief Reset configuration to factory defaults
 *
 * @return 0 on success, negative error code on failure
 */
int config_factory_reset(void);

/**
 * @brief Set configuration value
 *
 * @param key   Configuration key
 * @param value Pointer to value
 * @param len   Length of value
 * @return 0 on success, negative error code on failure
 */
int config_set(uint16_t key, const void *value, size_t len);

/**
 * @brief Get configuration value
 *
 * @param key    Configuration key
 * @param value  Output buffer
 * @param len    Length of buffer
 * @return 0 on success, negative error code on failure
 */
int config_get(uint16_t key, void *value, size_t len);

/**
 * @brief Save Unix timestamp to storage
 *
 * @param unix_time Unix timestamp
 * @return 0 on success, negative error code on failure
 */
int config_set_time(int64_t unix_time);

/**
 * @brief Get Unix timestamp from storage
 *
 * @param unix_time Output buffer for Unix timestamp
 * @return 0 on success, negative error code if time not set
 */
int config_get_time(int64_t *unix_time);

/**
 * @brief Set time values (YMDHMS)
 *
 * @param year Year
 * @param month Month (1-12)
 * @param day Day (1-31)
 * @param hour Hour (0-23)
 * @param min Minute (0-59)
 * @param sec Second (0-59)
 * @return 0 on success, negative error code on failure
 */
int config_set_time_ymd(uint16_t year, uint8_t month, uint8_t day,
                        uint8_t hour, uint8_t min, uint8_t sec);

/**
 * @brief Sync time baseline using current compensated time
 *
 * Recalculates current time from uptime compensation, then writes
 * it back as the new baseline. Call periodically (e.g. on recording
 * stop) to prevent long-term drift in the uptime-based clock.
 */
void config_sync_time(void);

/* Write the settings a setter has asked for but not written yet (they are
 * written shortly after the reply). Call before a reboot or a power-off. */
void config_flush(void);

/**
 * @brief Product serial number (factory-written, write-once)
 *
 * Stored in the "sn" settings subtree — survives AT+FACTORY (which only
 * resets the config keys) and app reflash (external flash). Charset
 * [A-Za-z0-9._-], max 32 chars.
 */
/** @brief Get the SN ("" when unset) */
const char *config_get_sn(void);

/** @brief True when an SN has been written */
bool config_sn_is_set(void);

/**
 * @brief Write the SN (first write only)
 *
 * @return 0 on success, -EINVAL bad charset/length, -EALREADY already set
 */
int config_set_sn(const char *sn);

/**
 * @brief Write the SN, overwriting an existing value (validated first)
 *
 * Used by the AT+SN rewrite path after the MAC proof has been verified.
 * The new value is validated BEFORE the settings store is touched, so a
 * rejected value leaves the old SN intact.
 *
 * @return 0 on success, -EINVAL bad charset/length, negative on flash error
 */
int config_set_sn_force(const char *sn);

/**
 * @brief Clear the SN (factory rework; AT+SN rewrite uses set_force instead)
 *
 * @return 0 on success, negative error code on failure
 */
int config_clear_sn(void);

/**
 * @brief Rebuild the settings file system from in-RAM values
 *
 * Erases the LittleFS superblock pair (fresh format on remount) and
 * re-saves config, time and the SN. BLE bonds are lost — call from the
 * AT+PAIR=reset path, where bonds die anyway and the SD card is wiped
 * (which also makes resetting the unsynced flag correct). The fuel-gauge
 * state should be re-persisted by the caller (battery_save_fg_state)
 * after this returns.
 *
 * @return 0 on success; on failure the mount is restored and the old
 *         (possibly degraded) file keeps working.
 */
int config_reformat_settings(void);

/**
 * @brief Set recording mode
 *
 * @param mode Recording mode
 * @return 0 on success, negative error code on failure
 */
int config_set_mode(enum recording_mode mode);

/**
 * @brief Set noise suppression level
 *
 * @param noise Noise suppression in dB
 * @return 0 on success, negative error code on failure
 */
int config_set_noise_suppress(uint8_t noise);

/**
 * @brief Set auto-delete days
 *
 * @param days Days (0-30) or -1 for off
 * @return 0 on success, negative error code on failure
 */

/**
 * @brief Set dereverb enabled
 *
 * @param enabled true to enable, false to disable
 * @return 0 on success, negative error code on failure
 */
int config_set_dereverb_enabled(bool enabled);

/**
 * @brief Set OLED brightness
 *
 * @param brightness Brightness (0-255)
 * @return 0 on success, negative error code on failure
 */
int config_set_oled_brightness(uint8_t brightness);

/**
 * @brief Generate a random WiFi AP password and save to config
 *
 * Generates 8-char alphanumeric password (excluding 0/O/l/1/I).
 *
 * @return 0 on success, negative error code on failure
 */
int config_generate_wifi_password(void);

/**
 * @brief Set WiFi AP password
 *
 * @param password Password string (up to 8 chars)
 * @return 0 on success, negative error code on failure
 */
int config_set_wifi_password(const char *password);

/**
 * @brief Get WiFi AP password
 *
 * @return Password string; a per-device random one is generated (and
 *         persisted) on the first call after it was never set
 */
const char *config_get_wifi_password(void);

/**
 * @brief Set device name
 *
 * @param name Device name string (1-32 chars, printable UTF-8)
 * @return 0 on success, negative error code on failure
 */
int config_set_device_name(const char *name);

/**
 * @brief Get device name
 *
 * @return Device name string, or empty string if not set
 */
const char *config_get_device_name(void);

/**
 * @brief Set WiFi AP channel
 *
 * @param channel Channel number (5GHz: 36-165)
 * @return 0 on success, negative error code on failure
 */
int config_set_wifi_channel(uint8_t channel);

/**
 * @brief Get WiFi AP channel
 *
 * @return Channel number
 */
uint8_t config_get_wifi_channel(void);

/**
 * @brief Set WiFi regulatory domain
 *
 * @param reg_domain 2-letter country code
 * @return 0 on success, negative error code on failure
 */
int config_set_wifi_reg_domain(const char *reg_domain);

/**
 * @brief Get WiFi regulatory domain
 *
 * @return 2-letter country code string
 */
const char *config_get_wifi_reg_domain(void);

/* STA-mode (router) credentials, persisted in settings. */
const char *config_get_wifi_sta_ssid(void);
const char *config_get_wifi_sta_psk(void);
int config_set_wifi_sta_creds(const char *ssid, const char *psk);

/* "Sync server": where the device announces itself when WiFi comes up
 * (see AT+UDP). Empty host = no server configured. */
const char *config_get_udp_host(void);
uint16_t config_get_udp_port(void);
const char *config_get_udp_sync_token(void);
int config_set_udp_sync_token(const char *token);

/* Consistent snapshot of target + port + auto + sync token (all four are
 * one persisted record now, so a reader never sees a new address with an old
 * token). */
struct clip_udp_config_snapshot {
    char host[16];
    uint16_t port;
    bool auto_join;
    char token[17];
};
void config_get_udp_snapshot(struct clip_udp_config_snapshot *out);
/* Atomic snapshot + authorization generation under the same config lock. */
void config_get_udp_snapshot_gen(struct clip_udp_config_snapshot *out,
                                 uint32_t *gen_out);

/* Commit a complete UDP sync-server configuration atomically:
 *  - first writes a blank tombstone when replacing an existing record, then
 *    the new record (power loss in between loads the disabled tombstone);
 *  - any write failure leaves the RAM configuration disabled (fail closed)
 *    and returns the error. */
int config_set_udp_record(const char *host, uint16_t port, bool auto_on,
                          const char *token);
/* Disable the sync server: persists a blank record (target/port/auto/token
 * all zero) and clears RAM; returns the write error (RAM stays disabled). */
int config_clear_udp_record(void);

/* Unattended sync: join the router automatically when there is something
 * to upload and a server is configured. */
bool config_get_wifi_auto(void);
int config_set_udp_target(const char *host, uint16_t port);
int config_set_wifi_auto(bool on);

/* True while any owner-reset transaction (pair reset, factory reset, new
 * BLE owner handoff) is active; setters must reject writes and readers
 * must fail closed. */
bool config_owner_reset_active(void);

/* Erase credentials synchronously and safely against the delayed-save work.
 * config_clear_wifi_sta(): STA SSID/PSK + unattended auto (AT+WSTA=clear).
 * config_clear_owner_credentials(): STA + UDP target + auto + sync token and a
 * fresh random AP password (PAIR=reset, FACTORY, new BLE owner). */
int config_clear_wifi_sta(void);
int config_clear_owner_credentials(void);

/* New-owner handoff gate + crash-recoverable reset transactions
 * (see owner_reset_policy.h and reset_txn_policy.h). */
int config_owner_reset_prearm(void);
int config_owner_reset_prearm_gen(uint32_t *gen_out);
int config_owner_reset_persist_marker(void);
int config_owner_reset_begin(void);
int config_owner_reset_begin_gen(uint32_t *gen_out);
int config_owner_reset_finish(void);
int config_owner_reset_rewrite_marker(void);
int config_owner_reset_disarm(void);
bool config_owner_reset_pending(void);
bool config_owner_reset_query_allowed(void);

/* Transaction-identity checked reset operations: only the holder of
 * (op, gen) may advance, finish or disarm, and disarming is only allowed
 * before any destructive step started (phase PREPARED). */
int config_reset_txn_begin(uint8_t op, uint32_t *gen_out);
int config_reset_txn_advance(uint32_t gen, uint8_t op, uint8_t phase);
int config_reset_txn_set_sd_no_card(uint32_t gen, uint8_t op, bool no_card);
int config_reset_txn_set_sd_media(uint32_t gen, uint8_t op, uint8_t media,
                                  uint32_t fingerprint);
int config_reset_txn_sd_reauthorize(uint32_t gen, uint8_t op);
bool config_reset_txn_is_quarantined(void);
int config_reset_txn_finish(uint32_t gen, uint8_t op);
int config_reset_txn_disarm(uint32_t gen, uint8_t op);
bool config_reset_txn_get(struct clip_reset_txn *out);
bool config_reset_txn_owned(uint8_t op, uint32_t gen);

/* SN backup readability: at least one raw copy (A/B/sn.bin) readable and
 * matching @p sn (g_serial_number when NULL/empty); ensure rewrites it. */
bool config_sn_backup_matches(const char *sn);
int config_sn_ensure_backup(const char *sn);

/* Monotonic UDP sync-server configuration generation (bumped on every
 * published/disabled record). */
uint32_t config_udp_cfg_generation(void);

/* Dedicated low-priority work queue for slow settings/SD I/O. */
struct k_work_q *clip_maintenance_workq(void);

/* AT+AUTODEL — the auto-delete policy: days (0-30) or -1 for off. Stored and
 * reported only; nothing is deleted (that is how it always was). */
int8_t config_get_auto_delete_days(void);
int config_set_auto_delete_days(int8_t days);

/**
 * @brief Arm/disarm the settings_load watchdog
 *
 * settings_load can block for ~40s on a corrupt settings file and cannot
 * be interrupted. Arm a watchdog (on the system workqueue thread, which
 * runs independently of the main thread where settings_load executes)
 * before a settings_load_subtree() call; if it hasn't returned within
 * SETTINGS_LOAD_TIMEOUT_MS, the watchdog wipes the file and reboots.
 */
void settings_load_watchdog_arm(void);
void settings_load_watchdog_disarm(void);

#endif /* CLIP_CONFIG_H */
