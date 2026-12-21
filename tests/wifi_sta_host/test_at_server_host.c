/*
 * Host dispatch tests for the S1 AT server policy model.
 *
 * S1 does not modify the official at_server.c; the firmware wiring lands in
 * S3.  This test drives a small, deterministic host model of the S3 dispatch
 * path built strictly on the pure-C modules delivered here:
 *
 *   UDP receive -> wifi_udp_auth_classify_ex() -> at_cmd_policy ->
 *   handler -> at_log redaction -> directed reply
 *
 * It exercises the official v1.0 command set across BLE / USB / UDP, the
 * STA-vs-AP authentication gate, binding conflicts, queue invalidation,
 * NUL/length validation, and verifies that sensitive command arguments and
 * responses never reach the log buffer.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "at_cmd_policy.h"
#include "at_log.h"
#include "wifi_sta_cfg.h"
#include "wifi_udp_auth.h"

#define FAKE_MAX_CMDS 48
/* The firmware queue size is 6 (CONFIG_CLIP_AT_SERVER_QUEUE_SIZE). */
#define CONFIG_CLIP_AT_SERVER_QUEUE_SIZE 6
#define FAKE_QUEUE    CONFIG_CLIP_AT_SERVER_QUEUE_SIZE
#define AT_MAX_CMD_LEN 256U
#define FAKE_MAX_REPLIES 32
#define FAKE_LOG_SIZE 32768U

/* Transport constants mirror transport.h / at_server.c values. */
#define TP_BLE 0U
#define TP_UDP 1U
#define TP_USB 2U

struct fake_reply {
    uint8_t transport;
    uint32_t ip;
    uint16_t port;
    char data[256];
};

struct fake_cmd {
    char name[32];
    char args[256];
};

struct fake_item {
    char line[AT_MAX_CMD_LEN];
    uint8_t transport;
    uint32_t ip;
    uint16_t port;
    uint32_t owner_epoch;
    uint32_t auth_epoch;
};

struct fake_server {
    struct fake_cmd cmds[FAKE_MAX_CMDS];
    int cmd_count;
    int calls[FAKE_MAX_CMDS];
    struct fake_item q[FAKE_QUEUE];
    int q_head;
    int q_count;
    uint32_t owner_epoch;
    uint32_t auth_epoch;
    struct wifi_udp_auth_state auth;
    struct wifi_udp_auth_tokens tokens;
    char session_token[WIFI_UDP_TOKEN_BUF];
    char sync_token[WIFI_UDP_TOKEN_BUF];
    bool sync_server_valid;
    uint32_t sync_server_ip;
    int activity;
    int drops;
    int auth_denials;
    int policy_denials;
    struct fake_reply replies[FAKE_MAX_REPLIES];
    int reply_count;
    char logbuf[FAKE_LOG_SIZE];
    size_t loglen;
};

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

static const char *const SENSITIVE_SESSION = "0123456789abcdef";
static const char *const SENSITIVE_SYNC = "fedcba9876543210";
static const char *const SENSITIVE_AP_PASS = "ApPass9z";

static char ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c - 'A' + 'a');
    }
    return c;
}

static bool name_eq_ci(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (ascii_lower(*a) != ascii_lower(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void append_log(struct fake_server *s, const char *text)
{
    size_t n = strlen(text);

    if (s->loglen + n + 2U >= sizeof(s->logbuf)) {
        return;
    }
    memcpy(s->logbuf + s->loglen, text, n);
    s->loglen += n;
    s->logbuf[s->loglen++] = '\n';
    s->logbuf[s->loglen] = '\0';
}

static void fake_add_cmd(struct fake_server *s, const char *name)
{
    if (s->cmd_count >= FAKE_MAX_CMDS) {
        return;
    }
    memset(&s->cmds[s->cmd_count], 0, sizeof(s->cmds[0]));
    memcpy(s->cmds[s->cmd_count].name, name, strlen(name) + 1U);
    s->cmd_count++;
}

static int cmd_index(const struct fake_server *s, const char *name)
{
    for (int i = 0; i < s->cmd_count; i++) {
        if (name_eq_ci(s->cmds[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static void fake_server_init(struct fake_server *s)
{
    memset(s, 0, sizeof(*s));
    /* Queue size macro is defined after struct; keep the values in sync. */
    fake_add_cmd(s, "GSTAT");
    fake_add_cmd(s, "BATT");
    fake_add_cmd(s, "STORAGE");
    fake_add_cmd(s, "DEVICE");
    fake_add_cmd(s, "VERSION");
    fake_add_cmd(s, "TIME");
    fake_add_cmd(s, "MODE");
    fake_add_cmd(s, "BRIGHTNESS");
    fake_add_cmd(s, "POWEROFF");
    fake_add_cmd(s, "FACTORY");
    fake_add_cmd(s, "PAIR");
    fake_add_cmd(s, "AUTODEL");
    fake_add_cmd(s, "GC");
    fake_add_cmd(s, "PURGE");
    fake_add_cmd(s, "SN");
    fake_add_cmd(s, "REBOOT");
    fake_add_cmd(s, "DFU");
    fake_add_cmd(s, "START");
    fake_add_cmd(s, "STOP");
    fake_add_cmd(s, "PAUSE");
    fake_add_cmd(s, "RESUME");
    fake_add_cmd(s, "MARK");
    fake_add_cmd(s, "LIST");
    fake_add_cmd(s, "MARKS");
    fake_add_cmd(s, "DOWNLOAD");
    fake_add_cmd(s, "CANCEL");
    fake_add_cmd(s, "DELETE");
    fake_add_cmd(s, "FORMAT");
    fake_add_cmd(s, "WIFI");
    fake_add_cmd(s, "WSTA");
    fake_add_cmd(s, "WSCAN");
    fake_add_cmd(s, "UDP");
    fake_add_cmd(s, "WIFICFG");
    fake_add_cmd(s, "NAME");
    fake_add_cmd(s, "USB");
    fake_add_cmd(s, "LOG");
    fake_add_cmd(s, "AUTH");

    memcpy(s->session_token, SENSITIVE_SESSION, WIFI_UDP_TOKEN_BUF);
    memcpy(s->sync_token, SENSITIVE_SYNC, WIFI_UDP_TOKEN_BUF);
    s->tokens.session_token = s->session_token;
    s->tokens.sync_token = s->sync_token;
    s->tokens.sync_server_valid = true;
    s->tokens.sync_server_ip = 0x0A000001U;
    s->sync_server_valid = true;
    s->sync_server_ip = 0x0A000001U;
    s->owner_epoch = 1U;
    s->auth_epoch = 1U;
    wifi_udp_auth_reset(&s->auth);
}

static void fake_set_mode_sta(struct fake_server *s)
{
    wifi_udp_auth_set_required(&s->auth, true);
    s->auth_epoch++;
}

static void fake_set_mode_ap(struct fake_server *s)
{
    wifi_udp_auth_set_required(&s->auth, false);
    s->auth_epoch++;
}

static void fake_bind_peer(struct fake_server *s, uint32_t ip, uint16_t port)
{
    wifi_udp_auth_revoke_peer(&s->auth);
    wifi_udp_auth_bind_peer(&s->auth, ip, port);
    s->auth_epoch++;
}

static void fake_revoke_peer(struct fake_server *s)
{
    wifi_udp_auth_revoke_peer(&s->auth);
    s->auth_epoch++;
}

static void fake_add_reply(struct fake_server *s, uint8_t transport,
                           uint32_t ip, uint16_t port, const char *data)
{
    struct fake_reply *r;

    if (s->reply_count >= FAKE_MAX_REPLIES) {
        return;
    }
    r = &s->replies[s->reply_count++];
    r->transport = transport;
    r->ip = ip;
    r->port = port;
    memset(r->data, 0, sizeof(r->data));
    if (data != NULL) {
        size_t n = strlen(data);

        if (n >= sizeof(r->data)) {
            n = sizeof(r->data) - 1U;
        }
        memcpy(r->data, data, n);
        r->data[n] = '\0';
    }
}

static bool reply_is_ok(const struct fake_reply *r)
{
    return strstr(r->data, "\"ok\":true") != NULL;
}

static void fake_clear_replies(struct fake_server *s)
{
    s->reply_count = 0;
}

static bool fake_log_contains(const struct fake_server *s, const char *needle)
{
    return strstr(s->logbuf, needle) != NULL;
}

/* Command execution model: official handlers + sensitive responses. */
static int fake_exec_handler(struct fake_server *s, const char *name,
                             const char *args, uint8_t transport,
                             char *resp, size_t resp_size)
{
    int idx = cmd_index(s, name);
    bool ok = true;

    if (idx < 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":false,\"msg\":\"Unknown command\"}\n");
        return 0;
    }
    s->calls[idx]++;

    if (name_eq_ci(name, "AUTH")) {
        if (transport != TP_UDP) {
            ok = false;
        } else if (!s->auth.require_auth) {
            snprintf(resp, resp_size,
                     "{\"ok\":true,\"data\":{\"auth\":\"not_required\"}}\n");
            return 1;
        } else {
            /* Handler sees the SET argument (the 16-hex token). */
            bool match = (strlen(args) == WIFI_UDP_TOKEN_LEN) &&
                         (wifi_udp_token_equals(args, s->session_token) ||
                          wifi_udp_token_equals(args, s->sync_token));

            if (!match) {
                snprintf(resp, resp_size,
                         "{\"ok\":false,\"msg\":\"Invalid token\"}\n");
                return 1;
            }
            /* Caller already classified/bound; mirror that reply. */
            if (transport == TP_UDP) {
                snprintf(resp, resp_size,
                         "{\"ok\":true,\"data\":{\"auth\":\"bound\"}}\n");
                return 1;
            }
            ok = false;
        }
    } else if (name_eq_ci(name, "WSTA")) {
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"data\":{\"mode\":\"sta\","
                 "\"ssid\":\"Home\",\"ip\":\"192.168.1.50\",\"port\":8089,"
                 "\"token\":\"%s\"}}\n", SENSITIVE_SESSION);
        return 1;
    } else if (name_eq_ci(name, "WIFI")) {
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"data\":{\"ssid\":\"ClipAP_1A2B\","
                 "\"password\":\"%s\",\"ip\":\"192.168.4.1\","
                 "\"port\":8089,\"mode\":\"ap\"}}\n",
                 SENSITIVE_AP_PASS);
        return 1;
    } else if (name_eq_ci(name, "UDP")) {
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"data\":{\"host\":\"192.168.1.10\","
                 "\"port\":8089,\"auto\":false,\"window_s\":90,"
                 "\"token\":\"%s\"}}\n", SENSITIVE_SYNC);
        return 1;
    } else if (name_eq_ci(name, "START") && strcmp(args, "rtc") == 0) {
        snprintf(resp, resp_size,
                 "{\"ok\":true,\"data\":{\"state\":\"streaming\","
                 "\"session\":\"20260101120000\"}}\n");
        return 1;
    }

    if (!ok) {
        snprintf(resp, resp_size, "{\"ok\":false,\"msg\":\"Not allowed\"}\n");
        return 1;
    }
    snprintf(resp, resp_size,
             "{\"ok\":true,\"data\":{\"cmd\":\"%s\"}}\n", name);
    return 1;
}

static uint8_t policy_kind(uint8_t transport)
{
    if (transport == TP_BLE) {
        return AT_TRANSPORT_BLE;
    }
    if (transport == TP_USB) {
        return AT_TRANSPORT_USB;
    }
    if (transport == TP_UDP) {
        return AT_TRANSPORT_UDP;
    }
    return AT_TRANSPORT_OTHER;
}

static void fake_dispatch_one(struct fake_server *s, const struct fake_item *it)
{
    char name[32];
    char args[AT_CMD_POLICY_ARGS_MAX];
    char resp[256];
    char logline[512];
    enum at_transport_decision dec;

    /* Stale owner or UDP authorization generation: drop silently. */
    if (it->owner_epoch != s->owner_epoch) {
        return;
    }
    if (it->transport == TP_UDP) {
        if (it->auth_epoch != s->auth_epoch) {
            return;
        }
        if (s->auth.require_auth &&
            !wifi_udp_auth_bound_to(&s->auth, it->ip, it->port)) {
            return;
        }
    }
    if (!at_cmd_line_parse(it->line, strlen(it->line), name, sizeof(name),
                           args, sizeof(args))) {
        fake_add_reply(s, it->transport, it->ip, it->port,
                       "{\"ok\":false,\"msg\":\"Parse error\"}\n");
        return;
    }
    dec = at_cmd_transport_check(policy_kind(it->transport), name, args);
    if (dec == AT_TRANSPORT_DENY_UDP || dec == AT_TRANSPORT_DENY) {
        const char *msg = (dec == AT_TRANSPORT_DENY_UDP) ?
            "{\"ok\":false,\"msg\":\"Not allowed over UDP\"}\n" :
            "{\"ok\":false,\"msg\":\"Not allowed\"}\n";

        s->policy_denials++;
        snprintf(logline, sizeof(logline), "AT command: %s type=%u",
                 name, 1U);
        append_log(s, logline);
        fake_add_reply(s, it->transport, it->ip, it->port, msg);
        return;
    }

    at_log_format_cmd(logline, sizeof(logline), name, 1U, args);
    append_log(s, logline);
    fake_exec_handler(s, name, args, it->transport, resp, sizeof(resp));
    at_log_format_response(logline, sizeof(logline), name, resp);
    append_log(s, logline);
    at_log_format_transport(logline, sizeof(logline), it->transport, name,
                            resp);
    append_log(s, logline);
    fake_add_reply(s, it->transport, it->ip, it->port, resp);
    if (it->transport == TP_UDP && reply_is_ok(&s->replies[s->reply_count - 1])) {
        s->activity++;
    }
}

static void fake_drain(struct fake_server *s)
{
    while (s->q_count > 0) {
        struct fake_item it = s->q[s->q_head];

        s->q_head = (s->q_head + 1) % FAKE_QUEUE;
        s->q_count--;
        fake_dispatch_one(s, &it);
    }
}

static void fake_invalidate_owner(struct fake_server *s)
{
    s->owner_epoch++;
}

/* Returns 0 on accept, -EINVAL on bad line, -ENOMEM when queue full.
 * UDP auth filtering happens at submit time, mirroring wifi_udp.c. */
static int fake_submit_len(struct fake_server *s, const char *line, size_t len,
                           uint8_t transport, uint32_t ip, uint16_t port)
{
    struct fake_item *it;

    if (line == NULL || len == 0U || len >= AT_MAX_CMD_LEN) {
        return -22; /* -EINVAL */
    }
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\0') {
            return -22;
        }
    }
    if (s->q_count >= FAKE_QUEUE) {
        return -12; /* -ENOMEM */
    }
    if (transport == TP_UDP) {
        enum wifi_udp_rx_decision d = wifi_udp_auth_classify_ex(
            &s->auth, true, ip, port, line, len, &s->tokens);

        if (d == WIFI_UDP_RX_DROP) {
            s->drops++;
            s->auth_denials++;
            return 0; /* silent drop, no reply, no queue */
        }
        if (d == WIFI_UDP_RX_AUTHORIZE) {
            enum wifi_udp_auth_bind_result br =
                wifi_udp_auth_bind_peer_checked(&s->auth, ip, port);

            if (br == WIFI_UDP_AUTH_BIND_CONFLICT ||
                br == WIFI_UDP_AUTH_BIND_INVALID) {
                s->drops++;
                s->auth_denials++;
                return 0;
            }
            s->auth_epoch++;
        }
    }
    it = &s->q[(s->q_head + s->q_count) % FAKE_QUEUE];
    memset(it, 0, sizeof(*it));
    memcpy(it->line, line, len);
    it->line[len] = '\0';
    it->transport = transport;
    it->ip = ip;
    it->port = port;
    it->owner_epoch = s->owner_epoch;
    it->auth_epoch = s->auth_epoch;
    s->q_count++;
    return 0;
}

static int fake_submit(struct fake_server *s, const char *line,
                       uint8_t transport, uint32_t ip, uint16_t port)
{
    return fake_submit_len(s, line, strlen(line), transport, ip, port);
}

static void make_line(char *dst, size_t size, const char *name,
                      const char *args)
{
    size_t pos = 0U;
    size_t n;

    if (size == 0U) {
        return;
    }
    dst[0] = '\0';
    n = strlen(name);
    if (3U + n + 2U >= size) {
        return;
    }
    memcpy(dst + pos, "AT+", 3);
    pos += 3;
    memcpy(dst + pos, name, n);
    pos += n;
    if (args != NULL && args[0] != '\0') {
        n = strlen(args);
        if (pos + 1U + n + 1U >= size) {
            dst[pos] = '\0';
            return;
        }
        dst[pos++] = '=';
        memcpy(dst + pos, args, n);
        pos += n;
    }
    dst[pos] = '\0';
}

static bool log_clean(const struct fake_server *s)
{
    return !fake_log_contains(s, SENSITIVE_SESSION) &&
           !fake_log_contains(s, SENSITIVE_SYNC) &&
           !fake_log_contains(s, SENSITIVE_AP_PASS) &&
           !fake_log_contains(s, "password1");
}

static void test_ap_mode_whitelist(void)
{
    struct fake_server s;
    char line[128];

    fake_server_init(&s);
    fake_set_mode_ap(&s);

    /* AP mode accepts UDP business commands without AUTH. */
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0C000002, 0x1111), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK_EQ_INT(s.replies[0].transport, TP_UDP);
    CHECK(reply_is_ok(&s.replies[0]));
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], 1);
    CHECK_EQ_INT(s.activity, 1);

    /* Management commands stay denied over UDP even in AP mode. */
    static const char *const denied_udp[] = {
        "AT+FORMAT", "AT+DELETE=20260101120000", "AT+PURGE", "AT+GC",
        "AT+PAIR=reset", "AT+FACTORY=confirm", "AT+DFU", "AT+REBOOT",
        "AT+POWEROFF", "AT+USB=on", "AT+WIFI=on", "AT+WIFI?",
        "AT+WSTA=on", "AT+WSCAN", "AT+UDP=auto,1",
        "AT+MARK", "AT+WIFICFG=36:US", "AT+LOG=off", "AT+NAME=Clip",
        "AT+MODE=normal", "AT+TIME=20260101120000", "AT+AUTODEL=off",
    };
    for (size_t i = 0; i < sizeof(denied_udp) / sizeof(denied_udp[0]); i++) {
        fake_clear_replies(&s);
        int before_activity = s.activity;

        CHECK_EQ_INT(fake_submit(&s, denied_udp[i], TP_UDP, 0x0C000002,
                                 0x1111), 0);
        fake_drain(&s);
        CHECK_EQ_INT(s.reply_count, 1);
        CHECK_EQ_INT(s.replies[0].transport, TP_UDP);
        CHECK_EQ_INT(s.replies[0].ip, 0x0C000002);
        CHECK_EQ_INT(s.replies[0].port, 0x1111);
        CHECK(strstr(s.replies[0].data, "Not allowed over UDP") != NULL);
        CHECK(!reply_is_ok(&s.replies[0]));
        CHECK_EQ_INT(s.activity, before_activity);
    }
    CHECK(log_clean(&s));

    /* BLE/USB run management without restrictions. */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+FORMAT", TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK_EQ_INT(s.replies[0].transport, TP_BLE);
    CHECK(reply_is_ok(&s.replies[0]));
    CHECK_EQ_INT(s.calls[cmd_index(&s, "FORMAT")], 1);

    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+WSTA=MyNet,password1", TP_USB, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK_EQ_INT(s.replies[0].transport, TP_USB);
    CHECK(reply_is_ok(&s.replies[0]));
    CHECK(log_clean(&s));

    /* WSTA response may carry the token to BLE caller, but the log must
     * never contain it. */
    CHECK(strstr(s.replies[0].data, SENSITIVE_SESSION) != NULL);
    CHECK(!fake_log_contains(&s, SENSITIVE_SESSION));

    /* AUTH is UDP-only. */
    make_line(line, sizeof(line), "AUTH", "00010f10abcdefff");
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, line, TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "Not allowed") != NULL);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "AUTH")], 0);

    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, line, TP_USB, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "Not allowed") != NULL);

    /* AP AUTH returns not_required (no binding). */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0C000002, 0x1111), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "not_required") != NULL);
    CHECK(!s.auth.peer_bound);
}

static void test_sta_auth_handshake_and_binding(void)
{
    struct fake_server s;
    char line[64];

    fake_server_init(&s);
    fake_set_mode_sta(&s);

    /* Unauthenticated UDP: every packet is silently dropped, including a
     * whitelisted command and an AUTH with the wrong token. */
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], 0);
    CHECK_EQ_INT(s.activity, 0);
    CHECK_EQ_INT(s.drops, 1);

    CHECK_EQ_INT(fake_submit(&s, "AT+AUTH=ffffffffffffffff", TP_UDP,
                             0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "AUTH")], 0);
    CHECK(!s.auth.peer_bound);
    CHECK_EQ_INT(s.drops, 2);

    /* Valid AUTH from peer P binds P and lets whitelisted commands run. */
    make_line(line, sizeof(line), "AUTH", SENSITIVE_SESSION);
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK_EQ_INT(s.replies[0].transport, TP_UDP);
    CHECK_EQ_INT(s.replies[0].ip, 0x0A000005);
    CHECK_EQ_INT(s.replies[0].port, 0x2222);
    CHECK(strstr(s.replies[0].data, "\"auth\":\"bound\"") != NULL);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "AUTH")], 1);
    CHECK(wifi_udp_auth_bound_to(&s.auth, 0x0A000005, 0x2222));
    int activity_after_auth = s.activity;

    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(reply_is_ok(&s.replies[0]));
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], 1);
    CHECK_EQ_INT(s.activity, activity_after_auth + 1);

    /* Whitelisted over UDP but denied by policy (e.g. WSTA=on) still gets a
     * policy rejection addressed to the bound peer. */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+WSTA=on", TP_UDP, 0x0A000005, 0x2222),
                 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "Not allowed over UDP") != NULL);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "WSTA")], 0);
    CHECK_EQ_INT(s.activity, activity_after_auth + 1);

    /* Another source Q is dropped even with the correct session token. */
    fake_clear_replies(&s);
    make_line(line, sizeof(line), "AUTH", SENSITIVE_SESSION);
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000006, 0x3333), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "AUTH")], 1);
    CHECK(wifi_udp_auth_bound_to(&s.auth, 0x0A000005, 0x2222));

    /* Bound peer repeating a wrong AUTH is dropped silently in the receive
     * layer (no reply, no handler call, binding unchanged). */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+AUTH=ffffffffffffffff", TP_UDP,
                             0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "AUTH")], 1);
    CHECK(wifi_udp_auth_bound_to(&s.auth, 0x0A000005, 0x2222));

    /* Sync token: accepted only from the configured AT+UDP server IP. */
    fake_revoke_peer(&s);
    make_line(line, sizeof(line), "AUTH", SENSITIVE_SYNC);
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000009, 0x4444), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK(!s.auth.peer_bound);

    s.tokens.sync_server_valid = true;
    s.tokens.sync_server_ip = 0x0A000001U;
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000001, 0x5555), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "\"auth\":\"bound\"") != NULL);
    CHECK(wifi_udp_auth_bound_to(&s.auth, 0x0A000001, 0x5555));

    /* Disabled sync server: sync token no longer works from that IP. */
    s.tokens.sync_server_valid = false;
    fake_revoke_peer(&s);
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000001, 0x5555), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    s.tokens.sync_server_valid = true;

    /* Explicit rebind: old peer dropped, new peer accepted. */
    CHECK(wifi_udp_auth_rebind_peer(&s.auth, 0x0A000007, 0x6666));
    s.auth_epoch++;
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000001, 0x5555), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 0);
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000007, 0x6666), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(reply_is_ok(&s.replies[0]));

    /* Back to AP: legacy unauthenticated UDP works again. */
    fake_set_mode_ap(&s);
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000009, 0x4444), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(reply_is_ok(&s.replies[0]));
    CHECK(log_clean(&s));
}

static void test_command_transport_matrix(void)
{
    struct fake_server s;
    char line[128];

    fake_server_init(&s);

    static const struct {
        const char *name;
        const char *args;
        bool udp_ok;
        bool handler_ble_usb;
    } cases[] = {
        { "LIST", "", true, true },
        { "MARKS", "20260101120000?1&2", true, true },
        { "DOWNLOAD", "20260101120000", true, true },
        { "CANCEL", "", true, true },
        { "GSTAT", "", true, true },
        { "BATT", "", true, true },
        { "STORAGE", "", true, true },
        { "DEVICE", "", true, true },
        { "VERSION", "", true, true },
        { "STOP", "", true, true },
        { "PAUSE", "", true, true },
        { "RESUME", "", true, true },
        { "START", "rtc", true, true },
        { "WIFI", "off", true, true },
        { "WSTA", "off", true, true },
        { "AUTH", SENSITIVE_SESSION, true, false }, /* UDP only */
        { "START", "", false, true },
        { "START", "normal", false, true },
        { "START", "enhanced", false, true },
        { "WIFI", "on", false, true },
        { "WIFI", "1", false, true },
        { "WIFI", "?", false, true },
        { "WIFI", "sta", false, true },
        { "WIFI", "ap", false, true },
        { "WSTA", "", false, true },
        { "WSTA", "on", false, true },
        { "WSTA", "clear", false, true },
        { "WSTA", "scan", false, true },
        { "WSTA", "diag", false, true },
        { "WSTA", "ps600", false, true },
        { "WSTA", "MyNet,password1", false, true },
        { "WSCAN", "", false, true },
        { "WSCAN", "2", false, true },
        { "UDP", "192.168.1.10,8089", false, true },
        { "UDP", "auto,1", false, true },
        { "UDP", "off", false, true },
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
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int idx = cmd_index(&s, cases[i].name);

        CHECK(idx >= 0);
        if (idx < 0) {
            continue;
        }
        make_line(line, sizeof(line), cases[i].name, cases[i].args);

        /* BLE */
        fake_clear_replies(&s);
        int before = s.calls[idx];
        CHECK_EQ_INT(fake_submit(&s, line, TP_BLE, 0, 0), 0);
        fake_drain(&s);
        CHECK_EQ_INT(s.reply_count, 1);
        CHECK_EQ_INT(s.replies[0].transport, TP_BLE);
        if (cases[i].handler_ble_usb) {
            CHECK_EQ_INT(s.calls[idx], before + 1);
            CHECK(reply_is_ok(&s.replies[0]));
        } else {
            CHECK_EQ_INT(s.calls[idx], before);
            CHECK(!reply_is_ok(&s.replies[0]));
            CHECK(strstr(s.replies[0].data, "Not allowed") != NULL);
        }

        /* USB */
        fake_clear_replies(&s);
        before = s.calls[idx];
        CHECK_EQ_INT(fake_submit(&s, line, TP_USB, 0, 0), 0);
        fake_drain(&s);
        CHECK_EQ_INT(s.reply_count, 1);
        CHECK_EQ_INT(s.replies[0].transport, TP_USB);
        if (cases[i].handler_ble_usb) {
            CHECK_EQ_INT(s.calls[idx], before + 1);
            CHECK(reply_is_ok(&s.replies[0]));
        } else {
            CHECK_EQ_INT(s.calls[idx], before);
            CHECK(!reply_is_ok(&s.replies[0]));
        }

        /* UDP unauthenticated in STA: silent drop (except AUTH itself,
         * which is the handshake that authorizes the peer). */
        fake_set_mode_sta(&s);
        fake_revoke_peer(&s);
        fake_clear_replies(&s);
        before = s.calls[idx];
        int activity_before = s.activity;

        CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000005, 0x2222), 0);
        fake_drain(&s);
        if (strcmp(cases[i].name, "AUTH") != 0) {
            CHECK_EQ_INT(s.reply_count, 0);
            CHECK_EQ_INT(s.calls[idx], before);
            CHECK_EQ_INT(s.activity, activity_before);
        } else {
            CHECK_EQ_INT(s.reply_count, 1);
            CHECK(reply_is_ok(&s.replies[0]));
            CHECK(wifi_udp_auth_bound_to(&s.auth, 0x0A000005, 0x2222));
            fake_revoke_peer(&s);
        }

        /* UDP authenticated: allowlist decides. */
        fake_bind_peer(&s, 0x0A000005, 0x2222);
        fake_clear_replies(&s);
        before = s.calls[idx];
        activity_before = s.activity;
        CHECK_EQ_INT(fake_submit(&s, line, TP_UDP, 0x0A000005, 0x2222), 0);
        fake_drain(&s);
        CHECK_EQ_INT(s.reply_count, 1);
        CHECK_EQ_INT(s.replies[0].transport, TP_UDP);
        CHECK_EQ_INT(s.replies[0].ip, 0x0A000005);
        CHECK_EQ_INT(s.replies[0].port, 0x2222);
        if (cases[i].udp_ok) {
            CHECK_EQ_INT(s.calls[idx], before + 1);
            CHECK(reply_is_ok(&s.replies[0]));
            CHECK_EQ_INT(s.activity, activity_before + 1);
        } else {
            CHECK_EQ_INT(s.calls[idx], before);
            CHECK(!reply_is_ok(&s.replies[0]));
            CHECK(strstr(s.replies[0].data, "Not allowed over UDP") != NULL);
            CHECK_EQ_INT(s.activity, activity_before);
        }
        CHECK(log_clean(&s));
    }

    /* Sensitive responses are visible to the caller but not in the log. */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+WSTA=on", TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK(s.reply_count == 1);
    CHECK(strstr(s.replies[0].data, SENSITIVE_SESSION) != NULL);
    CHECK(!fake_log_contains(&s, SENSITIVE_SESSION));
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+WIFI=on", TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK(strstr(s.replies[0].data, SENSITIVE_AP_PASS) != NULL);
    CHECK(!fake_log_contains(&s, SENSITIVE_AP_PASS));
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+UDP=192.168.1.10,8089", TP_BLE, 0, 0),
                 0);
    fake_drain(&s);
    CHECK(strstr(s.replies[0].data, SENSITIVE_SYNC) != NULL);
    CHECK(!fake_log_contains(&s, SENSITIVE_SYNC));
}

static void test_queue_owner_and_staleness(void)
{
    struct fake_server s;

    fake_server_init(&s);
    fake_set_mode_ap(&s);

    /* Filling the queue: capacity CONFIG_CLIP_AT_SERVER_QUEUE_SIZE, next returns -ENOMEM. */
    for (int i = 0; i < CONFIG_CLIP_AT_SERVER_QUEUE_SIZE; i++) {
        CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_BLE, 0, 0), 0);
    }
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_BLE, 0, 0), -12);
    CHECK_EQ_INT(s.q_count, CONFIG_CLIP_AT_SERVER_QUEUE_SIZE);
    fake_drain(&s);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")],
                 CONFIG_CLIP_AT_SERVER_QUEUE_SIZE);
    CHECK_EQ_INT(s.reply_count, CONFIG_CLIP_AT_SERVER_QUEUE_SIZE);

    /* Owner invalidation drops every queued command and sends no reply. */
    fake_clear_replies(&s);
    int before = s.calls[cmd_index(&s, "GSTAT")];

    CHECK_EQ_INT(fake_submit(&s, "AT+GSTAT", TP_BLE, 0, 0), 0);
    CHECK_EQ_INT(fake_submit(&s, "AT+GSTAT", TP_USB, 0, 0), 0);
    fake_invalidate_owner(&s);
    fake_drain(&s);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "GSTAT")], before);
    CHECK_EQ_INT(s.reply_count, 0);

    /* UDP authorization rotation invalidates queued UDP commands. */
    fake_clear_replies(&s);
    fake_set_mode_sta(&s);
    fake_bind_peer(&s, 0x0A000005, 0x2222);
    before = s.calls[cmd_index(&s, "LIST")];
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000005, 0x2222), 0);
    fake_revoke_peer(&s);
    fake_drain(&s);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], before);
    CHECK_EQ_INT(s.reply_count, 0);

    /* A fresh request after the rotation works once re-bound. */
    fake_bind_peer(&s, 0x0A000005, 0x2222);
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "AT+LIST", TP_UDP, 0x0A000005, 0x2222), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], before + 1);
    CHECK_EQ_INT(s.reply_count, 1);
}

static void test_nul_and_length_validation(void)
{
    struct fake_server s;

    fake_server_init(&s);
    fake_set_mode_ap(&s);

    static const uint8_t bad1[] = { 'A','T','+','L','I','S','T','\0','J','U','N','K' };
    static const uint8_t bad2[] = { 'A','T','+','L','I','S','T','\0' };
    int before = s.calls[cmd_index(&s, "LIST")];

    CHECK_EQ_INT(fake_submit_len(&s, NULL, 0, TP_BLE, 0, 0), -22);
    CHECK_EQ_INT(fake_submit_len(&s, "AT+LIST", 0, TP_BLE, 0, 0), -22);
    CHECK_EQ_INT(fake_submit_len(&s, (const char *)bad1, sizeof(bad1),
                                 TP_BLE, 0, 0), -22);
    CHECK_EQ_INT(fake_submit_len(&s, (const char *)bad2, sizeof(bad2),
                                 TP_BLE, 0, 0), -22);
    CHECK_EQ_INT(fake_submit_len(&s, (const char *)bad1, sizeof(bad1),
                                 TP_UDP, 0x0A000005, 0x2222), -22);
    CHECK_EQ_INT(fake_submit_len(&s, (const char *)bad2, sizeof(bad2),
                                 TP_UDP, 0x0A000005, 0x2222), -22);

    /* Exactly at the limit (len 255) is accepted; len 256 rejected. */
    {
        char longline[AT_MAX_CMD_LEN + 1];
        size_t n = 0U;

        memcpy(longline, "AT+LIST", 7);
        n = 7U;
        while (n < AT_MAX_CMD_LEN) {
            longline[n++] = ' ';
        }
        longline[AT_MAX_CMD_LEN] = '\0';
        CHECK_EQ_INT(fake_submit_len(&s, longline, AT_MAX_CMD_LEN, TP_BLE,
                                     0, 0), -22);
        CHECK_EQ_INT(fake_submit_len(&s, longline, AT_MAX_CMD_LEN - 1U,
                                     TP_BLE, 0, 0), 0);
        fake_drain(&s);
        CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], before + 1);
    }

    /* CR/LF terminated line is accepted. */
    fake_clear_replies(&s);
    before = s.calls[cmd_index(&s, "LIST")];
    CHECK_EQ_INT(fake_submit_len(&s, "AT+LIST\r\n", 9U, TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.calls[cmd_index(&s, "LIST")], before + 1);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(reply_is_ok(&s.replies[0]));

    /* Malformed AT line is answered with a parse error. */
    fake_clear_replies(&s);
    CHECK_EQ_INT(fake_submit(&s, "not an at line", TP_BLE, 0, 0), 0);
    fake_drain(&s);
    CHECK_EQ_INT(s.reply_count, 1);
    CHECK(strstr(s.replies[0].data, "Parse error") != NULL);
    CHECK(!reply_is_ok(&s.replies[0]));
}

int main(void)
{
    test_ap_mode_whitelist();
    test_sta_auth_handshake_and_binding();
    test_command_transport_matrix();
    test_queue_owner_and_staleness();
    test_nul_and_length_validation();

    printf("at_server_host: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}