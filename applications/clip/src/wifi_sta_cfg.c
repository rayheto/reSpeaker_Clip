/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "wifi_sta_cfg.h"

static bool is_hex_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool is_printable_ascii(unsigned char c)
{
    return c >= 0x20U && c <= 0x7EU;
}

static bool is_ctrl(unsigned char c)
{
    return c < 0x20U || c == 0x7FU;
}

static char ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c - 'A' + 'a');
    }
    return c;
}

static bool slice_eq_ci(const char *s, size_t len, const char *lit)
{
    size_t n = strlen(lit);

    if (len != n) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (ascii_lower(s[i]) != lit[i]) {
            return false;
        }
    }
    return true;
}

static bool slice_prefix_ci(const char *s, size_t len, const char *lit)
{
    size_t n = strlen(lit);

    if (len < n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (ascii_lower(s[i]) != lit[i]) {
            return false;
        }
    }
    return true;
}

void wifi_sta_cfg_clear(struct clip_wifi_sta_cfg *cfg)
{
    if (cfg == NULL) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)cfg;

    for (size_t i = 0; i < sizeof(*cfg); i++) {
        p[i] = 0U;
    }
}

enum wifi_sta_cfg_err wifi_sta_cfg_validate_ssid(const char *ssid, size_t len)
{
    if (ssid == NULL && len != 0U) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if (len == 0U) {
        return WIFI_STA_CFG_ERR_SSID;
    }
    if (len > CLIP_WIFI_STA_SSID_MAX) {
        return WIFI_STA_CFG_ERR_TOO_LONG;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)ssid[i];

        if (is_ctrl(c)) {
            return WIFI_STA_CFG_ERR_CTRL_CHAR;
        }
        if (c == ',' || c == '"' || c == '\\') {
            return WIFI_STA_CFG_ERR_FORBIDDEN_CHAR;
        }
    }
    return WIFI_STA_CFG_OK;
}

enum wifi_sta_cfg_err wifi_sta_cfg_validate_psk(const char *psk, size_t len,
                                               uint8_t *kind_out)
{
    uint8_t kind = WIFI_STA_PSK_NONE;

    if (psk == NULL && len != 0U) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if (len == 0U) {
        if (kind_out != NULL) {
            *kind_out = WIFI_STA_PSK_NONE;
        }
        return WIFI_STA_CFG_OK;
    }
    if (len > CLIP_WIFI_STA_PSK_MAX) {
        return WIFI_STA_CFG_ERR_TOO_LONG;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)psk[i];

        if (is_ctrl(c)) {
            return WIFI_STA_CFG_ERR_CTRL_CHAR;
        }
        if (c == '"' || c == '\\') {
            return WIFI_STA_CFG_ERR_FORBIDDEN_CHAR;
        }
    }
    if (len == 64U) {
        for (size_t i = 0; i < len; i++) {
            if (!is_hex_char(psk[i])) {
                return WIFI_STA_CFG_ERR_HEX;
            }
        }
        kind = WIFI_STA_PSK_HEX;
    } else if (len < 8U) {
        return WIFI_STA_CFG_ERR_PSK;
    } else {
        /* 8..63: printable ASCII only (already checked ctrl/quote/backslash). */
        for (size_t i = 0; i < len; i++) {
            if (!is_printable_ascii((unsigned char)psk[i])) {
                return WIFI_STA_CFG_ERR_PSK;
            }
        }
        kind = WIFI_STA_PSK_PASSPHRASE;
    }
    if (kind_out != NULL) {
        *kind_out = kind;
    }
    return WIFI_STA_CFG_OK;
}

int wifi_sta_cfg_validate(const struct clip_wifi_sta_cfg *cfg)
{
    enum wifi_sta_cfg_err err;
    uint8_t kind = WIFI_STA_PSK_NONE;

    if (cfg == NULL) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if (cfg->version != CLIP_WIFI_STA_CFG_VERSION || cfg->reserved != 0U) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if ((cfg->flags & ~(CLIP_WIFI_STA_FLAG_CONFIGURED |
                        CLIP_WIFI_STA_FLAG_ALLOW_OPEN)) != 0U) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if (cfg->ssid_len == 0U || cfg->ssid_len > CLIP_WIFI_STA_SSID_MAX) {
        return WIFI_STA_CFG_ERR_SSID;
    }
    if (cfg->ssid[cfg->ssid_len] != '\0') {
        return WIFI_STA_CFG_ERR_SSID;
    }
    err = wifi_sta_cfg_validate_ssid(cfg->ssid, cfg->ssid_len);
    if (err != WIFI_STA_CFG_OK) {
        return err;
    }
    if (cfg->psk_len > CLIP_WIFI_STA_PSK_MAX) {
        return WIFI_STA_CFG_ERR_TOO_LONG;
    }
    if (cfg->psk[cfg->psk_len] != '\0') {
        return WIFI_STA_CFG_ERR_PSK;
    }
    err = wifi_sta_cfg_validate_psk(cfg->psk, cfg->psk_len, &kind);
    if (err != WIFI_STA_CFG_OK) {
        return err;
    }
    if (cfg->psk_kind != kind) {
        return WIFI_STA_CFG_ERR_KIND;
    }
    if (cfg->psk_len == 0U) {
        if ((cfg->flags & CLIP_WIFI_STA_FLAG_ALLOW_OPEN) == 0U) {
            return WIFI_STA_CFG_ERR_PSK;
        }
    } else if ((cfg->flags & CLIP_WIFI_STA_FLAG_ALLOW_OPEN) != 0U) {
        return WIFI_STA_CFG_ERR_KIND;
    }
    return WIFI_STA_CFG_OK;
}

bool wifi_sta_cfg_is_configured(const struct clip_wifi_sta_cfg *cfg)
{
    if (cfg == NULL) {
        return false;
    }
    if (wifi_sta_cfg_validate(cfg) != WIFI_STA_CFG_OK) {
        return false;
    }
    return (cfg->flags & CLIP_WIFI_STA_FLAG_CONFIGURED) != 0U;
}

int wifi_sta_cfg_normalize(const struct clip_wifi_sta_cfg *in,
                           struct clip_wifi_sta_cfg *out)
{
    struct clip_wifi_sta_cfg tmp;
    enum wifi_sta_cfg_err err;
    uint8_t kind = WIFI_STA_PSK_NONE;

    if (in == NULL || out == NULL) {
        if (out != NULL) {
            wifi_sta_cfg_clear(out);
        }
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    if (in->ssid_len > CLIP_WIFI_STA_SSID_MAX ||
        in->psk_len > CLIP_WIFI_STA_PSK_MAX) {
        wifi_sta_cfg_clear(out);
        return WIFI_STA_CFG_ERR_TOO_LONG;
    }
    memset(&tmp, 0, sizeof(tmp));
    tmp.version = CLIP_WIFI_STA_CFG_VERSION;
    tmp.flags = (uint8_t)(in->flags | CLIP_WIFI_STA_FLAG_CONFIGURED);
    tmp.ssid_len = in->ssid_len;
    tmp.psk_len = in->psk_len;
    memcpy(tmp.ssid, in->ssid, tmp.ssid_len);
    memcpy(tmp.psk, in->psk, tmp.psk_len);

    err = wifi_sta_cfg_validate_ssid(tmp.ssid, tmp.ssid_len);
    if (err != WIFI_STA_CFG_OK) {
        wifi_sta_cfg_clear(&tmp);
        wifi_sta_cfg_clear(out);
        return err;
    }
    err = wifi_sta_cfg_validate_psk(tmp.psk, tmp.psk_len, &kind);
    if (err != WIFI_STA_CFG_OK) {
        wifi_sta_cfg_clear(&tmp);
        wifi_sta_cfg_clear(out);
        return err;
    }
    tmp.psk_kind = kind;
    if (tmp.psk_len == 0U) {
        tmp.flags |= CLIP_WIFI_STA_FLAG_ALLOW_OPEN;
    } else {
        tmp.flags &= (uint8_t)~CLIP_WIFI_STA_FLAG_ALLOW_OPEN;
    }
    err = (enum wifi_sta_cfg_err)wifi_sta_cfg_validate(&tmp);
    if (err != WIFI_STA_CFG_OK) {
        wifi_sta_cfg_clear(&tmp);
        wifi_sta_cfg_clear(out);
        return err;
    }
    memcpy(out, &tmp, sizeof(tmp));
    wifi_sta_cfg_clear(&tmp);
    return WIFI_STA_CFG_OK;
}

enum wifi_sta_cfg_err wifi_sta_cfg_parse_creds_n(
    const char *args, size_t len, struct clip_wifi_sta_cfg *out)
{
    size_t comma = 0U;
    bool found = false;
    size_t ssid_len;
    size_t psk_len;
    struct clip_wifi_sta_cfg tmp;
    enum wifi_sta_cfg_err err;
    uint8_t kind = WIFI_STA_PSK_NONE;

    if (out != NULL) {
        wifi_sta_cfg_clear(out);
    }
    if (args == NULL || out == NULL) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    for (size_t i = 0; i < len; i++) {
        if (args[i] == ',') {
            comma = i;
            found = true;
            break;
        }
    }
    if (!found) {
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    ssid_len = comma;
    psk_len = len - comma - 1U;
    if (ssid_len > CLIP_WIFI_STA_SSID_MAX ||
        psk_len > CLIP_WIFI_STA_PSK_MAX) {
        return WIFI_STA_CFG_ERR_TOO_LONG;
    }
    err = wifi_sta_cfg_validate_ssid(args, ssid_len);
    if (err != WIFI_STA_CFG_OK) {
        return err;
    }
    err = wifi_sta_cfg_validate_psk(args + comma + 1U, psk_len, &kind);
    if (err != WIFI_STA_CFG_OK) {
        return err;
    }

    memset(&tmp, 0, sizeof(tmp));
    tmp.version = CLIP_WIFI_STA_CFG_VERSION;
    tmp.flags = CLIP_WIFI_STA_FLAG_CONFIGURED;
    if (psk_len == 0U) {
        tmp.flags |= CLIP_WIFI_STA_FLAG_ALLOW_OPEN;
    }
    tmp.ssid_len = (uint8_t)ssid_len;
    tmp.psk_len = (uint8_t)psk_len;
    tmp.psk_kind = kind;
    memcpy(tmp.ssid, args, ssid_len);
    memcpy(tmp.psk, args + comma + 1U, psk_len);

    err = (enum wifi_sta_cfg_err)wifi_sta_cfg_validate(&tmp);
    if (err != WIFI_STA_CFG_OK) {
        wifi_sta_cfg_clear(&tmp);
        return err;
    }
    memcpy(out, &tmp, sizeof(tmp));
    wifi_sta_cfg_clear(&tmp);
    return WIFI_STA_CFG_OK;
}

enum wifi_sta_cfg_err wifi_sta_cfg_parse_creds(
    const char *args, struct clip_wifi_sta_cfg *out)
{
    if (args == NULL) {
        if (out != NULL) {
            wifi_sta_cfg_clear(out);
        }
        return WIFI_STA_CFG_ERR_SYNTAX;
    }
    return wifi_sta_cfg_parse_creds_n(args, strlen(args), out);
}

enum wifi_sta_wsta_kind wifi_sta_cfg_classify_wsta_args(
    const char *args, size_t len, uint32_t *ps_timeout_ms)
{
    if (ps_timeout_ms != NULL) {
        *ps_timeout_ms = 0U;
    }
    if (len == 0U) {
        return WIFI_STA_WSTA_QUERY;
    }
    if (args == NULL) {
        return WIFI_STA_WSTA_INVALID;
    }
    for (size_t i = 0; i < len; i++) {
        if (args[i] == ',') {
            return WIFI_STA_WSTA_CREDS;
        }
    }
    if (slice_eq_ci(args, len, "on") || slice_eq_ci(args, len, "1")) {
        return WIFI_STA_WSTA_ON;
    }
    if (slice_eq_ci(args, len, "off") || slice_eq_ci(args, len, "0")) {
        return WIFI_STA_WSTA_OFF;
    }
    if (slice_eq_ci(args, len, "clear")) {
        return WIFI_STA_WSTA_CLEAR;
    }
    if (slice_eq_ci(args, len, "scan")) {
        return WIFI_STA_WSTA_SCAN;
    }
    if (slice_eq_ci(args, len, "diag")) {
        return WIFI_STA_WSTA_DIAG;
    }
    if (len > 2U && slice_prefix_ci(args, len, "ps")) {
        uint32_t value = 0U;
        bool digits_ok = true;

        for (size_t i = 2; i < len; i++) {
            char c = args[i];

            if (c < '0' || c > '9') {
                digits_ok = false;
                break;
            }
            if (value > 100000U) {
                /* Saturate: anything this large is out of range anyway. */
                value = 100001U;
                continue;
            }
            value = value * 10U + (uint32_t)(c - '0');
        }
        if (digits_ok) {
            if (ps_timeout_ms != NULL) {
                *ps_timeout_ms = value;
            }
            return WIFI_STA_WSTA_PS;
        }
    }
    return WIFI_STA_WSTA_INVALID;
}

bool wifi_sta_cfg_is_clear_subcommand(const char *args, size_t len)
{
    return wifi_sta_cfg_classify_wsta_args(args, len, NULL) ==
           WIFI_STA_WSTA_CLEAR;
}

bool wifi_sta_cfg_ps_timeout_valid(uint32_t ms)
{
    return ms <= 10000U;
}

/* ---- Async config_dirty erase-race model -------------------------------- */

static uint32_t valid_key_mask(uint32_t mask)
{
    return mask & WIFI_STA_CFG_KEY_ALL_MASK;
}

void wifi_sta_cfg_dirty_init(struct wifi_sta_cfg_dirty_model *m)
{
    if (m == NULL) {
        return;
    }
    memset(m, 0, sizeof(*m));
}

void wifi_sta_cfg_dirty_set(struct wifi_sta_cfg_dirty_model *m,
                            uint32_t key_mask, uint32_t tag)
{
    uint32_t mask = valid_key_mask(key_mask);

    if (m == NULL) {
        return;
    }
    m->ram_present |= mask;
    m->dirty_mask |= mask;
    for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
        if ((mask & WIFI_STA_CFG_KEY_BIT(k)) != 0U) {
            m->ram_tag[k] = tag;
            m->key_gen[k]++;
        }
    }
}

void wifi_sta_cfg_dirty_capture(const struct wifi_sta_cfg_dirty_model *m,
                                struct wifi_sta_cfg_dirty_capture *cap)
{
    if (cap == NULL) {
        return;
    }
    memset(cap, 0, sizeof(*cap));
    if (m == NULL) {
        return;
    }
    cap->mask = m->dirty_mask;
    cap->generation = m->generation;
    cap->present = m->ram_present;
    for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
        cap->key_gen[k] = m->key_gen[k];
        cap->tag[k] = m->ram_tag[k];
    }
}

uint32_t wifi_sta_cfg_dirty_commit(struct wifi_sta_cfg_dirty_model *m,
                                   const struct wifi_sta_cfg_dirty_capture *cap)
{
    uint32_t written = 0U;
    uint32_t mask;

    if (m == NULL || cap == NULL) {
        return 0U;
    }
    mask = valid_key_mask(cap->mask);
    for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
        uint32_t bit = WIFI_STA_CFG_KEY_BIT(k);

        if ((mask & bit) == 0U) {
            continue;
        }
        if (cap->generation != m->generation ||
            cap->key_gen[k] != m->key_gen[k] ||
            (m->dirty_mask & bit) == 0U) {
            m->stale_blocked++;
            continue;
        }
        if ((cap->present & bit) != 0U) {
            m->saved_present |= bit;
            m->saved_tag[k] = cap->tag[k];
        } else {
            m->saved_present &= ~bit;
            m->saved_tag[k] = 0U;
        }
        m->dirty_mask &= ~bit;
        m->writes++;
        written++;
    }
    return written;
}

static void dirty_erase_common(struct wifi_sta_cfg_dirty_model *m,
                               uint32_t mask)
{
    m->ram_present &= ~mask;
    m->dirty_mask &= ~mask;
    for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
        if ((mask & WIFI_STA_CFG_KEY_BIT(k)) != 0U) {
            m->ram_tag[k] = 0U;
            m->key_gen[k]++;
        }
    }
    /* Generation bump invalidates every capture already in flight. */
    m->generation++;
}

void wifi_sta_cfg_dirty_erase_ram(struct wifi_sta_cfg_dirty_model *m,
                                  uint32_t key_mask)
{
    uint32_t mask = valid_key_mask(key_mask);

    if (m == NULL || mask == 0U) {
        return;
    }
    dirty_erase_common(m, mask);
    m->erases++;
}

uint32_t wifi_sta_cfg_dirty_flush_erase(struct wifi_sta_cfg_dirty_model *m,
                                        uint32_t key_mask)
{
    uint32_t mask = valid_key_mask(key_mask);
    uint32_t affected;
    uint32_t count = 0U;

    if (m == NULL || mask == 0U) {
        return 0U;
    }
    affected = mask & (m->ram_present | m->dirty_mask | m->saved_present);
    dirty_erase_common(m, mask);
    m->erases++;
    m->saved_present &= ~mask;
    for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
        if ((mask & WIFI_STA_CFG_KEY_BIT(k)) != 0U) {
            m->saved_tag[k] = 0U;
            if ((affected & WIFI_STA_CFG_KEY_BIT(k)) != 0U) {
                count++;
            }
        }
    }
    return count;
}

bool wifi_sta_cfg_dirty_key_saved(const struct wifi_sta_cfg_dirty_model *m,
                                  enum wifi_sta_cfg_key key, uint32_t *tag_out)
{
    uint32_t bit;

    if (m == NULL || (unsigned int)key >= WIFI_STA_CFG_KEY_COUNT) {
        return false;
    }
    bit = WIFI_STA_CFG_KEY_BIT(key);
    if ((m->saved_present & bit) == 0U) {
        if (tag_out != NULL) {
            *tag_out = 0U;
        }
        return false;
    }
    if (tag_out != NULL) {
        *tag_out = m->saved_tag[key];
    }
    return true;
}

bool wifi_sta_cfg_dirty_key_dirty(const struct wifi_sta_cfg_dirty_model *m,
                                  enum wifi_sta_cfg_key key)
{
    if (m == NULL || (unsigned int)key >= WIFI_STA_CFG_KEY_COUNT) {
        return false;
    }
    return (m->dirty_mask & WIFI_STA_CFG_KEY_BIT(key)) != 0U;
}

bool wifi_sta_cfg_dirty_key_present(const struct wifi_sta_cfg_dirty_model *m,
                                    enum wifi_sta_cfg_key key)
{
    if (m == NULL || (unsigned int)key >= WIFI_STA_CFG_KEY_COUNT) {
        return false;
    }
    return (m->ram_present & WIFI_STA_CFG_KEY_BIT(key)) != 0U;
}