/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "config_store_policy.h"

size_t config_setting_decode(void *dst, size_t size, bool is_string,
                             const void *src, size_t len)
{
    if (dst == NULL || size == 0U) {
        return 0U;
    }
    memset(dst, 0, size);
    size_t copy = len < size ? len : size;
    if (src != NULL && copy > 0U) {
        memcpy(dst, src, copy);
    }
    if (is_string) {
        ((char *)dst)[size - 1U] = '\0';
    }
    return copy;
}

uint32_t clip_udp_crc32(uint32_t seed, const uint8_t *data, size_t len)
{
    uint32_t crc = seed ^ 0xFFFFFFFFu;

    if (data == NULL) {
        return 0U;
    }
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);

            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

void clip_udp_record_init(struct clip_udp_record *r, const char *host,
                          uint16_t port, bool auto_on, const char *token)
{
    if (r == NULL) {
        return;
    }
    memset(r, 0, sizeof(*r));
    r->magic = CLIP_UDP_CFG_MAGIC;
    r->version = CLIP_UDP_CFG_VERSION;
    r->auto_join = auto_on ? 1U : 0U;
    r->port = port;
    if (host != NULL && host[0] != '\0') {
        size_t n = strlen(host);

        if (n >= sizeof(r->host)) {
            n = sizeof(r->host) - 1U;
        }
        memcpy(r->host, host, n);
        r->host[sizeof(r->host) - 1U] = '\0';
    }
    if (token != NULL && token[0] != '\0') {
        size_t n = strlen(token);

        if (n >= sizeof(r->token)) {
            n = sizeof(r->token) - 1U;
        }
        memcpy(r->token, token, n);
        r->token[sizeof(r->token) - 1U] = '\0';
    }
    /* CRC covers magic and every byte after the crc field. */
    uint32_t crc = clip_udp_crc32(0U, (const uint8_t *)&r->magic,
                                  sizeof(r->magic));

    crc = clip_udp_crc32(crc,
                         (const uint8_t *)r + offsetof(struct clip_udp_record, version),
                         sizeof(*r) - offsetof(struct clip_udp_record, version));
    r->crc = crc;
}

bool clip_udp_record_validate(const struct clip_udp_record *r)
{
    uint32_t crc;

    if (r == NULL || r->magic != CLIP_UDP_CFG_MAGIC ||
        r->version != CLIP_UDP_CFG_VERSION) {
        return false;
    }
    if (r->host[sizeof(r->host) - 1U] != '\0' ||
        r->token[sizeof(r->token) - 1U] != '\0') {
        return false;
    }
    crc = clip_udp_crc32(0U, (const uint8_t *)&r->magic, sizeof(r->magic));
    crc = clip_udp_crc32(crc,
                         (const uint8_t *)r + offsetof(struct clip_udp_record, version),
                         sizeof(*r) - offsetof(struct clip_udp_record, version));
    if (crc != r->crc) {
        return false;
    }
    if (r->auto_join > 1U) {
        return false;
    }
    if (r->host[0] == '\0') {
        return r->port == 0U && r->auto_join == 0U && r->token[0] == '\0';
    }
    if (r->port == 0U) {
        return false;
    }
    size_t tok_len = strlen(r->token);
    if (tok_len != 0U && tok_len != 16U) {
        return false;
    }
    if (tok_len == 16U) {
        for (size_t i = 0; i < 16U; i++) {
            char c = r->token[i];

            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                return false;
            }
        }
    }
    return true;
}

bool clip_udp_record_disabled(const struct clip_udp_record *r)
{
    return r != NULL && r->host[0] == '\0' && r->port == 0U &&
           r->auto_join == 0U && r->token[0] == '\0';
}

void clip_udp_record_clear(struct clip_udp_record *r)
{
    clip_udp_record_init(r, "", 0U, false, "");
}

static uint32_t sta_record_crc(const struct clip_sta_record *r)
{
    uint32_t crc = clip_udp_crc32(0U, (const uint8_t *)&r->magic,
                                  sizeof(r->magic));

    return clip_udp_crc32(crc,
                          (const uint8_t *)r +
                              offsetof(struct clip_sta_record, version),
                          sizeof(*r) -
                              offsetof(struct clip_sta_record, version));
}

void clip_sta_record_init(struct clip_sta_record *r, const char *ssid,
                          const char *psk)
{
    if (r == NULL) {
        return;
    }
    memset(r, 0, sizeof(*r));
    r->magic = CLIP_STA_CFG_MAGIC;
    r->version = CLIP_STA_CFG_VERSION;
    if (ssid != NULL && ssid[0] != '\0') {
        size_t n = strlen(ssid);

        if (n >= sizeof(r->ssid)) {
            n = sizeof(r->ssid) - 1U;
        }
        memcpy(r->ssid, ssid, n);
        r->ssid[sizeof(r->ssid) - 1U] = '\0';
    }
    if (psk != NULL && psk[0] != '\0') {
        size_t n = strlen(psk);

        if (n >= sizeof(r->psk)) {
            n = sizeof(r->psk) - 1U;
        }
        memcpy(r->psk, psk, n);
        r->psk[sizeof(r->psk) - 1U] = '\0';
    }
    r->crc = sta_record_crc(r);
}

bool clip_sta_record_validate(const struct clip_sta_record *r)
{
    if (r == NULL || r->magic != CLIP_STA_CFG_MAGIC ||
        r->version != CLIP_STA_CFG_VERSION ||
        r->ssid[sizeof(r->ssid) - 1U] != '\0' ||
        r->psk[sizeof(r->psk) - 1U] != '\0') {
        return false;
    }
    if (r->crc != sta_record_crc(r)) {
        return false;
    }
    if (r->ssid[0] == '\0' && r->psk[0] != '\0') {
        return false;
    }
    return true;
}

bool clip_sta_record_disabled(const struct clip_sta_record *r)
{
    return r != NULL && r->ssid[0] == '\0' && r->psk[0] == '\0';
}

void clip_sta_record_clear(struct clip_sta_record *r)
{
    clip_sta_record_init(r, "", "");
}