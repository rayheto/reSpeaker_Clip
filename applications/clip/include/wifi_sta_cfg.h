/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C WiFi STA credential parsing/validation helpers.
 *
 * The command contract follows the official v1.0 `AT+WSTA=<ssid>,<psk>`
 * syntax: the first comma splits the router name from the password.  There
 * is no JSON form and no band field; the record and parsers below exist so
 * the firmware and the host unit tests compile the exact same security
 * rules:
 *
 *   SSID: 1..32 UTF-8 bytes, no control characters 0x00..0x1F/0x7F and no
 *         comma, double quote or backslash.
 *   PSK : empty (open network) or 8..63 printable ASCII without control
 *         characters, double quote or backslash, or exactly 64 hex digits.
 *
 * `AT+WSTA=clear` is a comma-less subcommand; `AT+WSTA=clear,<psk>` is a
 * normal credential command for a network named "clear".  The classifier
 * below makes that distinction explicit.
 */

#ifndef CLIP_WIFI_STA_CFG_H
#define CLIP_WIFI_STA_CFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLIP_WIFI_STA_CFG_VERSION   1U
#define CLIP_WIFI_STA_SSID_MAX      32U
#define CLIP_WIFI_STA_PSK_MAX       64U  /* 64 hex digits or 8..63 chars */
#define CLIP_WIFI_STA_PSK_LEN_MAX   63U
#define CLIP_WIFI_STA_RECORD_SIZE   104U

#define CLIP_WIFI_STA_FLAG_CONFIGURED  (1U << 0)
#define CLIP_WIFI_STA_FLAG_ALLOW_OPEN  (1U << 1)

enum wifi_sta_psk_kind {
    WIFI_STA_PSK_NONE = 0,       /* open network, psk_len == 0 */
    WIFI_STA_PSK_PASSPHRASE = 1, /* 8..63 printable ASCII */
    WIFI_STA_PSK_HEX = 2,        /* exactly 64 hex digits */
};

/* Parse/validation error codes. */
enum wifi_sta_cfg_err {
    WIFI_STA_CFG_OK = 0,
    WIFI_STA_CFG_ERR_SYNTAX = -1,
    WIFI_STA_CFG_ERR_TOO_LONG = -2,
    WIFI_STA_CFG_ERR_SSID = -3,
    WIFI_STA_CFG_ERR_PSK = -4,
    WIFI_STA_CFG_ERR_CTRL_CHAR = -5,
    WIFI_STA_CFG_ERR_FORBIDDEN_CHAR = -6,
    WIFI_STA_CFG_ERR_HEX = -7,
    WIFI_STA_CFG_ERR_KIND = -8,
};

/* Single atomic credential record (fixed at 104 bytes). */
struct clip_wifi_sta_cfg {
    uint8_t version;   /* CLIP_WIFI_STA_CFG_VERSION */
    uint8_t flags;     /* CLIP_WIFI_STA_FLAG_* */
    uint8_t reserved;  /* must be 0 */
    uint8_t ssid_len;  /* 1..32 raw bytes (may be UTF-8) */
    uint8_t psk_len;   /* 0 or 8..64 */
    uint8_t psk_kind;  /* enum wifi_sta_psk_kind */
    char ssid[CLIP_WIFI_STA_SSID_MAX + 1U]; /* NUL-terminated mirror */
    char psk[CLIP_WIFI_STA_PSK_MAX + 1U];   /* NUL-terminated mirror */
};

typedef char clip_wifi_sta_cfg_size_assert
    [(sizeof(struct clip_wifi_sta_cfg) == CLIP_WIFI_STA_RECORD_SIZE) ? 1 : -1];

/**
 * @brief Validate a credential record
 *
 * @return 0 (WIFI_STA_CFG_OK) or a negative enum wifi_sta_cfg_err code
 */
int wifi_sta_cfg_validate(const struct clip_wifi_sta_cfg *cfg);

/**
 * @brief True when the record is valid and marked configured
 */
bool wifi_sta_cfg_is_configured(const struct clip_wifi_sta_cfg *cfg);

/**
 * @brief Produce a canonical, zero-padded copy of a credential record
 *
 * Copies only the declared ssid_len/psk_len bytes into a fully zeroed
 * record, derives psk_kind, sets version/reserved/configured/open flags and
 * validates the result.  Bytes past the declared lengths in @p in are
 * discarded so a rebuilt record never carries stale bytes to flash.
 *
 * @return 0 (WIFI_STA_CFG_OK) or a negative enum wifi_sta_cfg_err code;
 *         @p out is zeroed on failure
 */
int wifi_sta_cfg_normalize(const struct clip_wifi_sta_cfg *in,
                           struct clip_wifi_sta_cfg *out);

/**
 * @brief Zero the whole record with a volatile write loop
 */
void wifi_sta_cfg_clear(struct clip_wifi_sta_cfg *cfg);

/**
 * @brief Validate an SSID byte slice (no NUL termination requirement)
 */
enum wifi_sta_cfg_err wifi_sta_cfg_validate_ssid(const char *ssid, size_t len);

/**
 * @brief Validate a PSK byte slice and derive its kind
 *
 * Empty (len 0) is a valid open network and yields WIFI_STA_PSK_NONE.
 */
enum wifi_sta_cfg_err wifi_sta_cfg_validate_psk(const char *psk, size_t len,
                                               uint8_t *kind_out);

/**
 * @brief Parse the official `AT+WSTA=<ssid>,<psk>` argument string
 *
 * Splits at the FIRST comma (the PSK may contain commas; the SSID may not).
 * @p args must be NUL-terminated; see wifi_sta_cfg_parse_creds_n() for the
 * length-delimited variant.
 *
 * @return 0 on success (record filled and validated), negative error code
 *         otherwise (@p out is cleared on failure)
 */
enum wifi_sta_cfg_err wifi_sta_cfg_parse_creds(
    const char *args, struct clip_wifi_sta_cfg *out);

/**
 * @brief Length-delimited variant of wifi_sta_cfg_parse_creds()
 *
 * Embedded NUL bytes inside either field are rejected as control characters.
 */
enum wifi_sta_cfg_err wifi_sta_cfg_parse_creds_n(
    const char *args, size_t len, struct clip_wifi_sta_cfg *out);

/* Classified AT+WSTA arguments (official v1.0 command contract). */
enum wifi_sta_wsta_kind {
    WIFI_STA_WSTA_INVALID = 0,
    WIFI_STA_WSTA_QUERY, /* empty argument: AT+WSTA? */
    WIFI_STA_WSTA_ON,    /* on | 1 */
    WIFI_STA_WSTA_OFF,   /* off | 0 */
    WIFI_STA_WSTA_CLEAR, /* clear (no comma) */
    WIFI_STA_WSTA_SCAN,  /* scan */
    WIFI_STA_WSTA_DIAG,  /* diag */
    WIFI_STA_WSTA_PS,    /* ps<0-10000>; see wifi_sta_cfg_ps_timeout_valid */
    WIFI_STA_WSTA_CREDS, /* <ssid>,<psk> (first comma present) */
};

/**
 * @brief Classify the argument of AT+WSTA (case-insensitive keywords)
 *
 * Any argument containing a comma is WIFI_STA_WSTA_CREDS -- including
 * `clear,<psk>` and `on,<psk>` -- because a network may be named after a
 * subcommand.  For WIFI_STA_WSTA_PS, @p ps_timeout_ms (when non-NULL)
 * receives the parsed millisecond value (saturated on overflow).
 */
enum wifi_sta_wsta_kind wifi_sta_cfg_classify_wsta_args(
    const char *args, size_t len, uint32_t *ps_timeout_ms);

/**
 * @brief True only for the comma-less `AT+WSTA=clear` subcommand
 */
bool wifi_sta_cfg_is_clear_subcommand(const char *args, size_t len);

/**
 * @brief True when a parsed `AT+WSTA=ps<ms>` value is in range 0..10000
 */
bool wifi_sta_cfg_ps_timeout_valid(uint32_t ms);

/*
 * ---- Async config_dirty erase-race pure logic model ----------------------
 *
 * Official v1.0 config setters store the value in RAM, mark a config_dirty
 * bit and return immediately; the settings write runs on the system work
 * queue ~100 ms later.  Erasing credentials (`AT+WSTA=clear`, `AT+PAIR=reset`,
 * `AT+FACTORY=confirm`, new BLE owner) must therefore (a) wipe RAM with a
 * volatile loop, (b) clear the affected config_dirty bits and (c) flip a
 * generation so an already-captured delayed save can never write the old
 * value back to flash.  This small model encodes that contract so the host
 * tests can exhaustively interleave set / delayed capture / erase / commit.
 */
enum wifi_sta_cfg_key {
    WIFI_STA_CFG_KEY_SSID = 0,
    WIFI_STA_CFG_KEY_PSK,
    WIFI_STA_CFG_KEY_UDP_HOST,
    WIFI_STA_CFG_KEY_UDP_PORT,
    WIFI_STA_CFG_KEY_WIFI_AUTO,
    WIFI_STA_CFG_KEY_SYNC_TOKEN,
    WIFI_STA_CFG_KEY_COUNT
};

#define WIFI_STA_CFG_KEY_BIT(k) (1U << (unsigned int)(k))
#define WIFI_STA_CFG_KEY_ALL_MASK \
    ((1U << (unsigned int)WIFI_STA_CFG_KEY_COUNT) - 1U)
#define WIFI_STA_CFG_KEY_ERASE_ALL WIFI_STA_CFG_KEY_ALL_MASK
#define WIFI_STA_CFG_KEY_ERASE_STA \
    (WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_SSID) | \
     WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_PSK))

struct wifi_sta_cfg_dirty_model {
    uint32_t ram_present;   /* keys holding a value in RAM */
    uint32_t dirty_mask;    /* mirrors config_dirty */
    uint32_t saved_present; /* keys currently persisted in flash */
    uint32_t generation;    /* bumped on every erase/flush */
    uint32_t key_gen[WIFI_STA_CFG_KEY_COUNT];
    uint32_t ram_tag[WIFI_STA_CFG_KEY_COUNT];
    uint32_t saved_tag[WIFI_STA_CFG_KEY_COUNT];
    uint32_t stale_blocked; /* delayed commits refused after an erase */
    uint32_t writes;        /* commits that wrote to flash */
    uint32_t erases;        /* erase operations performed */
};

struct wifi_sta_cfg_dirty_capture {
    uint32_t mask;
    uint32_t generation;
    uint32_t present;
    uint32_t key_gen[WIFI_STA_CFG_KEY_COUNT];
    uint32_t tag[WIFI_STA_CFG_KEY_COUNT];
};

void wifi_sta_cfg_dirty_init(struct wifi_sta_cfg_dirty_model *m);

/* config_set_*: value(tag) in RAM, key marked dirty, delayed save pending. */
void wifi_sta_cfg_dirty_set(struct wifi_sta_cfg_dirty_model *m,
                            uint32_t key_mask, uint32_t tag);

/* Delayed work runs: snapshot the currently dirty keys, prior to commit. */
void wifi_sta_cfg_dirty_capture(const struct wifi_sta_cfg_dirty_model *m,
                                struct wifi_sta_cfg_dirty_capture *cap);

/* Commit a captured delayed save.  Returns the number of keys written; any
 * key whose generation changed (erase/flush/new set) is refused. */
uint32_t wifi_sta_cfg_dirty_commit(struct wifi_sta_cfg_dirty_model *m,
                                   const struct wifi_sta_cfg_dirty_capture *cap);

/* Erase path step 1/2: volatile RAM wipe + clear dirty bits + gen bump. */
void wifi_sta_cfg_dirty_erase_ram(struct wifi_sta_cfg_dirty_model *m,
                                  uint32_t key_mask);

/* Erase path step 2/2: synchronous flush of the erased state to flash.
 * Returns the number of keys that had any RAM/dirty/saved state before. */
uint32_t wifi_sta_cfg_dirty_flush_erase(struct wifi_sta_cfg_dirty_model *m,
                                        uint32_t key_mask);

bool wifi_sta_cfg_dirty_key_saved(const struct wifi_sta_cfg_dirty_model *m,
                                  enum wifi_sta_cfg_key key, uint32_t *tag_out);
bool wifi_sta_cfg_dirty_key_dirty(const struct wifi_sta_cfg_dirty_model *m,
                                  enum wifi_sta_cfg_key key);
bool wifi_sta_cfg_dirty_key_present(const struct wifi_sta_cfg_dirty_model *m,
                                    enum wifi_sta_cfg_key key);

#endif /* CLIP_WIFI_STA_CFG_H */