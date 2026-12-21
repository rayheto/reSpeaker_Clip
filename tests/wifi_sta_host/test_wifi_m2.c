/*
 * Host unit tests for the S1 WiFi STA AT/UDP-security pure-C modules:
 *  - at_cmd_policy.c   : official v1.0 command transport policy / UDP
 *                        allowlist / line parser / download argument parser
 *  - wifi_udp_auth.c   : session + sync token format/compare/parse,
 *                        constant-time compare, (IP,port) binding lifecycle
 *  - at_log.c          : log redaction for WSTA/WIFI/AUTH/UDP
 *  - ble_bond_policy.h : address-based new-owner pairing policy
 *  - owner_reset_policy.h : persisted owner-handoff gate lifecycle
 *  - transfer_busy_policy.h : transfer admission classification
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "at_cmd_policy.h"
#include "at_log.h"
#include "ble_bond_policy.h"
#include "owner_reset_policy.h"
#include "transfer_busy_policy.h"
#include "wifi_sta_cfg.h"
#include "wifi_sta_policy.h"
#include "wifi_udp_auth.h"

static int g_checks;
static int g_failed;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_INT(actual, expected) do { \
    long _a = (long)(actual); \
    long _e = (long)(expected); \
    g_checks++; \
    if (_a != _e) { \
        g_failed++; \
        fprintf(stderr, "FAIL %s:%d: %s = %ld, expected %ld\n", \
                __FILE__, __LINE__, #actual, _a, _e); \
    } \
} while (0)

static void make_line(char *dst, size_t size, const char *name,
                      const char *args)
{
    size_t pos = 0U;

    dst[0] = '\0';
    if (pos + 3U < size) { memcpy(dst + pos, "AT+", 3); pos += 3; }
    {
        size_t n = strlen(name);

        if (pos + n + 1U < size) { memcpy(dst + pos, name, n); pos += n; }
    }
    if (args != NULL && args[0] != '\0' &&
        pos + 1U + strlen(args) + 1U < size) {
        dst[pos++] = '=';
        size_t n = strlen(args);

        memcpy(dst + pos, args, n);
        pos += n;
    }
    dst[pos] = '\0';
}

static void test_token_format_compare_parse(void)
{
    const uint8_t rnd[8] = { 0x00, 0x01, 0x0f, 0x10, 0xab, 0xcd, 0xef, 0xff };
    const uint8_t rnd2[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    char tok[WIFI_UDP_TOKEN_BUF];
    char tok2[WIFI_UDP_TOKEN_BUF];
    char parsed[WIFI_UDP_TOKEN_BUF];

    wifi_udp_token_format(rnd, sizeof(rnd), tok);
    CHECK(strlen(tok) == WIFI_UDP_TOKEN_LEN);
    CHECK(strcmp(tok, "00010f10abcdefff") == 0);
    CHECK(wifi_udp_token_is_wellformed(tok, WIFI_UDP_TOKEN_LEN));
    wifi_udp_token_format(rnd, sizeof(rnd), tok2);
    CHECK(strcmp(tok, tok2) == 0);
    wifi_udp_token_format(rnd2, sizeof(rnd2), tok2);
    CHECK(strcmp(tok, tok2) != 0);
    CHECK(wifi_udp_token_is_wellformed(tok2, WIFI_UDP_TOKEN_LEN));
    wifi_udp_token_format(NULL, 0, tok2);
    CHECK(strcmp(tok2, "0000000000000000") == 0);
    wifi_udp_token_format(rnd, 4, tok2);
    CHECK(wifi_udp_token_is_wellformed(tok2, WIFI_UDP_TOKEN_LEN));
    CHECK(strstr(tok2, "ef") == NULL);

    CHECK(!wifi_udp_token_is_wellformed(tok, WIFI_UDP_TOKEN_LEN - 1));
    CHECK(!wifi_udp_token_is_wellformed(tok, WIFI_UDP_TOKEN_LEN + 1));
    CHECK(!wifi_udp_token_is_wellformed(NULL, WIFI_UDP_TOKEN_LEN));
    CHECK(!wifi_udp_token_is_wellformed("00010f10abcdeffg",
                                        WIFI_UDP_TOKEN_LEN));

    wifi_udp_token_format(rnd, sizeof(rnd), tok);
    CHECK(wifi_udp_token_equals(tok, "00010f10abcdefff"));
    CHECK(wifi_udp_token_equals(tok, "00010F10ABCDEFFF"));
    CHECK(!wifi_udp_token_equals(tok, "00010f10abcdeffe"));
    CHECK(!wifi_udp_token_equals(tok, "00010f10abcdefff0"));
    CHECK(!wifi_udp_token_equals(tok, "00010f10abcdeff"));
    CHECK(!wifi_udp_token_equals(NULL, tok));
    CHECK(!wifi_udp_token_equals(tok, NULL));
    CHECK(!wifi_udp_token_equals("zzzzzzzzzzzzzzzz", "zzzzzzzzzzzzzzzz"));

    /* Constant-time contract: every single-position mismatch (including the
     * first and last digit) is rejected, and uppercase/lowercase digits at
     * each position compare equal. */
    {
        char base[WIFI_UDP_TOKEN_BUF];
        char probe[WIFI_UDP_TOKEN_BUF];

        wifi_udp_token_format(rnd, sizeof(rnd), base);
        for (size_t pos = 0; pos < WIFI_UDP_TOKEN_LEN; pos++) {
            memcpy(probe, base, sizeof(base));
            probe[pos] = (probe[pos] == '0') ? '1' : '0';
            CHECK(!wifi_udp_token_equals(base, probe));
            CHECK(!wifi_udp_token_equals(probe, base));

            memcpy(probe, base, sizeof(base));
            if (probe[pos] >= 'a' && probe[pos] <= 'f') {
                probe[pos] = (char)(probe[pos] - 'a' + 'A');
            } else if (probe[pos] >= '0' && probe[pos] <= '9') {
                /* digits have no case: change to a different hex digit */
                probe[pos] = (probe[pos] == '9') ? '8' : '9';
                CHECK(!wifi_udp_token_equals(base, probe));
                continue;
            }
            CHECK(wifi_udp_token_equals(base, probe));
        }
        /* All positions different still rejected. */
        memcpy(probe, base, sizeof(base));
        for (size_t pos = 0; pos < WIFI_UDP_TOKEN_LEN; pos++) {
            probe[pos] = (base[pos] == 'f') ? '0' : 'f';
        }
        CHECK(!wifi_udp_token_equals(base, probe));
    }

    memset(tok2, 'A', sizeof(tok2));
    wifi_udp_token_clear(tok2);
    for (size_t i = 0; i < sizeof(tok2); i++) {
        CHECK(tok2[i] == '\0');
    }
    wifi_udp_token_clear(NULL);

    CHECK(wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff", 24, parsed));
    CHECK(strcmp(parsed, "00010f10abcdefff") == 0);
    CHECK(wifi_udp_parse_auth_line("AT+AUTH=00010F10ABCDEFFF", 24, parsed));
    CHECK(strcmp(parsed, "00010F10ABCDEFFF") == 0);
    CHECK(wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff\r\n", 26,
                                   parsed));
    CHECK(wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff\n", 25, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdeff", 23, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff0", 25, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdeffg", 24, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+auth=00010f10abcdefff", 24, parsed));
    CHECK(!wifi_udp_parse_auth_line("at+AUTH=00010f10abcdefff", 24, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH =00010f10abcdefff", 25, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff ", 25, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff\r\n\r\n", 28,
                                    parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+LIST", 7, parsed));
    CHECK(!wifi_udp_parse_auth_line(NULL, 24, parsed));
    CHECK(!wifi_udp_parse_auth_line("AT+AUTH=00010f10abcdefff", 24, NULL));
    CHECK(parsed[0] == '\0'); /* cleared on failure */
}

static void test_auth_state_classify(void)
{
    struct wifi_udp_auth_state s;
    const char *tok = "00010f10abcdefff";
    const char *tok_up = "00010F10ABCDEFFF";
    const char *auth_ok = "AT+AUTH=00010f10abcdefff";

    wifi_udp_auth_reset(&s);
    CHECK(!s.require_auth);
    CHECK(!s.peer_bound);
    /* AP mode: everything accepted, legacy behavior */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "x", 1,
                                        NULL),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, false, 0, 0, NULL, 0, NULL),
                 WIFI_UDP_RX_ACCEPT);

    /* STA mode, no peer bound yet */
    wifi_udp_auth_set_required(&s, true);
    CHECK(s.require_auth);
    CHECK(!s.peer_bound);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        "AT+AUTH=ffffffffffffffff", 24, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        auth_ok, 24, NULL),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        auth_ok, 24, "bad"),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, false, 0x0102, 0x1F90,
                                        auth_ok, 24, tok),
                 WIFI_UDP_RX_DROP);
    CHECK(!s.peer_bound); /* classify never mutates */

    /* Valid AUTH (case-insensitive hex) with matching token authorizes */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        "AT+AUTH=00010F10ABCDEFFF", 24,
                                        tok),
                 WIFI_UDP_RX_AUTHORIZE);
    CHECK(!s.peer_bound);
    wifi_udp_auth_bind_peer(&s, 0x0102, 0x1F90);
    CHECK(s.peer_bound);
    CHECK(s.peer_ip == 0x0102);
    CHECK(s.peer_port == 0x1F90);
    CHECK(wifi_udp_auth_bound_to(&s, 0x0102, 0x1F90));
    CHECK(!wifi_udp_auth_bound_to(&s, 0x0102, 0x1F91));

    /* Bound peer: exact (IP,port) only; other source ignored even with token */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0103, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F91, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, false, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, auth_ok,
                                        24, tok),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0103, 0x1F90,
                                        "AT+AUTH=00010f10abcdefff", 24,
                                        tok),
                 WIFI_UDP_RX_DROP);
    /* A bound peer repeating a wrong/malformed AUTH is dropped silently,
     * not admitted by the already-bound shortcut; only a valid AUTH is
     * accepted. */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        "AT+AUTH=ffffffffffffffff", 24, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        "AT+AUTH=1234", 12, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90,
                                        "AT+AUTH=00010f10abcdefff", 24, tok),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_ACCEPT);
    CHECK(s.peer_bound);

    /* Revocation (link loss / mode switch / OFF) clears the bound source */
    wifi_udp_auth_revoke_peer(&s);
    CHECK(!s.peer_bound);
    CHECK(s.peer_ip == 0);
    CHECK(s.peer_port == 0);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x1F90, auth_ok,
                                        24, tok),
                 WIFI_UDP_RX_AUTHORIZE);
    wifi_udp_auth_bind_peer(&s, 0x0A00, 0x1F90);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x1F90, "HEART", 5,
                                        NULL),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x1F90, auth_ok,
                                        24, tok_up),
                 WIFI_UDP_RX_ACCEPT);

    /* Returning to AP mode revokes the peer and accepts legacy packets */
    wifi_udp_auth_set_required(&s, false);
    CHECK(!s.require_auth);
    CHECK(!s.peer_bound);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0B00, 0x2222, "AT+LIST",
                                        7, NULL),
                 WIFI_UDP_RX_ACCEPT);

    /* Defensive NULL */
    CHECK_EQ_INT(wifi_udp_auth_classify(NULL, true, 0, 0, "x", 1, tok),
                 WIFI_UDP_RX_DROP);
    wifi_udp_auth_reset(NULL);
    wifi_udp_auth_revoke_peer(NULL);
    wifi_udp_auth_set_required(NULL, true);
    wifi_udp_auth_bind_peer(NULL, 1, 2);
    CHECK(!wifi_udp_auth_bound_to(NULL, 1, 2));
}

static void test_auth_binding_conflict_rebind(void)
{
    struct wifi_udp_auth_state s;
    const char *tok = "00010f10abcdefff";
    const char *auth = "AT+AUTH=00010f10abcdefff";

    wifi_udp_auth_reset(&s);
    wifi_udp_auth_set_required(&s, true);

    /* Checked bind: new -> OK, same -> SAME, other -> CONFLICT (unchanged). */
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, 0x0102, 0x1F90),
                 WIFI_UDP_AUTH_BIND_OK);
    CHECK(wifi_udp_auth_bound_to(&s, 0x0102, 0x1F90));
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, 0x0102, 0x1F90),
                 WIFI_UDP_AUTH_BIND_SAME);
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, 0x0A00, 0x2222),
                 WIFI_UDP_AUTH_BIND_CONFLICT);
    CHECK(wifi_udp_auth_bound_to(&s, 0x0102, 0x1F90));
    CHECK(!wifi_udp_auth_bound_to(&s, 0x0A00, 0x2222));

    /* A different peer presenting the correct token while bound is dropped
     * (binding conflict, no steal, classify never mutates state). */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x2222, auth, 24,
                                        tok),
                 WIFI_UDP_RX_DROP);
    CHECK(wifi_udp_auth_bound_to(&s, 0x0102, 0x1F90));
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, auth, 24,
                                        tok),
                 WIFI_UDP_RX_ACCEPT);

    /* Explicit rebind (token rotation) moves the single binding. */
    CHECK(wifi_udp_auth_rebind_peer(&s, 0x0A00, 0x2222));
    CHECK(wifi_udp_auth_bound_to(&s, 0x0A00, 0x2222));
    CHECK(!wifi_udp_auth_bound_to(&s, 0x0102, 0x1F90));
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x2222, "AT+LIST",
                                        7, tok),
                 WIFI_UDP_RX_ACCEPT);

    /* Revoke + rebind via the checked path also works. */
    wifi_udp_auth_revoke_peer(&s);
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, 0x0B00, 0x3333),
                 WIFI_UDP_AUTH_BIND_OK);
    CHECK(wifi_udp_auth_bound_to(&s, 0x0B00, 0x3333));

    /* NULL-safety of bind helpers. */
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(NULL, 1, 2),
                 WIFI_UDP_AUTH_BIND_INVALID);
    CHECK(!wifi_udp_auth_rebind_peer(NULL, 1, 2));
}

static void test_auth_sync_token(void)
{
    struct wifi_udp_auth_state s;
    struct wifi_udp_auth_tokens tokens;
    const char *session = "1111111111111111";
    const char *sync = "2222222222222222";
    const uint32_t server_ip = 0x0A000001U;
    const uint32_t other_ip = 0x0A000002U;
    const char *auth_session = "AT+AUTH=1111111111111111";
    const char *auth_sync = "AT+AUTH=2222222222222222";
    const char *auth_wrong = "AT+AUTH=3333333333333333";

    tokens.session_token = session;
    tokens.sync_token = sync;
    tokens.sync_server_valid = true;
    tokens.sync_server_ip = server_ip;

    CHECK(wifi_udp_auth_sync_applicable(&tokens, server_ip));
    CHECK(!wifi_udp_auth_sync_applicable(&tokens, other_ip));
    {
        struct wifi_udp_auth_tokens t2 = tokens;

        t2.sync_server_valid = false;
        CHECK(!wifi_udp_auth_sync_applicable(&t2, server_ip));
        t2 = tokens;
        t2.sync_token = NULL;
        CHECK(!wifi_udp_auth_sync_applicable(&t2, server_ip));
        t2 = tokens;
        t2.sync_token = "not-a-hex-token";
        CHECK(!wifi_udp_auth_sync_applicable(&t2, server_ip));
        t2 = tokens;
        t2.session_token = NULL;
        CHECK(wifi_udp_auth_sync_applicable(&t2, server_ip));
        CHECK(!wifi_udp_auth_sync_applicable(NULL, server_ip));
    }

    wifi_udp_auth_reset(&s);
    wifi_udp_auth_set_required(&s, true);

    /* Session token works from any peer. */
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, other_ip, 0x2222,
                                           auth_session, 24, &tokens),
                 WIFI_UDP_RX_AUTHORIZE);
    /* Sync token works only from the configured AT+UDP server IP. */
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_AUTHORIZE);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, other_ip, 0x1111,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_DROP);
    /* Sync token does not work if the server is not configured. */
    {
        struct wifi_udp_auth_tokens t2 = tokens;

        t2.sync_server_valid = false;
        CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                               auth_sync, 24, &t2),
                     WIFI_UDP_RX_DROP);
        t2 = tokens;
        t2.session_token = NULL;
        CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                               auth_sync, 24, &t2),
                     WIFI_UDP_RX_AUTHORIZE);
        CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, other_ip, 0x1111,
                                               auth_sync, 24, &t2),
                     WIFI_UDP_RX_DROP);
        CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                               auth_session, 24, &t2),
                     WIFI_UDP_RX_DROP);
    }

    /* Wrong/malformed packets and invalid peers are dropped. */
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           auth_wrong, 24, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           "AT+AUTH=222222222222222",
                                           23, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           "AT+LIST", 7, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, false, server_ip, 0x1111,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           NULL, 0, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           auth_sync, 24, NULL),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(NULL, true, server_ip, 0x1111,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_DROP);

    /* Once the server peer binds, another peer (even session-token holder)
     * is dropped; the same server peer is accepted. */
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, server_ip, 0x1111),
                 WIFI_UDP_AUTH_BIND_OK);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           "AT+LIST", 7, &tokens),
                 WIFI_UDP_RX_ACCEPT);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, other_ip, 0x2222,
                                           auth_session, 24, &tokens),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1112,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_DROP);

    /* Rotation: revoke peer, session token binds a new peer even if the old
     * sync token would also be valid. */
    wifi_udp_auth_revoke_peer(&s);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, other_ip, 0x3333,
                                           auth_session, 24, &tokens),
                 WIFI_UDP_RX_AUTHORIZE);
    CHECK_EQ_INT(wifi_udp_auth_bind_peer_checked(&s, other_ip, 0x3333),
                 WIFI_UDP_AUTH_BIND_OK);
    CHECK_EQ_INT(wifi_udp_auth_classify_ex(&s, true, server_ip, 0x1111,
                                           auth_sync, 24, &tokens),
                 WIFI_UDP_RX_DROP);
}

/* Official v1.0 command x transport truth table. */
struct cmd_policy_case {
    const char *name;
    const char *args;
    bool udp_ok;
    bool secure_only;
};

static void check_policy_case(const struct cmd_policy_case *c)
{
    bool udp_only = (strcmp(c->name, "AUTH") == 0);
    bool other_ok = !udp_only && !c->secure_only && c->udp_ok;
    char line[512];
    size_t len;

    CHECK_EQ_INT(at_cmd_udp_allowed(c->name, c->args), c->udp_ok);
    CHECK_EQ_INT(at_cmd_secure_transport_only(c->name), c->secure_only);
    CHECK_EQ_INT(at_cmd_udp_only(c->name), udp_only);

    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_BLE, c->name, c->args),
                 udp_only ? AT_TRANSPORT_DENY : AT_TRANSPORT_OK);
    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_USB, c->name, c->args),
                 udp_only ? AT_TRANSPORT_DENY : AT_TRANSPORT_OK);
    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_UDP, c->name, c->args),
                 c->udp_ok ? AT_TRANSPORT_OK : AT_TRANSPORT_DENY_UDP);
    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_OTHER, c->name,
                                        c->args),
                 other_ok ? AT_TRANSPORT_OK : AT_TRANSPORT_DENY);

    make_line(line, sizeof(line), c->name, c->args);
    len = strlen(line);
    CHECK_EQ_INT(at_cmd_line_udp_allowed(line, len), c->udp_ok);
}

static void test_at_cmd_policy_official_matrix(void)
{
    static const struct cmd_policy_case cases[] = {
        /* UDP allowlist: data plane + rtc stream lifecycle */
        { "LIST", "", true, false },
        { "LIST", "20260101120000?1&10", true, false },
        { "MARKS", "20260101120000?1&20", true, false },
        { "DOWNLOAD", "20260101120000", true, false },
        { "CANCEL", "", true, false },
        { "GSTAT", "", true, false },
        { "BATT", "", true, false },
        { "STORAGE", "", true, false },
        { "DEVICE", "", true, false },
        { "VERSION", "", true, false },
        { "STOP", "", true, false },
        { "PAUSE", "", true, false },
        { "RESUME", "", true, false },
        { "AUTH", "00010f10abcdefff", true, false },
        /* Operation-aware teardown / RTC forms */
        { "WIFI", "off", true, false },
        { "WIFI", "OFF", true, false },
        { "WIFI", "0", true, false },
        { "WSTA", "off", true, true },
        { "WSTA", "OFF", true, true },
        { "WSTA", "0", true, true },
        { "START", "rtc", true, false },
        { "START", "RTC", true, false },
        /* WSTA: everything except off|0 is BLE/USB-only */
        { "WSTA", "", false, true },
        { "WSTA", "on", false, true },
        { "WSTA", "1", false, true },
        { "WSTA", "clear", false, true },
        { "WSTA", "scan", false, true },
        { "WSTA", "diag", false, true },
        { "WSTA", "ps0", false, true },
        { "WSTA", "ps600", false, true },
        { "WSTA", "ps10000", false, true },
        { "WSTA", "MyNet,password1", false, true },
        { "WSTA", "clear,password1", false, true },
        { "WSTA", "off now", false, true },
        /* WSCAN / UDP: never UDP */
        { "WSCAN", "", false, true },
        { "WSCAN", "2", false, true },
        { "UDP", "", false, true },
        { "UDP", "192.168.1.5,8089", false, true },
        { "UDP", "auto,1", false, true },
        { "UDP", "off", false, true },
        /* WIFI: only off|0 over UDP */
        { "WIFI", "", false, false },
        { "WIFI", "?", false, false },
        { "WIFI", "on", false, false },
        { "WIFI", "1", false, false },
        { "WIFI", "sta", false, false },
        { "WIFI", "ap", false, false },
        { "WIFI", "off now", false, false },
        /* START: only rtc over UDP */
        { "START", "", false, false },
        { "START", "normal", false, false },
        { "START", "enhanced", false, false },
        { "START", "merge", false, false },
        { "START", "rtc ", false, false },
        /* Management / destructive: BLE/USB only, UDP default deny */
        { "FORMAT", "", false, true },
        { "DELETE", "20260101120000", false, true },
        { "PURGE", "", false, true },
        { "GC", "", false, true },
        { "PAIR", "reset", false, true },
        { "FACTORY", "confirm", false, true },
        { "SN", "ABC123", false, true },
        { "DFU", "", false, true },
        { "REBOOT", "", false, true },
        { "POWEROFF", "", false, true },
        { "USB", "on", false, true },
        { "NAME", "Clip", false, true },
        { "MODE", "enhanced", false, true },
        { "TIME", "20260101120000", false, true },
        { "AUTODEL", "off", false, true },
        { "LOG", "off", false, true },
        { "MARK", "", false, true },
        { "BRIGHTNESS", "50", false, true },
        { "WIFICFG", "36:US", false, true },
        /* Removed legacy forms and unknown names: default deny */
        { "WIFISTA", "", false, false },
        { "WIFISTA", "clear", false, false },
        { "CUSTOM", "", false, false },
        { "UNKNOWN", "", false, false },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        check_policy_case(&cases[i]);
    }

    /* Operation-aware helpers directly. */
    CHECK(at_cmd_wifi_udp_allowed("off"));
    CHECK(at_cmd_wifi_udp_allowed("0"));
    CHECK(at_cmd_wifi_udp_allowed("Off"));
    CHECK(!at_cmd_wifi_udp_allowed("on"));
    CHECK(!at_cmd_wifi_udp_allowed("1"));
    CHECK(!at_cmd_wifi_udp_allowed("?"));
    CHECK(!at_cmd_wifi_udp_allowed(""));
    CHECK(!at_cmd_wifi_udp_allowed(NULL));
    CHECK(at_cmd_wsta_udp_allowed("off"));
    CHECK(at_cmd_wsta_udp_allowed("0"));
    CHECK(at_cmd_wsta_udp_allowed("OFF"));
    CHECK(!at_cmd_wsta_udp_allowed("on"));
    CHECK(!at_cmd_wsta_udp_allowed("1"));
    CHECK(!at_cmd_wsta_udp_allowed("clear"));
    CHECK(!at_cmd_wsta_udp_allowed("scan"));
    CHECK(!at_cmd_wsta_udp_allowed("diag"));
    CHECK(!at_cmd_wsta_udp_allowed("ps600"));
    CHECK(!at_cmd_wsta_udp_allowed("MyNet,password1"));
    CHECK(!at_cmd_wsta_udp_allowed(""));
    CHECK(!at_cmd_wsta_udp_allowed(NULL));
    CHECK(at_cmd_start_udp_allowed("rtc"));
    CHECK(at_cmd_start_udp_allowed("RTC"));
    CHECK(!at_cmd_start_udp_allowed(""));
    CHECK(!at_cmd_start_udp_allowed("normal"));
    CHECK(!at_cmd_start_udp_allowed("enhanced"));
    CHECK(!at_cmd_start_udp_allowed("merge"));
    CHECK(!at_cmd_start_udp_allowed("rtc,extra"));
    CHECK(!at_cmd_start_udp_allowed(NULL));

    /* NULL/empty names never pass any predicate. */
    CHECK(!at_cmd_udp_allowed(NULL, ""));
    CHECK(!at_cmd_udp_allowed("", ""));
    CHECK(!at_cmd_secure_transport_only(NULL));
    CHECK(!at_cmd_udp_only(NULL));
    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_BLE, NULL, ""),
                 AT_TRANSPORT_DENY);
    CHECK_EQ_INT(at_cmd_transport_check(AT_TRANSPORT_UDP, "", ""),
                 AT_TRANSPORT_DENY_UDP);
}

static void test_at_cmd_policy_parser(void)
{
    char name[32];
    char args[64];

    CHECK(at_cmd_line_parse("AT+WIFI=off", strlen("AT+WIFI=off"),
                            name, sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WIFI") == 0 && strcmp(args, "off") == 0);
    CHECK(at_cmd_line_parse("AT+LIST?2&10", strlen("AT+LIST?2&10"),
                            name, sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "LIST") == 0 && args[0] == '\0');
    CHECK(at_cmd_line_parse("AT+WSTA=clear", strlen("AT+WSTA=clear"),
                            name, sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WSTA") == 0 && strcmp(args, "clear") == 0);
    CHECK(at_cmd_line_parse("AT+WSTA=clear,password1",
                            strlen("AT+WSTA=clear,password1"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WSTA") == 0 &&
          strcmp(args, "clear,password1") == 0);
    CHECK(at_cmd_line_parse("AT+WSTA?", strlen("AT+WSTA?"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WSTA") == 0 && args[0] == '\0');
    CHECK(at_cmd_line_parse("AT+WSCAN?2", strlen("AT+WSCAN?2"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WSCAN") == 0 && args[0] == '\0');
    CHECK(at_cmd_line_parse("AT+UDP=auto,1", strlen("AT+UDP=auto,1"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "UDP") == 0 && strcmp(args, "auto,1") == 0);
    CHECK(at_cmd_line_parse("AT+START=rtc", strlen("AT+START=rtc"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "START") == 0 && strcmp(args, "rtc") == 0);
    CHECK(at_cmd_line_parse("AT+WIFI = off\r\n",
                            strlen("AT+WIFI = off\r\n"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "WIFI") == 0 && strcmp(args, "off") == 0);
    CHECK(at_cmd_line_parse("AT+WIFI=off  \r\n",
                            strlen("AT+WIFI=off  \r\n"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(args, "off  ") == 0);
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI=off ", 12));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=off ", 12));
    CHECK(!at_cmd_line_udp_allowed("AT+START=rtc ", 13));
    CHECK(at_cmd_line_parse("at+wifi=OFF", strlen("at+wifi=OFF"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(name, "wifi") == 0 && strcmp(args, "OFF") == 0);
    CHECK(at_cmd_line_parse("AT+WSTA=My Net,pass word",
                            strlen("AT+WSTA=My Net,pass word"), name,
                            sizeof(name), args, sizeof(args)));
    CHECK(strcmp(args, "My Net,pass word") == 0);

    /* Raw line UDP allowlist, official forms. */
    CHECK(at_cmd_line_udp_allowed("AT+LIST", 7));
    CHECK(at_cmd_line_udp_allowed("AT+LIST?2&10", 12));
    CHECK(at_cmd_line_udp_allowed("AT+MARKS=20260101120000?1&20",
                                  strlen("AT+MARKS=20260101120000?1&20")));
    CHECK(at_cmd_line_udp_allowed("AT+DOWNLOAD=20260101120000",
                                  strlen("AT+DOWNLOAD=20260101120000")));
    CHECK(at_cmd_line_udp_allowed("AT+CANCEL", 9));
    CHECK(at_cmd_line_udp_allowed("AT+GSTAT", 8));
    CHECK(at_cmd_line_udp_allowed("AT+BATT?", 8));
    CHECK(at_cmd_line_udp_allowed("AT+STORAGE?", 11));
    CHECK(at_cmd_line_udp_allowed("AT+DEVICE?", 10));
    CHECK(at_cmd_line_udp_allowed("AT+VERSION", 10));
    CHECK(at_cmd_line_udp_allowed("AT+AUTH=00010f10abcdefff", 24));
    CHECK(at_cmd_line_udp_allowed("AT+WIFI=off", 11));
    CHECK(at_cmd_line_udp_allowed("AT+WIFI=0", 9));
    CHECK(at_cmd_line_udp_allowed("AT+WIFI=off\r\n", 13));
    CHECK(at_cmd_line_udp_allowed("at+wifi=OFF", 11));
    CHECK(at_cmd_line_udp_allowed("AT+WSTA=off", 11));
    CHECK(at_cmd_line_udp_allowed("AT+WSTA=0", 9));
    CHECK(at_cmd_line_udp_allowed("AT+START=rtc", 12));
    CHECK(at_cmd_line_udp_allowed("AT+STOP", 7));
    CHECK(at_cmd_line_udp_allowed("AT+PAUSE", 8));
    CHECK(at_cmd_line_udp_allowed("AT+RESUME", 9));

    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=on", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=clear", 13));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=scan", 12));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=diag", 12));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=ps600", 13));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA=MyNet,password1",
                                   strlen("AT+WSTA=MyNet,password1")));
    CHECK(!at_cmd_line_udp_allowed("AT+WSTA?", 8));
    CHECK(!at_cmd_line_udp_allowed("AT+WSCAN", 8));
    CHECK(!at_cmd_line_udp_allowed("AT+WSCAN?2", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+UDP=192.168.1.5,8089",
                                   strlen("AT+UDP=192.168.1.5,8089")));
    CHECK(!at_cmd_line_udp_allowed("AT+UDP=auto,1", 13));
    CHECK(!at_cmd_line_udp_allowed("AT+UDP=off", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+UDP?", 7));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI=on", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI=1", 9));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI=sta", 11));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI=ap", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFI?", 8));
    CHECK(!at_cmd_line_udp_allowed("AT+START", 8));
    CHECK(!at_cmd_line_udp_allowed("AT+START=normal",
                                   strlen("AT+START=normal")));
    CHECK(!at_cmd_line_udp_allowed("AT+START=enhanced",
                                   strlen("AT+START=enhanced")));
    CHECK(!at_cmd_line_udp_allowed("AT+FORMAT", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+DELETE=20260101120000",
                                   strlen("AT+DELETE=20260101120000")));
    CHECK(!at_cmd_line_udp_allowed("AT+PURGE", 9));
    CHECK(!at_cmd_line_udp_allowed("AT+GC", 6));
    CHECK(!at_cmd_line_udp_allowed("AT+REBOOT", 9));
    CHECK(!at_cmd_line_udp_allowed("AT+POWEROFF", 11));
    CHECK(!at_cmd_line_udp_allowed("AT+USB=on", 9));
    CHECK(!at_cmd_line_udp_allowed("AT+USB?", 7));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFICFG=36:US",
                                   strlen("AT+WIFICFG=36:US")));
    CHECK(!at_cmd_line_udp_allowed("AT+PAIR=reset",
                                   strlen("AT+PAIR=reset")));
    CHECK(!at_cmd_line_udp_allowed("AT+FACTORY=confirm",
                                   strlen("AT+FACTORY=confirm")));
    CHECK(!at_cmd_line_udp_allowed("AT+SN?", 6));
    CHECK(!at_cmd_line_udp_allowed("AT+DFU", 6));
    CHECK(!at_cmd_line_udp_allowed("AT+NAME=\"x\"",
                                   strlen("AT+NAME=\"x\"")));
    CHECK(!at_cmd_line_udp_allowed("AT+MODE=enhanced",
                                   strlen("AT+MODE=enhanced")));
    CHECK(!at_cmd_line_udp_allowed("AT+BRIGHTNESS=1X", 16));
    CHECK(!at_cmd_line_udp_allowed("AT+TIME=20260101120000",
                                   strlen("AT+TIME=20260101120000")));
    CHECK(!at_cmd_line_udp_allowed("AT+AUTODEL=off",
                                   strlen("AT+AUTODEL=off")));
    CHECK(!at_cmd_line_udp_allowed("AT+LOG=off", 10));
    CHECK(!at_cmd_line_udp_allowed("AT+MARK", 8));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFISTA=clear", 16));
    CHECK(!at_cmd_line_udp_allowed("AT+WIFISTA={}",
                                   strlen("AT+WIFISTA={}")));
    CHECK(!at_cmd_line_udp_allowed("AT+DELETE", 9));
    CHECK(!at_cmd_line_udp_allowed("AT+FORMATX", 10));
    CHECK(!at_cmd_line_udp_allowed(NULL, 0));
    CHECK(!at_cmd_line_udp_allowed("not an at line", 14));

    /* Malformed lines never match an allowed command. */
    CHECK(!at_cmd_line_parse_name("", 0, name, sizeof(name)));
    CHECK(!at_cmd_line_parse_name("AT", 2, name, sizeof(name)));
    CHECK(!at_cmd_line_parse_name("AT+", 3, name, sizeof(name)));
    CHECK(!at_cmd_line_parse_name("XX+WSTA", 7, name, sizeof(name)));
    CHECK(!at_cmd_line_parse_name("AT+LONGNAME", 11, name, 4));
    CHECK(!at_cmd_line_parse(NULL, 0, name, sizeof(name), args,
                             sizeof(args)));
    CHECK(!at_cmd_line_parse_name(
        "AT+WSTAXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX",
        strlen("AT+WSTAXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX"), name,
        sizeof(name)));
    {
        const char with_nul[] = { 'A', 'T', '+', 'L', 'I', 'S', 'T', '\0',
                                  'J', 'U', 'N', 'K' };

        CHECK(!at_cmd_line_parse_name(with_nul, sizeof(with_nul), name,
                                      sizeof(name)));
        CHECK(!at_cmd_line_parse(with_nul, sizeof(with_nul), name,
                                 sizeof(name), args, sizeof(args)));
        CHECK(!at_cmd_line_udp_allowed(with_nul, sizeof(with_nul)));
    }
}

static void test_ble_bond_policy(void)
{
    struct ble_bond_snapshot snap;
    struct ble_pairing_action act;
    const uint8_t a[BLE_BOND_ADDR_LEN] = { 1, 2, 3, 4, 5, 6, 0 };
    const uint8_t a_type1[BLE_BOND_ADDR_LEN] = { 1, 2, 3, 4, 5, 6, 1 };
    const uint8_t b[BLE_BOND_ADDR_LEN] = { 9, 8, 7, 6, 5, 4, 0 };
    const uint8_t c[BLE_BOND_ADDR_LEN] = { 1, 1, 1, 1, 1, 1, 0 };
    const uint8_t d[BLE_BOND_ADDR_LEN] = { 2, 2, 2, 2, 2, 2, 0 };
    const uint8_t e[BLE_BOND_ADDR_LEN] = { 3, 3, 3, 3, 3, 3, 0 };

    ble_bond_snapshot_reset(&snap);
    CHECK(!ble_bond_snapshot_contains(&snap, a));
    ble_bond_snapshot_add(&snap, a);
    CHECK(snap.count == 1);
    CHECK(ble_bond_snapshot_contains(&snap, a));
    CHECK(!ble_bond_snapshot_contains(&snap, a_type1));
    ble_bond_snapshot_add(&snap, a); /* duplicate ignored */
    CHECK(snap.count == 1);
    ble_bond_snapshot_add(&snap, b);
    ble_bond_snapshot_add(&snap, c);
    ble_bond_snapshot_add(&snap, d);
    CHECK(snap.count == BLE_BOND_SNAPSHOT_MAX);
    ble_bond_snapshot_add(&snap, e); /* overflow ignored */
    CHECK(snap.count == BLE_BOND_SNAPSHOT_MAX);
    CHECK(!ble_bond_snapshot_contains(&snap, e));
    CHECK(ble_bond_snapshot_contains(&snap, d));

    /* First pairing on an empty snapshot is a new owner */
    ble_bond_snapshot_reset(&snap);
    ble_bond_pairing_action(&snap, a, true, &act);
    CHECK(act.clear_sta_credentials);
    CHECK(act.regenerate_ap_password);

    /* MAX_PAIRED=1 overwrite: new phone B is still a new owner */
    ble_bond_snapshot_reset(&snap);
    ble_bond_snapshot_add(&snap, a);
    ble_bond_pairing_action(&snap, b, true, &act);
    CHECK(act.clear_sta_credentials);
    CHECK(act.regenerate_ap_password);

    /* Same bonded phone re-pairing: no credential wipe */
    ble_bond_pairing_action(&snap, a, true, &act);
    CHECK(!act.clear_sta_credentials);
    CHECK(!act.regenerate_ap_password);
    ble_bond_pairing_action(&snap, a_type1, true, &act);
    CHECK(act.clear_sta_credentials);
    CHECK(act.regenerate_ap_password);

    /* Not bonded / NULL safe */
    ble_bond_pairing_action(&snap, b, false, &act);
    CHECK(!act.clear_sta_credentials);
    CHECK(!act.regenerate_ap_password);
    ble_bond_pairing_action(NULL, b, true, &act);
    CHECK(!act.clear_sta_credentials);
    ble_bond_pairing_action(&snap, NULL, true, &act);
    CHECK(!act.clear_sta_credentials);
    ble_bond_pairing_action(&snap, b, true, NULL);
    ble_bond_snapshot_add(NULL, a);
    ble_bond_snapshot_add(&snap, NULL);
    CHECK(!ble_bond_snapshot_contains(NULL, a));
    CHECK(!ble_bond_snapshot_contains(&snap, NULL));
    ble_bond_snapshot_reset(NULL);
}

static void test_reconnect_token_rotation(void)
{
    struct wifi_udp_auth_state s;
    const char *tok_a = "00010f10abcdefff";
    const char *tok_b = "ffffffffffffffff";
    const char *auth_a = "AT+AUTH=00010f10abcdefff";
    const char *auth_b = "AT+AUTH=ffffffffffffffff";

    wifi_udp_auth_reset(&s);
    wifi_udp_auth_set_required(&s, true);
    /* Old session authorized and bound */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, auth_a,
                                        24, tok_a),
                 WIFI_UDP_RX_AUTHORIZE);
    wifi_udp_auth_bind_peer(&s, 0x0102, 0x1F90);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, "AT+LIST",
                                        7, tok_a),
                 WIFI_UDP_RX_ACCEPT);

    /* Disconnect revokes peer + rotates expected token */
    wifi_udp_auth_revoke_peer(&s);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0A00, 0x2222, auth_a,
                                        24, tok_b),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, auth_a,
                                        24, tok_b),
                 WIFI_UDP_RX_DROP);
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0B00, 0x3333, auth_b,
                                        24, tok_b),
                 WIFI_UDP_RX_AUTHORIZE);
    wifi_udp_auth_bind_peer(&s, 0x0B00, 0x3333);
    /* Old peer (even with new token) is rejected once a new peer is bound */
    CHECK_EQ_INT(wifi_udp_auth_classify(&s, true, 0x0102, 0x1F90, auth_b,
                                        24, tok_b),
                 WIFI_UDP_RX_DROP);
}

static void test_active_identity_vs_saved_config(void)
{
    struct wifi_sta_info info;
    const char *ssid_a = "HomeA";
    const char *ssid_b = "HomeB";
    struct clip_wifi_sta_cfg cfg;

    wifi_sta_info_clear(&info);
    wifi_sta_info_begin(&info, WIFI_STA_STATE_CONNECTING, ssid_a,
                        (uint8_t)strlen(ssid_a));
    wifi_sta_info_update_link(&info, true, -50, 1, 36, 0);
    wifi_sta_info_commit_connected(&info, "192.168.1.5", -50, 1, 36);
    CHECK(wifi_sta_info_peer_ready(&info));
    CHECK(strcmp(info.ssid, ssid_a) == 0);

    /* Active link A verifies OK against the active SSID; comparing with a
     * newly saved B would misclassify the healthy link as LOST. */
    bool match_a = (strlen(info.ssid) == strlen(ssid_a)) &&
                   (memcmp(info.ssid, ssid_a, strlen(ssid_a)) == 0);
    bool match_b = (strlen(info.ssid) == strlen(ssid_b)) &&
                   (memcmp(info.ssid, ssid_b, strlen(ssid_b)) == 0);
    CHECK(match_a);
    CHECK(!match_b);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(
                     true, WIFI_STA_IFACE_STATE_COMPLETED, match_a, true),
                 WIFI_STA_LINK_OK);
    CHECK_EQ_INT(wifi_sta_link_probe_classify(
                     true, WIFI_STA_IFACE_STATE_COMPLETED, match_b, true),
                 WIFI_STA_LINK_LOST);

    /* Credentials parse to canonical records without leaking the PSK into
     * any summary-like output. */
    CHECK_EQ_INT(wifi_sta_cfg_parse_creds("HomeA,passwordA", &cfg),
                 WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "HomeA") == 0);
    CHECK_EQ_INT(wifi_sta_cfg_parse_creds("HomeB,passwordB", &cfg),
                 WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "HomeB") == 0);
    CHECK(strcmp(cfg.psk, "passwordB") == 0);
    wifi_sta_cfg_clear(&cfg);

    /* Reconnect commits B atomically: active identity becomes B. */
    wifi_sta_info_begin(&info, WIFI_STA_STATE_CONNECTING, ssid_b,
                        (uint8_t)strlen(ssid_b));
    wifi_sta_info_update_link(&info, true, -60, 0, 6, 0);
    wifi_sta_info_commit_connected(&info, "10.0.0.9", -60, 0, 6);
    CHECK(strcmp(info.ssid, ssid_b) == 0);
    CHECK(strcmp(info.ip, "10.0.0.9") == 0);
}

static void test_owner_reset_lifecycle(void)
{
    struct owner_reset_state s;

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
    CHECK(!owner_reset_clear_needed(&s));
    CHECK(!owner_reset_regen_needed(&s));

    owner_reset_state_begin(&s);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, true);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    owner_reset_mark_clear_done(&s);
    CHECK(!owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, true);
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    owner_reset_mark_clear_done(&s);
    owner_reset_mark_regen_done(&s);
    CHECK(!owner_reset_clear_needed(&s));
    CHECK(!owner_reset_regen_needed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    owner_reset_marker_cleared(&s);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));

    owner_reset_state_begin(&s);
    owner_reset_marker_cleared(&s);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(!owner_reset_state_prearm(&s, false));
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));

    CHECK(owner_reset_state_prearm(&s, true));
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, true);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_state_prearm(&s, true));
    owner_reset_mark_clear_done(&s);
    owner_reset_mark_regen_done(&s);
    owner_reset_state_disarm(&s, true);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
    CHECK(!owner_reset_clear_needed(&s));
    CHECK(!owner_reset_regen_needed(&s));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_state_prearm(&s, true));
    owner_reset_state_disarm(&s, false);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, true);
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    /* NULL-safety. */
    owner_reset_state_boot(NULL, true);
    owner_reset_state_begin(NULL);
    owner_reset_state_cancel(NULL);
    owner_reset_state_disarm(NULL, true);
    CHECK(!owner_reset_state_prearm(NULL, true));
    CHECK(!owner_reset_wifi_allowed(NULL));
    CHECK(!owner_reset_query_allowed(NULL));
    CHECK(!owner_reset_clear_needed(NULL));
    CHECK(!owner_reset_regen_needed(NULL));
}

static void test_auth_register_and_pairing_owner_sequence(void)
{
    struct owner_reset_state s;

    CHECK(owner_auth_registration_ready(0, 0));
    CHECK(!owner_auth_registration_ready(-22, 0));
    CHECK(!owner_auth_registration_ready(0, -22));
    CHECK(!owner_auth_registration_ready(-22, -22));

    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    if (!owner_auth_registration_ready(-22, 0)) {
        CHECK(owner_reset_wifi_allowed(&s));
        CHECK(owner_reset_query_allowed(&s));
        CHECK(!owner_reset_clear_needed(&s));
    }

    CHECK(owner_auth_registration_ready(0, 0));
    CHECK(!owner_reset_state_prearm(&s, false));
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));

    CHECK(owner_reset_state_prearm(&s, true));
    CHECK(!owner_reset_query_allowed(&s));
    memset(&s, 0, sizeof(s));
    owner_reset_state_boot(&s, true);
    CHECK(!owner_reset_wifi_allowed(&s));
    CHECK(!owner_reset_query_allowed(&s));
    CHECK(owner_reset_clear_needed(&s));
    CHECK(owner_reset_regen_needed(&s));

    owner_reset_mark_clear_done(&s);
    owner_reset_mark_regen_done(&s);
    owner_reset_marker_cleared(&s);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
    owner_reset_state_boot(&s, false);
    CHECK(owner_reset_wifi_allowed(&s));
    CHECK(owner_reset_query_allowed(&s));
}

static void test_download_parse_and_transfer_admission(void)
{
    char sid[32];
    char fn[32];
    enum at_download_parse_result r;

    r = at_download_parse_args("", sid, sizeof(sid), fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_MISSING);
    r = at_download_parse_args(NULL, sid, sizeof(sid), fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_MISSING);
    r = at_download_parse_args("20260101120000", sid, sizeof(sid), fn,
                               sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_OK);
    CHECK(strcmp(sid, "20260101120000") == 0);
    CHECK(fn[0] == '\0');
    r = at_download_parse_args("20260101120000:0002.opus", sid, sizeof(sid),
                               fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_OK);
    CHECK(strcmp(fn, "0002.opus") == 0);
    r = at_download_parse_args("2026010112000", sid, sizeof(sid), fn,
                               sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_SESSION);
    r = at_download_parse_args("2026010112000x", sid, sizeof(sid), fn,
                               sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_SESSION);
    r = at_download_parse_args("20260101120000:../etc/passwd", sid,
                               sizeof(sid), fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_FILENAME);
    r = at_download_parse_args("20260101120000:0000.opus", sid, sizeof(sid),
                               fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_FILENAME);
    r = at_download_parse_args("20260101120000:10000.opus", sid, sizeof(sid),
                               fn, sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_FILENAME);
    r = at_download_parse_args("20260101120000:", sid, sizeof(sid), fn,
                               sizeof(fn), 9999);
    CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_BAD_FILENAME);
    {
        char longarg[132];

        memset(longarg, '1', 128);
        longarg[128] = '\0';
        r = at_download_parse_args(longarg, sid, sizeof(sid), fn,
                                   sizeof(fn), 9999);
        CHECK_EQ_INT(r, AT_DOWNLOAD_ERR_TOO_LONG);
    }

    CHECK(at_session_id_valid("20260101120000"));
    CHECK(!at_session_id_valid("2026010112000"));
    CHECK(!at_session_id_valid("2026010112000x"));
    CHECK(!at_session_id_valid(NULL));
    CHECK(at_download_filename_valid("0001.opus", 1));
    CHECK(!at_download_filename_valid("0002.opus", 1));
    CHECK(!at_download_filename_valid("../01.opus", 9999));

    /* Real transfer busy/idempotent classification used by transfer.c */
    CHECK_EQ_INT(transfer_busy_decide(false, false, 0, 1, false),
                 TRANSFER_BUSY_NEW);
    CHECK_EQ_INT(transfer_busy_decide(true, true, 1, 1, true),
                 TRANSFER_BUSY_REISSUE);
    CHECK_EQ_INT(transfer_busy_decide(true, true, 1, 1, false),
                 TRANSFER_BUSY_ACTIVE);
    CHECK_EQ_INT(transfer_busy_decide(true, true, 1, 0, true),
                 TRANSFER_BUSY_ACTIVE);
    CHECK_EQ_INT(transfer_busy_decide(true, false, 1, 1, true),
                 TRANSFER_BUSY_ACTIVE);
}

static void test_self_cancel_revert_decision(void)
{
    CHECK_EQ_INT(wifi_revert_decide(7U, 7U, false, false), WIFI_REVERT_APPLY);
    CHECK_EQ_INT(wifi_revert_decide(7U, 8U, false, false),
                 WIFI_REVERT_DROP_STALE);
    CHECK_EQ_INT(wifi_revert_decide(7U, 7U, true, false),
                 WIFI_REVERT_DROP_ACTIVE);
    CHECK_EQ_INT(wifi_revert_decide(7U, 7U, false, true),
                 WIFI_REVERT_DROP_ACTIVE);
    CHECK_EQ_INT(wifi_revert_decide(0U, 0U, false, false),
                 WIFI_REVERT_DROP_STALE);
}

static void test_log_redaction_m2(void)
{
    const char *psk = "SuperSecret!42";
    const char *tok = "00010f10abcdefff";
    char args[160];
    char resp[256];
    char out[256];

    (void)snprintf(args, sizeof(args), "MyHome,%s", psk);
    (void)snprintf(resp, sizeof(resp),
                   "{\"ok\":true,\"data\":{\"mode\":\"sta\","
                   "\"token\":\"%s\",\"ip\":\"10.0.0.2\"}}", tok);
    at_log_format_cmd(out, sizeof(out), "WSTA", 1, args);
    CHECK(strstr(out, psk) == NULL);
    CHECK(strstr(out, "redacted") != NULL);
    at_log_format_cmd(out, sizeof(out), "wsta", 1, args);
    CHECK(strstr(out, psk) == NULL);
    at_log_format_cmd(out, sizeof(out), "AUTH", 1, tok);
    CHECK(strstr(out, tok) == NULL);
    CHECK(strstr(out, "redacted") != NULL);
    at_log_format_cmd(out, sizeof(out), "UDP", 1, "192.168.1.5,8089");
    CHECK(strstr(out, "192.168.1.5") == NULL);
    CHECK(strstr(out, "redacted") != NULL);
    at_log_format_cmd(out, sizeof(out), "WIFI", 1, "on");
    CHECK(strstr(out, "args=on") == NULL);
    CHECK(strstr(out, "redacted") != NULL);
    at_log_format_response(out, sizeof(out), "WSTA", resp);
    CHECK(strstr(out, tok) == NULL);
    CHECK(strstr(out, psk) == NULL);
    CHECK(strstr(out, "{\"ok\":true}") != NULL);
    at_log_format_transport(out, sizeof(out), 1, "WIFI", resp);
    CHECK(strstr(out, tok) == NULL);
    CHECK(strstr(out, "{\"ok\":true}") != NULL);
    /* WSCAN is diagnostic, not credential-bearing: no redaction. */
    at_log_format_cmd(out, sizeof(out), "WSCAN", 1, "2");
    CHECK(strstr(out, "args=2") != NULL);
}

int main(void)
{
    test_token_format_compare_parse();
    test_auth_state_classify();
    test_auth_binding_conflict_rebind();
    test_auth_sync_token();
    test_at_cmd_policy_official_matrix();
    test_at_cmd_policy_parser();
    test_ble_bond_policy();
    test_reconnect_token_rotation();
    test_active_identity_vs_saved_config();
    test_owner_reset_lifecycle();
    test_auth_register_and_pairing_owner_sequence();
    test_self_cancel_revert_decision();
    test_download_parse_and_transfer_admission();
    test_log_redaction_m2();

    printf("wifi_m2: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}