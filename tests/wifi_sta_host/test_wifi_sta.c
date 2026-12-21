/*
 * Host unit tests for the S1 pure-C WiFi STA configuration / redaction layer:
 *  - wifi_sta_cfg.c : official AT+WSTA=<ssid>,<psk> validation, record
 *                     normalization, subcommand classification and the
 *                     async config_dirty erase-race model
 *  - at_log.c       : AT log redaction for WSTA/WIFI/AUTH/UDP
 *
 * Build/run: make -C tests/wifi_sta_host test
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "at_log.h"
#include "wifi_sta_cfg.h"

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

static int parse_str(const char *s, struct clip_wifi_sta_cfg *out)
{
    return wifi_sta_cfg_parse_creds(s, out);
}

static void fill_chars(char *dst, size_t n, char c)
{
    for (size_t i = 0; i < n; i++) {
        dst[i] = c;
    }
    dst[n] = '\0';
}

static void build_creds(char *dst, size_t dst_size, const char *ssid,
                        const char *psk, bool comma)
{
    size_t sl = strlen(ssid);
    size_t pl = strlen(psk);
    size_t pos = 0U;

    /* Test inputs are all well below dst_size; clamp defensively. */
    if (pos + sl + 1U < dst_size) {
        memcpy(dst + pos, ssid, sl);
        pos += sl;
    }
    if (comma && pos + 1U < dst_size) {
        dst[pos++] = ',';
    }
    if (pos + pl + 1U < dst_size) {
        memcpy(dst + pos, psk, pl);
        pos += pl;
    }
    dst[pos] = '\0';
}

static void test_parse_basic_and_first_comma(void)
{
    struct clip_wifi_sta_cfg cfg;
    int rc;

    rc = parse_str("HomeNet,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "HomeNet") == 0);
    CHECK(strcmp(cfg.psk, "password1") == 0);
    CHECK_EQ_INT(cfg.ssid_len, 7);
    CHECK_EQ_INT(cfg.psk_len, 9);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_PASSPHRASE);
    CHECK_EQ_INT(cfg.version, CLIP_WIFI_STA_CFG_VERSION);
    CHECK_EQ_INT(cfg.reserved, 0);
    CHECK(wifi_sta_cfg_validate(&cfg) == WIFI_STA_CFG_OK);
    CHECK(wifi_sta_cfg_is_configured(&cfg));
    CHECK((cfg.flags & CLIP_WIFI_STA_FLAG_ALLOW_OPEN) == 0);

    /* First comma splits; a PSK may contain commas. */
    rc = parse_str("MyNet,pa,ss,word", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "MyNet") == 0);
    CHECK(strcmp(cfg.psk, "pa,ss,word") == 0);
    CHECK_EQ_INT(cfg.psk_len, 10);

    /* Empty PSK is an open network. */
    rc = parse_str("OpenNet,", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "OpenNet") == 0);
    CHECK_EQ_INT(cfg.psk_len, 0);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_NONE);
    CHECK((cfg.flags & CLIP_WIFI_STA_FLAG_ALLOW_OPEN) != 0);
    CHECK(cfg.psk[0] == '\0');
    CHECK(wifi_sta_cfg_is_configured(&cfg));

    /* Comma-less / malformed inputs. */
    CHECK_EQ_INT(parse_str("clear", &cfg), WIFI_STA_CFG_ERR_SYNTAX);
    CHECK_EQ_INT(parse_str("noCommaAtAll", &cfg), WIFI_STA_CFG_ERR_SYNTAX);
    CHECK_EQ_INT(parse_str("", &cfg), WIFI_STA_CFG_ERR_SYNTAX);
    CHECK_EQ_INT(parse_str(NULL, &cfg), WIFI_STA_CFG_ERR_SYNTAX);
    CHECK_EQ_INT(parse_str("HomeNet,password1", NULL),
                 WIFI_STA_CFG_ERR_SYNTAX);
    CHECK_EQ_INT(parse_str(",password1", &cfg), WIFI_STA_CFG_ERR_SSID);
    CHECK_EQ_INT(parse_str("a,b", &cfg), WIFI_STA_CFG_ERR_PSK);
    CHECK_EQ_INT(parse_str("HomeNet,1234567", &cfg), WIFI_STA_CFG_ERR_PSK);

    /* A network named after a subcommand is a normal credential command. */
    rc = parse_str("clear,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "clear") == 0);
    CHECK(strcmp(cfg.psk, "password1") == 0);
    rc = parse_str("off,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "off") == 0);
    rc = parse_str("on,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "on") == 0);
    rc = parse_str("scan,pw123456", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "scan") == 0);
    rc = parse_str("ps600,pw123456", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "ps600") == 0);

    /* Quotes/backslash are forbidden in the SSID. */
    CHECK_EQ_INT(parse_str("a\"b,password1", &cfg),
                 WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
    CHECK_EQ_INT(parse_str("a\\b,password1", &cfg),
                 WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);

    /* Length-delimited variant with embedded NULs. */
    {
        static const char with_nul_ssid[] = { 'a', '\0', 'b', ',', 'p', 'a',
                                              's', 's', 'w', 'o', 'r', 'd',
                                              '1' };
        static const char with_nul_psk[] = { 'a', 'b', ',', 'p', 'a', 's',
                                             's', '\0', 'w', 'o', 'r', 'd',
                                             '1', '2' };
        struct clip_wifi_sta_cfg nulcfg;

        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(with_nul_ssid,
                                                sizeof(with_nul_ssid), &cfg),
                     WIFI_STA_CFG_ERR_CTRL_CHAR);
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(with_nul_psk,
                                                sizeof(with_nul_psk), &cfg),
                     WIFI_STA_CFG_ERR_CTRL_CHAR);
        /* Output record is fully cleared on every failure. */
        memset(&nulcfg, 0xA5, sizeof(nulcfg));
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n("bad", 3, &nulcfg),
                     WIFI_STA_CFG_ERR_SYNTAX);
        {
            static const unsigned char zero[sizeof(nulcfg)] = { 0 };

            CHECK(memcmp(&nulcfg, zero, sizeof(nulcfg)) == 0);
        }
    }
}

static void test_ssid_boundaries(void)
{
    struct clip_wifi_sta_cfg cfg;
    char ssid[40];
    char args[64];

    /* 1, 2, 31 and 32 bytes accepted; 33 rejected. */
    fill_chars(ssid, 1, 'A');
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.ssid_len, 1);

    fill_chars(ssid, 2, 'A');
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.ssid_len, 2);

    fill_chars(ssid, 31, 'A');
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.ssid_len, 31);

    fill_chars(ssid, 32, 'A');
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.ssid_len, 32);

    fill_chars(ssid, 33, 'A');
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_ERR_TOO_LONG);

    /* Multi-byte UTF-8 bytes count by byte: 32 ok, 33 too long. */
    fill_chars(ssid, 32, (char)0xE4);
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.ssid_len, 32);

    fill_chars(ssid, 33, (char)0xE4);
    build_creds(args, sizeof(args), ssid, "password1", true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_ERR_TOO_LONG);

    CHECK_EQ_INT(parse_str("家庭网络-5G,password1", &cfg), WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.ssid, "家庭网络-5G") == 0);
    CHECK_EQ_INT(cfg.ssid_len, strlen("家庭网络-5G"));

    /* Printable ASCII SSID characters except comma/quote/backslash. */
    for (unsigned int c = 0x20U; c <= 0x7EU; c++) {
        char one[2] = { (char)c, '\0' };
        int rc;

        build_creds(args, sizeof(args), one, "password1", true);
        rc = parse_str(args, &cfg);
        if (c == ',' || c == '"' || c == '\\') {
            if (c == '"' || c == '\\') {
                CHECK_EQ_INT(rc, WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
            } else {
                /* First comma splits: SSID becomes empty. */
                CHECK_EQ_INT(rc, WIFI_STA_CFG_ERR_SSID);
            }
        } else {
            CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
            CHECK(cfg.ssid[0] == (char)c);
        }
    }

    /* Control characters 0x00..0x1F and 0x7F are rejected in the SSID. */
    for (unsigned int c = 0U; c <= 0x7FU; c++) {
        char args_n[16];
        struct clip_wifi_sta_cfg ctrlcfg;

        if (c == 0x20U) {
            continue;
        }
        if (c > 0x1FU && c != 0x7FU) {
            continue;
        }
        args_n[0] = (char)c;
        args_n[1] = ',';
        memcpy(&args_n[2], "password1", 9);
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(args_n, 11, &ctrlcfg),
                     WIFI_STA_CFG_ERR_CTRL_CHAR);
    }

    /* Direct record validation rejects comma, quote and backslash in SSID. */
    {
        struct clip_wifi_sta_cfg rec;
        static const char *const bad_ssids[] = { "a,b", "a\"b", "a\\b" };

        for (size_t i = 0; i < sizeof(bad_ssids) / sizeof(bad_ssids[0]); i++) {
            memset(&rec, 0, sizeof(rec));
            rec.version = CLIP_WIFI_STA_CFG_VERSION;
            rec.flags = CLIP_WIFI_STA_FLAG_CONFIGURED;
            rec.ssid_len = (uint8_t)strlen(bad_ssids[i]);
            memcpy(rec.ssid, bad_ssids[i], rec.ssid_len);
            rec.psk_len = 9;
            rec.psk_kind = WIFI_STA_PSK_PASSPHRASE;
            memcpy(rec.psk, "password1", 9);
            CHECK_EQ_INT(wifi_sta_cfg_validate(&rec),
                         WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
        }
    }
}

static void test_psk_boundaries(void)
{
    struct clip_wifi_sta_cfg cfg;
    char psk[80];
    char args[128];

    /* Lengths 1..7 rejected, 8 and 63 accepted. */
    for (size_t n = 1; n <= 7; n++) {
        fill_chars(psk, n, 'x');
        build_creds(args, sizeof(args), "a", psk, true);
        CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_ERR_PSK);
    }
    fill_chars(psk, 8, 'x');
    build_creds(args, sizeof(args), "a", psk, true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.psk_len, 8);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_PASSPHRASE);
    fill_chars(psk, 63, 'z');
    build_creds(args, sizeof(args), "a", psk, true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.psk_len, 63);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_PASSPHRASE);

    /* 64-char hex PSKs (lower/upper/mixed) are accepted as HEX. */
    CHECK_EQ_INT(parse_str("a,0123456789abcdef0123456789abcdef"
                           "0123456789abcdef0123456789abcdef", &cfg),
                 WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.psk_len, 64);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_HEX);
    CHECK_EQ_INT(parse_str("a,0123456789ABCDEF0123456789ABCDEF"
                           "0123456789ABCDEF0123456789ABCDEF", &cfg),
                 WIFI_STA_CFG_OK);
    CHECK_EQ_INT(parse_str("a,0123456789AbCdEf0123456789aBcDeF"
                           "0123456789abcdefABCDEF0123456789", &cfg),
                 WIFI_STA_CFG_OK);
    CHECK_EQ_INT(cfg.psk_kind, WIFI_STA_PSK_HEX);

    /* Any non-hex position in a 64-char PSK is rejected. */
    {
        char hexkey[65];
        char hexargs[70];

        fill_chars(hexkey, 64, 'a');
        for (size_t pos = 0; pos < 64; pos++) {
            hexkey[pos] = 'g';
            memcpy(hexargs, "a,", 2);
            memcpy(hexargs + 2, hexkey, 64);
            hexargs[66] = '\0';
            CHECK_EQ_INT(parse_str(hexargs, &cfg), WIFI_STA_CFG_ERR_HEX);
            hexkey[pos] = 'a';
        }
    }

    /* 64 printable non-hex characters are rejected; 65+ is too long. */
    fill_chars(psk, 64, 'p');
    build_creds(args, sizeof(args), "a", psk, true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_ERR_HEX);

    fill_chars(psk, 65, 'a');
    build_creds(args, sizeof(args), "a", psk, true);
    CHECK_EQ_INT(parse_str(args, &cfg), WIFI_STA_CFG_ERR_TOO_LONG);

    /* Printable ASCII characters 0x20..0x7E in an 8-char PSK. */
    for (unsigned int c = 0x20U; c <= 0x7EU; c++) {
        char p[9];
        int rc;

        fill_chars(p, 8, 'a');
        p[3] = (char)c;
        build_creds(args, sizeof(args), "a", p, true);
        rc = parse_str(args, &cfg);
        if (c == '"' || c == '\\') {
            CHECK_EQ_INT(rc, WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
        } else {
            CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
            CHECK(cfg.psk[3] == (char)c);
        }
    }

    /* Control characters 0x00..0x1F and 0x7F are rejected in a PSK. */
    for (unsigned int c = 0U; c <= 0x7FU; c++) {
        char args_n[16];

        if (c > 0x1FU && c != 0x7FU) {
            continue;
        }
        memcpy(args_n, "ab,passw", 8);
        args_n[8] = (char)c;
        memcpy(&args_n[9], "rd1", 3);
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(args_n, 12, &cfg),
                     WIFI_STA_CFG_ERR_CTRL_CHAR);
    }

    /* Non-ASCII bytes are not printable ASCII in an 8..63 PSK. */
    {
        char args_n[16];

        memcpy(args_n, "ab,pass", 7);
        args_n[7] = (char)0x80;
        memcpy(&args_n[8], "word1", 5);
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(args_n, 13, &cfg),
                     WIFI_STA_CFG_ERR_PSK);
        args_n[7] = (char)0xE4;
        CHECK_EQ_INT(wifi_sta_cfg_parse_creds_n(args_n, 13, &cfg),
                     WIFI_STA_CFG_ERR_PSK);
    }

    /* Quote/backslash rejected in 8..63 PSKs and in 64-char forms. */
    CHECK_EQ_INT(parse_str("a,pass\"word", &cfg),
                 WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
    CHECK_EQ_INT(parse_str("a,pass\\word", &cfg),
                 WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
    {
        char hexargs[70];

        memcpy(hexargs, "a,", 2);
        fill_chars(hexargs + 2, 64, 'a');
        hexargs[2 + 4] = '"';
        CHECK_EQ_INT(parse_str(hexargs, &cfg),
                     WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);
    }

    /* A space and a comma inside a passphrase are allowed. */
    CHECK_EQ_INT(parse_str("a,pass word", &cfg), WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.psk, "pass word") == 0);
    CHECK_EQ_INT(parse_str("a,pass,word", &cfg), WIFI_STA_CFG_OK);
    CHECK(strcmp(cfg.psk, "pass,word") == 0);
}

static void test_classify_wsta_args(void)
{
    uint32_t ps = 12345U;

    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("", 0, &ps),
                 WIFI_STA_WSTA_QUERY);
    CHECK_EQ_INT(ps, 0);

    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("on", 2, NULL),
                 WIFI_STA_WSTA_ON);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ON", 2, NULL),
                 WIFI_STA_WSTA_ON);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("1", 1, NULL),
                 WIFI_STA_WSTA_ON);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("off", 3, NULL),
                 WIFI_STA_WSTA_OFF);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("OFF", 3, NULL),
                 WIFI_STA_WSTA_OFF);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("0", 1, NULL),
                 WIFI_STA_WSTA_OFF);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clear", 5, NULL),
                 WIFI_STA_WSTA_CLEAR);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("CLEAR", 5, NULL),
                 WIFI_STA_WSTA_CLEAR);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("scan", 4, NULL),
                 WIFI_STA_WSTA_SCAN);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("SCAN", 4, NULL),
                 WIFI_STA_WSTA_SCAN);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("diag", 4, NULL),
                 WIFI_STA_WSTA_DIAG);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("DIAG", 4, NULL),
                 WIFI_STA_WSTA_DIAG);

    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps0", 3, &ps),
                 WIFI_STA_WSTA_PS);
    CHECK_EQ_INT(ps, 0);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps600", 5, &ps),
                 WIFI_STA_WSTA_PS);
    CHECK_EQ_INT(ps, 600);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("PS10000", 7, &ps),
                 WIFI_STA_WSTA_PS);
    CHECK_EQ_INT(ps, 10000);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps10001", 7, &ps),
                 WIFI_STA_WSTA_PS);
    CHECK_EQ_INT(ps, 10001);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args(
                     "ps999999999999999999999999", 26, &ps),
                 WIFI_STA_WSTA_PS);
    CHECK(ps > 10000U);

    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps", 2, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("psx", 3, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps-1", 4, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps 600", 6, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clear ", 6, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clearx", 6, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("on ", 3, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("noComma", 7, NULL),
                 WIFI_STA_WSTA_INVALID);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args(NULL, 0, NULL),
                 WIFI_STA_WSTA_QUERY);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args(NULL, 3, NULL),
                 WIFI_STA_WSTA_INVALID);

    /* Any comma makes it a credential command, even keyword prefixes. */
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clear,", 6, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clear,password1", 16, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("clear,x", 7, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("on,password1", 13, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("off,password1", 14, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("scan,pw123456", 13, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("diag,pw123456", 13, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("ps600,pw123456", 14, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("1,pw123456", 10, NULL),
                 WIFI_STA_WSTA_CREDS);
    CHECK_EQ_INT(wifi_sta_cfg_classify_wsta_args("MyNet,password1", 15, NULL),
                 WIFI_STA_WSTA_CREDS);

    CHECK(wifi_sta_cfg_is_clear_subcommand("clear", 5));
    CHECK(wifi_sta_cfg_is_clear_subcommand("CLEAR", 5));
    CHECK(!wifi_sta_cfg_is_clear_subcommand("clear,", 6));
    CHECK(!wifi_sta_cfg_is_clear_subcommand("clear,password1", 16));
    CHECK(!wifi_sta_cfg_is_clear_subcommand("clearx", 6));
    CHECK(!wifi_sta_cfg_is_clear_subcommand("", 0));
    CHECK(!wifi_sta_cfg_is_clear_subcommand(NULL, 0));

    CHECK(wifi_sta_cfg_ps_timeout_valid(0));
    CHECK(wifi_sta_cfg_ps_timeout_valid(1));
    CHECK(wifi_sta_cfg_ps_timeout_valid(600));
    CHECK(wifi_sta_cfg_ps_timeout_valid(9999));
    CHECK(wifi_sta_cfg_ps_timeout_valid(10000));
    CHECK(!wifi_sta_cfg_ps_timeout_valid(10001));
    CHECK(!wifi_sta_cfg_ps_timeout_valid(0xFFFFFFFFU));
}

static void test_record_validate_normalize_clear(void)
{
    struct clip_wifi_sta_cfg cfg;
    struct clip_wifi_sta_cfg in;
    struct clip_wifi_sta_cfg out;
    struct clip_wifi_sta_cfg expect;
    int rc;

    rc = parse_str("HomeNet,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);

    /* normalize() from a reused dirty buffer zeroes everything past len. */
    memset(&in, 0x5A, sizeof(in));
    in.version = 99;
    in.flags = 0;
    in.reserved = 0xEE;
    in.ssid_len = 4;
    in.psk_len = 10;
    memcpy(in.ssid, "Home", 4);
    in.ssid[4] = 'X';
    memcpy(in.psk, "shortpass1", 10);
    in.psk[10] = 'Y';

    memset(&out, 0xA5, sizeof(out));
    rc = wifi_sta_cfg_normalize(&in, &out);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK_EQ_INT(wifi_sta_cfg_validate(&out), WIFI_STA_CFG_OK);
    CHECK(wifi_sta_cfg_is_configured(&out));
    CHECK_EQ_INT(out.version, CLIP_WIFI_STA_CFG_VERSION);
    CHECK_EQ_INT(out.reserved, 0);
    CHECK_EQ_INT(out.flags, CLIP_WIFI_STA_FLAG_CONFIGURED);
    CHECK_EQ_INT(out.ssid_len, 4);
    CHECK_EQ_INT(out.psk_len, 10);
    CHECK_EQ_INT(out.psk_kind, WIFI_STA_PSK_PASSPHRASE);
    CHECK(strcmp(out.ssid, "Home") == 0);
    CHECK(strcmp(out.psk, "shortpass1") == 0);
    for (size_t i = 5; i < sizeof(out.ssid); i++) {
        CHECK_EQ_INT((unsigned char)out.ssid[i], 0);
    }
    for (size_t i = 11; i < sizeof(out.psk); i++) {
        CHECK_EQ_INT((unsigned char)out.psk[i], 0);
    }

    /* Idempotent. */
    rc = wifi_sta_cfg_normalize(&out, &expect);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK(memcmp(&out, &expect, sizeof(out)) == 0);

    /* Open record normalize. */
    memset(&in, 0, sizeof(in));
    in.ssid_len = 3;
    memcpy(in.ssid, "Caf", 3);
    in.psk_len = 0;
    rc = wifi_sta_cfg_normalize(&in, &out);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK_EQ_INT(out.flags, CLIP_WIFI_STA_FLAG_CONFIGURED |
                            CLIP_WIFI_STA_FLAG_ALLOW_OPEN);
    CHECK_EQ_INT(out.psk_len, 0);
    CHECK_EQ_INT(out.psk_kind, WIFI_STA_PSK_NONE);

    /* 64-hex kind is derived by normalize. */
    memset(&in, 0, sizeof(in));
    in.ssid_len = 1;
    in.ssid[0] = 'a';
    in.psk_len = 64;
    memcpy(in.psk, "0123456789abcdef0123456789abcdef"
                   "0123456789abcdef0123456789abcdef", 64);
    rc = wifi_sta_cfg_normalize(&in, &out);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    CHECK_EQ_INT(out.psk_kind, WIFI_STA_PSK_HEX);
    CHECK_EQ_INT(wifi_sta_cfg_validate(&out), WIFI_STA_CFG_OK);

    /* Oversized/empty/invalid inputs rejected and output cleared. */
    memset(&in, 0, sizeof(in));
    in.ssid_len = 33;
    memset(&out, 0xA5, sizeof(out));
    CHECK_EQ_INT(wifi_sta_cfg_normalize(&in, &out),
                 WIFI_STA_CFG_ERR_TOO_LONG);
    {
        static const unsigned char zero[CLIP_WIFI_STA_RECORD_SIZE] = { 0 };

        CHECK(memcmp(&out, zero, sizeof(out)) == 0);
    }
    memset(&in, 0, sizeof(in));
    in.ssid_len = 0;
    CHECK(wifi_sta_cfg_normalize(&in, &out) != WIFI_STA_CFG_OK);
    in.ssid_len = 2;
    memcpy(in.ssid, "ok", 2);
    in.psk_len = 7;
    memcpy(in.psk, "1234567", 7);
    CHECK_EQ_INT(wifi_sta_cfg_normalize(&in, &out), WIFI_STA_CFG_ERR_PSK);
    CHECK(wifi_sta_cfg_normalize(NULL, &out) != WIFI_STA_CFG_OK);
    CHECK(wifi_sta_cfg_normalize(&in, NULL) != WIFI_STA_CFG_OK);

    /* Corrupt record variants rejected by validate(). */
    CHECK_EQ_INT(sizeof(struct clip_wifi_sta_cfg), CLIP_WIFI_STA_RECORD_SIZE);
    memset(&cfg, 0, sizeof(cfg));
    cfg.version = 2;
    cfg.flags = CLIP_WIFI_STA_FLAG_CONFIGURED;
    cfg.ssid_len = 1;
    cfg.ssid[0] = 'a';
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);

    rc = parse_str("HomeNet,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    cfg.reserved = 1;
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.flags = 0x80;
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.ssid_len = 33;
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.ssid[cfg.ssid_len] = 'X';
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.psk_kind = WIFI_STA_PSK_HEX;
    CHECK_EQ_INT(wifi_sta_cfg_validate(&cfg), WIFI_STA_CFG_ERR_KIND);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.flags |= CLIP_WIFI_STA_FLAG_ALLOW_OPEN;
    CHECK_EQ_INT(wifi_sta_cfg_validate(&cfg), WIFI_STA_CFG_ERR_KIND);
    rc = parse_str("OpenNet,", &cfg);
    cfg.flags &= (uint8_t)~CLIP_WIFI_STA_FLAG_ALLOW_OPEN;
    CHECK_EQ_INT(wifi_sta_cfg_validate(&cfg), WIFI_STA_CFG_ERR_PSK);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.psk[3] = '\x01';
    CHECK_EQ_INT(wifi_sta_cfg_validate(&cfg), WIFI_STA_CFG_ERR_CTRL_CHAR);
    rc = parse_str("HomeNet,password1", &cfg);
    cfg.psk[3] = '"';
    CHECK_EQ_INT(wifi_sta_cfg_validate(&cfg),
                 WIFI_STA_CFG_ERR_FORBIDDEN_CHAR);

    /* clear() wipes the whole 104-byte record including the PSK. */
    rc = parse_str("HomeNet,password1", &cfg);
    CHECK_EQ_INT(rc, WIFI_STA_CFG_OK);
    wifi_sta_cfg_clear(&cfg);
    {
        static const unsigned char zero[CLIP_WIFI_STA_RECORD_SIZE] = { 0 };

        CHECK(memcmp(&cfg, zero, sizeof(cfg)) == 0);
    }
    CHECK(!wifi_sta_cfg_is_configured(&cfg));
    CHECK(wifi_sta_cfg_validate(&cfg) != WIFI_STA_CFG_OK);
    CHECK(strstr(cfg.psk, "password") == NULL);
    wifi_sta_cfg_clear(NULL);
}

static void test_log_redaction(void)
{
    static const char *const sensitive[] = {
        "WSTA", "wsta", "WIFI", "wifi", "AUTH", "auth", "UDP", "udp"
    };
    static const char *const non_sensitive[] = {
        "WSCAN", "WIFICFG", "GSTAT", "LIST", "START", "STOP", ""
    };
    const char *secret = "S3cr3t,Pass:123!";
    const char *token = "AbCdEf0123456789";
    char args[256];
    char resp_ok[512];
    char resp_err[512];
    char out[512];
    char logbuf[8192];

    (void)snprintf(args, sizeof(args),
                   "MyHome,%s", secret);
    (void)snprintf(resp_ok, sizeof(resp_ok),
                   "{\"ok\":true,\"msg\":\"Saved\",\"data\":{\"mode\":\"sta\","
                   "\"ssid\":\"MyHome\",\"ip\":\"192.168.1.42\","
                   "\"token\":\"%s\"}}", token);
    (void)snprintf(resp_err, sizeof(resp_err),
                   "{\"ok\":false,\"msg\":\"Invalid PSK\","
                   "\"data\":{\"token\":\"%s\"}}", token);

    for (size_t i = 0; i < sizeof(sensitive) / sizeof(sensitive[0]); i++) {
        CHECK(at_log_cmd_is_sensitive(sensitive[i]));
    }
    for (size_t i = 0; i < sizeof(non_sensitive) /
                           sizeof(non_sensitive[0]); i++) {
        CHECK(!at_log_cmd_is_sensitive(non_sensitive[i]));
    }
    CHECK(!at_log_cmd_is_sensitive(NULL));

    logbuf[0] = '\0';
    for (size_t i = 0; i < sizeof(sensitive) / sizeof(sensitive[0]); i++) {
        const char *name = sensitive[i];

        at_log_format_cmd(out, sizeof(out), name, 1, args);
        CHECK(strstr(out, name) != NULL);
        CHECK(strstr(out, secret) == NULL);
        CHECK(strstr(out, token) == NULL);
        CHECK(strstr(out, "redacted") != NULL);
        strncat(logbuf, out, sizeof(logbuf) - strlen(logbuf) - 1U);
        strncat(logbuf, "\n", sizeof(logbuf) - strlen(logbuf) - 1U);

        at_log_format_response(out, sizeof(out), name, resp_ok);
        CHECK(strstr(out, name) != NULL);
        CHECK(strstr(out, "{\"ok\":true}") != NULL);
        CHECK(strstr(out, secret) == NULL);
        CHECK(strstr(out, token) == NULL);
        strncat(logbuf, out, sizeof(logbuf) - strlen(logbuf) - 1U);
        strncat(logbuf, "\n", sizeof(logbuf) - strlen(logbuf) - 1U);

        at_log_format_response(out, sizeof(out), name, resp_err);
        CHECK(strstr(out, "{\"ok\":false}") != NULL);
        CHECK(strstr(out, token) == NULL);
        CHECK(strstr(out, "Invalid PSK") == NULL);
        strncat(logbuf, out, sizeof(logbuf) - strlen(logbuf) - 1U);
        strncat(logbuf, "\n", sizeof(logbuf) - strlen(logbuf) - 1U);

        at_log_format_transport(out, sizeof(out), 1, name, resp_ok);
        CHECK(strstr(out, name) != NULL);
        CHECK(strstr(out, "{\"ok\":true}") != NULL);
        CHECK(strstr(out, secret) == NULL);
        CHECK(strstr(out, token) == NULL);
        strncat(logbuf, out, sizeof(logbuf) - strlen(logbuf) - 1U);
        strncat(logbuf, "\n", sizeof(logbuf) - strlen(logbuf) - 1U);
    }
    CHECK(strstr(logbuf, secret) == NULL);
    CHECK(strstr(logbuf, token) == NULL);

    /* Non-sensitive commands keep full diagnostic detail. */
    at_log_format_cmd(out, sizeof(out), "GSTAT", 2, "foo");
    CHECK(strstr(out, "GSTAT") != NULL);
    CHECK(strstr(out, "args=foo") != NULL);
    at_log_format_response(out, sizeof(out), "GSTAT", resp_ok);
    CHECK(strstr(out, resp_ok) != NULL);
    at_log_format_transport(out, sizeof(out), 1, "GSTAT", resp_ok);
    CHECK(strstr(out, resp_ok) != NULL);

    /* Tiny output buffers: NUL-terminated and never leak secrets. */
    {
        char tiny[8];

        memset(tiny, 'X', sizeof(tiny));
        at_log_format_response(tiny, sizeof(tiny), "WSTA", resp_ok);
        CHECK(tiny[sizeof(tiny) - 1] == '\0');
        CHECK(strstr(tiny, secret) == NULL);
        CHECK(strstr(tiny, token) == NULL);

        memset(tiny, 'X', sizeof(tiny));
        at_log_format_cmd(tiny, sizeof(tiny), "AUTH", 1, args);
        CHECK(tiny[sizeof(tiny) - 1] == '\0');
        CHECK(strstr(tiny, secret) == NULL);

        memset(tiny, 'X', sizeof(tiny));
        at_log_format_transport(tiny, sizeof(tiny), 0, "UDP", resp_ok);
        CHECK(tiny[sizeof(tiny) - 1] == '\0');
        CHECK(strstr(tiny, token) == NULL);
    }

    /* Defensive NULL/zero-size handling. */
    at_log_format_cmd(NULL, 0, "WSTA", 1, args);
    at_log_format_cmd(out, 0, "WSTA", 1, args);
    at_log_format_response(out, sizeof(out), "AUTH", NULL);
    CHECK(strstr(out, "{\"ok\":false}") != NULL);
    at_log_format_transport(out, sizeof(out), 0, "UDP", NULL);
    CHECK(strstr(out, "{\"ok\":false}") != NULL);
}

static void test_config_dirty_erase_race(void)
{
    struct wifi_sta_cfg_dirty_model m;
    struct wifi_sta_cfg_dirty_capture cap;
    struct wifi_sta_cfg_dirty_capture cap2;
    uint32_t tag = 0U;
    const uint32_t all = WIFI_STA_CFG_KEY_ALL_MASK;
    const uint32_t sta = WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_SSID) |
                         WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_PSK);

    wifi_sta_cfg_dirty_init(&m);
    CHECK_EQ_INT(m.ram_present, 0);
    CHECK_EQ_INT(m.dirty_mask, 0);
    CHECK_EQ_INT(m.saved_present, 0);
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK(!wifi_sta_cfg_dirty_key_dirty(&m, WIFI_STA_CFG_KEY_PSK));
    CHECK(!wifi_sta_cfg_dirty_key_present(&m, WIFI_STA_CFG_KEY_PSK));

    /* Set + delayed capture + commit saves the value. */
    wifi_sta_cfg_dirty_set(&m, sta, 0x1111U);
    CHECK(wifi_sta_cfg_dirty_key_present(&m, WIFI_STA_CFG_KEY_SSID));
    CHECK(wifi_sta_cfg_dirty_key_dirty(&m, WIFI_STA_CFG_KEY_PSK));
    wifi_sta_cfg_dirty_capture(&m, &cap);
    CHECK_EQ_INT(cap.mask, sta);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap), 2);
    CHECK(wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK_EQ_INT(tag, 0x1111U);
    CHECK(!wifi_sta_cfg_dirty_key_dirty(&m, WIFI_STA_CFG_KEY_PSK));
    CHECK_EQ_INT(m.stale_blocked, 0);

    /* Core race: set -> capture -> erase -> delayed commit must be refused. */
    wifi_sta_cfg_dirty_set(&m, WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_PSK),
                           0x2222U);
    wifi_sta_cfg_dirty_capture(&m, &cap);
    CHECK_EQ_INT(cap.mask, WIFI_STA_CFG_KEY_BIT(WIFI_STA_CFG_KEY_PSK));
    wifi_sta_cfg_dirty_flush_erase(&m, sta);
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_SSID, &tag));
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK(!wifi_sta_cfg_dirty_key_present(&m, WIFI_STA_CFG_KEY_PSK));
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap), 0);
    CHECK_EQ_INT(m.stale_blocked, 1);
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK_EQ_INT(m.saved_present, 0);

    /* Erase RAM before capture: nothing to save. */
    wifi_sta_cfg_dirty_set(&m, all, 0x3333U);
    wifi_sta_cfg_dirty_erase_ram(&m, all);
    CHECK_EQ_INT(m.dirty_mask, 0);
    wifi_sta_cfg_dirty_capture(&m, &cap);
    CHECK_EQ_INT(cap.mask, 0);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap), 0);
    CHECK_EQ_INT(m.saved_present, 0);

    /* Erase + flush, then a fresh set: old captured save cannot resurrect. */
    wifi_sta_cfg_dirty_init(&m);
    wifi_sta_cfg_dirty_set(&m, sta, 0xAAAAU);
    wifi_sta_cfg_dirty_capture(&m, &cap);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_flush_erase(&m, sta), 2);
    wifi_sta_cfg_dirty_set(&m, sta, 0xBBBBU);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap), 0);
    CHECK_EQ_INT(m.saved_present, 0);
    wifi_sta_cfg_dirty_capture(&m, &cap2);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap2), 2);
    CHECK(wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_SSID, &tag));
    CHECK_EQ_INT(tag, 0xBBBBU);
    CHECK(wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK_EQ_INT(tag, 0xBBBBU);

    /* Partial erase leaves other keys dirty and saves them on re-capture. */
    wifi_sta_cfg_dirty_init(&m);
    wifi_sta_cfg_dirty_set(&m, all, 0x4444U);
    wifi_sta_cfg_dirty_capture(&m, &cap);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_flush_erase(&m, sta), 2);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap), 0);
    /* The generation bump conservatively invalidates every captured key. */
    CHECK_EQ_INT(m.stale_blocked, 6);
    wifi_sta_cfg_dirty_capture(&m, &cap2);
    CHECK_EQ_INT(cap2.mask, all & ~sta);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &cap2), 4);
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_SSID, &tag));
    CHECK(!wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_PSK, &tag));
    CHECK(wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_UDP_HOST, &tag));
    CHECK_EQ_INT(tag, 0x4444U);
    CHECK(wifi_sta_cfg_dirty_key_saved(&m, WIFI_STA_CFG_KEY_SYNC_TOKEN,
                                       &tag));
    CHECK_EQ_INT(tag, 0x4444U);

    /* Flush on a clean model is a no-op and invalid key bits are ignored. */
    wifi_sta_cfg_dirty_init(&m);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_flush_erase(&m, all), 0);
    CHECK_EQ_INT(m.saved_present, 0);
    wifi_sta_cfg_dirty_set(&m, 0xFFFFFFFFU, 0x5555U);
    CHECK_EQ_INT(m.ram_present, all);
    CHECK_EQ_INT(m.dirty_mask, all);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_flush_erase(&m, 0xFFFFFFFFU), 6);
    CHECK_EQ_INT(m.ram_present, 0);
    CHECK_EQ_INT(m.dirty_mask, 0);
    CHECK_EQ_INT(m.saved_present, 0);

    /* Interleaving sweep: for every key and every operation order, a
     * completed erase/flush never leaves the old value persisted. */
    for (unsigned int round = 0; round < 16U; round++) {
        for (unsigned int k = 0; k < WIFI_STA_CFG_KEY_COUNT; k++) {
            uint32_t bit = WIFI_STA_CFG_KEY_BIT(k);
            uint32_t old_tag = 0x1000U + round * 16U + k;
            struct wifi_sta_cfg_dirty_capture c1;
            struct wifi_sta_cfg_dirty_capture c2;

            wifi_sta_cfg_dirty_init(&m);
            wifi_sta_cfg_dirty_set(&m, bit, old_tag);
            wifi_sta_cfg_dirty_capture(&m, &c1);
            if ((round + k) % 2U == 0U) {
                wifi_sta_cfg_dirty_erase_ram(&m, bit);
                CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &c1), 0);
                wifi_sta_cfg_dirty_capture(&m, &c2);
                CHECK_EQ_INT(c2.mask, 0);
                wifi_sta_cfg_dirty_flush_erase(&m, bit);
            } else {
                wifi_sta_cfg_dirty_flush_erase(&m, bit);
                CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &c1), 0);
                wifi_sta_cfg_dirty_capture(&m, &c2);
                CHECK_EQ_INT(c2.mask, 0);
            }
            CHECK(!wifi_sta_cfg_dirty_key_saved(&m, (enum wifi_sta_cfg_key)k,
                                                &tag));
            CHECK(!wifi_sta_cfg_dirty_key_present(&m,
                                                  (enum wifi_sta_cfg_key)k));
            CHECK_EQ_INT(m.saved_present, 0);
            CHECK_EQ_INT(m.dirty_mask, 0);

            /* New value after erase still persists normally. */
            wifi_sta_cfg_dirty_set(&m, bit, old_tag + 1U);
            wifi_sta_cfg_dirty_capture(&m, &c2);
            CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, &c2), 1);
            CHECK(wifi_sta_cfg_dirty_key_saved(&m, (enum wifi_sta_cfg_key)k,
                                               &tag));
            CHECK_EQ_INT(tag, old_tag + 1U);
        }
    }

    /* NULL-safety of the model helpers. */
    wifi_sta_cfg_dirty_init(NULL);
    wifi_sta_cfg_dirty_set(NULL, all, 1U);
    wifi_sta_cfg_dirty_capture(NULL, &cap);
    CHECK_EQ_INT(cap.mask, 0);
    wifi_sta_cfg_dirty_capture(&m, NULL);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(NULL, &cap), 0);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_commit(&m, NULL), 0);
    wifi_sta_cfg_dirty_erase_ram(NULL, all);
    CHECK_EQ_INT(wifi_sta_cfg_dirty_flush_erase(NULL, all), 0);
    CHECK(!wifi_sta_cfg_dirty_key_saved(NULL, WIFI_STA_CFG_KEY_SSID, &tag));
    CHECK(!wifi_sta_cfg_dirty_key_dirty(NULL, WIFI_STA_CFG_KEY_SSID));
    CHECK(!wifi_sta_cfg_dirty_key_present(NULL, WIFI_STA_CFG_KEY_SSID));
}

int main(void)
{
    test_parse_basic_and_first_comma();
    test_ssid_boundaries();
    test_psk_boundaries();
    test_classify_wsta_args();
    test_record_validate_normalize_clear();
    test_log_redaction();
    test_config_dirty_erase_race();

    printf("wifi_sta_host: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}