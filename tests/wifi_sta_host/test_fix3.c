/*
 * FIX3 host tests: UDP client-epoch linkage, config auto generation split,
 * reset transaction strict phases, BLE bond policy.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ble_bond_policy.h"
#include "config_store_policy.h"
#include "reset_txn_policy.h"
#include "transfer_busy_policy.h"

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

/* Model of transport_udp.c's client/stream epochs using the SAME pure
 * helpers compiled into the firmware. Covers the full FIX3 B1 failure:
 * FILE_START -> FILE_END -> FILE_ACK(NACK) -> repair -> FILE_END ->
 * FILE_ACK(OK) -> TRANSFER_DONE must keep stream_epoch == client_epoch. */
static void test_udp_epoch_linkage(void)
{
    bool had_addr = false;
    uint32_t old_ip = 0U;
    uint16_t old_port = 0U;
    uint32_t client_epoch = 1U;
    uint32_t socket_gen = 5U;
    bool stream_bound = false;
    uint32_t stream_epoch = 0U;
    uint32_t stream_socket_gen = 0U;
    uint32_t peer_ip = 0x010000A8U;
    uint16_t peer_port = 0x1F99U;

    /* First commit (AT+DOWNLOAD / START=RTC): address changes from none. */
    bool changed = udp_client_addr_changed(had_addr, old_ip, old_port,
                                           peer_ip, peer_port);
    CHECK(changed);
    if (changed) {
        client_epoch = udp_epoch_next(client_epoch);
    }
    had_addr = true;
    old_ip = peer_ip;
    old_port = peer_port;
    uint32_t E = client_epoch; /* 2 */

    /* FILE_START binds the stream to the live client/socket epochs. */
    stream_bound = true;
    stream_epoch = client_epoch;
    stream_socket_gen = socket_gen;

    /* FILE_END opens the ACK window; FILE_ACK(NACK) only consumes the
     * window and never commits a destination -> epoch unchanged. */
    CHECK(udp_ack_window_matches(true, true, 11U, 11U, peer_ip, peer_ip,
                                 peer_port, peer_port));
    CHECK(client_epoch == E);
    CHECK(stream_epoch == client_epoch);

    /* Selective repair sends DATA at explicit seqs via raw_sendto_stream. */
    CHECK(udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                              stream_socket_gen, socket_gen));
    CHECK(udp_stream_target_ok(stream_bound, true, stream_epoch,
                               client_epoch, stream_socket_gen, socket_gen));

    /* Retry FILE_END + FILE_ACK(OK). */
    CHECK(udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                              stream_socket_gen, socket_gen));

    /* TRANSFER_DONE must still be sendable (the FIX2 regression was -ESTALE). */
    CHECK(udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                              stream_socket_gen, socket_gen));

    /* A repeated commit of the SAME address is idempotent (repeated RTC
     * DOWNLOAD from the same source): no epoch bump, stream stays valid. */
    changed = udp_client_addr_changed(had_addr, old_ip, old_port,
                                      peer_ip, peer_port);
    CHECK(!changed);
    CHECK(client_epoch == E);
    CHECK(udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                              stream_socket_gen, socket_gen));

    /* A real address change (different port/IP) bumps and invalidates. */
    uint16_t other_port = 0x2328U;
    changed = udp_client_addr_changed(had_addr, old_ip, old_port, peer_ip,
                                      other_port);
    CHECK(changed);
    client_epoch = udp_epoch_next(client_epoch);
    CHECK(client_epoch == E + 1U);
    CHECK(!udp_stream_epoch_ok(stream_bound, stream_epoch, client_epoch,
                               stream_socket_gen, socket_gen));

    /* Rolling epoch wraps to 1, never 0. */
    CHECK(udp_epoch_next(0xFFFFFFFFU) == 1U);
}

static void test_config_auto_generation_split(void)
{
    struct clip_udp_record a;
    struct clip_udp_record b;
    struct clip_udp_record c;

    clip_udp_record_init(&a, "192.168.1.10", 8089U, false,
                         "0123456789abcdef");
    b = a;
    b.auto_join = 1U; /* only the scheduling flag changed */
    CHECK(clip_udp_record_same_auth(&a, &b));
    CHECK(!clip_udp_record_equal(&a, &b));

    /* Different port / host / token is an authorization change. */
    c = a;
    c.port = 8090U;
    CHECK(!clip_udp_record_same_auth(&a, &c));
    c = a;
    c.host[0] = '2';
    CHECK(!clip_udp_record_same_auth(&a, &c));
    c = a;
    c.token[0] = 'f';
    CHECK(!clip_udp_record_same_auth(&a, &c));

    /* Idempotent identical record. */
    c = a;
    CHECK(clip_udp_record_equal(&a, &c));
    CHECK(clip_udp_record_same_auth(&a, &c));
}

static void test_reset_txn_strict_and_media(void)
{
    struct clip_reset_txn t;

    /* PAIR chain must advance one step at a time and finish only at DONE. */
    clip_reset_txn_init(&t, CLIP_RESET_PAIR, 3U, CLIP_RESET_PHASE_PREPARED);
    CHECK(!clip_reset_txn_can_finish(&t));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_SD));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_BONDS));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_PREPARED));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_BONDS));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_SD));
    CHECK(!clip_reset_txn_set_sd_media(&t, 77U, 0U));
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_PRESENT,
                                      0xCAFEBABEU));
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_PRESENT &&
          t.sd_media_fp == 0xCAFEBABEU);
    CHECK(clip_reset_txn_validate(&t));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_BONDS));
    CHECK(!clip_reset_txn_can_finish(&t));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(clip_reset_txn_can_finish(&t));

    /* OWNER has its own short chain. */
    clip_reset_txn_init(&t, CLIP_RESET_OWNER, 4U, CLIP_RESET_PHASE_PREPARED);
    CHECK(!clip_reset_txn_advance(&t, CLIP_RESET_PHASE_SD));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_CONFIG));
    CHECK(clip_reset_txn_advance(&t, CLIP_RESET_PHASE_DONE));
    CHECK(clip_reset_txn_can_finish(&t));

    /* Unrecorded media default and every legal media state validate. */
    clip_reset_txn_init(&t, CLIP_RESET_FACTORY, 5U,
                        CLIP_RESET_PHASE_PREPARED);
    CHECK(t.sd_media == CLIP_RESET_SD_MEDIA_UNRECORDED);
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_ABSENT, 0U));
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_MISMATCH, 0U));
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_REAUTH, 0U));
    CHECK(clip_reset_txn_set_sd_media(&t, CLIP_RESET_SD_MEDIA_PRESENT, 1U));
    CHECK(clip_reset_txn_validate(&t));
}

static void test_strict_ble_policy_and_udp_config(void)
{
    CHECK(ble_bond_pool_full_action(false, false) ==
          BLE_BOND_FULL_DISCONNECT_ONLY);
    CHECK(ble_bond_pool_full_action(false, true) == BLE_BOND_FULL_CLEAR);
    CHECK(ble_bond_pool_full_action(true, false) == BLE_BOND_FULL_CLEAR);
    CHECK(ble_key_delete_proved(0));
    CHECK(!ble_key_delete_proved(-EIO));
    CHECK(!ble_key_write_proved(-EIO, 0, 0, false, 0, 0));
}

int main(void)
{
    test_udp_epoch_linkage();
    test_config_auto_generation_split();
    test_reset_txn_strict_and_media();
    test_strict_ble_policy_and_udp_config();
    printf("test_fix3: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
