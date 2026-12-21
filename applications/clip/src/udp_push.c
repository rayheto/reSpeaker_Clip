/*
 * Copyright (c) 2026 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Sync server — phone-less LAN sync.
 *
 * The device never uploads by itself. When WiFi comes up it announces
 * itself to the configured server (AT+UDP) with the same event the phone
 * gets over BLE, plus its id and how many recordings are on the card; the
 * server then pulls with the regular UDP protocol and the Python SDK
 * (WiFiSync) — CRC32, ACK and retransmission stay exactly as they are.
 *
 * Unattended mode (AT+UDP=auto,1) additionally brings the STA link up by
 * itself after a recording stops, at boot, and after the router dropped the
 * device. Recording and WiFi are mutually exclusive, so such a session is a
 * short window: it closes CLIP_STA_WINDOW_S after the last transfer. */

#include <stdio.h>
#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/random/random.h>

#include "clip.h"
#include "clip_event.h"
#include "config.h"
#include "display.h"
#include "rtc_stream.h"
#include "storage.h"
#include "transfer.h"
#include "transport_udp.h"
#include "udp_push.h"
#include "wifi.h"
#include "ota_wifi_policy.h"

LOG_MODULE_REGISTER(udp_push, LOG_LEVEL_NONE);

#define ANNOUNCE_COPIES      3     /* datagrams are unreliable; stagger them */
#define ANNOUNCE_GAP_MS      300
#define RETRY_BASE_S         15
#define RETRY_MAX_S          300
#define RETRY_MAX_ATTEMPTS   8
#define PREEMPT_TIMEOUT_MS   15000
#define PREEMPT_POLL_MS      100

static K_MUTEX_DEFINE(udp_cfg_mu);
static struct sockaddr_in server_addr;
static bool server_valid;
/* AT+UDP sync token: authenticates the sync server's (IP, port) peer in
 * wifi_udp on top of the source-IP filter. Never part of an announcement. */
static char sync_token[WIFI_UDP_TOKEN_BUF];
static bool sync_token_valid;
/* Unattended upload window state. A reservation (gen + immutable server
 * target/config generation) is made BEFORE the WIFI_ON event is posted; the
 * queued event carries that gen and is rejected if it was canceled/changed.
 * owned survives a foreground reconnect and is rebound to the new session
 * BEFORE the UDP server opens receive; expected arms the 90 s timer. */
static K_MUTEX_DEFINE(window_mu);
static bool window_pending;
static bool window_owned;
static volatile bool window_expected;
static uint32_t window_gen;
static uint32_t window_gen_seq;
static uint32_t window_session_gen;
static uint32_t window_cfg_gen;
static uint32_t window_server_ip;
static uint32_t cfg_gen_published;
static atomic_t preempt_active = ATOMIC_INIT(0);
static bool preempt_off_sent;
static int64_t preempt_deadline_ms;
static uint8_t retry_attempts;
static uint8_t announce_left;
static char announce_json[320];

static void udp_push_wipe_token_locked(void);

static struct k_work_delayable announce_work;
static struct k_work_delayable kick_work;
static struct k_work_delayable retry_work;
static struct k_work_delayable window_work;
static struct k_work_delayable preempt_work;

void udp_push_refresh(void)
{
	struct clip_udp_config_snapshot snap;
	struct sockaddr_in addr;
	uint32_t gen = 0U;
	bool valid = false;

	/* Snapshot and authorization generation come from ONE config_mu
	 * critical section: a concurrent update can never pair an old
	 * snapshot with a newer generation. */
	config_get_udp_snapshot_gen(&snap, &gen);
	memset(&addr, 0, sizeof(addr));
	if (snap.host[0] != '\0') {
		struct in_addr in;
		if (net_addr_pton(AF_INET, snap.host, &in) == 0 && snap.port != 0U) {
			addr.sin_family = AF_INET;
			addr.sin_addr = in;
			addr.sin_port = htons(snap.port);
			valid = true;
		}
	}
	/* Address and token are published together under the config lock: the
	 * receive path always reads one consistent snapshot. */
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	cfg_gen_published = gen;
	server_valid = false;
	memset(&server_addr, 0, sizeof(server_addr));
	if (!valid) {
		udp_push_wipe_token_locked();
	} else {
		server_addr = addr;
		server_valid = true;
		if (snap.token[0] != '\0' &&
		    wifi_udp_token_is_wellformed(snap.token, WIFI_UDP_TOKEN_LEN)) {
			memcpy(sync_token, snap.token, WIFI_UDP_TOKEN_BUF);
			sync_token[WIFI_UDP_TOKEN_LEN] = '\0';
			sync_token_valid = true;
		} else {
			udp_push_wipe_token_locked();
		}
	}
	k_mutex_unlock(&udp_cfg_mu);
	wifi_udp_token_clear(snap.token);
}

bool udp_push_server_configured(void)
{
	bool v;

	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	v = server_valid;
	k_mutex_unlock(&udp_cfg_mu);
	return v;
}

uint32_t udp_push_cfg_gen(void)
{
	uint32_t v;

	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	v = cfg_gen_published;
	k_mutex_unlock(&udp_cfg_mu);
	return v;
}

bool udp_push_server_ip(uint32_t *ip_net)
{
	bool v = false;

	if (ip_net == NULL) {
		return false;
	}
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	if (server_valid) {
		*ip_net = server_addr.sin_addr.s_addr;
		v = true;
	}
	k_mutex_unlock(&udp_cfg_mu);
	return v;
}

void udp_push_auth_snapshot(bool *server_valid_out, uint32_t *server_ip,
                            char token_out[WIFI_UDP_TOKEN_BUF])
{
	if (server_valid_out) {
		*server_valid_out = false;
	}
	if (server_ip) {
		*server_ip = 0U;
	}
	if (token_out) {
		wifi_udp_token_clear(token_out);
	}
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	if (server_valid) {
		if (server_valid_out) {
			*server_valid_out = true;
		}
		if (server_ip) {
			*server_ip = server_addr.sin_addr.s_addr;
		}
	}
	if (server_valid && sync_token_valid && token_out) {
		memcpy(token_out, sync_token, WIFI_UDP_TOKEN_BUF);
	}
	k_mutex_unlock(&udp_cfg_mu);
}

static void udp_push_wipe_token_locked(void)
{
	volatile unsigned char *p = (volatile unsigned char *)sync_token;

	for (size_t i = 0; i < sizeof(sync_token); i++) {
		p[i] = 0U;
	}
	sync_token_valid = false;
}

const char *udp_push_sync_token(void)
{
	/* Callers that need address+token consistency use
	 * udp_push_auth_snapshot(); kept for external diagnostics. */
	return sync_token_valid ? sync_token : NULL;
}

bool udp_push_make_sync_token(char out[WIFI_UDP_TOKEN_BUF])
{
	uint8_t rnd[8];
	volatile unsigned char *p = (volatile unsigned char *)rnd;
	int err;

	if (out == NULL) {
		return false;
	}
	wifi_udp_token_clear(out);
	err = sys_csrand_get(rnd, sizeof(rnd));
	if (err != 0) {
		for (size_t i = 0; i < sizeof(rnd); i++) {
			p[i] = 0U;
		}
		return false;
	}
	wifi_udp_token_format(rnd, sizeof(rnd), out);
	for (size_t i = 0; i < sizeof(rnd); i++) {
		p[i] = 0U;
	}
	if (!wifi_udp_token_is_wellformed(out, WIFI_UDP_TOKEN_LEN)) {
		wifi_udp_token_clear(out);
		return false;
	}
	return true;
}

bool udp_push_issue_sync_token(char out[WIFI_UDP_TOKEN_BUF])
{
	if (!udp_push_make_sync_token(out)) {
		udp_push_clear_sync_token();
		return false;
	}
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	memcpy(sync_token, out, WIFI_UDP_TOKEN_BUF);
	sync_token_valid = true;
	k_mutex_unlock(&udp_cfg_mu);
	return true;
}

bool udp_push_set_sync_token(const char *token)
{
	char tmp[WIFI_UDP_TOKEN_BUF];

	if (token == NULL ||
	    !wifi_udp_token_is_wellformed(token, WIFI_UDP_TOKEN_LEN)) {
		udp_push_clear_sync_token();
		return false;
	}
	memcpy(tmp, token, WIFI_UDP_TOKEN_LEN);
	tmp[WIFI_UDP_TOKEN_LEN] = '\0';
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	memcpy(sync_token, tmp, WIFI_UDP_TOKEN_BUF);
	sync_token_valid = true;
	k_mutex_unlock(&udp_cfg_mu);
	wifi_udp_token_clear(tmp);
	return true;
}

void udp_push_clear_sync_token(void)
{
	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	udp_push_wipe_token_locked();
	k_mutex_unlock(&udp_cfg_mu);
}

bool udp_push_source_ok(const struct sockaddr *addr)
{
	static uint16_t dropped;
	bool ok = true;

	if (addr == NULL || addr->sa_family != AF_INET) {
		return true;
	}
	const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;

	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	if (server_valid) {
		ok = (sin->sin_addr.s_addr == server_addr.sin_addr.s_addr);
	}
	k_mutex_unlock(&udp_cfg_mu);
	if (!ok && ++dropped % 20 == 1) {
		LOG_DBG("UDP datagram from a host other than the sync server dropped");
	}
	return ok;
}

void udp_push_device_id(char *out, size_t len)
{
	uint8_t id[8];
	ssize_t n = hwinfo_get_device_id(id, sizeof(id));
	size_t pos = 0;

	if (n <= 0) {
		strncpy(out, "unknown", len - 1);
		out[len - 1] = '\0';
		return;
	}
	for (ssize_t i = 0; i < n && pos + 2 < len; i++) {
		pos += snprintk(out + pos, len - pos, "%02x", id[i]);
	}
	out[pos] = '\0';
}

static bool auto_wanted(void)
{
	if (config_owner_reset_active() || clip_data_reset_pending()) {
		return false;
	}
	if (ota_wifi_start_blocked(clip_event_ota_in_progress(),
	                           clip_event_ota_pending(),
	                           clip_event_ota_wifi_fence())) {
		return false;
	}
	return udp_push_server_configured() && config_get_wifi_auto() &&
	       config_get_wifi_sta_ssid()[0] != '\0';
}

bool udp_push_auto_configured(void)
{
	return auto_wanted();
}

static void build_announce(bool up)
{
	char dev[17];
	int sessions = storage_count_sessions();
	const struct clip_context *c = clip_get_context();
	const char *sn = config_get_sn();

	if (sessions < 0) {
		sessions = -1;   /* card not mounted: let the server list for itself */
	}
	udp_push_device_id(dev, sizeof(dev));
	snprintk(announce_json, sizeof(announce_json),
		 "{\"event\":\"wifi\",\"status\":\"%s\",\"dev\":\"%s\",\"sn\":\"%s\","
		 "\"fw\":\"%s\",\"mode\":\"%s\",\"ip\":\"%s\",\"port\":%d,"
		 "\"sessions\":%d,\"bat\":%u}",
		 up ? "on" : "off", dev, sn ? sn : "", CLIP_VERSION,
		 wifi_get_mode() == WIFI_RADIO_MODE_STA ? "sta" : "ap",
		 wifi_get_ip_address(),
		 WIFI_AP_UDP_PORT, sessions,
		 (unsigned)c->status.battery_percent);
}

static bool copy_server_addr(struct sockaddr_in *out)
{
	bool ok;

	k_mutex_lock(&udp_cfg_mu, K_FOREVER);
	ok = server_valid;
	if (ok) {
		*out = server_addr;
	}
	k_mutex_unlock(&udp_cfg_mu);
	return ok;
}

static void announce_work_fn(struct k_work *work)
{
	struct sockaddr_in sa;

	ARG_UNUSED(work);

	if (announce_left == 0 || !copy_server_addr(&sa)) {
		return;
	}
	/* Always to the server's listen port. Announcing at the peer the
	 * transport learned from the server's last pull reaches nobody: that
	 * is the socket's ephemeral source port, which the server closes
	 * after the pull (seen on the bench: the "device online" of the
	 * second window went to a dead port and the server never pulled).
	 * The transport itself is left alone on purpose. It used to be
	 * re-pointed at the server here, so the answer to a request that
	 * arrived between two copies went to the listen port instead of the
	 * socket that asked: the server's first AT+LIST (it answers an
	 * announcement within milliseconds, a list takes >1 s) was lost, and
	 * the legacy server fell back to the default page of 10 sessions. */
	(void)transport_udp_send_event_to((struct sockaddr *)&sa,
					   sizeof(sa), announce_json);
	announce_left--;
	if (announce_left > 0) {
		k_work_reschedule(&announce_work, K_MSEC(ANNOUNCE_GAP_MS));
	}
}

static void window_state_clear(bool cancel_timer)
{
	k_mutex_lock(&window_mu, K_FOREVER);
	window_pending = false;
	window_owned = false;
	window_expected = false;
	window_session_gen = 0U;
	k_mutex_unlock(&window_mu);
	if (cancel_timer) {
		k_work_cancel_delayable(&window_work);
	}
}

void udp_push_announce(bool up)
{
	if (!up) {
		/* Any teardown (window expiry, manual off, router drop, preempt)
		 * ends the upload window so a later manual WiFi session is not
		 * mistaken for an auto window. */
		window_state_clear(true);
	}
	if (!udp_push_server_configured()) {
		return;
	}
	build_announce(up);
	if (!up) {
		/* Best effort, before the socket goes away — to the listen port
		 * (see announce_work_fn). */
		struct sockaddr_in sa;

		if (copy_server_addr(&sa)) {
			transport_udp_send_event_to((struct sockaddr *)&sa,
						    sizeof(sa), announce_json);
		}
		return;
	}
	/* The link is up again: restart the reconnect back-off. */
	retry_attempts = 0;
	k_work_cancel_delayable(&announce_work);
	announce_left = ANNOUNCE_COPIES;
	k_work_reschedule(&announce_work, K_MSEC(50));
}

/* Bring the STA link up if an upload window is due. Runs on the system
 * workqueue: never call wifi_on() here (it blocks for seconds), post the
 * event and let the dispatcher/worker do it. */
static void start_window(void)
{
	struct sockaddr_in sa;
	uint32_t gen = 0;
	uint32_t cfg_gen;

	if (!auto_wanted() || atomic_get(&preempt_active) != 0 ||
	    wifi_is_running() || wifi_on_pending() ||
	    wifi_ops_busy() || wifi_is_recovering() || wifi_scan_active() ||
	    clip_event_get_state() != CLIP_STATE_IDLE ||
	    !storage_has_unsynced_sessions()) {
		return;
	}
	if (!copy_server_addr(&sa)) {
		return;
	}
	/* Reserve under the same policy lock used by the dispatcher's final
	 * validation and by cancel_auto(): a cancel can never slip between the
	 * last check and the event enqueue. */
	wifi_policy_lock();
	k_mutex_lock(&window_mu, K_FOREVER);
	if (!auto_wanted() || wifi_is_running() || wifi_on_pending() ||
	    clip_event_get_state() != CLIP_STATE_IDLE) {
		k_mutex_unlock(&window_mu);
		wifi_policy_unlock();
		return;
	}
	cfg_gen = config_udp_cfg_generation();
	gen = ++window_gen_seq;
	if (gen == 0U) {
		gen = ++window_gen_seq;
	}
	window_gen = gen;
	window_pending = true;
	window_owned = true;
	window_expected = false;
	window_session_gen = 0U;
	window_cfg_gen = cfg_gen;
	window_server_ip = sa.sin_addr.s_addr;
	k_mutex_unlock(&window_mu);
	if (clip_post_wifi_on_auto(gen) != 0) {
		udp_push_window_abort();
	}
	wifi_policy_unlock();
}

uint32_t udp_push_window_reservation_gen(void)
{
	uint32_t gen;

	k_mutex_lock(&window_mu, K_FOREVER);
	gen = window_gen;
	k_mutex_unlock(&window_mu);
	return gen;
}

bool udp_push_window_owned(void)
{
	bool owned;

	k_mutex_lock(&window_mu, K_FOREVER);
	owned = window_owned || window_pending || window_expected;
	k_mutex_unlock(&window_mu);
	return owned;
}

bool udp_push_auto_event_valid(uint32_t gen)
{
	struct sockaddr_in sa;
	bool ok;
	uint32_t cfg_gen;

	k_mutex_lock(&window_mu, K_FOREVER);
	ok = window_pending && window_gen == gen && window_owned &&
	     window_cfg_gen == config_udp_cfg_generation() &&
	     window_server_ip != 0U;
	cfg_gen = window_cfg_gen;
	uint32_t ip = window_server_ip;
	k_mutex_unlock(&window_mu);
	if (!ok || !auto_wanted() || cfg_gen != config_udp_cfg_generation()) {
		udp_push_window_abort_gen(gen);
		return false;
	}
	if (!copy_server_addr(&sa) || sa.sin_addr.s_addr != ip) {
		udp_push_window_abort_gen(gen);
		return false;
	}
	return true;
}

static void kick_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	start_window();
}

static void retry_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (retry_attempts++ >= RETRY_MAX_ATTEMPTS) {
		LOG_WRN("auto sync: giving up after %u retries", retry_attempts);
		return;
	}
	start_window();
}

void udp_push_auto_kick(void)
{
	if (!auto_wanted()) {
		return;
	}
	/* Let the recording's file close / the boot settle first. */
	k_work_reschedule(&kick_work, K_SECONDS(2));
}

void udp_push_link_lost(void)
{
	uint32_t delay;

	if (!auto_wanted()) {
		return;
	}
	delay = RETRY_BASE_S << MIN(retry_attempts, 5);
	delay = MIN(delay, RETRY_MAX_S);
	k_work_reschedule(&retry_work, K_SECONDS(delay));
}

static void window_work_fn(struct k_work *work)
{
	bool expected;
	uint32_t sess;

	ARG_UNUSED(work);

	k_mutex_lock(&window_mu, K_FOREVER);
	expected = window_expected;
	sess = window_session_gen;
	k_mutex_unlock(&window_mu);
	if (!expected) {
		return;
	}
	if (!wifi_is_operational() ||
	    wifi_get_mode() != WIFI_RADIO_MODE_STA ||
	    sess == 0U || wifi_session_gen() != sess) {
		/* Session ended or was replaced: this window is stale. */
		k_mutex_lock(&window_mu, K_FOREVER);
		if (window_session_gen == sess) {
			window_expected = false;
			window_session_gen = 0U;
			window_owned = false;
			window_pending = false;
		}
		k_mutex_unlock(&window_mu);
		return;
	}
	if (transfer_is_busy() || rtc_stream_session_active()) {
		/* A pull (including its cleanup) or RTC stream is in progress:
		 * keep the link up. */
		k_work_reschedule(&window_work, K_SECONDS(30));
		return;
	}
	LOG_DBG("auto sync: window over, leaving the router");
	k_mutex_lock(&window_mu, K_FOREVER);
	window_expected = false;
	window_session_gen = 0U;
	window_owned = false;
	window_pending = false;
	k_mutex_unlock(&window_mu);
	(void)clip_post_event(CLIP_EVENT_WIFI_OFF);
}

bool udp_push_window_start_gen(uint32_t expected_gen)
{
	uint32_t session = wifi_session_gen();
	bool bind = false;
	bool ok = false;

	if (session == 0U || !wifi_is_operational() ||
	    wifi_get_mode() != WIFI_RADIO_MODE_STA) {
		return false;
	}
	k_mutex_lock(&window_mu, K_FOREVER);
	if (window_owned && window_pending && window_gen == expected_gen &&
	    expected_gen != 0U &&
	    window_cfg_gen == config_udp_cfg_generation() && session != 0U) {
		/* Commit the source/session binding BEFORE receive opens. */
		window_pending = false;
		window_expected = true;
		window_session_gen = session;
		bind = true;
		ok = true;
	}
	k_mutex_unlock(&window_mu);
	if (bind) {
		k_work_reschedule(&window_work, K_SECONDS(CONFIG_CLIP_STA_WINDOW_S));
	}
	return ok;
}

bool udp_push_window_start(void)
{
	uint32_t session = wifi_session_gen();
	bool bind = false;
	bool ok = true;

	if (session == 0U || !wifi_is_operational() ||
	    wifi_get_mode() != WIFI_RADIO_MODE_STA) {
		return false;
	}
	k_mutex_lock(&window_mu, K_FOREVER);
	if (window_owned && !window_expected) {
		if (window_cfg_gen == config_udp_cfg_generation() &&
		    session != 0U) {
			/* Commit the source/session binding BEFORE receive opens. */
			window_pending = false;
			window_expected = true;
			window_session_gen = session;
			bind = true;
		} else {
			ok = false;
		}
	}
	k_mutex_unlock(&window_mu);
	if (bind) {
		k_work_reschedule(&window_work, K_SECONDS(CONFIG_CLIP_STA_WINDOW_S));
	}
	return ok;
}

void udp_push_window_reconnect_begin(void)
{
	/* Called after announce(false) only when an auto window owned the
	 * session before link loss; preserve ownership so the new session is
	 * rebound before receive opens. */
	k_mutex_lock(&window_mu, K_FOREVER);
	window_owned = true;
	window_pending = false;
	window_expected = false;
	window_session_gen = 0U;
	k_mutex_unlock(&window_mu);
	k_work_cancel_delayable(&window_work);
}

bool udp_push_window_active(void)
{
	bool expected;
	uint32_t sess;
	uint32_t cfg;

	k_mutex_lock(&window_mu, K_FOREVER);
	expected = window_expected && window_owned;
	sess = window_session_gen;
	cfg = window_cfg_gen;
	k_mutex_unlock(&window_mu);
	return expected && sess != 0U && cfg == config_udp_cfg_generation() &&
	       config_get_wifi_auto() && udp_push_server_configured() &&
	       wifi_is_operational() &&
	       wifi_get_mode() == WIFI_RADIO_MODE_STA &&
	       wifi_session_gen() == sess;
}

bool udp_push_cancel_auto(void)
{
	bool had_window;

	/* Same lock order as the dispatcher (wifi_policy_lock -> window_mu):
	 * the clear+bump is atomic against the final validation + enqueue. */
	wifi_policy_lock();
	k_mutex_lock(&window_mu, K_FOREVER);
	had_window = window_pending || window_owned || window_expected;
	window_pending = false;
	window_owned = false;
	window_expected = false;
	window_session_gen = 0U;
	/* Bump the reservation id so a queued auto WIFI_ON event is invalid. */
	window_gen_seq++;
	if (window_gen_seq == 0U) {
		window_gen_seq = 1U;
	}
	window_gen = window_gen_seq;
	k_mutex_unlock(&window_mu);
	wifi_policy_unlock();
	k_work_cancel_delayable(&kick_work);
	k_work_cancel_delayable(&retry_work);
	k_work_cancel_delayable(&window_work);
	return had_window;
}

void udp_push_window_abort(void)
{
	window_state_clear(true);
}

/* Abort ONLY the reservation/state belonging to @p gen. A stale event or
 * expired old reservation must never clear a newer window_pending that was
 * established after it (gen 0 matches nothing). */
void udp_push_window_abort_gen(uint32_t gen)
{
	bool matched = false;

	if (gen == 0U) {
		return;
	}
	k_mutex_lock(&window_mu, K_FOREVER);
	if (window_gen == gen) {
		window_pending = false;
		window_owned = false;
		window_expected = false;
		window_session_gen = 0U;
		matched = true;
	}
	k_mutex_unlock(&window_mu);
	if (matched) {
		k_work_cancel_delayable(&window_work);
	}
}

/* Non-blocking polling state machine on the system workqueue: never block the
 * workqueue waiting on wifi_wait_ops_done() because DHCP / net_mgmt callbacks
 * share this queue. Tears down the unattended STA window and starts recording
 * once the WiFi worker is idle and its heap is back. */
static void preempt_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!atomic_get(&preempt_active)) {
		return;
	}
	if (k_uptime_get() > preempt_deadline_ms) {
		LOG_WRN("auto sync: preempt timed out");
		atomic_set(&preempt_active, 0);
		display_post_error("Cannot Record", "WiFi Is On");
		return;
	}
	if (transfer_is_active()) {
		transfer_cancel();
		k_work_reschedule(&preempt_work, K_MSEC(PREEMPT_POLL_MS));
		return;
	}
	if (wifi_on_pending()) {
		k_work_reschedule(&preempt_work, K_MSEC(PREEMPT_POLL_MS));
		return;
	}
	if (clip_event_get_state() == CLIP_STATE_WIFI_SYNC && !preempt_off_sent) {
		preempt_off_sent = true;
		(void)clip_post_event(CLIP_EVENT_WIFI_OFF);
		k_work_reschedule(&preempt_work, K_MSEC(PREEMPT_POLL_MS));
		return;
	}
	if (wifi_is_running() || wifi_ops_busy() ||
	    clip_event_get_state() == CLIP_STATE_WIFI_SYNC) {
		k_work_reschedule(&preempt_work, K_MSEC(PREEMPT_POLL_MS));
		return;
	}

	atomic_set(&preempt_active, 0);
	if (clip_event_get_state() == CLIP_STATE_IDLE) {
		(void)clip_post_event(CLIP_EVENT_START);
	}
}

void udp_push_preempt_for_recording(void)
{
	window_state_clear(true);
	k_mutex_lock(&window_mu, K_FOREVER);
	window_gen_seq++;
	window_gen = window_gen_seq;
	k_mutex_unlock(&window_mu);
	k_work_cancel_delayable(&kick_work);
	k_work_cancel_delayable(&retry_work);
	k_work_cancel_delayable(&window_work);
	k_work_cancel_delayable(&announce_work);

	if (!atomic_cas(&preempt_active, 0, 1)) {
		return;
	}
	preempt_off_sent = false;
	preempt_deadline_ms = k_uptime_get() + PREEMPT_TIMEOUT_MS;
	if (transfer_is_active()) {
		transfer_cancel();
	}
	k_work_reschedule(&preempt_work, K_NO_WAIT);
}

int udp_push_init(void)
{
	k_work_init_delayable(&announce_work, announce_work_fn);
	k_work_init_delayable(&kick_work, kick_work_fn);
	k_work_init_delayable(&retry_work, retry_work_fn);
	k_work_init_delayable(&window_work, window_work_fn);
	k_work_init_delayable(&preempt_work, preempt_work_fn);
	udp_push_refresh();
	return 0;
}
