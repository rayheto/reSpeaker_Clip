/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * WiFi engine on the official v1.0.0 skeleton, hardened with:
 *   - deterministic FICR-derived locally-administered MAC (02:43:<4B>)
 *   - explicit AP/STA IPv4 management (CONFIG_NET_CONFIG_SETTINGS=n)
 *   - F1 RPU_ACTIVE + wifi_coex_op_allowed() guards on every nrf_wifi_coex_*
 *   - request generation cancel (wifi_gen_state / wifi_done_state)
 *   - STA association 20 s x 2 local deadline, wrong-password stop,
 *     DHCP 15 s timeout, foreground 2/5/10 s x 3 reconnect backoff
 *   - complete 6-item teardown confirmation + recovery state machine
 *   - STA UDP session token (generated / rotated / volatile-cleared)
 *   - idle-timer renewal only for authenticated non-heartbeat traffic or
 *     while the device sends transfer frames
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/ethernet_mgmt.h>
#include <zephyr/net/hostname.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/drivers/wifi/nrf_wifi/bus/rpu_hw_if.h>
#include <ctype.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <net/wifi_ready.h>
#include "wifi.h"
#include "wifi_udp.h"
#include "transport_udp.h"
#include "config.h"
#include "clip_event.h"
#include "ble.h"
#include "display.h"
#include "transfer.h"
#include "rtc_stream.h"
#include "udp_push.h"
#include "battery.h"
#include "ota_wifi_policy.h"

#ifdef CONFIG_NRF70_SR_COEX
#include <coex.h>
#endif

LOG_MODULE_REGISTER(wifi, LOG_LEVEL_ERR); /* flash budget: keep ERR diagnostics only */

/* SCAN_RESULT/SCAN_DONE feed the AT+WSTA=scan probe and AT+WSCAN list. */
#define WIFI_AP_MGMT_EVENTS (NET_EVENT_WIFI_AP_ENABLE_RESULT |  \
			     NET_EVENT_WIFI_AP_DISABLE_RESULT | \
			     NET_EVENT_WIFI_AP_STA_CONNECTED |  \
			     NET_EVENT_WIFI_AP_STA_DISCONNECTED | \
			     NET_EVENT_WIFI_SCAN_RESULT | NET_EVENT_WIFI_SCAN_DONE)

/* One callback per (layer, layer code): net_mgmt matches both fields with ==. */
#define WIFI_STA_MGMT_EVENTS (NET_EVENT_WIFI_CONNECT_RESULT | \
			      NET_EVENT_WIFI_DISCONNECT_RESULT)
#define WIFI_STA_IPV4_EVENTS (NET_EVENT_IPV4_ADDR_ADD)

BUILD_ASSERT((int)WIFI_STATE_INACTIVE == WIFI_STA_IFACE_STATE_INACTIVE,
	     "wifi_iface_state mirror drift");
BUILD_ASSERT((int)WIFI_STATE_COMPLETED == WIFI_STA_IFACE_STATE_COMPLETED,
	     "wifi_iface_state mirror drift");
BUILD_ASSERT((int)WIFI_STATUS_CONN_SUCCESS == WIFI_STA_CONN_STATUS_OK,
	     "wifi_conn_status mirror drift");
BUILD_ASSERT((int)WIFI_STATUS_CONN_FAIL == WIFI_STA_CONN_STATUS_FAIL,
	     "wifi_conn_status mirror drift");
BUILD_ASSERT((int)WIFI_STATUS_CONN_WRONG_PASSWORD == WIFI_STA_CONN_STATUS_WRONG_PASS,
	     "wifi_conn_status mirror drift");
BUILD_ASSERT((int)WIFI_STATUS_CONN_TIMEOUT == WIFI_STA_CONN_STATUS_TIMEOUT,
	     "wifi_conn_status mirror drift");
BUILD_ASSERT((int)WIFI_STATUS_CONN_AP_NOT_FOUND == WIFI_STA_CONN_STATUS_AP_NOT_FOUND,
	     "wifi_conn_status mirror drift");
BUILD_ASSERT(CONFIG_WIFI_MGMT_AP_MAX_NUM_STA == WIFI_AP_MAX_CLIENTS,
	     "single-client AP policy requires CONFIG_WIFI_MGMT_AP_MAX_NUM_STA=1");
BUILD_ASSERT(CONFIG_CLIP_WIFI_STA_CONNECT_TIMEOUT_S == WIFI_STA_CONNECT_TIMEOUT_S,
	     "Kconfig/policy STA connect timeout drift");
BUILD_ASSERT(CONFIG_CLIP_WIFI_STA_DHCP_TIMEOUT_S == WIFI_STA_DHCP_TIMEOUT_S,
	     "Kconfig/policy STA DHCP timeout drift");

#ifdef CONFIG_NRF70_SR_COEX
#define WIFI_BARRIER_CMD_BIT 50U
#define WIFI_BARRIER_EVENT (NET_WIFI_EVENT | BIT64(WIFI_BARRIER_CMD_BIT))
BUILD_ASSERT(WIFI_BARRIER_CMD_BIT < NET_MGMT_MAX_COMMANDS,
	     "barrier command bit out of range");
#endif

#define WIFI_AP_ENABLE_RETRIES 2
#define WIFI_STARVE_EVENT_POLL_MS     250
#define WIFI_IFACE_READY_WAIT_MS      8000
#define WIFI_TEARDOWN_DOWN_RETRIES    2
#define WIFI_AP_DISABLE_RETRIES       2
#define WIFI_AP_DISABLE_EVENT_WAIT_MS 2000
#define WIFI_STA_DISCONNECT_RETRIES   2
#define WIFI_STA_DISCONNECT_WAIT_MS   2000
#define WIFI_RECOVERY_MAX_ATTEMPTS    3

#define WIFI_STA_RC_RETRY_SCHEDULED      (1)
#define WIFI_STA_RC_NOOP                 (2)
#define WIFI_STA_ERR_RECONNECT_EXHAUSTED (-ENETDOWN)

static char ap_ssid[32] = "ClipAP_Test";
static volatile bool sta_connected; /* AP mode: a client is associated */
/* "WiFi is up" flag the rest of the app reads: AP enabled or STA has a DHCP
 * lease. Written from the worker, the net_mgmt thread and the AT thread. */
static volatile bool ap_running;
static uint8_t ap_run_mark;
static volatile bool wifi_ready;

/* Desired operating mode (set by AT/API before a start request). */
enum clip_wifi_op_mode { CLIP_WIFI_MODE_AP = 0, CLIP_WIFI_MODE_STA };
static volatile enum clip_wifi_op_mode wifi_mode = CLIP_WIFI_MODE_AP;
static volatile bool sta_link_up;  /* STA mode: associated (mgmt thread writes) */
static int sta_assoc_status;       /* last CONNECT_RESULT status (diag) */
static char sta_ip[INET_ADDRSTRLEN];
/* STA event diagnostics (AT+WSTA=diag). */
static uint16_t sta_ev_conn;
static uint16_t sta_ev_disc;
static uint16_t sta_ev_addr;
static int sta_conn_ms;
static int64_t sta_t_req;
static uint16_t wifi_on_calls;
static uint16_t wifi_off_calls;
static uint16_t sta_connect_calls;

enum wifi_flag_bit {
	WIFI_FLAG_RPU_ACTIVE = 0,
	WIFI_FLAG_RECOVERY,
};
static atomic_t wifi_flags = ATOMIC_INIT(0);
static atomic_t wifi_phase = ATOMIC_INIT(WIFI_PHASE_OFF);
static atomic_t wifi_mode_atomic = ATOMIC_INIT(WIFI_RADIO_MODE_OFF);
static atomic_t sta_proto_active = ATOMIC_INIT(0);
static atomic_t ap_proto_active = ATOMIC_INIT(0);
static atomic_t sta_session_gen = ATOMIC_INIT(0);
static atomic_t wifi_session_seq = ATOMIC_INIT(1);
static atomic_t sta_activity_seq = ATOMIC_INIT(0);
static atomic_t sta_last_activity_ms = ATOMIC_INIT(0);
static atomic_t sta_reconnect_attempt = ATOMIC_INIT(0);
static atomic_t sta_link_loss_xfer_gen = ATOMIC_INIT(0);
static atomic_t link_loss_rtc_cancel = ATOMIC_INIT(0);
static volatile bool sta_reconnect_wanted;

static inline bool wifi_flag(int bit)
{
	return (atomic_get(&wifi_flags) & BIT(bit)) != 0;
}

static inline void wifi_flag_set(int bit, bool on)
{
	if (on) {
		atomic_set_bit(&wifi_flags, bit);
	} else {
		atomic_clear_bit(&wifi_flags, bit);
	}
}

static inline enum wifi_phase wifi_phase_get(void)
{
	return (enum wifi_phase)atomic_get(&wifi_phase);
}

static void wifi_session_bump(void)
{
	uint32_t v = (uint32_t)atomic_inc(&wifi_session_seq) + 1U;

	if (v == 0U) {
		v = 1U;
	}
	atomic_set(&wifi_session_seq, (atomic_val_t)v);
}

uint32_t wifi_session_gen(void)
{
	return (uint32_t)atomic_get(&wifi_session_seq);
}

static inline bool wifi_rpu_active(void)
{
	return wifi_flag(WIFI_FLAG_RPU_ACTIVE);
}

/* AT+WSTA=scan probe state (filled by the mgmt event handler). */
static atomic_t scan_active = ATOMIC_INIT(0);
static volatile bool scan_cancel;
static bool scan_recovery_fence;
static bool scan_probe_on;
static bool scan_probe_done;
static bool scan_probe_hit;
static uint16_t scan_probe_cnt;
static int8_t scan_probe_best_rssi;
static int scan_probe_status;
static int8_t scan_hit_rssi;
static uint8_t scan_hit_band;
static uint8_t scan_hit_ch;
static uint8_t scan_hit_sec;
static uint8_t scan_hit_mfp;

/* The networks AT+WSCAN lists, one entry per SSID and strongest first. */
#define WIFI_SCAN_MAX_NETS 10
static struct wifi_scan_net scan_nets[WIFI_SCAN_MAX_NETS];
static uint8_t scan_net_count;
static volatile bool scan_list_want;
static int64_t scan_list_at = -1;

/* An SSID is any 32 bytes; the list carries printable, JSON-safe UTF-8. */
static bool ssid_text_ok(const uint8_t *s, uint8_t len)
{
	for (uint8_t i = 0; i < len; i++) {
		uint8_t c = s[i];
		uint8_t follow;

		if (c < 0x80) {
			if (c < 0x20 || c > 0x7e || c == '"' || c == '\\') {
				return false;
			}
			continue;
		}
		if (c < 0xc2 || c > 0xf4) {
			return false;
		}
		follow = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
		if (i + follow >= len) {
			return false;
		}
		if ((c == 0xe0 && s[i + 1] < 0xa0) || (c == 0xed && s[i + 1] >= 0xa0) ||
		    (c == 0xf0 && s[i + 1] < 0x90) || (c == 0xf4 && s[i + 1] >= 0x90)) {
			return false;
		}
		while (follow-- > 0) {
			if ((s[++i] & 0xc0) != 0x80) {
				return false;
			}
		}
	}
	return true;
}

static void scan_net_fill(struct wifi_scan_net *e, const struct wifi_scan_result *r,
			  uint8_t len)
{
	memcpy(e->ssid, r->ssid, len);
	e->ssid[len] = '\0';
	e->rssi = r->rssi;
	e->band = r->band;
	e->channel = r->channel;
	e->security = (uint8_t)r->security;
	e->mfp = (uint8_t)r->mfp;
}

static void scan_list_raise(uint8_t i)
{
	while (i > 0 && scan_nets[i - 1].rssi < scan_nets[i].rssi) {
		struct wifi_scan_net above = scan_nets[i - 1];

		scan_nets[i - 1] = scan_nets[i];
		scan_nets[i] = above;
		i--;
	}
}

static void scan_list_add(const struct wifi_scan_result *r)
{
	uint8_t len = MIN(r->ssid_length, WIFI_SSID_MAX_LEN);
	uint8_t i;

	if (len == 0 || !ssid_text_ok(r->ssid, len)) {
		return;
	}
	for (i = 0; i < scan_net_count; i++) {
		struct wifi_scan_net *e = &scan_nets[i];

		if (strlen(e->ssid) != len || memcmp(e->ssid, r->ssid, len) != 0) {
			continue;
		}
		if (r->rssi > e->rssi) {
			scan_net_fill(e, r, len);
			scan_list_raise(i);
		}
		return;
	}
	if (scan_net_count == WIFI_SCAN_MAX_NETS) {
		if (scan_nets[scan_net_count - 1].rssi >= r->rssi) {
			return;
		}
		scan_net_count--;
	}
	scan_net_fill(&scan_nets[scan_net_count++], r, len);
	scan_list_raise(scan_net_count - 1);
}

static bool rpu_state_suspect;


const char *wifi_get_last_error(void)
{
	return "";
}

static struct net_mgmt_event_callback wifi_mgmt_cb;
static struct net_mgmt_event_callback wifi_sta_mgmt_cb;
static struct net_mgmt_event_callback wifi_sta_ipv4_cb;
static K_SEM_DEFINE(wifi_ready_sem, 0, 1);
static K_SEM_DEFINE(ap_enabled_sem, 0, 1);
static K_SEM_DEFINE(ap_disabled_sem, 0, 1);
static K_SEM_DEFINE(sta_connected_sem, 0, 1);
static K_SEM_DEFINE(sta_disconnected_sem, 0, 1);
static K_SEM_DEFINE(sta_addr_sem, 0, 1);

/* ---- Idle auto-off (official 1.0 policy + authenticated-activity touch) ----
 *
 * On battery: off CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S after the last use;
 * below the battery floor: 30 s without a transfer/stream; on charger: stays
 * up. Only authenticated non-heartbeat UDP business packets (wifi_udp calls
 * wifi_notify_udp_activity) or an active outbound transfer renew it. */
#define WIFI_LOW_BATT_IDLE_S 30
#define WIFI_BUSY_RECHECK    K_SECONDS(2)

static atomic_t wifi_idle_mark;
static uint16_t wifi_idle_offs;

static void wifi_idle_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(wifi_idle_work, wifi_idle_handler);

static void cancel_wifi_timeout(void)
{
	k_work_cancel_delayable(&wifi_idle_work);
	atomic_set(&wifi_idle_mark, 0);
}

void wifi_activity_touch(void)
{
	int32_t now = (int32_t)k_uptime_get_32();

	if (!ap_running || CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S <= 0) {
		return;
	}
	if ((int32_t)(now - atomic_get(&wifi_idle_mark)) < MSEC_PER_SEC) {
		return;
	}
	atomic_set(&wifi_idle_mark, now);
	k_work_reschedule(&wifi_idle_work,
			  K_SECONDS(battery_wifi_allowed() ? CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S
							   : WIFI_LOW_BATT_IDLE_S));
}

void wifi_notify_udp_activity(void)
{
	/* Called only for authenticated non-heartbeat business packets from the
	 * UDP receive path (or accepted AT commands). */
	if (wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running) {
		atomic_set(&sta_last_activity_ms, (atomic_val_t)k_uptime_get_32());
		atomic_inc(&sta_activity_seq);
	}
	wifi_activity_touch();
}

uint16_t wifi_idle_off_count(void)
{
	return wifi_idle_offs;
}

void wifi_battery_changed(void)
{
	if (ap_running && !battery_wifi_allowed()) {
		k_work_reschedule(&wifi_idle_work, K_NO_WAIT);
	}
}

static void wifi_idle_handler(struct k_work *work)
{
	int32_t idle_ms;
	uint32_t limit_ms;
	bool low;
	bool busy;

	ARG_UNUSED(work);
	if (!ap_running || CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S <= 0) {
		return;
	}
	if (battery_vbus_present()) {
		atomic_set(&wifi_idle_mark, (int32_t)k_uptime_get_32());
		k_work_reschedule(&wifi_idle_work, K_SECONDS(CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S));
		return;
	}
	busy = transfer_is_busy() ||
	       (rtc_stream_session_active() &&
		rtc_stream_transport_type() == TRANSPORT_TYPE_UDP);
	if (busy) {
		k_work_reschedule(&wifi_idle_work, WIFI_BUSY_RECHECK);
		return;
	}
	idle_ms = (int32_t)k_uptime_get_32() - atomic_get(&wifi_idle_mark);
	low = !battery_wifi_allowed();
	limit_ms = (low ? WIFI_LOW_BATT_IDLE_S : CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S) * MSEC_PER_SEC;
	if (idle_ms < 0 || (uint32_t)idle_ms < limit_ms) {
		k_work_reschedule(&wifi_idle_work,
				  K_MSEC(idle_ms < 0 ? limit_ms : limit_ms - (uint32_t)idle_ms));
		return;
	}
	(void)0;
	wifi_idle_offs++;
	clip_post_event(CLIP_EVENT_WIFI_OFF);
}

/* Transfer cancel on link loss: only the generation captured at loss time is
 * canceled, never a newer transfer. */
static void wifi_transfer_cancel_work_handler(struct k_work *work);
static K_WORK_DEFINE(wifi_transfer_cancel_work, wifi_transfer_cancel_work_handler);

static void wifi_transfer_cancel_work_handler(struct k_work *work)
{
	uint32_t loss_gen = (uint32_t)atomic_get(&sta_link_loss_xfer_gen);

	ARG_UNUSED(work);
	/* Only the transfer generation captured at loss time may be canceled:
	 * a delayed/stale work item must never abort a newer transfer. */
	if (loss_gen != 0U) {
		(void)transfer_cancel_if_generation(loss_gen);
		/* Consume only the generation we read: a newer link loss that
		 * stored a fresh generation must not be cleared by this work. */
		(void)atomic_cas(&sta_link_loss_xfer_gen, (atomic_val_t)loss_gen,
				 0);
	}
	if (atomic_cas(&link_loss_rtc_cancel, 1, 0)) {
		rtc_stream_wifi_disconnected();
	}
}

/* Drain every net_mgmt event queued before this point (single VIF: a late
 * event from an old session cannot mutate the new one). */
#ifdef CONFIG_NRF70_SR_COEX
static void wifi_barrier_event_handler(uint64_t mgmt_event,
				       struct net_if *iface, void *info,
				       size_t info_length, void *user_data);
NET_MGMT_REGISTER_EVENT_HANDLER(wifi_barrier_handler, WIFI_BARRIER_EVENT,
				wifi_barrier_event_handler, NULL);
#endif
static K_MUTEX_DEFINE(wifi_barrier_mu);
static K_SEM_DEFINE(wifi_barrier_sem, 0, 1);
static uint32_t wifi_barrier_seq;
static atomic_t wifi_barrier_ack = ATOMIC_INIT(0);

#ifdef CONFIG_NRF70_SR_COEX
static void wifi_barrier_event_handler(uint64_t mgmt_event,
				       struct net_if *iface, void *info,
				       size_t info_length, void *user_data)
{
	ARG_UNUSED(mgmt_event);
	ARG_UNUSED(iface);
	ARG_UNUSED(user_data);

	if (info == NULL || info_length != sizeof(uint32_t)) {
		return;
	}
	atomic_set(&wifi_barrier_ack, (atomic_val_t)(*(const uint32_t *)info));
	k_sem_give(&wifi_barrier_sem);
}
#endif

static bool wifi_mgmt_barrier_sync(void)
{
#ifdef CONFIG_NRF70_SR_COEX
	bool ok;
	uint32_t seq;
	int64_t deadline;

	k_mutex_lock(&wifi_barrier_mu, K_FOREVER);
	while (k_sem_take(&wifi_barrier_sem, K_NO_WAIT) == 0) {
	}
	seq = ++wifi_barrier_seq;
	net_mgmt_event_notify_with_info(WIFI_BARRIER_EVENT,
					net_if_get_first_wifi(), &seq,
					sizeof(seq));
	deadline = k_uptime_get() + 2000;
	while ((uint32_t)atomic_get(&wifi_barrier_ack) != seq) {
		int64_t left = deadline - k_uptime_get();

		if (left <= 0) {
			break;
		}
		(void)k_sem_take(&wifi_barrier_sem,
				 K_MSEC(left > 100 ? 100 : (int)left));
	}
	ok = (uint32_t)atomic_get(&wifi_barrier_ack) == seq;
	k_mutex_unlock(&wifi_barrier_mu);
	return ok;
#else
	/* Coex disabled: the barrier event still reaches the net_mgmt queue via
	 * a plain wait for the queue to drain; the build always has SR coex. */
	(void)k_sem_take(&wifi_barrier_sem, K_MSEC(10));
	return true;
#endif
}

#ifdef CONFIG_NRF70_SR_COEX
static void wifi_coex_configure(struct net_if *iface, bool is_5ghz)
{
	bool sep = IS_ENABLED(CONFIG_COEX_SEP_ANTENNAS);
	bool ble = IS_ENABLED(CONFIG_SR_PROTOCOL_BLE);
	enum nrf_wifi_pta_wlan_op_band band = is_5ghz ?
		NRF_WIFI_PTA_WLAN_OP_BAND_5_GHZ : NRF_WIFI_PTA_WLAN_OP_BAND_2_4_GHZ;
	int ret;

	/* F1: never command an RPU that may already be stopped/removed. The
	 * NCS coex helpers pass rpu_ctx without a NULL check. */
	if (!wifi_coex_op_allowed(wifi_rpu_active(),
				  iface != NULL && net_if_is_admin_up(iface))) {
		LOG_WRN("Coex config skipped: RPU not active");
		return;
	}
	ret = nrf_wifi_coex_config_non_pta(sep, ble);
	if (ret) {
		LOG_WRN("Coex non-PTA config failed: %d", ret);
	}
	ret = nrf_wifi_coex_config_pta(band, sep, ble);
	if (ret) {
		LOG_WRN("Coex PTA config failed: %d", ret);
	}
	LOG_DBG("coex PTA (%s sep=%d ble=%d)", is_5ghz ? "5GHz" : "2.4GHz", sep, ble);
}
#endif

static void generate_ap_ssid(void)
{
	uint8_t chip_id[16];
	ssize_t len = hwinfo_get_device_id(chip_id, sizeof(chip_id));

	if (len > 0) {
		uint32_t suffix = 0;
		int off = len > 4 ? len - 4 : 0;

		for (int i = 0; i < 4 && (off + i) < len; i++) {
			suffix = (suffix << 8) | chip_id[off + i];
		}
		snprintf(ap_ssid, sizeof(ap_ssid), "%s%04X",
			 WIFI_AP_SSID_PREFIX, (unsigned)(suffix & 0xFFFF));
	}
	LOG_DBG("AP SSID: %s", ap_ssid);
}

/* Deterministic locally-administered unicast MAC: 02:43:<FICR tail 4B>. */
static void wifi_set_deterministic_mac(struct net_if *iface)
{
	uint8_t chip_id[16];
	uint8_t mac[6];
	ssize_t len;
	struct ethernet_req_params params;
	int ret;

	if (!iface || net_if_is_admin_up(iface)) {
		return;
	}
	len = hwinfo_get_device_id(chip_id, sizeof(chip_id));
	if (len <= 0 ||
	    !wifi_sta_mac_from_device_id(chip_id, (size_t)len, mac)) {
		LOG_WRN("Deterministic MAC: device id unavailable");
		return;
	}
	memset(&params, 0, sizeof(params));
	memcpy(params.mac_address.addr, mac, sizeof(mac));
	ret = net_mgmt(NET_REQUEST_ETHERNET_SET_MAC_ADDRESS, iface,
		       &params, sizeof(params));
	if (ret) {
		int set_ret = net_if_set_link_addr(iface, mac, sizeof(mac),
						   NET_LINK_ETHERNET);

		LOG_WRN("Set deterministic MAC via mgmt failed: %d", ret);
		if (set_ret) {
			LOG_WRN("Set deterministic MAC fallback failed: %d", set_ret);
		}
	}
}

/* Format a device name as an RFC 1123 DHCP hostname label (ASCII alnum + '-'). */
static size_t sanitize_hostname(const char *src, char *dst, size_t dst_size)
{
	size_t pos = 0;

	if (!src || dst_size < 2) {
		return 0;
	}
	for (const unsigned char *p = (const unsigned char *)src;
	     *p && pos < dst_size - 1; p++) {
		if (isalnum(*p)) {
			dst[pos++] = (char)*p;
		} else if ((*p == '-' || *p == '_' || *p == ' ') &&
			   pos > 0 && dst[pos - 1] != '-') {
			dst[pos++] = '-';
		}
	}
	while (pos > 0 && dst[pos - 1] == '-') {
		pos--;
	}
	dst[pos] = '\0';
	return pos;
}

static void wifi_update_hostname(void)
{
#if defined(CONFIG_NET_HOSTNAME_DYNAMIC)
	char host[NET_HOSTNAME_MAX_LEN + 1];
	size_t len = sanitize_hostname(config_get_device_name(), host, sizeof(host));

	if (len == 0) {
		len = sanitize_hostname(ble_get_device_name(), host, sizeof(host));
	}
	if (len == 0) {
		len = sanitize_hostname(ap_ssid, host, sizeof(host));
	}
	if (len > 0) {
		(void)net_hostname_set(host, len);
	}
#endif
}

/* ---- STA session token + snapshot (independent mutexes; never nested with
 * the UDP receive mutex) ---- */
static K_MUTEX_DEFINE(wifi_token_mu);
static char sta_token[WIFI_UDP_TOKEN_BUF];
static bool sta_token_valid;

static void secure_zero(void *buf, size_t len)
{
	volatile unsigned char *p = (volatile unsigned char *)buf;

	for (size_t i = 0; i < len; i++) {
		p[i] = 0U;
	}
}

static bool wifi_sta_make_token(char out[WIFI_UDP_TOKEN_BUF])
{
	uint8_t rnd[8];
	int err;

	wifi_udp_token_clear(out);
	err = sys_csrand_get(rnd, sizeof(rnd));
	if (err != 0) {
		secure_zero(rnd, sizeof(rnd));
		return false;
	}
	wifi_udp_token_format(rnd, sizeof(rnd), out);
	secure_zero(rnd, sizeof(rnd));
	return wifi_udp_token_is_wellformed(out, WIFI_UDP_TOKEN_LEN);
}

static bool wifi_sta_token_generate(void)
{
	char tmp[WIFI_UDP_TOKEN_BUF];
	bool ok;

	if (!wifi_sta_make_token(tmp)) {
		wifi_udp_token_clear(tmp);
		k_mutex_lock(&wifi_token_mu, K_FOREVER);
		wifi_udp_token_clear(sta_token);
		sta_token_valid = false;
		k_mutex_unlock(&wifi_token_mu);
		return false;
	}
	k_mutex_lock(&wifi_token_mu, K_FOREVER);
	memcpy(sta_token, tmp, WIFI_UDP_TOKEN_BUF);
	sta_token_valid = true;
	k_mutex_unlock(&wifi_token_mu);
	wifi_udp_token_clear(tmp);
	ok = true;
	return ok;
}

bool wifi_sta_token_copy(char out[WIFI_UDP_TOKEN_BUF])
{
	bool ok;

	if (out == NULL) {
		return false;
	}
	wifi_udp_token_clear(out);
	k_mutex_lock(&wifi_token_mu, K_FOREVER);
	ok = sta_token_valid &&
	     wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running;
	if (ok) {
		memcpy(out, sta_token, WIFI_UDP_TOKEN_BUF);
	}
	k_mutex_unlock(&wifi_token_mu);
	return ok;
}

bool wifi_sta_token_ready(void)
{
	bool ok;

	k_mutex_lock(&wifi_token_mu, K_FOREVER);
	ok = sta_token_valid &&
	     wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running;
	k_mutex_unlock(&wifi_token_mu);
	return ok;
}

bool wifi_sta_token_verify(const char *token)
{
	bool ok;

	if (token == NULL) {
		return false;
	}
	k_mutex_lock(&wifi_token_mu, K_FOREVER);
	ok = sta_token_valid &&
	     wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running &&
	     wifi_udp_token_equals(sta_token, token);
	k_mutex_unlock(&wifi_token_mu);
	return ok;
}

bool wifi_sta_token_rotate(void)
{
	/* Generate under token_mu, then revoke the bound UDP peer outside it
	 * (wifi_udp_revoke_peer takes the UDP rx mutex; never invert). */
	if (!wifi_sta_token_generate()) {
		return false;
	}
	wifi_udp_revoke_peer();
	return true;
}

void wifi_sta_token_clear(void)
{
	k_mutex_lock(&wifi_token_mu, K_FOREVER);
	wifi_udp_token_clear(sta_token);
	sta_token_valid = false;
	k_mutex_unlock(&wifi_token_mu);
}

/* ---- Interface / IPv4 helpers ---- */
static bool wifi_iface_status_get(struct net_if *iface,
				  struct wifi_iface_status *st)
{
	if (!iface || !st) {
		return false;
	}
	memset(st, 0, sizeof(*st));
	return net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, st, sizeof(*st)) == 0;
}

static enum wifi_sta_link_probe wifi_sta_probe_link(
	struct net_if *iface, const char *ssid, size_t ssid_len,
	struct wifi_iface_status *st_out)
{
	struct wifi_iface_status st;
	enum wifi_sta_link_probe probe;
	bool ssid_match;
	bool infra;

	if (!wifi_iface_status_get(iface, &st)) {
		return WIFI_STA_LINK_QUERY_FAILED;
	}
	ssid_match = (st.ssid_len == ssid_len) &&
		     (ssid_len == 0U || memcmp(st.ssid, ssid, ssid_len) == 0);
	infra = (st.iface_mode == WIFI_MODE_INFRA);
	probe = wifi_sta_link_probe_classify(true, (int)st.state,
					     ssid_match, infra);
	if (probe == WIFI_STA_LINK_OK && st_out) {
		*st_out = st;
	}
	return probe;
}

/* Remove every IPv4 unicast address and the gateway from the interface. The
 * single IPv4 slot must be free before DHCP or the AP static address. */
static bool wifi_ipv4_release_all(struct net_if *iface)
{
	unsigned int pass;
	bool clean = true;

	if (!iface) {
		return false;
	}
	for (pass = 0; pass < 4U; pass++) {
		struct net_if_ipv4 *ipv4;
		bool found = false;
		struct in_addr addr;

		memset(&addr, 0, sizeof(addr));
		net_if_lock(iface);
		ipv4 = iface->config.ip.ipv4;
		if (ipv4) {
			for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
				if (ipv4->unicast[i].ipv4.is_used &&
				    ipv4->unicast[i].ipv4.address.family == NET_AF_INET) {
					addr.s_addr =
						ipv4->unicast[i].ipv4.address.in_addr.s_addr;
					found = true;
					break;
				}
			}
		}
		net_if_unlock(iface);
		if (!found) {
			break;
		}
		if (!net_if_ipv4_addr_rm(iface, &addr)) {
			LOG_WRN("IPv4 addr removal failed");
			clean = false;
			break;
		}
	}
	{
		struct net_if_ipv4 *ipv4;

		net_if_lock(iface);
		ipv4 = iface->config.ip.ipv4;
		if (ipv4) {
			for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
				if (ipv4->unicast[i].ipv4.is_used &&
				    ipv4->unicast[i].ipv4.address.family == NET_AF_INET) {
					clean = false;
				}
			}
		}
		net_if_unlock(iface);
	}
	{
		struct in_addr zero = { 0 };

		net_if_ipv4_set_gw(iface, &zero);
	}
	return clean;
}

static bool sta_lease_get(struct net_if *iface, char *ip, size_t len)
{
	struct net_if_ipv4 *ipv4;

	if (!iface || !ip || len == 0) {
		return false;
	}
	if (iface->config.dhcpv4.state != NET_DHCPV4_BOUND) {
		return false;
	}
	ipv4 = iface->config.ip.ipv4;
	if (ipv4 == NULL) {
		return false;
	}
	for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
		struct net_if_addr *a = &ipv4->unicast[i].ipv4;

		if (!a->is_used || a->addr_type != NET_ADDR_DHCP ||
		    net_ipv4_is_ll_addr(&a->address.in_addr)) {
			continue;
		}
		net_addr_ntop(AF_INET, &a->address.in_addr, ip, len);
		return ip[0] != '\0';
	}
	return false;
}

static int wifi_ap_disable_confirmed(struct net_if *iface)
{
	struct wifi_iface_status st;

	if (!iface) {
		return -EIO;
	}
	if (atomic_get(&ap_proto_active) == 0) {
		return 0;
	}
	for (int attempt = 0; attempt < WIFI_AP_DISABLE_RETRIES; attempt++) {
		int ret;
		bool query_ok;

		k_sem_reset(&ap_disabled_sem);
		ret = net_mgmt(NET_REQUEST_WIFI_AP_DISABLE, iface, NULL, 0);
		if (ret == 0) {
			(void)k_sem_take(&ap_disabled_sem,
					 K_MSEC(WIFI_AP_DISABLE_EVENT_WAIT_MS));
		} else if (ret != -ENODEV && ret != -EALREADY) {
			LOG_WRN("AP disable request: %d", ret);
		}
		query_ok = wifi_iface_status_get(iface, &st);
		if (wifi_proto_stop_confirmed(query_ok,
					      query_ok ? (int)st.state : 0)) {
			atomic_set(&ap_proto_active, 0);
			return 0;
		}
		LOG_WRN("AP disable unconfirmed (query_ok=%d state=%d)",
			query_ok, query_ok ? (int)st.state : -1);
		k_sleep(K_MSEC(100));
	}
	return -EIO;
}

static int wifi_sta_disconnect_confirmed(struct net_if *iface)
{
	struct wifi_iface_status st;

	if (!iface) {
		return -EIO;
	}
	if (atomic_get(&sta_proto_active) == 0) {
		sta_link_up = false;
		return 0;
	}
	for (int attempt = 0; attempt < WIFI_STA_DISCONNECT_RETRIES; attempt++) {
		int ret;
		bool query_ok;

		k_sem_reset(&sta_disconnected_sem);
		ret = net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface, NULL, 0);
		if (ret == 0) {
			(void)k_sem_take(&sta_disconnected_sem,
					 K_MSEC(WIFI_STA_DISCONNECT_WAIT_MS));
		} else if (ret != -ENETDOWN && ret != -ENODEV) {
			LOG_WRN("STA disconnect request: %d", ret);
		}
		query_ok = wifi_iface_status_get(iface, &st);
		if (wifi_proto_stop_confirmed(query_ok,
					      query_ok ? (int)st.state : 0)) {
			atomic_set(&sta_proto_active, 0);
			sta_link_up = false;
			sta_ip[0] = '\0';
			return 0;
		}
		LOG_WRN("STA disconnect unconfirmed (query_ok=%d state=%d)",
			query_ok, query_ok ? (int)st.state : -1);
		k_sleep(K_MSEC(100));
	}
	return -EIO;
}
/* ---- Worker request queue, generations and completion ring ---- */
enum wifi_req_op {
	WIFI_REQ_OFF = 0,
	WIFI_REQ_AP_ON,
	WIFI_REQ_STA_ON,
	WIFI_REQ_STA_RECONNECT,
	WIFI_REQ_RECOVERY,
};

struct wifi_req {
	uint32_t gen;
	uint8_t op;
	uint32_t aux;
};

K_MSGQ_DEFINE(wifi_req_q, sizeof(struct wifi_req), 4, 4);

static K_MUTEX_DEFINE(wifi_op_mu);
static K_CONDVAR_DEFINE(wifi_op_cv);
static bool wifi_op_busy;
static int wifi_op_rc;
static struct wifi_gen_state wifi_gens;
static struct wifi_done_state wifi_done;
static atomic_t wifi_ap_pending_ct = ATOMIC_INIT(0);
static atomic_t wifi_sta_pending_ct = ATOMIC_INIT(0);
static atomic_t wifi_off_pending_ct = ATOMIC_INIT(0);
static atomic_t wifi_recovery_attempts = ATOMIC_INIT(0);
static atomic_t wifi_recovery_terminal_flag = ATOMIC_INIT(0);
static atomic_t wifi_recovery_gen = ATOMIC_INIT(0);
static atomic_t wifi_worker_req_gen = ATOMIC_INIT(0);

static bool wifi_req_canceled(uint32_t req_gen);
static void wifi_sta_reconnect_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(sta_reconnect_work, wifi_sta_reconnect_work_handler);
static void wifi_recovery_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(wifi_recovery_work, wifi_recovery_work_handler);

static int wifi_on(uint32_t req_gen, uint32_t auto_gen);
static int wifi_off_exec(void);
static int wifi_teardown_all(struct net_if *iface, bool emit_notify,
			     bool from_recovery);
static int wifi_worker_exec_recovery(const struct wifi_req *req);
static int wifi_sta_reconnect_attempt(uint32_t req_gen);
static bool wifi_sta_reconnect_schedule(uint8_t attempt);
static void wifi_schedule_recovery(uint32_t failed_gen);
static void wifi_recovery_clear(void);
/* ---- Management event handlers ---- */
static void wifi_sta_link_loss(void);

static void wifi_mgmt_event_handler(struct net_mgmt_event_callback *cb,
				    uint64_t mgmt_event, struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	switch (mgmt_event) {
	case NET_EVENT_WIFI_AP_ENABLE_RESULT: {
		const struct wifi_status *status = (const struct wifi_status *)cb->info;
		int st = status ? status->status : -1;

		if (st != 0) {
			(void)0;
		} else {
			LOG_DBG("WiFi AP enabled");
			if (wifi_phase_get() == WIFI_PHASE_AP_STARTING ||
			    wifi_phase_get() == WIFI_PHASE_AP_RUNNING) {
				if (wifi_mode == CLIP_WIFI_MODE_AP) {
					ap_running = true;
					ap_run_mark = 2;
				}
				atomic_set(&ap_proto_active, 1);
			} else {
				/* Late success after teardown/timeout: protocol may
				 * be active; teardown/recovery must disable it. */
				atomic_set(&ap_proto_active, 1);
			}
		}
		k_sem_give(&ap_enabled_sem);
		break;
	}
	case NET_EVENT_WIFI_AP_DISABLE_RESULT:
		LOG_DBG("WiFi AP disabled");
		if (wifi_mode == CLIP_WIFI_MODE_AP &&
		    (wifi_phase_get() == WIFI_PHASE_AP_STOPPING ||
		     wifi_phase_get() == WIFI_PHASE_AP_STARTING ||
		     wifi_phase_get() == WIFI_PHASE_AP_RUNNING)) {
			ap_running = false;
			ap_run_mark = 6;
			sta_connected = false;
			atomic_set(&ap_proto_active, 0);
		}
		k_sem_give(&ap_disabled_sem);
		break;
	case NET_EVENT_WIFI_AP_STA_CONNECTED:
		if (!wifi_phase_accepts_ap_client(wifi_phase_get()) ||
		    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_AP) {
			/* Stale AP client event from an older/other mode. */
			break;
		}
		LOG_DBG("AP: client connected");
		sta_connected = true;
		wifi_activity_touch();
		wifi_udp_rotate_ap_client();
		break;
	case NET_EVENT_WIFI_AP_STA_DISCONNECTED:
		if (!wifi_phase_accepts_ap_client(wifi_phase_get()) ||
		    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_AP) {
			/* Stale AP event: never cancel a transfer of another
			 * session/mode. */
			break;
		}
		LOG_DBG("AP: client left");
		sta_connected = false;
		wifi_activity_touch();
		wifi_udp_rotate_ap_client();
		atomic_set(&sta_link_loss_xfer_gen, transfer_get_generation());
		atomic_set(&link_loss_rtc_cancel, 1);
		k_work_submit(&wifi_transfer_cancel_work);
		break;
	case NET_EVENT_WIFI_SCAN_RESULT: {
		const struct wifi_scan_result *r =
			(const struct wifi_scan_result *)cb->info;
		const char *want = config_get_wifi_sta_ssid();

		if (r == NULL) {
			break;
		}
		if (scan_list_want) {
			scan_list_add(r);
		}
		if (!scan_probe_on) {
			break;
		}
		scan_probe_cnt++;
		if (r->rssi > scan_probe_best_rssi) {
			scan_probe_best_rssi = r->rssi;
		}
		if (want[0] != '\0' && r->ssid_length == strlen(want) &&
		    memcmp(r->ssid, want, r->ssid_length) == 0) {
			if (!scan_probe_hit || r->rssi > scan_hit_rssi) {
				scan_probe_hit = true;
				scan_hit_rssi = r->rssi;
				scan_hit_band = r->band;
				scan_hit_ch = r->channel;
				scan_hit_sec = (uint8_t)r->security;
				scan_hit_mfp = (uint8_t)r->mfp;
			}
		}
		break;
	}
	case NET_EVENT_WIFI_SCAN_DONE: {
		const struct wifi_status *st = (const struct wifi_status *)cb->info;

		if (scan_probe_on) {
			scan_probe_status = st ? st->status : 0;
			scan_probe_done = true;
		}
		break;
	}
	default:
		break;
	}
}

static void wifi_sta_event_handler(struct net_mgmt_event_callback *cb,
				   uint64_t mgmt_event, struct net_if *iface)
{
	ARG_UNUSED(cb);

	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const struct wifi_status *status = (const struct wifi_status *)cb->info;
		int st = status ? status->status : -999;

		sta_assoc_status = st;
		if (st == 0) {
			LOG_WRN("STA associated");
			sta_link_up = true;
		} else {
			(void)0;
			sta_link_up = false;
		}
		sta_ev_conn++;
		sta_conn_ms = (int)(k_uptime_get() - sta_t_req);
		k_sem_give(&sta_connected_sem);
		break;
	}
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		LOG_WRN("STA disconnected");
		sta_ev_disc++;
		sta_link_up = false;
		k_sem_give(&sta_disconnected_sem);
		if (wifi_mode == CLIP_WIFI_MODE_STA &&
		    wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running) {
			/* The router dropped an active session: foreground
			 * reconnect with back-off (or hand over to udp_push). */
			wifi_sta_link_loss();
		}
		break;
	default:
		break;
	}
}

static void wifi_sta_ipv4_event_handler(struct net_mgmt_event_callback *cb,
					uint64_t mgmt_event, struct net_if *iface)
{
	ARG_UNUSED(mgmt_event);

	{
		const struct in_addr *addr = (const struct in_addr *)cb->info;
		enum wifi_phase phase = wifi_phase_get();

		if (wifi_mode != CLIP_WIFI_MODE_STA) {
			return;
		}
		if (addr == NULL || net_ipv4_is_ll_addr(addr)) {
			return;
		}
		{
			struct net_if *addr_iface = iface;
			struct net_if_addr *ifaddr =
				net_if_ipv4_addr_lookup(addr, &addr_iface);

			if (!ifaddr || ifaddr->addr_type != NET_ADDR_DHCP) {
				char ip[INET_ADDRSTRLEN];

				net_addr_ntop(AF_INET, addr, ip, sizeof(ip));
				LOG_WRN("STA IPv4 %s ignored (type %d, not a lease)",
					ip, ifaddr ? ifaddr->addr_type : -1);
				return;
			}
		}
		if (phase != WIFI_PHASE_STA_CONNECTING &&
		    phase != WIFI_PHASE_STA_DHCP &&
		    phase != WIFI_PHASE_STA_RECONNECTING &&
		    phase != WIFI_PHASE_STA_CONNECTED) {
			return;
		}
		net_addr_ntop(AF_INET, addr, sta_ip, sizeof(sta_ip));
		LOG_WRN("STA IPv4: %s", sta_ip);
		sta_ev_addr++;
		ap_running = true;
		ap_run_mark = 1;
		wifi_activity_touch();
		k_sem_give(&sta_addr_sem);
	}
}

static void wifi_ready_callback(bool ready)
{
	wifi_ready = ready;
	if (ready) {
		k_sem_give(&wifi_ready_sem);
	}
}

int wifi_init(void)
{
	struct net_if *iface;
	wifi_ready_callback_t cb;
	int ret;

	generate_ap_ssid();
	wifi_update_hostname();
	wifi_gen_init(&wifi_gens);
	wifi_done_init(&wifi_done);

	iface = net_if_get_first_wifi();
	if (iface) {
		wifi_set_deterministic_mac(iface);
	}

	net_mgmt_init_event_callback(&wifi_mgmt_cb, wifi_mgmt_event_handler,
				     WIFI_AP_MGMT_EVENTS);
	net_mgmt_add_event_callback(&wifi_mgmt_cb);

	net_mgmt_init_event_callback(&wifi_sta_mgmt_cb, wifi_sta_event_handler,
				     WIFI_STA_MGMT_EVENTS);
	net_mgmt_add_event_callback(&wifi_sta_mgmt_cb);
	net_mgmt_init_event_callback(&wifi_sta_ipv4_cb, wifi_sta_ipv4_event_handler,
				     WIFI_STA_IPV4_EVENTS);
	net_mgmt_add_event_callback(&wifi_sta_ipv4_cb);

	if (iface) {
		cb.wifi_ready_cb = wifi_ready_callback;
		ret = register_wifi_ready_callback(cb, iface);
		if (ret) {
			LOG_WRN("wifi_ready cb reg failed %d", ret);
		}
	}

	udp_push_init();
	return 0;
}

static int wifi_set_reg_domain(struct net_if *iface)
{
	struct wifi_reg_domain regd = {0};
	int ret;

	regd.oper = WIFI_MGMT_SET;
	strncpy(regd.country_code, config_get_wifi_reg_domain(), WIFI_COUNTRY_CODE_LEN);

	ret = net_mgmt(NET_REQUEST_WIFI_REG_DOMAIN, iface, &regd, sizeof(regd));
	if (ret) {
		LOG_WRN("set reg domain: %d", ret);
	}
	return ret;
}

static int wifi_enable_ap(struct net_if *iface, uint32_t req_gen);
static int wifi_rpu_cold_boot(struct net_if *iface, uint32_t req_gen);

/* Drive the nRF7002 BUCKEN and IOVDD control pins low again after admin-down. */
static void wifi_rpu_park_pins(void)
{
	int ret = nrf_wifi_gpio_config_early();

	if (ret) {
		LOG_WRN("RPU pin park failed: %d", ret);
	}
}

/* net_if_up + wait for the driver's ready callback, tracking the RPU guard
 * flag: set only when the interface is admin-up and the RPU reported ready. */
static int wifi_iface_up(struct net_if *iface, uint32_t req_gen)
{
	bool was_down;
	int ret;

	if (!iface) {
		return -ENODEV;
	}
	was_down = !net_if_is_admin_up(iface);
	if (was_down) {
		wifi_ready = false;
		k_sem_reset(&wifi_ready_sem);
		ret = net_if_up(iface);
		if (ret) {
			(void)0;
			(void)0;
			wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
				      wifi_rpu_active_after_ensure_up(false,
					net_if_is_admin_up(iface)));
			return ret;
		}
	}
	wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
		      wifi_rpu_active_after_ensure_up(was_down,
				net_if_is_admin_up(iface)));
	if (!wifi_ready) {
		int64_t deadline = k_uptime_get() + WIFI_IFACE_READY_WAIT_MS;

		while (!wifi_ready) {
			int64_t left;
			int wait_ms;
			bool canceled = false;

			if (req_gen != 0U) {
				k_mutex_lock(&wifi_op_mu, K_FOREVER);
				canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
				k_mutex_unlock(&wifi_op_mu);
			}
			if (canceled) {
				return -ECANCELED;
			}
			left = deadline - k_uptime_get();
			if (left <= 0) {
				(void)0;
				(void)0;
				rpu_state_suspect = true;
				(void)net_if_down(iface);
				if (!net_if_is_admin_up(iface)) {
					wifi_rpu_park_pins();
				}
				wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
					      wifi_rpu_active_after_teardown(
						      wifi_rpu_active(),
						      net_if_is_admin_up(iface)));
				return -ETIMEDOUT;
			}
			wait_ms = left > 250 ? 250 : (int)left;
			(void)k_sem_take(&wifi_ready_sem, K_MSEC(wait_ms));
		}
	}
	return 0;
}

/* Cold-boot the RPU: confirmed admin-down + park (clears RPU_ACTIVE), settle
 * delay, then up + ready (re-sets RPU_ACTIVE). F1: the flag flips only on
 * confirmed transitions so coex never runs against a removed RPU context. */
static int wifi_rpu_cold_boot(struct net_if *iface, uint32_t req_gen)
{
	int64_t t0 = k_uptime_get();
	bool up_ok;
	bool ready_ok = false;
	int ret;

	LOG_WRN("RPU cold boot (state suspect)");
	wifi_ready = false;
	k_sem_reset(&wifi_ready_sem);

	if (net_if_is_admin_up(iface)) {
		ret = net_if_down(iface);
		if (ret) {
			LOG_WRN("RPU cold boot: net_if_down %d", ret);
		}
	}
	if (!net_if_is_admin_up(iface)) {
		wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
			      wifi_rpu_active_after_teardown(wifi_rpu_active(),
							     false));
		wifi_rpu_park_pins();
	} else {
		/* Unconfirmed down: leave RPU_ACTIVE as-is (conservative guard). */
		LOG_WRN("RPU cold boot: admin-down unconfirmed; keeping RPU guard");
	}

	k_sleep(K_MSEC(2000));
	if (req_gen != 0U) {
		bool canceled;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			return -ECANCELED;
		}
	}

	ret = net_if_up(iface);
	up_ok = (ret == 0);
	if (up_ok) {
		if (!wifi_ready) {
			ret = k_sem_take(&wifi_ready_sem,
					 K_MSEC(WIFI_IFACE_READY_WAIT_MS));
			ready_ok = (ret == 0);
		} else {
			ready_ok = true;
		}
	}
	wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
		      wifi_rpu_cold_boot_ready(up_ok, ready_ok));
	if (!ready_ok) {
		(void)0;
		if (up_ok) {
			(void)net_if_down(iface);
			if (!net_if_is_admin_up(iface)) {
				wifi_rpu_park_pins();
			}
			wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
				      wifi_rpu_active_after_teardown(
					      wifi_rpu_active(),
					      net_if_is_admin_up(iface)));
		}
		return -ETIMEDOUT;
	}
	rpu_state_suspect = false;
	(void)0;
	return 0;
}

/* net_if_down + pin park; the only way the RPU is powered down outside the
 * full teardown. Keeps the F1 RPU guard in step with the interface. */
static void wifi_power_down_iface(struct net_if *iface)
{
	if (!iface) {
		return;
	}
	wifi_ready = false;
	k_sem_reset(&wifi_ready_sem);
	if (net_if_is_admin_up(iface)) {
		int rc = net_if_down(iface);

		if (rc) {
			LOG_WRN("net_if_down failed: %d", rc);
		}
	}
	if (!net_if_is_admin_up(iface)) {
		wifi_rpu_park_pins();
	}
	wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
		      wifi_rpu_active_after_teardown(wifi_rpu_active(),
						     net_if_is_admin_up(iface)));
}

static int wifi_enable_ap(struct net_if *iface, uint32_t req_gen)
{
	struct wifi_connect_req_params req;
	uint8_t channel = config_get_wifi_channel();
	bool is_5ghz = (channel >= 36);
	int ret;

	memset(&req, 0, sizeof(req));
	req.ssid = (const uint8_t *)ap_ssid;
	req.ssid_length = strlen(ap_ssid);
	req.psk = (const uint8_t *)config_get_wifi_password();
	req.psk_length = strlen(config_get_wifi_password());
	if (req.psk_length == 0U) {
		/* Never bring up an AP without a usable per-device password. */
		LOG_ERR("AP password unavailable");
		return -EINVAL;
	}
	req.channel = channel;
	req.security = WIFI_SECURITY_TYPE_PSK;
	req.mfp = WIFI_MFP_OPTIONAL;
	req.band = is_5ghz ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;

	for (int attempt = 0; attempt <= WIFI_AP_ENABLE_RETRIES; attempt++) {
		int64_t t0 = k_uptime_get();
		int64_t deadline;

		if (req_gen != 0U) {
			bool canceled;

			k_mutex_lock(&wifi_op_mu, K_FOREVER);
			canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
			k_mutex_unlock(&wifi_op_mu);
			if (canceled) {
				return -ECANCELED;
			}
		}
		k_sem_reset(&ap_enabled_sem);
		ret = net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface, &req, sizeof(req));
		if (ret) {
			(void)0;
			(void)0;
			continue;
		}
		atomic_set(&ap_proto_active, 1);

		deadline = k_uptime_get() + WIFI_AP_ENABLE_RESULT_WAIT_MS;
		ret = -ETIMEDOUT;
		while (k_uptime_get() < deadline) {
			int wait_ms = (int)MIN(deadline - k_uptime_get(),
					       WIFI_STARVE_EVENT_POLL_MS);

			if (k_sem_take(&ap_enabled_sem,
				       K_MSEC(wait_ms > 0 ? wait_ms : 1)) == 0) {
				/* Result arrived: success sets ap_running. */
				if (ap_running) {
					ret = 0;
					break;
				}
				ret = -EIO;
				break;
			}
			if (ap_running) {
				ret = 0;
				break;
			}
		}
		if (ret == 0) {
			LOG_WRN("AP enabled (attempt %d, %d ms)",
				attempt, (int)(k_uptime_get() - t0));
			(void)0;
			return 0;
		}
		if (ret != -ETIMEDOUT && ret != 0) {
			(void)0;
			(void)0;
			continue;
		}
		/* Timeout: a result may still land late; poll the outcome before
		 * declaring the attempt dead. */
		for (int i = 0; i < 24 && !ap_running; i++) {
			k_sleep(K_MSEC(250));
		}
		if (ap_running) {
			LOG_WRN("AP enable late success (attempt %d)", attempt);
			(void)0;
			return 0;
		}
		LOG_WRN("AP enable timeout (attempt %d, %d ms)",
			attempt, (int)(k_uptime_get() - t0));
		(void)0;
		rpu_state_suspect = true;
		if (attempt < WIFI_AP_ENABLE_RETRIES) {
			(void)wifi_rpu_cold_boot(iface, req_gen);
			wifi_set_reg_domain(iface);
		}
	}
	if (ap_running) {
		return 0;
	}
	return -ETIMEDOUT;
}

/* 802.11 power save for the STA session (0 = off). */
static unsigned int sta_ps_timeout_ms = CONFIG_CLIP_STA_PS_TIMEOUT_MS;

static void wifi_sta_power_save(struct net_if *iface, bool enable)
{
	struct wifi_ps_params ps = {0};

	ps.enabled = enable ? WIFI_PS_ENABLED : WIFI_PS_DISABLED;
	ps.type = WIFI_PS_PARAM_STATE;
	if (net_mgmt(NET_REQUEST_WIFI_PS, iface, &ps, sizeof(ps)) != 0) {
		LOG_WRN("STA power save %s failed", enable ? "on" : "off");
		(void)0;
		return;
	}
	if (enable && sta_ps_timeout_ms > 0) {
		ps.type = WIFI_PS_PARAM_TIMEOUT;
		ps.timeout_ms = sta_ps_timeout_ms;
		if (net_mgmt(NET_REQUEST_WIFI_PS, iface, &ps, sizeof(ps)) != 0) {
			LOG_WRN("STA power save timeout %u failed", sta_ps_timeout_ms);
		}
	}
}

unsigned int wifi_sta_ps_config(unsigned int set_ms)
{
	if (set_ms != (unsigned int)-1) {
		sta_ps_timeout_ms = set_ms;
	}
	return sta_ps_timeout_ms;
}

int wifi_sta_apply_ps(void)
{
	struct net_if *iface;

	if (!wifi_is_operational() ||
	    wifi_get_mode() != WIFI_RADIO_MODE_STA) {
		return 0;
	}
	iface = net_if_get_first_wifi();
	if (!iface) {
		return -ENODEV;
	}
	wifi_sta_power_save(iface, sta_ps_timeout_ms > 0U);
	return 0;
}

#ifdef CONFIG_NRF70_SR_COEX
static void wifi_sta_coex_follow(struct net_if *iface)
{
	struct wifi_iface_status st = {0};
	bool is_5ghz = false;

	if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) == 0) {
		is_5ghz = (st.band == WIFI_FREQ_BAND_5_GHZ);
	}
	wifi_coex_configure(iface, is_5ghz);
}
#else
static void wifi_sta_coex_follow(struct net_if *iface)
{
	ARG_UNUSED(iface);
}
#endif

static bool wifi_supp_completed(struct net_if *iface)
{
	struct wifi_iface_status st = {0};

	return net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) == 0 &&
	       st.state == WIFI_STATE_COMPLETED;
}

static int wifi_sta_dhcp_wait(struct net_if *iface, const char *ssid,
			      size_t ssid_len, uint32_t req_gen,
			      struct wifi_iface_status *st_out, bool *st_valid_out)
{
	int64_t deadline;
	bool leased = false;
	int ret = WIFI_STA_ERR_DHCP_TIMEOUT;

	*st_valid_out = false;
	net_dhcpv4_stop(iface);
	if (!wifi_ipv4_release_all(iface)) {
		return -EIO;
	}
	if (req_gen != 0U) {
		bool canceled;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			return WIFI_STA_ERR_ABORTED;
		}
	}
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (req_gen != 0U && wifi_gen_is_canceled(&wifi_gens, req_gen)) {
		k_mutex_unlock(&wifi_op_mu);
		return WIFI_STA_ERR_ABORTED;
	}
	atomic_set(&wifi_phase, WIFI_PHASE_STA_DHCP);
	atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_STA);
	k_mutex_unlock(&wifi_op_mu);

	sta_ip[0] = '\0';
	k_sem_reset(&sta_addr_sem);
	wifi_update_hostname();
	net_dhcpv4_start(iface);
	deadline = k_uptime_get() +
		   (int64_t)CONFIG_CLIP_WIFI_STA_DHCP_TIMEOUT_S * MSEC_PER_SEC;

	while (k_uptime_get() < deadline) {
		int64_t left;
		int wait_ms;
		struct wifi_iface_status st;

		if (req_gen != 0U) {
			bool canceled;

			k_mutex_lock(&wifi_op_mu, K_FOREVER);
			canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
			k_mutex_unlock(&wifi_op_mu);
			if (canceled) {
				ret = WIFI_STA_ERR_ABORTED;
				break;
			}
		}
		if (sta_lease_get(iface, sta_ip, sizeof(sta_ip))) {
			leased = true;
			break;
		}
		left = deadline - k_uptime_get();
		if (left <= 0) {
			break;
		}
		wait_ms = left > 500 ? 500 : (int)left;
		if (k_sem_take(&sta_addr_sem, K_MSEC(wait_ms)) == 0 &&
		    sta_ip[0] != '\0') {
			leased = true;
			break;
		}
		(void)st;
	}
	if (!leased) {
		if (ret != WIFI_STA_ERR_ABORTED) {
			LOG_WRN("STA DHCP timeout");
			(void)0;
			ret = WIFI_STA_ERR_DHCP_TIMEOUT;
		}
		net_dhcpv4_stop(iface);
		(void)wifi_ipv4_release_all(iface);
		return ret;
	}
	if (req_gen != 0U) {
		bool canceled;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			net_dhcpv4_stop(iface);
			(void)wifi_ipv4_release_all(iface);
			return WIFI_STA_ERR_ABORTED;
		}
	}
	if (wifi_sta_probe_link(iface, ssid, ssid_len, NULL) == WIFI_STA_LINK_OK) {
		struct wifi_iface_status st;

		if (wifi_iface_status_get(iface, &st)) {
			*st_out = st;
			*st_valid_out = true;
		}
	}
	return 0;
}

static bool wifi_psk_is_64hex(const char *psk, size_t len)
{
	if (psk == NULL || len != 64U) {
		return false;
	}
	for (size_t i = 0; i < len; i++) {
		char c = psk[i];

		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
		      (c >= 'A' && c <= 'F'))) {
			return false;
		}
	}
	return true;
}

static int wifi_sta_connect(struct net_if *iface, uint32_t req_gen,
			    bool reconnecting)
{
	char ssid[33];
	char psk[65];
	size_t ssid_len;
	size_t psk_len;
	uint8_t attempt_cap;
	int last_err = WIFI_STA_ERR_CONNECT_FAILED;
	bool associated = false;
	struct wifi_iface_status ifstat;
	bool st_valid = false;

	sta_connect_calls++;

	memset(ssid, 0, sizeof(ssid));
	memset(psk, 0, sizeof(psk));
	strncpy(ssid, config_get_wifi_sta_ssid(), sizeof(ssid) - 1);
	strncpy(psk, config_get_wifi_sta_psk(), sizeof(psk) - 1);
	ssid_len = strlen(ssid);
	psk_len = strlen(psk);
	if (ssid_len == 0U) {
		(void)0;
		secure_zero(psk, sizeof(psk));
		return WIFI_STA_ERR_NOT_CONFIGURED;
	}
	/* NCS supp_api.c formats the key as `set_network N psk "%s"` (quoted);
	 * wpa_config_parse_psk rejects a quoted 64-char value (ASCII passphrase
	 * must be 8..63), so the hardware path cannot join with a raw 64-hex
	 * PSK. Reject clearly instead of failing later without a reason. */
	if (wifi_psk_is_64hex(psk, psk_len)) {
		(void)0;
		(void)0;
		secure_zero(psk, sizeof(psk));
		secure_zero(ssid, sizeof(ssid));
		return WIFI_STA_ERR_PSK_UNSUPPORTED;
	}

	attempt_cap = wifi_sta_associate_attempt_cap(reconnecting);
	for (uint8_t attempt = 0; attempt < attempt_cap; attempt++) {
		struct wifi_connect_req_params req;
		int64_t deadline;
		enum wifi_sta_conn_class cls = WIFI_STA_CONN_FAIL;
		int ret;
		bool got_result = false;
		bool canceled;

		if (req_gen != 0U) {
			k_mutex_lock(&wifi_op_mu, K_FOREVER);
			canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
			k_mutex_unlock(&wifi_op_mu);
			if (canceled) {
				secure_zero(psk, sizeof(psk));
				secure_zero(ssid, sizeof(ssid));
				return WIFI_STA_ERR_ABORTED;
			}
		}
		/* Drain queued events from an older attempt before starting. */
		if (!wifi_mgmt_barrier_sync()) {
			last_err = WIFI_STA_ERR_CONNECT_FAILED;
			break;
		}
		k_sem_reset(&sta_connected_sem);
		k_sem_reset(&sta_disconnected_sem);
		sta_link_up = false;
		sta_ip[0] = '\0';
		sta_assoc_status = -1;

		memset(&req, 0, sizeof(req));
		req.ssid = (const uint8_t *)ssid;
		req.ssid_length = (uint8_t)ssid_len;
		if (psk_len > 0U) {
			req.psk = (const uint8_t *)psk;
			req.psk_length = (uint8_t)psk_len;
			req.security = WIFI_SECURITY_TYPE_PSK;
			req.mfp = WIFI_MFP_OPTIONAL;
		} else {
			req.psk = NULL;
			req.psk_length = 0;
			req.security = WIFI_SECURITY_TYPE_NONE;
			req.mfp = WIFI_MFP_DISABLE;
		}
		req.channel = WIFI_CHANNEL_ANY;
		req.band = WIFI_FREQ_BAND_UNKNOWN;
		req.timeout = CONFIG_CLIP_WIFI_STA_CONNECT_TIMEOUT_S;

		sta_t_req = k_uptime_get();
		ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &req, sizeof(req));
		memset(&req, 0, sizeof(req));
		if (ret) {
			(void)0;
			(void)0;
			cls = WIFI_STA_CONN_FAIL;
			goto attempt_done;
		}
		atomic_set(&sta_proto_active, 1);
		LOG_WRN("STA connecting to \"%s\" (try %u)", ssid, attempt);

		deadline = sta_t_req +
			   (int64_t)wifi_sta_assoc_deadline_ms(
				   CONFIG_CLIP_WIFI_STA_CONNECT_TIMEOUT_S);
		while (k_uptime_get() < deadline) {
			int64_t left = deadline - k_uptime_get();
			int wait_ms = left > 500 ? 500 : (left > 0 ? (int)left : 1);

			if (req_gen != 0U) {
				k_mutex_lock(&wifi_op_mu, K_FOREVER);
				canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
				k_mutex_unlock(&wifi_op_mu);
				if (canceled) {
					secure_zero(psk, sizeof(psk));
					secure_zero(ssid, sizeof(ssid));
					return WIFI_STA_ERR_ABORTED;
				}
			}
			if (k_sem_take(&sta_connected_sem, K_MSEC(wait_ms)) == 0) {
				if (wifi_req_canceled(req_gen)) {
					secure_zero(psk, sizeof(psk));
					secure_zero(ssid, sizeof(ssid));
					return WIFI_STA_ERR_ABORTED;
				}
				got_result = true;
				if (sta_link_up) {
					associated = true;
				} else {
					cls = wifi_sta_classify_connect_status(
						sta_assoc_status);
				}
				break;
			}
			if (wifi_supp_completed(iface)) {
				associated = true;
				sta_link_up = true;
				LOG_WRN("STA completed without a result event");
				break;
			}
		}
		if (!associated && !got_result) {
			cls = WIFI_STA_CONN_TIMEOUT;
		}
		if (associated) {
			if (wifi_sta_probe_link(iface, ssid, ssid_len,
						&ifstat) == WIFI_STA_LINK_OK) {
				st_valid = true;
			}
			break;
		}

attempt_done:
		{
			bool retryable = wifi_sta_conn_class_is_retryable(cls);

			switch (cls) {
			case WIFI_STA_CONN_AUTH_FAIL:
				last_err = WIFI_STA_ERR_AUTH;
				(void)0;
				break;
			case WIFI_STA_CONN_AP_NOT_FOUND:
				last_err = WIFI_STA_ERR_CONNECT_FAILED;
				(void)0;
				break;
			case WIFI_STA_CONN_TIMEOUT:
				last_err = WIFI_STA_ERR_CONNECT_TIMEOUT;
				(void)0;
				break;
			default:
				last_err = WIFI_STA_ERR_CONNECT_FAILED;
				(void)0;
				break;
			}
			if (!wifi_sta_connect_retry_allowed((uint8_t)(attempt + 1U),
							    retryable)) {
				break;
			}
			/* Retry: confirm the failed attempt is torn down first. */
			if (atomic_get(&sta_proto_active) != 0) {
				if (wifi_sta_disconnect_confirmed(iface) != 0) {
					last_err = WIFI_STA_ERR_CONNECT_FAILED;
					break;
				}
			}
			net_dhcpv4_stop(iface);
			if (!wifi_ipv4_release_all(iface)) {
				last_err = WIFI_STA_ERR_CONNECT_FAILED;
				break;
			}
		}
	}

	if (!associated) {
		secure_zero(psk, sizeof(psk));
		secure_zero(ssid, sizeof(ssid));
		return last_err;
	}

	{
		int ret = wifi_sta_dhcp_wait(iface, ssid, ssid_len, req_gen,
					     &ifstat, &st_valid);

		if (ret != 0) {
			secure_zero(psk, sizeof(psk));
			secure_zero(ssid, sizeof(ssid));
			return ret;
		}
	}
	wifi_sta_coex_follow(iface);
	if (st_valid) {
	}
	wifi_sta_power_save(iface, sta_ps_timeout_ms > 0U);
	(void)0;
	(void)0;
	secure_zero(psk, sizeof(psk));
	secure_zero(ssid, sizeof(ssid));
	return 0;
}/* ---- AP DHCP server + static IPv4 helpers ---- */
static int wifi_start_dhcp_server(struct net_if *iface)
{
	struct in_addr pool_start;
	int ret;

	net_addr_pton(AF_INET, WIFI_AP_IP_ADDR, &pool_start);
	pool_start.s_addr = htonl(ntohl(pool_start.s_addr) + 1);

	ret = net_dhcpv4_server_start(iface, &pool_start);
	if (ret && ret != -EALREADY) {
		LOG_WRN("DHCP server start failed: %d", ret);
	}
	return ret;
}

static int wifi_ap_configure_ipv4(struct net_if *iface)
{
	struct in_addr addr, netmask, gw;
	struct net_if_addr *ifaddr;
	struct net_if *found_if = NULL;

	net_addr_pton(AF_INET, WIFI_AP_IP_ADDR, &addr);
	net_addr_pton(AF_INET, WIFI_AP_IP_NETMASK, &netmask);
	net_addr_pton(AF_INET, WIFI_AP_IP_GW, &gw);
	ifaddr = net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr && !net_if_ipv4_addr_lookup(&addr, &found_if)) {
		LOG_WRN("Failed to set AP IP address");
		return -EIO;
	}
	if (!net_if_ipv4_set_netmask_by_addr(iface, &addr, &netmask)) {
		LOG_WRN("Failed to set AP netmask");
		return -EIO;
	}
	net_if_ipv4_set_gw(iface, &gw);
	return 0;
}

static bool wifi_req_canceled(uint32_t req_gen)
{
	bool canceled;

	if (req_gen == 0U) {
		return false;
	}
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
	k_mutex_unlock(&wifi_op_mu);
	return canceled;
}

/* ---- Bring-up / teardown (runs on the WiFi worker thread) ---- */
static int wifi_on(uint32_t req_gen, uint32_t auto_gen)
{
	struct net_if *iface;
	int ret;
	bool sta = (wifi_mode == CLIP_WIFI_MODE_STA);

	wifi_on_calls++;

	if (sta) {
		if (wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running &&
		    atomic_get(&wifi_mode_atomic) == WIFI_RADIO_MODE_STA) {
			/* Idempotent re-issue on an already-connected STA session:
			 * keep the session and its token (AT+WSTA=on re-fetch). */
			return 0;
		}
		ap_running = false;
		ap_run_mark = 3;
		if (config_get_wifi_sta_ssid()[0] == '\0') {
			(void)0;
			return WIFI_STA_ERR_NOT_CONFIGURED;
		}
	} else if (ap_running) {
		return 0;
	}

	iface = net_if_get_first_wifi();
	if (!iface) {
		(void)0;
		(void)0;
		return -ENODEV;
	}

	/* Single VIF: any leftover session/interface state from the other mode
	 * is torn down (confirmed) before this one powers up. */
	if (wifi_phase_get() != WIFI_PHASE_OFF || ap_running ||
	    net_if_is_admin_up(iface)) {
		ret = wifi_teardown_all(iface, false, false);
		if (ret) {
			ap_running = false;
			ap_run_mark = 4;
			ble_set_wifi_busy(false);
			return ret;
		}
	}
	int64_t t_start = k_uptime_get();
	ble_set_wifi_busy(true);

	if (rpu_state_suspect) {
		ret = wifi_rpu_cold_boot(iface, req_gen);
		if (ret == -ECANCELED) {
			goto canceled;
		}
		if (ret) {
			(void)0;
			(void)0;
			ap_running = false;
			ap_run_mark = 4;
			ble_set_wifi_busy(false);
			return ret;
		}
	} else if (!net_if_is_admin_up(iface)) {
		ret = wifi_iface_up(iface, req_gen);
		if (ret == -ECANCELED) {
			goto canceled;
		}
		if (ret) {
			LOG_WRN("RPU did not come up (%d), retrying with a cold boot", ret);
			(void)0;
			rpu_state_suspect = true;
			ret = wifi_rpu_cold_boot(iface, req_gen);
			if (ret == -ECANCELED) {
				goto canceled;
			}
			if (ret) {
				(void)0;
				ap_running = false;
				ap_run_mark = 4;
				ble_set_wifi_busy(false);
				return ret;
			}
		}
	}
	LOG_WRN("wifi_on: iface ready in %d ms (rpu_suspect=%d)",
		(int)(k_uptime_get() - t_start), rpu_state_suspect);
	wifi_set_reg_domain(iface);

	if (sta) {
		bool canceled;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = (req_gen != 0U &&
			    wifi_gen_is_canceled(&wifi_gens, req_gen));
		if (!canceled) {
			sta_reconnect_wanted = false;
			atomic_set(&sta_proto_active, 0);
			atomic_set(&sta_reconnect_attempt, 0);
			atomic_set(&wifi_phase, WIFI_PHASE_STA_CONNECTING);
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_STA);
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			goto canceled;
		}
		if (!wifi_sta_token_generate()) {
			(void)0;
			wifi_sta_token_clear();
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return WIFI_STA_ERR_CONNECT_FAILED;
		}
#ifdef CONFIG_NRF70_SR_COEX
		wifi_coex_configure(iface, false);
#endif
		ret = wifi_sta_connect(iface, req_gen, false);
		if (ret) {
			LOG_WRN("wifi_on: STA failed (%s) rc=%d", "", ret);
			(void)wifi_teardown_all(iface, false, false);
			ap_running = false;
			ap_run_mark = 4;
			ble_set_wifi_busy(false);
			wifi_sta_token_clear();
			return ret;
		}
		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = (req_gen != 0U &&
			    wifi_gen_is_canceled(&wifi_gens, req_gen));
		if (!canceled) {
			ap_running = true;
			ap_run_mark = 1;
			atomic_set(&wifi_phase, WIFI_PHASE_STA_CONNECTED);
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_STA);
			atomic_inc(&sta_session_gen);
			wifi_session_bump();
			atomic_set(&sta_last_activity_ms,
				   (atomic_val_t)k_uptime_get_32());
			atomic_inc(&sta_activity_seq);
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return -ECANCELED;
		}
		{
			struct wifi_iface_status st;
			bool st_valid = wifi_iface_status_get(iface, &st);


		}
		/* Commit the unattended-window source/session binding BEFORE the
		 * UDP server opens receive. An auto-started session whose
		 * reservation disappeared must NOT open UDP without the window's
		 * source filter and 90 s timeout: tear it down instead. */
		if (auto_gen != 0U) {
			if (!udp_push_window_start_gen(auto_gen)) {
				/* Only this request's reservation gen is aborted; a
				 * newer reservation must survive. */
				udp_push_window_abort_gen(auto_gen);
				wifi_sta_token_clear();
				(void)wifi_teardown_all(iface, false, false);
				ble_set_wifi_busy(false);
				return -ECANCELED;
			}
		} else if (!udp_push_window_owned()) {
			/* Interactive session: no auto window may linger. */
			udp_push_window_abort();
		}
		ret = wifi_udp_start(true);
		if (ret) {
			(void)0;
			wifi_sta_token_clear();
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return ret;
		}
		if (req_gen != 0U && wifi_req_canceled(req_gen)) {
			/* Canceled while the session was being published / UDP was
			 * starting: tear down, never leave a zombie online. */
			wifi_sta_token_clear();
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return -ECANCELED;
		}
	} else {
		bool canceled;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = (req_gen != 0U &&
			    wifi_gen_is_canceled(&wifi_gens, req_gen));
		if (!canceled) {
			ap_running = false;
			atomic_set(&ap_proto_active, 0);
			atomic_set(&wifi_phase, WIFI_PHASE_AP_STARTING);
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_AP);
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			goto canceled;
		}
		ret = wifi_enable_ap(iface, req_gen);
		if (ret) {
			LOG_WRN("AP fail");
			(void)wifi_teardown_all(iface, false, false);
			ap_running = false;
			ap_run_mark = 4;
			ble_set_wifi_busy(false);
			return ret;
		}
		atomic_set(&ap_proto_active, 1);
		if (req_gen != 0U && wifi_req_canceled(req_gen)) {
			goto canceled;
		}
#ifdef CONFIG_NRF70_SR_COEX
		wifi_coex_configure(iface, config_get_wifi_channel() >= 36);
#endif
		ret = wifi_ap_configure_ipv4(iface);
		if (ret) {
			LOG_WRN("AP IPv4 config failed: %d", ret);
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return ret;
		}
		ret = wifi_start_dhcp_server(iface);
		if (ret && ret != -EALREADY) {
			LOG_WRN("DHCP server start failed: %d", ret);
		}
		ret = wifi_udp_start(false);
		if (ret) {
			(void)0;
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return ret;
		}
		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = (req_gen != 0U &&
			    wifi_gen_is_canceled(&wifi_gens, req_gen));
		if (!canceled) {
			ap_running = true;
			atomic_set(&wifi_phase, WIFI_PHASE_AP_RUNNING);
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_AP);
			wifi_session_bump();
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			goto canceled;
		}
	}

	wifi_activity_touch();
	LOG_DBG("WiFi up (%s): %s:%d",
		wifi_mode == CLIP_WIFI_MODE_STA ? "sta" : "ap",
		wifi_mode == CLIP_WIFI_MODE_STA ? sta_ip : WIFI_AP_IP_ADDR,
		WIFI_AP_UDP_PORT);
	udp_push_announce(true);
	ble_notify_event("wifi", "on");
	display_notify_wifi(true);
	return 0;

canceled:
	(void)wifi_teardown_all(iface, false, false);
	ble_set_wifi_busy(false);
	return -ECANCELED;
}

static int wifi_teardown_all(struct net_if *iface, bool emit_notify,
			     bool from_recovery)
{
	enum wifi_phase phase = wifi_phase_get();
	enum wifi_radio_mode mode =
		(enum wifi_radio_mode)atomic_get(&wifi_mode_atomic);
	bool was_ap = wifi_phase_is_ap(phase) || mode == WIFI_RADIO_MODE_AP;
	bool was_sta = wifi_phase_is_sta(phase) || mode == WIFI_RADIO_MODE_STA;
	bool recovering = (phase == WIFI_PHASE_RECOVERY) ||
			  wifi_flag(WIFI_FLAG_RECOVERY);
	bool active = (phase != WIFI_PHASE_OFF) || ap_running ||
		      atomic_get(&ap_proto_active) != 0 ||
		      atomic_get(&sta_proto_active) != 0 ||
		      net_if_is_admin_up(iface) || wifi_flag(WIFI_FLAG_RECOVERY);
	bool udp_ok = true;
	bool xfer_ok = true;
	bool dhcp_ok = true;
	bool ipv4_ok = true;
	bool disconnect_ok = true;
	bool down_ok = true;
	int err = 0;

	if (!iface) {
		return -ENODEV;
	}
	if (!active) {
		cancel_wifi_timeout();
		return 0;
	}

	cancel_wifi_timeout();
	k_work_cancel_delayable(&sta_reconnect_work);
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	sta_reconnect_wanted = false;
	atomic_set(&sta_link_loss_xfer_gen, 0);
	if (!recovering) {
		if (was_ap) {
			atomic_set(&wifi_phase, WIFI_PHASE_AP_STOPPING);
		} else if (was_sta) {
			atomic_set(&wifi_phase, WIFI_PHASE_STA_STOPPING);
		}
	}
	ap_running = false;
	sta_connected = false;
	sta_link_up = false;
	k_mutex_unlock(&wifi_op_mu);

	wifi_sta_token_clear();

	/* Tell the sync server we are leaving, then stop the UDP server. */
	udp_push_announce(false);
	udp_push_window_abort();
	wifi_udp_block();
	transfer_acquire_hold(TRANSFER_HOLD_WIFI_TEARDOWN);

	xfer_ok = false;
	for (int i = 0; i < 200; i++) {
		if (transfer_is_active()) {
			(void)transfer_cancel();
		}
		if (!transfer_is_busy()) {
			xfer_ok = true;
			break;
		}
		k_sleep(K_MSEC(10));
	}
	if (!xfer_ok) {
		(void)0;
		err = -EBUSY;
	}

	{
		int u = wifi_udp_stop();

		if (u) {
			(void)0;
			udp_ok = false;
			err = err ? err : u;
		}
	}

	net_dhcpv4_stop(iface);
	if (iface->config.dhcpv4.state != NET_DHCPV4_DISABLED) {
		(void)0;
		dhcp_ok = false;
		err = err ? err : -EIO;
	}
	if (was_ap || phase == WIFI_PHASE_AP_STOPPING ||
	    atomic_get(&ap_proto_active) != 0) {
		int s = net_dhcpv4_server_stop(iface);

		if (s && s != -ENOENT && s != -EALREADY) {
			LOG_WRN("DHCP server stop: %d", s);
			dhcp_ok = false;
			err = err ? err : s;
		}
	}
	if (was_ap || phase == WIFI_PHASE_AP_STOPPING ||
	    atomic_get(&ap_proto_active) != 0) {
		int d = wifi_ap_disable_confirmed(iface);

		if (d) {
			disconnect_ok = false;
			err = err ? err : d;
		}
	}
	if (was_sta || phase == WIFI_PHASE_STA_STOPPING ||
	    atomic_get(&sta_proto_active) != 0) {
		int d = wifi_sta_disconnect_confirmed(iface);

		if (d) {
			disconnect_ok = false;
			err = err ? err : d;
		}
	}

	ipv4_ok = wifi_ipv4_release_all(iface);
	if (!ipv4_ok) {
		(void)0;
		err = err ? err : -EIO;
	}

	wifi_ready = false;
	k_sem_reset(&wifi_ready_sem);

#ifdef CONFIG_NRF70_SR_COEX
	/* F1: reset coex only while the RPU is still alive. A recovery pass
	 * after an incomplete first teardown may run with the interface already
	 * admin-down (RPU context removed); issuing coex then crashes. */
	if (wifi_coex_op_allowed(wifi_rpu_active(),
				 net_if_is_admin_up(iface))) {
		int cr = nrf_wifi_coex_hw_reset();

		if (cr) {
			LOG_WRN("Coex HW reset failed: %d", cr);
		}
	} else {
		LOG_DBG("Coex HW reset skipped: RPU not active");
	}
#endif

	if (!disconnect_ok) {
		/* Protocol stop unconfirmed: keep the interface up so recovery can
		 * positively query/disable instead of treating admin-down as proof. */
		down_ok = !net_if_is_admin_up(iface);
	} else if (net_if_is_admin_up(iface)) {
		int d = 0;

		for (int i = 0; i < WIFI_TEARDOWN_DOWN_RETRIES; i++) {
			d = net_if_down(iface);
			if (!d || d == -EALREADY) {
				break;
			}
			LOG_WRN("net_if_down failed: %d", d);
			k_sleep(K_MSEC(50));
		}
		down_ok = !net_if_is_admin_up(iface);
		if (!down_ok) {
			err = err ? err : (d ? d : -EIO);
		}
	} else {
		down_ok = true;
	}
	if (!net_if_is_admin_up(iface)) {
		wifi_rpu_park_pins();
	}
	wifi_flag_set(WIFI_FLAG_RPU_ACTIVE,
		      wifi_rpu_active_after_teardown(wifi_rpu_active(),
						     net_if_is_admin_up(iface)));

	if (!wifi_teardown_confirmed(udp_ok, xfer_ok, dhcp_ok, ipv4_ok,
				     disconnect_ok, down_ok)) {
		(void)0;
		wifi_session_bump();
		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		atomic_set(&wifi_phase, WIFI_PHASE_RECOVERY);
		wifi_flag_set(WIFI_FLAG_RECOVERY, true);
		if (was_ap || atomic_get(&ap_proto_active) != 0) {
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_AP);
		} else if (was_sta) {
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_STA);
		}
		k_mutex_unlock(&wifi_op_mu);
		wifi_sta_token_clear();
		transfer_release_hold(TRANSFER_HOLD_WIFI_TEARDOWN);
		if (!from_recovery) {
			wifi_schedule_recovery(
				(uint32_t)atomic_get(&wifi_worker_req_gen));
		}
		return err ? err : -EIO;
	}

	wifi_session_bump();
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	atomic_set(&wifi_phase, WIFI_PHASE_OFF);
	atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_OFF);
	wifi_flag_set(WIFI_FLAG_RECOVERY, false);
	ap_running = false;
	sta_connected = false;
	sta_link_up = false;
	atomic_set(&sta_proto_active, 0);
	atomic_set(&ap_proto_active, 0);
	k_mutex_unlock(&wifi_op_mu);
	wifi_sta_token_clear();
	transfer_release_hold(TRANSFER_HOLD_WIFI_TEARDOWN);
	wifi_recovery_clear();
	ble_set_wifi_busy(false);
	if (emit_notify) {
		ble_notify_event("wifi", "off");
		display_notify_wifi(false);
	}
	return 0;
}

static int wifi_off_exec(void)
{
	struct net_if *iface = net_if_get_first_wifi();

	wifi_off_calls++;
	cancel_wifi_timeout();
	k_work_cancel_delayable(&sta_reconnect_work);
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	sta_reconnect_wanted = false;
	k_mutex_unlock(&wifi_op_mu);
	if (!iface) {
		return -ENODEV;
	}
	return wifi_teardown_all(iface, true, false);
}

/* ---- Recovery state machine ---- */
static void wifi_recovery_clear(void)
{
	atomic_inc(&wifi_recovery_gen);
	atomic_set(&wifi_recovery_attempts, 0);
	atomic_set(&wifi_recovery_terminal_flag, 0);
	if (scan_recovery_fence) {
		scan_recovery_fence = false;
		scan_cancel = false;
		atomic_set(&scan_active, 0);
		ble_set_wifi_busy(false);
	}
}

static void wifi_schedule_recovery(uint32_t failed_gen)
{
	(void)failed_gen;
	atomic_inc(&wifi_recovery_gen);
	atomic_set(&wifi_recovery_attempts, 0);
	atomic_set(&wifi_recovery_terminal_flag, 0);
	k_work_reschedule(&wifi_recovery_work, K_MSEC(500));
}

static void wifi_recovery_work_handler(struct k_work *work)
{
	struct wifi_req req;
	uint32_t my_gen = (uint32_t)atomic_get(&wifi_recovery_gen);
	int ret;

	ARG_UNUSED(work);
	if (wifi_phase_get() != WIFI_PHASE_RECOVERY &&
	    !wifi_flag(WIFI_FLAG_RECOVERY)) {
		return;
	}
	if ((uint32_t)atomic_get(&wifi_recovery_gen) != my_gen) {
		return;
	}
	memset(&req, 0, sizeof(req));
	req.op = WIFI_REQ_RECOVERY;
	req.aux = my_gen;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (k_msgq_num_free_get(&wifi_req_q) == 0) {
		k_mutex_unlock(&wifi_op_mu);
		k_work_reschedule(&wifi_recovery_work, K_MSEC(200));
		return;
	}
	wifi_op_busy = true;
	ret = k_msgq_put(&wifi_req_q, &req, K_NO_WAIT);
	if (ret != 0) {
		if (k_msgq_num_used_get(&wifi_req_q) == 0) {
			wifi_op_busy = false;
		}
		k_condvar_broadcast(&wifi_op_cv);
		k_mutex_unlock(&wifi_op_mu);
		k_work_reschedule(&wifi_recovery_work, K_MSEC(200));
		return;
	}
	k_mutex_unlock(&wifi_op_mu);
}

static int wifi_worker_exec_recovery(const struct wifi_req *req)
{
	struct net_if *iface = net_if_get_first_wifi();
	static const uint32_t delays[] = { 500U, 1000U, 2000U };
	int rc;
	int attempts;

	if (!iface) {
		return -ENODEV;
	}
	if ((wifi_phase_get() != WIFI_PHASE_RECOVERY &&
	     !wifi_flag(WIFI_FLAG_RECOVERY)) ||
	    (uint32_t)atomic_get(&wifi_recovery_gen) != req->aux) {
		return 0;
	}
	rc = wifi_teardown_all(iface, true, true);
	if (rc == 0) {
		wifi_recovery_clear();
		if (clip_event_get_state() == CLIP_STATE_WIFI_SYNC) {
			while (clip_post_event(CLIP_EVENT_WIFI_OFF) != 0) {
				k_sleep(K_MSEC(100));
			}
		}
		return 0;
	}
	attempts = (int)atomic_get(&wifi_recovery_attempts) + 1;
	atomic_set(&wifi_recovery_attempts, attempts);
	if (attempts >= WIFI_RECOVERY_MAX_ATTEMPTS) {
		atomic_set(&wifi_recovery_terminal_flag, 1);
		wifi_udp_block();
		wifi_sta_token_clear();
		(void)0;
		ble_notify_event("wifi", "recovery_failed");
		display_post_error("WiFi Error", "Try Again");
		if (clip_event_get_state() == CLIP_STATE_WIFI_SYNC) {
			while (clip_post_event(CLIP_EVENT_WIFI_OFF) != 0) {
				k_sleep(K_MSEC(100));
			}
		}
		return rc;
	}
	LOG_WRN("WiFi recovery retry %d/%d", attempts, WIFI_RECOVERY_MAX_ATTEMPTS);
	k_work_reschedule(&wifi_recovery_work,
			  K_MSEC(delays[attempts - 1 < 2 ? attempts - 1 : 2]));
	return rc;
}

/* ---- STA unexpected link loss: foreground reconnect with back-off ---- */
static void wifi_sta_link_loss(void)
{
	bool enter = false;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (wifi_mode == CLIP_WIFI_MODE_STA &&
	    wifi_phase_get() == WIFI_PHASE_STA_CONNECTED && ap_running &&
	    !sta_reconnect_wanted) {
		ap_running = false;
		ap_run_mark = 8;
		atomic_set(&wifi_phase, WIFI_PHASE_STA_RECONNECTING);
		sta_link_up = false;
		sta_ip[0] = '\0';
		sta_connected = false;
		sta_reconnect_wanted = true;
		atomic_set(&sta_reconnect_attempt, 0);
		atomic_set(&sta_link_loss_xfer_gen, transfer_get_generation());
		atomic_set(&link_loss_rtc_cancel, 1);
		wifi_session_bump();
		enter = true;
	}
	k_mutex_unlock(&wifi_op_mu);
	if (!enter) {
		return;
	}
	(void)0;
	(void)0;
	cancel_wifi_timeout();
	wifi_sta_token_clear();
	wifi_udp_block();
	transport_udp_update_active(false);
	transport_udp_clear_client();
	k_work_submit(&wifi_transfer_cancel_work);
	ble_notify_event("wifi", "off");
	display_notify_wifi(false);
	{
		bool auto_owned = udp_push_window_owned();

		udp_push_announce(false);
		if (auto_owned) {
			udp_push_window_reconnect_begin();
		}
	}
	k_work_reschedule(&sta_reconnect_work,
			  K_MSEC(wifi_sta_reconnect_delay_ms(0)));
}

static void wifi_sta_reconnect_work_handler(struct k_work *work)
{
	struct wifi_req req;
	int ret;

	ARG_UNUSED(work);
	if (!sta_reconnect_wanted ||
	    wifi_phase_get() != WIFI_PHASE_STA_RECONNECTING ||
	    wifi_mode != CLIP_WIFI_MODE_STA ||
	    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_STA) {
		return;
	}
	if (atomic_get(&wifi_sta_pending_ct) > 0) {
		k_work_reschedule(&sta_reconnect_work, K_MSEC(200));
		return;
	}
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (!sta_reconnect_wanted ||
	    wifi_phase_get() != WIFI_PHASE_STA_RECONNECTING ||
	    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_STA) {
		k_mutex_unlock(&wifi_op_mu);
		return;
	}
	if (k_msgq_num_free_get(&wifi_req_q) == 0) {
		k_mutex_unlock(&wifi_op_mu);
		k_work_reschedule(&sta_reconnect_work, K_MSEC(2000));
		return;
	}
	memset(&req, 0, sizeof(req));
	req.gen = wifi_gen_alloc(&wifi_gens);
	req.op = WIFI_REQ_STA_RECONNECT;
	wifi_op_busy = true;
	atomic_inc(&wifi_sta_pending_ct);
	ret = k_msgq_put(&wifi_req_q, &req, K_NO_WAIT);
	if (ret != 0) {
		atomic_dec(&wifi_sta_pending_ct);
		if (k_msgq_num_used_get(&wifi_req_q) == 0) {
			wifi_op_busy = false;
		}
		k_condvar_broadcast(&wifi_op_cv);
		k_mutex_unlock(&wifi_op_mu);
		k_work_reschedule(&sta_reconnect_work, K_MSEC(2000));
		return;
	}
	k_mutex_unlock(&wifi_op_mu);
}

static bool wifi_sta_reconnect_schedule(uint8_t attempt)
{
	uint32_t delay_ms = 0;

	if (!wifi_sta_reconnect_next(attempt, CONFIG_CLIP_WIFI_STA_RECONNECT_MAX,
				     &delay_ms)) {
		return false;
	}
	atomic_set(&sta_reconnect_attempt, (atomic_val_t)(attempt + 1U));
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (!sta_reconnect_wanted ||
	    wifi_phase_get() != WIFI_PHASE_STA_RECONNECTING ||
	    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_STA) {
		k_mutex_unlock(&wifi_op_mu);
		return false;
	}
	k_work_reschedule(&sta_reconnect_work, K_MSEC(delay_ms));
	k_mutex_unlock(&wifi_op_mu);
	return true;
}

static int wifi_sta_reconnect_attempt(uint32_t req_gen)
{
	struct net_if *iface = net_if_get_first_wifi();
	uint8_t attempt;
	int ret = WIFI_STA_ERR_CONNECT_FAILED;
	bool cleanup_ok = true;
	bool canceled;

	if (!iface) {
		return -ENODEV;
	}
	if (wifi_req_canceled(req_gen)) {
		return WIFI_STA_ERR_ABORTED;
	}
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (!sta_reconnect_wanted ||
	    wifi_phase_get() != WIFI_PHASE_STA_RECONNECTING ||
	    atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_STA) {
		k_mutex_unlock(&wifi_op_mu);
		return WIFI_STA_RC_NOOP;
	}
	attempt = (uint8_t)atomic_get(&sta_reconnect_attempt);
	k_mutex_unlock(&wifi_op_mu);
	if (attempt >= CONFIG_CLIP_WIFI_STA_RECONNECT_MAX) {
		goto exhausted;
	}

	{
		uint32_t old_gen =
			(uint32_t)atomic_get(&sta_link_loss_xfer_gen);
		bool cleared = false;

		for (int i = 0; i < 200; i++) {
			if (!transfer_is_busy()) {
				cleared = true;
				break;
			}
			if (old_gen != 0U &&
			    wifi_reconnect_should_cancel_xfer(
				    transfer_is_active(),
				    transfer_get_generation(), old_gen)) {
				(void)transfer_cancel_if_generation(old_gen);
			}
			k_sleep(K_MSEC(10));
		}
		if (!cleared) {
			(void)0;
			cleanup_ok = false;
		} else {
			atomic_set(&sta_link_loss_xfer_gen, 0);
		}
	}
	if (cleanup_ok) {
		if (wifi_udp_stop() != 0) {
			LOG_WRN("UDP stop before reconnect failed");
			cleanup_ok = false;
		}
		transport_udp_update_active(false);
		transport_udp_clear_client();
	}
	if (cleanup_ok) {
		net_dhcpv4_stop(iface);
		if (!wifi_ipv4_release_all(iface)) {
			cleanup_ok = false;
		}
	}
	if (cleanup_ok && !net_if_is_admin_up(iface)) {
		ret = wifi_iface_up(iface, req_gen);
		if (ret) {
			cleanup_ok = (ret == -ECANCELED);
		}
	}
	if (cleanup_ok) {
		wifi_set_reg_domain(iface);
		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = (wifi_gen_is_canceled(&wifi_gens, req_gen) ||
			    !sta_reconnect_wanted ||
			    wifi_phase_get() != WIFI_PHASE_STA_RECONNECTING);
		if (!canceled) {
			atomic_set(&wifi_phase, WIFI_PHASE_STA_CONNECTING);
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			return WIFI_STA_ERR_ABORTED;
		}
		ret = wifi_sta_connect(iface, req_gen, true);
	} else {
		ret = -EIO;
	}
	if (ret == WIFI_STA_ERR_ABORTED || wifi_req_canceled(req_gen)) {
		return WIFI_STA_ERR_ABORTED;
	}

	if (cleanup_ok && ret == 0) {
		bool canceled2;
		enum wifi_phase ph;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		ph = wifi_phase_get();
		canceled2 = (wifi_gen_is_canceled(&wifi_gens, req_gen) ||
			     !sta_reconnect_wanted ||
			     !wifi_sta_reconnect_commit_ok(false,
					sta_reconnect_wanted,
					ph == WIFI_PHASE_STA_CONNECTING,
					ph == WIFI_PHASE_STA_DHCP));
		if (!canceled2) {
			ap_running = true;
			ap_run_mark = 1;
			atomic_set(&wifi_phase, WIFI_PHASE_STA_CONNECTED);
			atomic_set(&wifi_mode_atomic, WIFI_RADIO_MODE_STA);
			atomic_inc(&sta_session_gen);
			wifi_session_bump();
			sta_reconnect_wanted = false;
			atomic_set(&sta_reconnect_attempt, 0);
			atomic_set(&sta_last_activity_ms,
				   (atomic_val_t)k_uptime_get_32());
			atomic_inc(&sta_activity_seq);
		}
		k_mutex_unlock(&wifi_op_mu);
		if (canceled2) {
			/* A real cancel during the success window must tear the
			 * half-open session down instead of leaving it wedged. */
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return WIFI_STA_ERR_ABORTED;
		}
		{
			struct wifi_iface_status st;
			bool st_valid = wifi_iface_status_get(iface, &st);


		}
		if (!wifi_sta_token_rotate()) {
			(void)0;
			goto exhausted;
		}
		/* Bind the auto window to the new session before receive opens.
		 * If the owned window expired/was revoked, do not silently open
		 * UDP outside a window: fail the reconnect. */
		if (!udp_push_window_start()) {
			udp_push_window_abort();
			wifi_sta_token_clear();
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			goto exhausted;
		}
		ret = wifi_udp_start(true);
		if (ret) {
			(void)0;
			goto exhausted;
		}
		if (wifi_gen_is_canceled(&wifi_gens, req_gen)) {
			(void)wifi_teardown_all(iface, false, false);
			ble_set_wifi_busy(false);
			return WIFI_STA_ERR_ABORTED;
		}
		wifi_activity_touch();
		udp_push_announce(true);
		ble_notify_event("wifi", "on");
		display_notify_wifi(true);
		return 0;
	}

	LOG_WRN("STA reconnect attempt %u failed: %d",
		(unsigned)(attempt + 1U), ret);
	if (ret == WIFI_STA_ERR_AUTH) {
		goto exhausted;
	}
	if (cleanup_ok) {
		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled = wifi_gen_is_canceled(&wifi_gens, req_gen);
		k_mutex_unlock(&wifi_op_mu);
		if (canceled) {
			return WIFI_STA_ERR_ABORTED;
		}
		if (atomic_get(&sta_proto_active) != 0) {
			if (wifi_sta_disconnect_confirmed(iface) != 0) {
				cleanup_ok = false;
			}
		}
		net_dhcpv4_stop(iface);
		if (iface->config.dhcpv4.state != NET_DHCPV4_DISABLED) {
			cleanup_ok = false;
		}
		if (!wifi_ipv4_release_all(iface)) {
			cleanup_ok = false;
		}
		if (wifi_udp_stop() != 0) {
			cleanup_ok = false;
		}
	}
	{
		bool canceled_final;
		bool wanted;
		bool sta_mode;
		enum wifi_sta_reconnect_decision dec;
		uint32_t delay_ms = 0U;
		uint8_t next_attempt = attempt;

		k_mutex_lock(&wifi_op_mu, K_FOREVER);
		canceled_final = wifi_gen_is_canceled(&wifi_gens, req_gen);
		wanted = sta_reconnect_wanted;
		sta_mode = (atomic_get(&wifi_mode_atomic) ==
			    WIFI_RADIO_MODE_STA);
		k_mutex_unlock(&wifi_op_mu);

		if (wifi_sta_reconnect_after_failure(cleanup_ok, canceled_final,
						     wanted, sta_mode, attempt,
						     CONFIG_CLIP_WIFI_STA_RECONNECT_MAX,
						     &dec, &delay_ms,
						     &next_attempt)) {
			bool restored = false;

			/* Restore the RECONNECTING phase the schedule gate
			 * requires (the failed attempt left it CONNECTING/DHCP)
			 * and cover every cleanup path. */
			k_mutex_lock(&wifi_op_mu, K_FOREVER);
			if (!wifi_gen_is_canceled(&wifi_gens, req_gen) &&
			    sta_reconnect_wanted &&
			    atomic_get(&wifi_mode_atomic) ==
				    WIFI_RADIO_MODE_STA) {
				atomic_set(&wifi_phase,
					   WIFI_PHASE_STA_RECONNECTING);
				restored = true;
			}
			k_mutex_unlock(&wifi_op_mu);
			if (dec == WIFI_STA_RECONNECT_EXHAUST) {
				goto exhausted;
			}
			if (restored && wifi_sta_reconnect_schedule(attempt)) {
				return WIFI_STA_RC_RETRY_SCHEDULED;
			}
			/* Not restored (canceled / state changed) or schedule
			 * refused: abort, never misreport "Router Lost". */
			return WIFI_STA_ERR_ABORTED;
		} else if (dec == WIFI_STA_RECONNECT_ABORT) {
			return WIFI_STA_ERR_ABORTED;
		}
	}

exhausted:
	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	sta_reconnect_wanted = false;
	k_mutex_unlock(&wifi_op_mu);
	k_work_cancel_delayable(&sta_reconnect_work);
	LOG_WRN("STA reconnect exhausted");
	(void)wifi_teardown_all(iface, true, false);
	display_post_error("WiFi Error", "Router Lost");
	while (clip_post_event(CLIP_EVENT_WIFI_OFF) != 0) {
		k_sleep(K_MSEC(100));
	}
	/* Hand the link to the unattended sync retry when AT+UDP=auto,1 owns
	 * it (udp_push_link_lost() itself is a no-op otherwise). */
	udp_push_link_lost();
	return WIFI_STA_ERR_RECONNECT_EXHAUSTED;
}/* ---- Request queue / worker / waiters ---- */
static bool wifi_on_pending_locked(void)
{
	return atomic_get(&wifi_ap_pending_ct) > 0 ||
	       atomic_get(&wifi_sta_pending_ct) > 0 ||
	       atomic_get(&wifi_off_pending_ct) > 0;
}

static bool wifi_radio_running_locked(void)
{
	enum wifi_phase p = wifi_phase_get();

	if (wifi_flag(WIFI_FLAG_RECOVERY) || p == WIFI_PHASE_RECOVERY) {
		return true;
	}
	if (p == WIFI_PHASE_OFF) {
		return false;
	}
	if (wifi_phase_is_ap(p) || wifi_phase_is_sta(p)) {
		return true;
	}
	return atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_OFF;
}

static int wifi_enqueue_request_ex(uint8_t op, uint32_t *gen_out,
				   bool *merged, uint32_t expect_session,
				   uint8_t expect_mode, uint32_t auto_gen)
{
	struct wifi_req req;
	bool is_ap = (op == WIFI_REQ_AP_ON);
	bool is_sta_start = (op == WIFI_REQ_STA_ON);
	bool is_sta_op = (op == WIFI_REQ_STA_ON || op == WIFI_REQ_STA_RECONNECT);
	bool is_off = (op == WIFI_REQ_OFF);
	bool invalidate_udp = false;
	int ret;

	memset(&req, 0, sizeof(req));
	if (gen_out) {
		*gen_out = 0U;
	}
	if (merged) {
		*merged = false;
	}

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (expect_session != 0U) {
		if (!wifi_is_operational() ||
		    wifi_session_gen() != expect_session ||
		    atomic_get(&wifi_mode_atomic) != expect_mode) {
			k_mutex_unlock(&wifi_op_mu);
			return -ESTALE;
		}
	}
	if ((op == WIFI_REQ_AP_ON || op == WIFI_REQ_STA_ON ||
	     op == WIFI_REQ_STA_RECONNECT) &&
	    atomic_get(&scan_active) != 0) {
		k_mutex_unlock(&wifi_op_mu);
		LOG_WRN("WiFi request refused: scan active");
		return -EBUSY;
	}
	if (k_msgq_num_free_get(&wifi_req_q) == 0) {
		k_mutex_unlock(&wifi_op_mu);
		LOG_WRN("WiFi request queue full (op %u)", op);
		return -ENOMEM;
	}
	if (is_ap) {
		bool was_merged = false;
		uint32_t gen = wifi_gen_alloc_ap_on(&wifi_gens, &was_merged);

		if (was_merged) {
			if (gen_out) {
				*gen_out = gen;
			}
			if (merged) {
				*merged = true;
			}
			k_mutex_unlock(&wifi_op_mu);
			return 0;
		}
		req.gen = gen;
		req.aux = auto_gen;
		wifi_mode = CLIP_WIFI_MODE_AP;
		sta_reconnect_wanted = false;
	} else if (is_sta_start) {
		bool was_merged = false;
		uint32_t gen = wifi_gen_alloc_sta_on(&wifi_gens, &was_merged);

		if (was_merged) {
			if (auto_gen != 0U) {
				/* A manual STA start is already pending: do not
				 * attach the auto reservation to it; the auto
				 * window aborts and retries later. */
				k_mutex_unlock(&wifi_op_mu);
				return -EBUSY;
			}
			if (gen_out) {
				*gen_out = gen;
			}
			if (merged) {
				*merged = true;
			}
			k_mutex_unlock(&wifi_op_mu);
			return 0;
		}
		req.gen = gen;
		req.aux = auto_gen;
		wifi_mode = CLIP_WIFI_MODE_STA;
		sta_reconnect_wanted = false;
	} else if (is_off) {
		req.gen = wifi_gen_alloc(&wifi_gens);
		sta_reconnect_wanted = false;
	} else {
		req.gen = wifi_gen_alloc(&wifi_gens);
	}
	req.op = op;

	wifi_op_busy = true;
	if (is_ap) {
		atomic_inc(&wifi_ap_pending_ct);
	}
	if (is_sta_op) {
		atomic_inc(&wifi_sta_pending_ct);
	}
	if (is_off) {
		atomic_inc(&wifi_off_pending_ct);
	}
	ret = k_msgq_put(&wifi_req_q, &req, K_NO_WAIT);
	if (ret == 0) {
		if (is_off) {
			wifi_gen_note_off(&wifi_gens, req.gen);
			invalidate_udp = true;
		} else if (is_ap) {
			invalidate_udp = !(wifi_phase_get() == WIFI_PHASE_AP_RUNNING &&
					   ap_running);
		} else if (is_sta_start) {
			invalidate_udp = !(wifi_phase_get() == WIFI_PHASE_STA_CONNECTED &&
					   ap_running);
		}
		if (gen_out) {
			*gen_out = req.gen;
		}
	} else {
		if (is_ap) {
			atomic_dec(&wifi_ap_pending_ct);
			wifi_gen_retire_ap_on(&wifi_gens, req.gen);
		}
		if (is_sta_op) {
			atomic_dec(&wifi_sta_pending_ct);
			if (is_sta_start) {
				wifi_gen_retire_sta_on(&wifi_gens, req.gen);
			}
		}
		if (is_off) {
			atomic_dec(&wifi_off_pending_ct);
		}
		if (k_msgq_num_used_get(&wifi_req_q) == 0) {
			wifi_op_busy = false;
		}
		k_condvar_broadcast(&wifi_op_cv);
	}
	k_mutex_unlock(&wifi_op_mu);

	if (ret == 0) {
		if (invalidate_udp) {
			wifi_udp_invalidate_requests();
		}
		if (is_off || is_ap || is_sta_start) {
			k_work_cancel_delayable(&sta_reconnect_work);
		}
		/* Wake a connect/disconnect wait loop so a canceled generation
		 * aborts promptly instead of at the next poll tick. */
		k_sem_give(&sta_connected_sem);
		k_sem_give(&sta_disconnected_sem);
	}
	return ret;
}

static int wifi_enqueue_request(uint8_t op, uint32_t *gen_out, bool *merged)
{
	return wifi_enqueue_request_ex(op, gen_out, merged, 0U, 0U, 0U);
}

int wifi_request_off_for_session(uint32_t expected_session,
				 enum wifi_radio_mode expected_mode,
				 uint32_t *gen_out)
{
	if (expected_session == 0U) {
		return -EINVAL;
	}
	return wifi_enqueue_request_ex(WIFI_REQ_OFF, gen_out, NULL,
				       expected_session, (uint8_t)expected_mode, 0U);
}

static void wifi_worker_finish(struct wifi_req *req, int rc, bool allow_revert,
			       enum wifi_revert_action *rev_out)
{
	enum wifi_revert_action rev = WIFI_REVERT_DROP_STALE;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (req->gen != 0U) {
		wifi_done_record(&wifi_done, req->gen, rc);
	}
	wifi_op_rc = rc;
	if (req->op == WIFI_REQ_AP_ON) {
		atomic_dec(&wifi_ap_pending_ct);
		wifi_gen_retire_ap_on(&wifi_gens, req->gen);
	} else if (req->op == WIFI_REQ_STA_ON) {
		atomic_dec(&wifi_sta_pending_ct);
		wifi_gen_retire_sta_on(&wifi_gens, req->gen);
	} else if (req->op == WIFI_REQ_STA_RECONNECT) {
		atomic_dec(&wifi_sta_pending_ct);
	} else if (req->op == WIFI_REQ_OFF) {
		atomic_dec(&wifi_off_pending_ct);
	}
	if (k_msgq_num_used_get(&wifi_req_q) == 0) {
		wifi_op_busy = false;
	}
	if (allow_revert) {
		rev = wifi_revert_decide(req->gen, wifi_gens.next_gen,
					 wifi_on_pending_locked(),
					 wifi_radio_running_locked());
	}
	k_condvar_broadcast(&wifi_op_cv);
	k_mutex_unlock(&wifi_op_mu);
	if (rev_out) {
		*rev_out = rev;
	}
}

static void wifi_worker_fn(void *p1, void *p2, void *p3)
{
	struct wifi_req req;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		int rc = 0;
		bool allow_revert = false;
		enum wifi_revert_action rev = WIFI_REVERT_DROP_STALE;

		k_msgq_get(&wifi_req_q, &req, K_FOREVER);
		atomic_set(&wifi_worker_req_gen, (atomic_val_t)req.gen);

		switch (req.op) {
		case WIFI_REQ_AP_ON:
		case WIFI_REQ_STA_ON:
			if (wifi_req_canceled(req.gen)) {
				rc = -ECANCELED;
			} else if (req.aux != 0U &&
				   !udp_push_auto_event_valid(req.aux)) {
				/* Reservation was canceled/expired between dispatch
				 * and worker execution: never bring the radio up. */
				rc = -ECANCELED;
			} else {
				rc = wifi_on(req.gen, req.aux);
			}
			if (rc != 0) {
				/* A failed/cancelled start must not leave an
				 * unattended-sync window expected for a later
				 * manual session. Only this request's own auto
				 * reservation gen is aborted: a stale req.aux must
				 * not clear a newer reservation. */
				if (req.aux != 0U) {
					udp_push_window_abort_gen(req.aux);
				} else {
					udp_push_window_abort();
				}
			}
			allow_revert = (rc != 0 && rc != -ECANCELED);
			break;
		case WIFI_REQ_STA_RECONNECT:
			if (wifi_req_canceled(req.gen)) {
				rc = WIFI_STA_ERR_ABORTED;
			} else {
				rc = wifi_sta_reconnect_attempt(req.gen);
			}
			break;
		case WIFI_REQ_RECOVERY:
			rc = wifi_worker_exec_recovery(&req);
			break;
		case WIFI_REQ_OFF:
		default:
			rc = wifi_off_exec();
			break;
		}

		wifi_worker_finish(&req, rc, allow_revert, &rev);

		if (rev == WIFI_REVERT_APPLY) {
			display_post_notice("WiFi Error", "Try Again");
			while (clip_post_wifi_off_revert(req.gen) != 0) {
				k_sleep(K_MSEC(100));
			}
		}
		if ((req.op == WIFI_REQ_AP_ON || req.op == WIFI_REQ_STA_ON) &&
		    rc != 0 && rc != -ECANCELED) {
			LOG_WRN("WiFi %s failed: %d",
				req.op == WIFI_REQ_STA_ON ? "STA on" : "on", rc);
			if (req.op == WIFI_REQ_STA_ON) {
				ble_notify_event("wifi", "sta_failed");
			}
		} else if (req.op == WIFI_REQ_OFF && rc != 0) {
			LOG_WRN("WiFi off failed: %d", rc);
		}
		atomic_set(&wifi_worker_req_gen, 0);
	}
}

/* 6144: official 1.0 measured the router-join path at 4,072 B of 4,096; the
 * 2 KB added came from the AT server thread. Runs net_mgmt, DHCP, the
 * association deadline loop and the confirmed teardown. */
K_THREAD_DEFINE(wifi_worker_thread, 6144,
		wifi_worker_fn, NULL, NULL, NULL,
		5, 0, 0);

int wifi_request_mode_async_gen_auto(enum wifi_radio_mode mode,
				     uint32_t auto_gen, uint32_t *gen_out,
				     bool *merged)
{
	uint8_t op;

	if (merged) {
		*merged = false;
	}
	switch (mode) {
	case WIFI_RADIO_MODE_AP:
		op = WIFI_REQ_AP_ON;
		break;
	case WIFI_RADIO_MODE_STA:
		op = WIFI_REQ_STA_ON;
		break;
	case WIFI_RADIO_MODE_OFF:
	default:
		op = WIFI_REQ_OFF;
		break;
	}
	return wifi_enqueue_request_ex(op, gen_out, merged, 0U, 0U, auto_gen);
}

int wifi_request_mode_async_gen(enum wifi_radio_mode mode,
				uint32_t *gen_out, bool *merged)
{
	uint8_t op;

	if (merged) {
		*merged = false;
	}
	switch (mode) {
	case WIFI_RADIO_MODE_AP:
		op = WIFI_REQ_AP_ON;
		break;
	case WIFI_RADIO_MODE_STA:
		op = WIFI_REQ_STA_ON;
		break;
	case WIFI_RADIO_MODE_OFF:
	default:
		op = WIFI_REQ_OFF;
		break;
	}
	return wifi_enqueue_request(op, gen_out, merged);
}

int wifi_request_mode_async(enum wifi_radio_mode mode)
{
	return wifi_request_mode_async_gen(mode, NULL, NULL);
}

int wifi_request_async(bool on)
{
	if (!on) {
		return wifi_request_mode_async(WIFI_RADIO_MODE_OFF);
	}
	return wifi_request_mode_async(wifi_is_sta_mode() ? WIFI_RADIO_MODE_STA
							  : WIFI_RADIO_MODE_AP);
}

bool wifi_on_pending(void)
{
	return atomic_get(&wifi_ap_pending_ct) > 0 ||
	       atomic_get(&wifi_sta_pending_ct) > 0 ||
	       atomic_get(&wifi_off_pending_ct) > 0;
}

bool wifi_ap_start_pending(void)
{
	return atomic_get(&wifi_ap_pending_ct) > 0;
}

bool wifi_request_is_current(uint32_t gen)
{
	bool current;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	current = wifi_gen_is_latest(&wifi_gens, gen);
	k_mutex_unlock(&wifi_op_mu);
	return current;
}

enum wifi_revert_action wifi_revert_check(uint32_t revert_gen)
{
	enum wifi_revert_action action;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	action = wifi_revert_decide(revert_gen, wifi_gens.next_gen,
				    wifi_on_pending_locked(),
				    wifi_radio_running_locked());
	k_mutex_unlock(&wifi_op_mu);
	return action;
}

bool wifi_sta_abort_connecting(void)
{
	bool ok = false;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (atomic_get(&wifi_sta_pending_ct) > 0 &&
	    atomic_get(&wifi_ap_pending_ct) == 0) {
		wifi_gen_cancel_pending(&wifi_gens);
		sta_reconnect_wanted = false;
		ok = true;
	}
	k_mutex_unlock(&wifi_op_mu);
	if (ok) {
		k_work_cancel_delayable(&sta_reconnect_work);
		k_sem_give(&sta_connected_sem);
		k_sem_give(&sta_disconnected_sem);
	}
	return ok;
}

bool wifi_request_cancel_gen(uint32_t gen)
{
	bool canceled = false;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (gen != 0U) {
		int done_rc = 0;
		enum wifi_done_lookup look =
			wifi_done_lookup(&wifi_done, gen, &done_rc);

		if (look == WIFI_DONE_NOT_FOUND &&
		    (int32_t)(gen - wifi_gens.next_gen) <= 0 &&
		    (int32_t)(wifi_gens.cancel_gen - gen) < 0) {
			wifi_gens.cancel_gen = gen;
			if (wifi_gens.live_sta_on_gen == gen) {
				wifi_gens.live_sta_on_gen = 0U;
			}
			if (wifi_gens.live_ap_on_gen == gen) {
				wifi_gens.live_ap_on_gen = 0U;
			}
			canceled = true;
		}
	}
	if (canceled) {
		sta_reconnect_wanted = false;
	}
	k_mutex_unlock(&wifi_op_mu);
	if (canceled) {
		k_work_cancel_delayable(&sta_reconnect_work);
		k_sem_give(&sta_connected_sem);
		k_sem_give(&sta_disconnected_sem);
	}
	return canceled;
}

static k_timeout_t wifi_timeout_remaining(k_timeout_t timeout,
					  int64_t deadline_ms)
{
	if (K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		return K_FOREVER;
	}
	{
		int64_t left = deadline_ms - k_uptime_get();

		if (left <= 0) {
			return K_NO_WAIT;
		}
		return K_MSEC(left);
	}
}

static int64_t wifi_deadline_from_timeout(k_timeout_t timeout)
{
	if (K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		return INT64_MAX;
	}
	if (timeout.ticks <= 0) {
		return k_uptime_get();
	}
	return k_uptime_get() + (int64_t)k_ticks_to_ms_ceil64(timeout.ticks);
}

int wifi_wait_request_done(uint32_t req_gen, k_timeout_t timeout, int *rc_out)
{
	int rc = -EAGAIN;
	int64_t deadline = wifi_deadline_from_timeout(timeout);

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	if (req_gen == 0U) {
		k_mutex_unlock(&wifi_op_mu);
		return -EINVAL;
	}
	for (;;) {
		int got_rc = 0;
		enum wifi_done_lookup look =
			wifi_done_lookup(&wifi_done, req_gen, &got_rc);

		if (look == WIFI_DONE_FOUND) {
			rc = 0;
			if (rc_out) {
				*rc_out = got_rc;
			}
			break;
		}
		if (look == WIFI_DONE_EXPIRED) {
			rc = -ESTALE;
			break;
		}
		if ((int32_t)(req_gen - wifi_gens.next_gen) > 0) {
			rc = -EINVAL;
			break;
		}
		{
			k_timeout_t remaining =
				wifi_timeout_remaining(timeout, deadline);

			if (K_TIMEOUT_EQ(remaining, K_NO_WAIT) &&
			    !K_TIMEOUT_EQ(timeout, K_FOREVER)) {
				rc = -EAGAIN;
				break;
			}
			if (k_condvar_wait(&wifi_op_cv, &wifi_op_mu,
					   remaining) != 0) {
				rc = -EAGAIN;
				break;
			}
		}
	}
	k_mutex_unlock(&wifi_op_mu);
	return rc;
}

int wifi_wait_ops_done(k_timeout_t timeout)
{
	int rc;
	int64_t deadline = wifi_deadline_from_timeout(timeout);

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	rc = wifi_op_rc;
	while (wifi_op_busy || k_msgq_num_used_get(&wifi_req_q) > 0) {
		k_timeout_t remaining = wifi_timeout_remaining(timeout, deadline);

		if (K_TIMEOUT_EQ(remaining, K_NO_WAIT) &&
		    !K_TIMEOUT_EQ(timeout, K_FOREVER)) {
			rc = -EAGAIN;
			break;
		}
		if (k_condvar_wait(&wifi_op_cv, &wifi_op_mu, remaining) != 0) {
			rc = -EAGAIN;
			break;
		}
		rc = wifi_op_rc;
	}
	k_mutex_unlock(&wifi_op_mu);
	return rc;
}

bool wifi_ops_busy(void)
{
	bool busy;

	k_mutex_lock(&wifi_op_mu, K_FOREVER);
	busy = wifi_op_busy || k_msgq_num_used_get(&wifi_req_q) > 0;
	k_mutex_unlock(&wifi_op_mu);
	return busy;
}

/* ---- Status / mode accessors ---- */
bool wifi_is_interface_up(void)
{
	struct net_if *iface = net_if_get_first_wifi();

	if (!iface) {
		return false;
	}
	return net_if_is_up(iface);
}

bool wifi_ap_is_running(void)
{
	/* Session up for both modes (AP enabled, or STA with a DHCP lease):
	 * the official callers (clip_event, at_commands, display) rely on it.
	 * A foreground STA reconnect owns the session (state WIFI_SYNC) until
	 * it succeeds or is torn down, so an OFF/AT+WSTA=off request during it
	 * still reaches the worker and cancels the reconnect. */
	return ap_running ||
	       (sta_reconnect_wanted && wifi_mode == CLIP_WIFI_MODE_STA);
}

bool wifi_is_recovering(void)
{
	return wifi_flag(WIFI_FLAG_RECOVERY) ||
	       wifi_phase_get() == WIFI_PHASE_RECOVERY;
}

bool wifi_recovery_terminal(void)
{
	return atomic_get(&wifi_recovery_terminal_flag) != 0;
}

bool wifi_is_operational(void)
{
	enum wifi_phase p = wifi_phase_get();

	if (wifi_is_recovering()) {
		return false;
	}
	if (p == WIFI_PHASE_AP_RUNNING) {
		return ap_running;
	}
	if (p == WIFI_PHASE_STA_CONNECTED) {
		return ap_running;
	}
	return false;
}

bool wifi_is_running(void)
{
	enum wifi_phase p = wifi_phase_get();

	if (wifi_is_recovering()) {
		return true;
	}
	if (p == WIFI_PHASE_OFF) {
		return false;
	}
	if (wifi_phase_is_ap(p) || wifi_phase_is_sta(p)) {
		return true;
	}
	return atomic_get(&wifi_mode_atomic) != WIFI_RADIO_MODE_OFF;
}

bool wifi_blocks_recording(void)
{
	return wifi_is_running() || wifi_on_pending();
}

enum wifi_radio_mode wifi_get_mode(void)
{
	return (enum wifi_radio_mode)atomic_get(&wifi_mode_atomic);
}

bool wifi_sta_is_active(void)
{
	enum wifi_phase p = wifi_phase_get();

	if (atomic_get(&wifi_sta_pending_ct) > 0) {
		return true;
	}
	if (wifi_phase_is_sta(p)) {
		return true;
	}
	if (wifi_is_recovering() &&
	    atomic_get(&wifi_mode_atomic) == WIFI_RADIO_MODE_STA) {
		return true;
	}
	if (atomic_get(&wifi_mode_atomic) == WIFI_RADIO_MODE_STA &&
	    p != WIFI_PHASE_OFF) {
		return true;
	}
	return false;
}

bool wifi_is_peer_ready(void)
{
	enum wifi_phase p = wifi_phase_get();

	if (p == WIFI_PHASE_AP_RUNNING) {
		return sta_connected;
	}
	if (p == WIFI_PHASE_STA_CONNECTED) {
		return ap_running && sta_ip[0] != '\0';
	}
	return false;
}

/* ---- Diagnostics ---- */
void wifi_call_stats(uint16_t *on, uint16_t *off, uint16_t *conn)
{
	*on = wifi_on_calls;
	*off = wifi_off_calls;
	*conn = sta_connect_calls;
}

uint8_t wifi_ap_run_mark(void)
{
	return ap_run_mark;
}

const char *wifi_supp_state_name(void)
{
	static const char *const names[] = {
		"DISCONNECTED", "IFACE_DISABLED", "INACTIVE", "SCANNING",
		"AUTHENTICATING", "ASSOCIATING", "ASSOCIATED", "4WAY",
		"GROUP", "COMPLETED",
	};
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_iface_status st = {0};

	if (!iface ||
	    net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, iface, &st, sizeof(st)) != 0) {
		return "none";
	}
	if (st.state < 0 || st.state > WIFI_STATE_COMPLETED) {
		return "?";
	}
	return names[st.state];
}

void wifi_sta_event_stats(uint16_t *conn, uint16_t *disc, uint16_t *addr, int *conn_ms)
{
	*conn = sta_ev_conn;
	*disc = sta_ev_disc;
	*addr = sta_ev_addr;
	*conn_ms = sta_conn_ms;
}

void wifi_heap_stats(size_t *free_bytes, size_t *max_used)
{
	struct k_heap *heaps = NULL;
	int n = k_heap_array_get(&heaps);
	size_t biggest = 0;

	*free_bytes = 0;
	*max_used = 0;
	for (int i = 0; i < n; i++) {
		struct sys_memory_stats st;

		if (heaps[i].heap.init_bytes <= biggest ||
		    sys_heap_runtime_stats_get(&heaps[i].heap, &st) != 0) {
			continue;
		}
		biggest = heaps[i].heap.init_bytes;
		*free_bytes = st.free_bytes;
		*max_used = st.max_allocated_bytes;
	}
}

/* ---- Active scan (AT+WSTA=scan / AT+WSCAN) ---- */
bool wifi_scan_active(void)
{
	return atomic_get(&scan_active) != 0;
}

void wifi_scan_cancel(void)
{
	if (atomic_get(&scan_active) != 0) {
		scan_cancel = true;
	}
}

int wifi_scan_probe(char *out, size_t out_len)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_scan_params params = {0};
	int64_t t0 = k_uptime_get();
	bool was_up;
	bool reserved = false;
	bool canceled = false;
	int ret = 0;

	out[0] = '\0';
	if (!iface) {
		return -ENODEV;
	}

	/* Atomic check + reservation against the WiFi worker, OTA and the
	 * owner-reset gate: the scan powers the same single net_if. */
	wifi_policy_lock();
	bool allowed = wifi_radio_scan_allowed(
		wifi_is_running(), wifi_on_pending(), wifi_ops_busy(),
		wifi_is_recovering(), wifi_scan_active(),
		ota_wifi_start_blocked(clip_event_ota_in_progress(),
				       clip_event_ota_pending(),
				       clip_event_ota_wifi_fence()),
		config_owner_reset_active());
	if (allowed && !atomic_cas(&scan_active, 0, 1)) {
		allowed = false;
	}
	if (allowed) {
		scan_cancel = false;
		reserved = true;
	}
	wifi_policy_unlock();
	if (!reserved) {
		snprintf(out, out_len, "busy: WiFi/OTA/reset active");
		return -EBUSY;
	}

	was_up = net_if_is_admin_up(iface);
	if (ap_running || was_up || wifi_is_recovering()) {
		atomic_set(&scan_active, 0);
		snprintf(out, out_len, "busy: WiFi is running");
		return -EBUSY;
	}
	ble_set_wifi_busy(true);
	if (scan_cancel) {
		snprintf(out, out_len, "cancelled");
		ret = -ECANCELED;
		goto out;
	}
	if (!was_up) {
		if (rpu_state_suspect) {
			ret = wifi_rpu_cold_boot(iface, 0);
		} else {
			ret = wifi_iface_up(iface, 0);
			if (ret != 0 && ret != -ECANCELED) {
				rpu_state_suspect = true;
			}
		}
		if (ret != 0) {
			snprintf(out, out_len, "ifup=%d", ret);
			goto out;
		}
	}
	if (scan_cancel) {
		/* Canceled during the cold start: never issue the scan request. */
		snprintf(out, out_len, "cancelled");
		ret = -ECANCELED;
		goto out;
	}
	wifi_set_reg_domain(iface);

	scan_probe_on = true;
	scan_probe_done = false;
	scan_probe_hit = false;
	scan_probe_cnt = 0;
	scan_probe_best_rssi = -128;
	scan_probe_status = -1;
	params.scan_type = WIFI_SCAN_TYPE_ACTIVE;
	params.bands = BIT(WIFI_FREQ_BAND_2_4_GHZ) | BIT(WIFI_FREQ_BAND_5_GHZ);
	ret = net_mgmt(NET_REQUEST_WIFI_SCAN, iface, &params, sizeof(params));
	if (ret != 0) {
		scan_probe_on = false;
		snprintf(out, out_len, "req=%d", ret);
		goto out;
	}
	for (int i = 0; i < 80 && !scan_probe_done; i++) {
		if (scan_cancel) {
			canceled = true;
			break;
		}
		k_sleep(K_MSEC(250));
	}
	scan_probe_on = false;
	if (canceled) {
		snprintf(out, out_len, "cancelled");
		ret = -ECANCELED;
		goto out;
	}
	snprintf(out, out_len,
		 "%s n=%u best=%d st=%d | %s rssi=%d band=%u ch=%u sec=%u mfp=%u | %dms",
		 scan_probe_done ? "done" : "timeout", (unsigned)scan_probe_cnt,
		 (int)scan_probe_best_rssi, scan_probe_status,
		 scan_probe_hit ? config_get_wifi_sta_ssid() : "-",
		 (int)scan_hit_rssi, (unsigned)scan_hit_band,
		 (unsigned)scan_hit_ch, (unsigned)scan_hit_sec,
		 (unsigned)scan_hit_mfp, (int)(k_uptime_get() - t0));
	ret = scan_probe_done ? 0 : -ETIMEDOUT;
out:
	if (!was_up) {
		wifi_power_down_iface(iface);
		if (!wifi_scan_radio_released(net_if_is_admin_up(iface),
					      wifi_rpu_active())) {
			/* Interface still up / RPU not confirmed off: enter the
			 * recovery path and keep the scan fence (scan_active)
			 * so the OTA tracker cannot judge the release DONE. */
			(void)0;
			scan_probe_on = false;
			scan_recovery_fence = true;
			k_mutex_lock(&wifi_op_mu, K_FOREVER);
			atomic_set(&wifi_phase, WIFI_PHASE_RECOVERY);
			wifi_flag_set(WIFI_FLAG_RECOVERY, true);
			if (atomic_get(&wifi_mode_atomic) ==
			    WIFI_RADIO_MODE_OFF) {
				atomic_set(&wifi_mode_atomic,
					   was_up ? WIFI_RADIO_MODE_STA :
					    WIFI_RADIO_MODE_OFF);
			}
			k_mutex_unlock(&wifi_op_mu);
			wifi_schedule_recovery(0);
			snprintf(out, out_len, "powerdown_failed");
			return -EIO;
		}
	}
	ble_set_wifi_busy(false);
	scan_probe_on = false;
	scan_cancel = false;
	atomic_set(&scan_active, 0);
	return ret;
}

int wifi_scan_networks(char *out, size_t out_len)
{
	struct net_if *iface = net_if_get_first_wifi();
	int ret;

	if (!ap_running && (iface == NULL || !net_if_is_admin_up(iface))) {
		scan_net_count = 0;
	}
	scan_list_want = true;
	ret = wifi_scan_probe(out, out_len);
	scan_list_want = false;
	if (ret == 0) {
		scan_list_at = k_uptime_get();
	}
	return ret;
}

int wifi_scan_network_count(void)
{
	return scan_net_count;
}

const char *wifi_band_name(uint8_t band)
{
	switch (band) {
	case WIFI_FREQ_BAND_5_GHZ:
		return "5";
	case WIFI_FREQ_BAND_6_GHZ:
		return "6";
	default:
		return "2.4";
	}
}

const char *wifi_sec_name(uint8_t security, uint8_t mfp)
{
	switch (security) {
	case WIFI_SECURITY_TYPE_NONE:
		return "open";
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
		return "wpa2";
	case WIFI_SECURITY_TYPE_SAE:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		return mfp == WIFI_MFP_REQUIRED ? "wpa3" : "wpa2";
	case WIFI_SECURITY_TYPE_WPA_PSK:
		return "wpa";
	case WIFI_SECURITY_TYPE_WEP:
		return "wep";
	case WIFI_SECURITY_TYPE_EAP:
		return "enterprise";
	default:
		return "other";
	}
}

const struct wifi_scan_net *wifi_scan_network(int index)
{
	return index < scan_net_count ? &scan_nets[index] : NULL;
}

int wifi_scan_age_s(void)
{
	return scan_list_at < 0 ? -1 : (int)((k_uptime_get() - scan_list_at) / MSEC_PER_SEC);
}

const char *wifi_get_ssid(void)
{
	return ap_ssid;
}

const char *wifi_get_password(void)
{
	return config_get_wifi_password();
}

const char *wifi_get_ip_address(void)
{
	if (wifi_mode == CLIP_WIFI_MODE_STA) {
		return sta_ip[0] ? sta_ip : "0.0.0.0";
	}
	return WIFI_AP_IP_ADDR;
}

void wifi_set_mode_sta(bool sta)
{
	wifi_mode = sta ? CLIP_WIFI_MODE_STA : CLIP_WIFI_MODE_AP;
}

bool wifi_is_sta_mode(void)
{
	return wifi_mode == CLIP_WIFI_MODE_STA;
}

bool wifi_is_sta_connected(void)
{
	return sta_connected;
}

static K_MUTEX_DEFINE(wifi_policy_mu);

void wifi_policy_lock(void)
{
	k_mutex_lock(&wifi_policy_mu, K_FOREVER);
}

void wifi_policy_unlock(void)
{
	k_mutex_unlock(&wifi_policy_mu);
}