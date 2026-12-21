/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure-C helpers for the persisted configuration store:
 *  - decoding one settings entry into a fixed-size RAM field without leaving
 *    stale tail bytes from a longer previous value;
 *  - the single consistent UDP sync-server record (target, port, auto, sync
 *    token) so a target/token rotation is committed atomically and a
 *    damaged record fails closed instead of mixing a new address with an old
 *    token.
 */

#ifndef CLIP_CONFIG_STORE_POLICY_H
#define CLIP_CONFIG_STORE_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decode one settings entry: zero the whole destination, copy at most @p size
 * bytes, and NUL-terminate string fields. Returns the number of source bytes
 * copied (bounded by @p size). A NULL source copies nothing (all zero). */
size_t config_setting_decode(void *dst, size_t size, bool is_string,
                             const void *src, size_t len);

#define CLIP_UDP_CFG_MAGIC    0x55445031u /* "UDP1" */
#define CLIP_UDP_CFG_VERSION  1u
#define CLIP_UDP_HOST_MAX     16u
#define CLIP_UDP_TOKEN_BUF    17u

/* Fixed-layout record, no implicit padding (52 bytes): */
struct clip_udp_record {
    uint32_t magic;
    uint32_t crc;          /* CRC32 of all other bytes */
    uint8_t version;
    uint8_t auto_join;
    uint16_t port;
    uint8_t reserved[2];
    char host[CLIP_UDP_HOST_MAX];
    char token[CLIP_UDP_TOKEN_BUF];
    uint8_t pad[5];
};

typedef char clip_udp_record_size_assert[
    (sizeof(struct clip_udp_record) == 52U) ? 1 : -1];

/* IEEE CRC32 helper (no Zephyr dependency). */
uint32_t clip_udp_crc32(uint32_t seed, const uint8_t *data, size_t len);

/* Build a record from RAM values (host/token may be NULL/empty). Copies at
 * most CLIP_UDP_HOST_MAX-1 / CLIP_UDP_TOKEN_BUF-1 bytes, NUL terminates and
 * fills the CRC. */
void clip_udp_record_init(struct clip_udp_record *r, const char *host,
                          uint16_t port, bool auto_on, const char *token);

/* Validate magic, version, CRC, NUL termination and token shape. */
bool clip_udp_record_validate(const struct clip_udp_record *r);

/* True when the record carries no target (disabled/blank tombstone). */
bool clip_udp_record_disabled(const struct clip_udp_record *r);

/* Build the blank (disabled) tombstone record. */
void clip_udp_record_clear(struct clip_udp_record *r);

/* True when two records carry the same authorization material (target host,
 * port and sync token). The auto_join scheduling flag is NOT authorization:
 * toggling AUTH+UDP=auto must not bump the authorization generation or
 * invalidate an online UDP session. */
static inline bool clip_udp_record_same_auth(
    const struct clip_udp_record *a, const struct clip_udp_record *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    return a->port == b->port &&
           strncmp(a->host, b->host, CLIP_UDP_HOST_MAX) == 0 &&
           strncmp(a->token, b->token, CLIP_UDP_TOKEN_BUF) == 0;
}

/* True when two records are identical (including auto_join). */
static inline bool clip_udp_record_equal(const struct clip_udp_record *a,
                                         const struct clip_udp_record *b)
{
    return clip_udp_record_same_auth(a, b) &&
           (a->auto_join ? 1U : 0U) == (b->auto_join ? 1U : 0U);
}

/* ---- Atomic STA credential record -------------------------------------
 * SSID and PSK are committed as one fixed-size, CRC-protected settings
 * record so a power cut between the two writes can never leave a mixed
 * pair (new SSID with the previous PSK). A damaged record fails closed
 * (credentials disabled) instead of falling back to legacy keys. */
#define CLIP_STA_CFG_MAGIC    0x53544131u /* "STA1" */
#define CLIP_STA_CFG_VERSION  1u
#define CLIP_STA_SSID_BUF     33u
#define CLIP_STA_PSK_BUF      65u

struct clip_sta_record {
    uint32_t magic;
    uint32_t crc;
    uint8_t version;
    uint8_t reserved[3];
    char ssid[CLIP_STA_SSID_BUF];
    char psk[CLIP_STA_PSK_BUF];
    uint8_t pad[2];
};

typedef char clip_sta_record_size_assert[
    (sizeof(struct clip_sta_record) == 112U) ? 1 : -1];

void clip_sta_record_init(struct clip_sta_record *r, const char *ssid,
                          const char *psk);
bool clip_sta_record_validate(const struct clip_sta_record *r);
bool clip_sta_record_disabled(const struct clip_sta_record *r);
void clip_sta_record_clear(struct clip_sta_record *r);

#endif /* CLIP_CONFIG_STORE_POLICY_H */