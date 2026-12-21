/*
 * Copyright (c) 2025 Seeed Technology Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>
#include <string.h>
#include <stdio.h>
#include <zephyr/settings/settings.h>
#include <hal/nrf_ficr.h>

#include "ble.h"
#include "clip.h"
#include "at_server.h"
#include "transport.h"
#include "transport_ble.h"
#include "transfer.h"
#include "display.h"
#include "config.h"
#include "clip_event.h"
#include "rtc_stream.h"
#include "wifi.h"
#include "wifi_udp.h"
#include "ble_bond_policy.h"
#include "owner_reset_policy.h"
#include "reset_txn_policy.h"

LOG_MODULE_REGISTER(ble, LOG_LEVEL_ERR); /* flash budget: INF kept for battery/wifi/storage/button/audio/main */

/* BLE context */
static struct ble_context ble_ctx = {
    .conn = NULL,
    .notify_enabled = false,
    .file_data_notify_enabled = false,
    .audio_vis_notify_enabled = false,
    .device_name = "Clip",
};

/* Command callback */
static ble_cmd_callback_t cmd_callback = NULL;

/* Response buffer */
static char response_buffer[BLE_RESPONSE_BUFFER_SIZE];

/* Service UUID: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E */
static const struct bt_uuid_128 svc_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x6E400001, 0xB5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9E));

/* Characteristic UUIDs */
static const struct bt_uuid_128 cmd_recv_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x6E400002, 0xB5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9E));

static const struct bt_uuid_128 resp_send_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x6E400003, 0xB5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9E));

/* File Data UUID: 6E400004-B5A3-F393-E0A9-E50E24DCCA9E */
static const struct bt_uuid_128 file_data_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x6E400004, 0xB5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9E));

/* Audio Visualization UUID: 6E400005-B5A3-F393-E0A9-E50E24DCCA9E */
static const struct bt_uuid_128 audio_vis_uuid = BT_UUID_INIT_128(
    BT_UUID_128_ENCODE(0x6E400005, 0xB5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9E));

/* Advertising data - dynamically built */
static struct bt_data ad[2];
static struct bt_data sd[1];
static uint8_t adv_flags = BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR;
static uint8_t svc_uuid_bytes[16];

/* Bonded peers seen at connect time (address-based new-owner detection;
 * handles MAX_PAIRED=1 overwrite where the bond count stays 1). */
static struct ble_bond_snapshot pairing_bond_snapshot;
static uint8_t pairing_peer_addr[BLE_BOND_ADDR_LEN];
/* Pre-pairing persisted key snapshot for the pairing peer (length + content
 * fingerprint only, never key material): proves THIS pairing changed it. */
static bool pairing_pre_key_valid;
static bool pairing_pre_key_present;
static uint32_t pairing_pre_key_len;
static uint32_t pairing_pre_key_hash;
static uint8_t pairing_pre_key_addr[BLE_BOND_ADDR_LEN];

/* New-owner credential/AP-password handoff (runs off the BT callback). */
static struct k_work_delayable owner_handoff_work;
static bool owner_prearm_active;
static bool owner_prearm_clean;
static bool owner_prearm_resume_udp;
static uint32_t owner_prearm_gen;
static uint32_t owner_handoff_gen;
static atomic_t ble_conn_gen = ATOMIC_INIT(1);
static void owner_prearm_cancel(void);
/* Current BLE connection belongs to the bonded owner at L2 and may drive
 * management commands / receive replies. */
static bool owner_conn_bonded;
static bool owner_off_req_sent;
static uint32_t owner_off_gen;
static uint8_t owner_handoff_phase;

/* Work queue for advertising restart */
/* Advertising must be on whenever no peer is connected. Zephyr does not
 * restart legacy advertising after a connection attempt that failed to be
 * established (HCI 0x3e), and a start that fails is not retried anywhere
 * else. Both were seen on the bench after a WiFi bring-up had dropped the
 * BLE link: the device stayed invisible until its button was pressed. So
 * this looks again every ADV_ENSURE_PERIOD while nobody is connected; with
 * advertising already on it costs no HCI command (bt_le_adv_start() then
 * answers -EALREADY in the host). */
#define ADV_ENSURE_PERIOD K_SECONDS(5)

static void adv_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(adv_work, adv_work_handler);

/* Track current advertising speed */
static bool is_fast_adv;

/* Fast advertising: for initial pairing discovery (100-150ms) */
static const struct bt_le_adv_param adv_param_fast =
    BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONN, BT_GAP_ADV_FAST_INT_MIN_1,
                         BT_GAP_ADV_FAST_INT_MAX_1, NULL);

/* "Slow" advertising: ~100-150ms — a middle ground. Connection-friendly
 * (a scanning phone connects within ~1 adv interval) but ~2x slower than
 * the 30-60ms fast bug. 1-2s was too slow to connect reliably. */
static const struct bt_le_adv_param adv_param_slow =
    BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONN,
                         BT_GAP_ADV_FAST_INT_MIN_2,
                         BT_GAP_ADV_FAST_INT_MAX_2, NULL);

#define ADV_FAST_TIMEOUT_MS  CONFIG_CLIP_ADV_FAST_TIMEOUT_MS   /* Switch to slow advertising after N ms */
#define BLE_INACTIVITY_TIMEOUT_MS (5 * 60 * 1000)  /* 5 minutes */

static struct k_work_delayable adv_timeout_work;
static struct k_work_delayable inactivity_work;

/* Work for security timeout */
static struct k_work_delayable security_timeout_work;

/* Work for requesting security */
static struct k_work_delayable security_request_work;

/* Work for transfer cancel on disconnect */
static struct k_work transfer_cancel_work;

/* Security request handler - called from work queue */
static void security_request_handler(struct k_work *work)
{
    if (ble_ctx.conn) {
        char addr[BT_ADDR_LE_STR_LEN];
        bt_addr_le_to_str(bt_conn_get_dst(ble_ctx.conn), addr, sizeof(addr));
        LOG_INF("sec req: %s", addr);

        int sec_err = bt_conn_set_security(ble_ctx.conn, BT_SECURITY_L2);
        if (sec_err) {
            if (sec_err == -ENOMEM) {
                /* Keys pool full: the single RAM slot (MAX_PAIRED=1) is
                 * occupied by the stored owner. In Production
                 * (CONFIG_BT_KEYS_OVERWRITE_OLDEST=n) a stranger that
                 * connects here must NEVER evict the owner's bond: only a
                 * peer that is itself the known bonded owner (a load
                 * anomaly) or a build with overwrite-oldest enabled may
                 * clear bonds. Otherwise refuse the stranger with
                 * AUTH_FAIL and keep the owner's bond intact. */
                enum ble_bond_full_action act = ble_bond_pool_full_action(
                    owner_conn_bonded,
                    IS_ENABLED(CONFIG_BT_KEYS_OVERWRITE_OLDEST));

                if (act == BLE_BOND_FULL_CLEAR) {
                    (void)0;
                    (void)ble_clear_bonds();
                    (void)bt_conn_disconnect(
                        ble_ctx.conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
                } else {
                    (void)0;
                    (void)bt_conn_disconnect(
                        ble_ctx.conn, BT_HCI_ERR_AUTH_FAIL);
                }
            }
        } else {
            LOG_INF("sec req sent");
            /* Start 10 second timeout for security establishment */
            k_work_schedule(&security_timeout_work, K_SECONDS(10));
        }
    }
}

/* MTU exchange */
static volatile bool mtu_exchanged;
static struct k_work_delayable mtu_work;

/* MTU exchange callback */
static void mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
                            struct bt_gatt_exchange_params *params)
{
    if (!err) {
        mtu_exchanged = true;
        LOG_DBG("MTU: %u", bt_gatt_get_mtu(conn));
    } else {
        LOG_WRN("MTU fail: %d", err);
        mtu_exchanged = true;
    }
}

/* MTU exchange params */
static struct bt_gatt_exchange_params mtu_params = {
    .func = mtu_exchange_cb,
};

/* Request MTU exchange. The host stack only invokes the completion
 * callback when this device sends the MTU request itself. If the central
 * already exchanged the MTU, bt_gatt_exchange_mtu() returns -EALREADY
 * without calling the callback, so mark the exchange as done here.
 * Otherwise mtu_exchanged would stay false forever and a later connection
 * parameter update would re-trigger the connect-time default parameter
 * request (overriding e.g. tight RTC parameters). */
static void ble_mtu_exchange_try(struct bt_conn *conn)
{
    int err = bt_gatt_exchange_mtu(conn, &mtu_params);

    if (err == -EALREADY) {
        mtu_exchanged = true;
    }
}

/* Delayed MTU exchange handler */
static void mtu_work_handler(struct k_work *work)
{
    if (ble_ctx.conn) {
        ble_mtu_exchange_try(ble_ctx.conn);
    }
}

/* Transfer cancel work handler - cancel transfer if active */
static void transfer_cancel_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    if (transfer_is_active()) {
        transfer_cancel();
    }
}

/* Coexistence-friendly defaults: moderate interval + long supervision
 * timeout so a WiFi-AP cold start doesn't supervise the BLE link out.
 * History: interval=6/timeout=500 (5 s) disconnected on WiFi-on; 8 s
 * survived a normal AP start but not the RPU cold-boot path now used to
 * recover a wedged RPU (down + 2 s settle + up + ready wait can exceed
 * 10 s of effectively unavailable airtime). 16 s covers that with margin
 * while still dropping a genuinely dead link in reasonable time. */
static const struct bt_le_conn_param conn_params_default = {
    .interval_min = 15,   /* 18.75 ms */
    .interval_max = 30,   /* 37.5 ms */
    .latency = 0,
    .timeout = 1600,      /* 16 s */
};

/* Tight params for the duration of an RTC stream: 20 ms Opus frames need a
 * sub-20 ms connection cadence. Same generous supervision timeout keeps the
 * WiFi coexistence margin. */
static volatile uint16_t conn_interval_units;

static const struct bt_le_conn_param conn_params_rtc = {
    .interval_min = 6,    /* 7.5 ms */
    .interval_max = 12,   /* 15 ms */
    .latency = 0,
    .timeout = 1600,      /* 16 s */
};

/* True while tight RTC connection parameters are in effect. Prevents the
 * connect-time default parameter request from overriding them. */
static bool rtc_params_active;

/* Relaxed params for as long as a Wi-Fi session is up: the nRF70 RPU holds
 * the radio for seconds at a time while it is brought up or cold-booted,
 * so BLE demands as little airtime as possible. The long interval also
 * means fewer anchor points that could be missed while the coexistence
 * arbiter favours WiFi. */
static const struct bt_le_conn_param conn_params_wifi_busy = {
    .interval_min = 60,   /* 75 ms */
    .interval_max = 90,   /* 112.5 ms */
    .latency = 0,
    .timeout = 1600,      /* 16 s */
};

/* True while a Wi-Fi session wants the relaxed parameters. */
static bool wifi_busy_params;

/* Given whenever the link has applied a connection parameter update. */
static K_SEM_DEFINE(param_updated_sem, 0, 1);

/* LE parameters updated callback */
static void le_param_updated(struct bt_conn *conn, uint16_t interval,
                             uint16_t latency, uint16_t timeout)
{

    conn_interval_units = interval;
    k_sem_give(&param_updated_sem);

    if (!mtu_exchanged && ble_ctx.conn == conn) {
        ble_mtu_exchange_try(conn);
        /* After MTU exchange, request the parameters of the moment: the
         * fast default ones, or the relaxed Wi-Fi ones for a peer that
         * connects while a Wi-Fi session is up. Never override tight RTC
         * parameters while a stream is active. */
        if (!rtc_params_active) {
            bt_conn_le_param_update(conn,
                    wifi_busy_params ? &conn_params_wifi_busy : &conn_params_default);
        }
    }
}

uint16_t ble_get_conn_interval(void)
{
    return conn_interval_units;
}

/* True once the link runs on the relaxed timing. */
static bool wifi_params_relaxed(void)
{
    return conn_interval_units >= conn_params_wifi_busy.interval_min &&
           conn_interval_units <= conn_params_wifi_busy.interval_max;
}

/* How long wifi_on() waits for the link to have changed its timing before
 * it touches the RPU. On a connection younger than
 * CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT (5 s) the host holds the request
 * until its own timer fires; the central then picks the instant (0.2-1.3 s
 * on the bench). */
#define WIFI_BUSY_PARAMS_WAIT K_SECONDS(7)

void ble_set_wifi_busy(bool busy)
{
    wifi_busy_params = busy;

    if (!ble_ctx.conn) {
        return;
    }

    /* RTC streaming keeps its tight cadence: its audio would starve at
     * 75 ms intervals. The generous supervision timeout is its shield. */
    if (rtc_params_active) {
        return;
    }

    k_sem_reset(&param_updated_sem);
    int err = bt_conn_le_param_update(ble_ctx.conn,
                    busy ? &conn_params_wifi_busy : &conn_params_default);
    if (err) {
        if (err != -EALREADY) {
            LOG_DBG("wifi-busy param update (%d) failed: %d", busy, err);
            wifi_busy_params = false;
        }
        return;
    }
    if (!busy) {
        return;
    }

    if (wifi_params_relaxed()) {
        return;
    }

    /* Wait for the update before the RPU is powered. A change of timing
     * still in flight when the bring-up starts was lost on the bench, and
     * a link whose two sides disagree on the timing is dead: 4 of 14
     * AT+WIFI=on ended in a supervision timeout 16 s later, the reply to
     * the command included. The restore at wifi_off() needs no such care,
     * the radio is quiet there. */
    k_timepoint_t end = sys_timepoint_calc(WIFI_BUSY_PARAMS_WAIT);

    while (ble_ctx.conn) {
        k_timeout_t left = sys_timepoint_timeout(end);

        if (K_TIMEOUT_EQ(left, K_NO_WAIT) ||
            k_sem_take(&param_updated_sem, left) != 0) {
            LOG_WRN("wifi-busy conn params: no update in time");
            break;
        }
        if (wifi_params_relaxed()) {
            break;
        }
        /* An update that was not ours (the connect-time one on a young
         * link): ours is still to come. */
    }
}

void ble_request_rtc_conn_params(bool rtc)
{
    if (!ble_ctx.conn) {
        return;
    }

    int err = bt_conn_le_param_update(ble_ctx.conn,
                                      rtc ? &conn_params_rtc : &conn_params_default);
    if (err && err != -EALREADY) {
        LOG_DBG("conn param update (%s) failed: %d", rtc ? "rtc" : "default", err);
    } else {
        rtc_params_active = rtc;
    }
}

/* Reject connection parameters that are too aggressive */
static bool le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
    /* Require a coexistence-friendly minimum so WiFi AP bring-up (and the
     * RPU cold-boot recovery path, which can hold the radio for 10 s+)
     * can't supervise the link out. */
    if (param->timeout < 1600) {
        LOG_DBG("Clamping conn params: timeout %u", param->timeout);
        param->timeout = 1600;
        param->interval_min = 30;
        param->interval_max = 50;
        param->latency = 0;
        return true; /* accept the clamped counter-proposal (false = reject) */
    }

    LOG_DBG("accept: int=%u-%u lat=%u to=%u",
            param->interval_min, param->interval_max, param->latency, param->timeout);
    return true;
}

/* Security timeout handler */
static void security_timeout_handler(struct k_work *work)
{
    if (ble_ctx.conn) {
        char addr[BT_ADDR_LE_STR_LEN];
        bt_addr_le_to_str(bt_conn_get_dst(ble_ctx.conn), addr, sizeof(addr));
        LOG_WRN("sec timeout: %s", addr);
        bt_conn_disconnect(ble_ctx.conn, BT_HCI_ERR_AUTH_FAIL);
    }
}

/* Forward declarations */
static ssize_t cmd_recv_write(struct bt_conn *conn,
                              const struct bt_gatt_attr *attr,
                              const void *buf, uint16_t len,
                              uint16_t offset, uint8_t flags);
static void resp_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value);
static void file_data_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value);
static void audio_vis_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value);

/* GATT service definition */
BT_GATT_SERVICE_DEFINE(clip_svc,
    /* Primary Service */
    BT_GATT_PRIMARY_SERVICE(&svc_uuid.uuid),

    /* Command Receive Characteristic (Write) */
    BT_GATT_CHARACTERISTIC(&cmd_recv_uuid.uuid,
                           BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_WRITE_ENCRYPT,
                           NULL, cmd_recv_write, NULL),

    /* Response Send Characteristic (Notify) */
    BT_GATT_CHARACTERISTIC(&resp_send_uuid.uuid,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           NULL, NULL, NULL),
    BT_GATT_CCC(resp_ccc_cfg_changed,
                BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT),

    /* File Data Characteristic (Notify) */
    BT_GATT_CHARACTERISTIC(&file_data_uuid.uuid,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           NULL, NULL, NULL),
    BT_GATT_CCC(file_data_ccc_cfg_changed,
                BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT),

    /* Audio Visualization Characteristic (Notify) */
    BT_GATT_CHARACTERISTIC(&audio_vis_uuid.uuid,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           NULL, NULL, NULL),
    BT_GATT_CCC(audio_vis_ccc_cfg_changed,
                BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT),
);

/* CCC callback */
static void resp_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    ble_ctx.notify_enabled = (value & BT_GATT_CCC_NOTIFY);
    LOG_DBG("Notify: %d", ble_ctx.notify_enabled);

    /* Update transport when connection and notification are both ready */
    if (ble_ctx.notify_enabled && ble_ctx.conn) {
        transport_ble_update_connection(ble_ctx.conn, true);
        LOG_DBG("BLE: conn+notify ready");
    } else if (!ble_ctx.notify_enabled && ble_ctx.conn) {
        /* Notification disabled - clear transport */
        transport_ble_update_connection(ble_ctx.conn, false);
        LOG_DBG("BLE transport: notification disabled");
    }
    /* Note: if CCC is written before connection, transport will be set in connected() callback */
}

static void file_data_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    ble_ctx.file_data_notify_enabled = (value & BT_GATT_CCC_NOTIFY);
    LOG_DBG("File data notify: %d", ble_ctx.file_data_notify_enabled);
}

static void audio_vis_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    ble_ctx.audio_vis_notify_enabled = (value & BT_GATT_CCC_NOTIFY);
    LOG_DBG("Audio vis notify: %d", ble_ctx.audio_vis_notify_enabled);
}

/* Generate device name from FICR device ID */
static void generate_device_name(void)
{
    uint32_t device_id_low = nrf_ficr_deviceid_get(NRF_FICR, 0);
    uint16_t id_suffix = device_id_low & 0xFFFF;
    snprintf(ble_ctx.device_name, sizeof(ble_ctx.device_name),
             "Clip %04X", id_suffix);
    LOG_DBG("Device name: %s", ble_ctx.device_name);
}

/* Advertising fast→slow timeout handler */
static void adv_timeout_handler(struct k_work *work)
{
	/* Skip if already connected (no advertising active) */
	if (ble_is_connected()) {
		return;
	}

	/* Drop to slow advertising when idle — applies to bonded AND unbonded.
	 * Slow adv is still discoverable/connitable (just ~1-2s to find vs
	 * instant); staying fast forever wastes too much idle current. */
	enum clip_state state = clip_event_get_state();
	if (state != CLIP_STATE_IDLE) {
		k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_FAST_TIMEOUT_MS));
		return;
	}

	LOG_INF("slow adv");
	is_fast_adv = false;
	bt_le_adv_stop();
	(void)bt_le_adv_start(&adv_param_slow, ad, ARRAY_SIZE(ad),
			      sd, ARRAY_SIZE(sd));
}

/* BLE inactivity timeout handler - disconnect after 5 minutes idle */
static void inactivity_timeout_handler(struct k_work *work)
{
	if (ble_ctx.conn) {
		bt_conn_disconnect(ble_ctx.conn,
				   BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

/* Advertising (re)start: after a disconnect, and every ADV_ENSURE_PERIOD
 * while disconnected (see above). */
static void adv_work_handler(struct k_work *work)
{
	int err;
	const struct bt_le_adv_param *param = ble_is_bonded()
		? &adv_param_slow : &adv_param_fast;

	ARG_UNUSED(work);

	if (ble_ctx.conn) {
		return;
	}

	err = bt_le_adv_start(param, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	k_work_reschedule(&adv_work, ADV_ENSURE_PERIOD);
	if (err == -EALREADY) {
		/* On, as it should be. The fast-to-slow switch keeps its own
		 * timer: pushed back here, an unbonded device would never
		 * leave the fast interval. */
		return;
	}
	if (err) {
		return;
	}

	/* Started now, after a disconnect or a connection attempt that was
	 * never established: the fast-to-slow timer starts with it. */
	k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_FAST_TIMEOUT_MS));
	is_fast_adv = true;
}

/* Bond count callback for checking existing bonds */
static void count_bond_cb(const struct bt_bond_info *info, void *user_data)
{
    int *count = (int *)user_data;
    (*count)++;
}

static void bond_addr_pack(const bt_addr_le_t *addr,
                           uint8_t out[BLE_BOND_ADDR_LEN])
{
    memcpy(out, addr->a.val, 6U);
    out[6] = addr->type;
}

static void bond_snapshot_cb(const struct bt_bond_info *info, void *user_data)
{
    struct ble_bond_snapshot *snap = (struct ble_bond_snapshot *)user_data;
    uint8_t addr[BLE_BOND_ADDR_LEN];

    bond_addr_pack(&info->addr, addr);
    ble_bond_snapshot_add(snap, addr);
}

uint32_t ble_conn_generation(void)
{
    return (uint32_t)atomic_get(&ble_conn_gen);
}

static void ble_conn_gen_bump(void)
{
    uint32_t v = (uint32_t)atomic_inc(&ble_conn_gen) + 1U;

    if (v == 0U) {
        v = 1U;
        atomic_set(&ble_conn_gen, (atomic_val_t)v);
    }
}

/* Persisted BT key path for a peer (same encoding as bt_settings_encode_key
 * with BT_ID_DEFAULT): "bt/keys/<addr reversed hex><type>". */
static void ble_key_path(const bt_addr_le_t *addr, char *path, size_t len)
{
    snprintf(path, len, "bt/keys/%02x%02x%02x%02x%02x%02x%u",
             addr->a.val[5], addr->a.val[4], addr->a.val[3],
             addr->a.val[2], addr->a.val[1], addr->a.val[0],
             (unsigned)addr->type);
}

#define BLE_KEY_REC_MAX 256U

struct ble_key_state {
    ssize_t state;   /* >0: present with length; 0: proven absent; <0: error */
    uint32_t len;
    uint32_t hash;
};

static uint32_t ble_key_hash(const uint8_t *buf, size_t len)
{
    uint32_t h = 2166136261u;

    for (size_t i = 0; i < len; i++) {
        h ^= buf[i];
        h *= 16777619u;
    }
    return h;
}

/* Read the persisted key record state for @p addr. Distinguishes a proven
 * absence (0), a present record (>0, with length + content fingerprint) and
 * a backend read error (<0). Never logs the record contents. */
static struct ble_key_state ble_persisted_key_state(const bt_addr_le_t *addr)
{
    struct ble_key_state st = { .state = -EINVAL, .len = 0U, .hash = 0U };
    char path[40];
    uint8_t buf[BLE_KEY_REC_MAX];

    if (addr == NULL) {
        return st;
    }
    ble_key_path(addr, path, sizeof(path));
    ssize_t len = settings_get_val_len(path);

    if (len < 0) {
        st.state = len;
        return st;
    }
    if (len == 0) {
        st.state = 0;
        return st;
    }
    if (len > (ssize_t)sizeof(buf)) {
        st.state = -EOVERFLOW;
        return st;
    }
    ssize_t rc = settings_load_one(path, buf, sizeof(buf));

    if (rc != len) {
        st.state = (rc < 0) ? rc : -EIO;
        memset(buf, 0, sizeof(buf));
        return st;
    }
    st.state = len;
    st.len = (uint32_t)len;
    st.hash = ble_key_hash(buf, (size_t)len);
    memset(buf, 0, sizeof(buf));
    return st;
}

struct ble_key_scan {
    uint8_t count;
    char names[CONFIG_BT_MAX_PAIRED + 2][24];
};

static int ble_key_scan_cb(const char *key, size_t len,
                           settings_read_cb read_cb, void *cb_arg,
                           void *param)
{
    struct ble_key_scan *scan = (struct ble_key_scan *)param;

    ARG_UNUSED(len);
    ARG_UNUSED(read_cb);
    ARG_UNUSED(cb_arg);
    if (scan != NULL && key != NULL &&
        scan->count < ARRAY_SIZE(scan->names)) {
        strncpy(scan->names[scan->count], key,
                sizeof(scan->names[0]) - 1);
        scan->names[scan->count][sizeof(scan->names[0]) - 1] = '\0';
        scan->count++;
    }
    return 0;
}

/* Probe that the settings store is readable at all (a backend open/read
 * failure must never be mistaken for "no keys left"). A missing settings
 * file (-ENOENT) is a valid empty store. */
static bool ble_settings_store_readable(void)
{
    ssize_t probe = settings_get_val_len("config/__probe");

    return probe >= 0 || probe == -ENOENT;
}

/* Returns 0 only when every persisted bt/keys record is proven deleted.
 * A delete error, a record that survives deletion, or an unreadable store
 * returns a negative error (fail closed). Never logs key contents. */
static int ble_persist_keys_gone(void)
{
    char path[64];
    struct ble_key_scan scan;
    int err = 0;

    if (!ble_settings_store_readable()) {
        return -EIO;
    }
    memset(&scan, 0, sizeof(scan));
    (void)settings_load_subtree_direct("bt/keys", ble_key_scan_cb, &scan);
    for (uint8_t i = 0; i < scan.count; i++) {
        int drc;

        snprintf(path, sizeof(path), "bt/keys/%s", scan.names[i]);
        drc = settings_delete(path);
        if (drc != 0 && drc != -ENOENT) {
            err = drc;
        }
        if (ble_settings_store_readable() &&
            settings_get_val_len(path) != 0) {
            err = err ? err : -EIO;
        }
    }
    if (err != 0) {
        return err;
    }
    memset(&scan, 0, sizeof(scan));
    (void)settings_load_subtree_direct("bt/keys", ble_key_scan_cb, &scan);
    if (scan.count != 0) {
        return -EIO;
    }
    return ble_settings_store_readable() ? 0 : -EIO;
}

static int ble_delete_persisted_key(const bt_addr_le_t *addr)
{
    char path[40];
    int err = 0;

    if (addr == NULL) {
        return -EINVAL;
    }
    ble_key_path(addr, path, sizeof(path));
    for (int i = 0; i < 3; i++) {
        struct ble_key_state st = ble_persisted_key_state(addr);

        if (st.state == 0) {
            /* Absent, but never hide a settings_delete error observed on
             * the way here: the caller verifies the result fail-closed. */
            return err;
        }
        if (st.state < 0) {
            err = (int)st.state;
        }
        int drc = settings_delete(path);

        if (drc != 0 && drc != -ENOENT) {
            err = drc;
        }
    }
    struct ble_key_state st = ble_persisted_key_state(addr);

    if (st.state == 0) {
        return err;
    }
    if (st.state < 0) {
        return (int)st.state;
    }
    return err != 0 ? err : -EIO;
}

enum owner_handoff_step {
    OWNER_OH_START = 0,
    OWNER_OH_STOP_WIFI,
    OWNER_OH_CLEAR,
};

/* Async tick state machine: never blocks or sleeps here (DHCP, recovery,
 * OTA, low-battery and BLE self-heal share the system queue). Runs on the
 * maintenance work queue instead so slow settings writes never stall
 * k_sys_work_q. Progress is a short k_work_reschedule(100 ms) poll while
 * WiFi converges; failures keep the persisted txn/gate closed and retry. */
static bool owner_txn_current(void)
{
    struct clip_reset_txn txn;

    if (owner_handoff_gen != 0U && config_reset_txn_owned(CLIP_RESET_OWNER,
                                                          owner_handoff_gen)) {
        return true;
    }
    if (config_reset_txn_get(&txn)) {
        if (txn.op != CLIP_RESET_OWNER) {
            return false;
        }
        owner_handoff_gen = txn.gen;
        return true;
    }
    return false;
}

static void owner_handoff_work_handler(struct k_work *work)
{
    int err = 0;

    ARG_UNUSED(work);

    if (config_reset_txn_is_quarantined()) {
        /* Unknown/corrupt persisted transaction: stay isolated; never guess
         * an OWNER handoff. Recovery is an explicit AT+FACTORY/PAIR reset. */
        owner_handoff_phase = OWNER_OH_START;
        return;
    }
    switch (owner_handoff_phase) {
    case OWNER_OH_START:
        wifi_udp_block();
        wifi_scan_cancel();
        at_server_invalidate_pending();
        {
            struct clip_reset_txn txn;

            if (config_reset_txn_get(&txn) && txn.op != CLIP_RESET_OWNER) {
                /* Another transaction (PAIR/FACTORY) owns the marker: never
                 * touch or finish it from the new-owner handoff. */
                owner_handoff_phase = OWNER_OH_START;
                owner_off_req_sent = false;
                return;
            }
        }
        err = config_owner_reset_persist_marker();
        if (err != 0) {
            break;
        }
        if (!owner_txn_current()) {
            return;
        }
        owner_off_req_sent = false;
        owner_off_gen = 0;
        owner_handoff_phase = OWNER_OH_STOP_WIFI;
        /* fall through */
    case OWNER_OH_STOP_WIFI:
        if (!owner_txn_current()) {
            owner_handoff_phase = OWNER_OH_START;
            owner_off_req_sent = false;
            return;
        }
        if (wifi_is_running() || wifi_on_pending()) {
            (void)wifi_sta_abort_connecting();
            if (!owner_off_req_sent) {
                uint32_t gen = 0U;

                if (wifi_request_mode_async_gen(WIFI_RADIO_MODE_OFF, &gen,
                                                NULL) == 0) {
                    owner_off_req_sent = true;
                    owner_off_gen = gen;
                }
            } else {
                int rc = 0;
                int wrc = owner_off_gen != 0U ?
                    wifi_wait_request_done(owner_off_gen, K_NO_WAIT, &rc) :
                    0;

                if (wrc == 0) {
                    owner_off_req_sent = false;
                    owner_off_gen = 0;
                    if (rc != 0) {
                        (void)0;
                    }
                } else if (wrc == -ESTALE) {
                    /* Completed and evicted from the done ring. */
                    owner_off_req_sent = false;
                    owner_off_gen = 0;
                }
            }
            if (wifi_recovery_terminal()) {
                /* Terminal recovery cannot converge by polling: keep the
                 * gate closed and retry slowly (no 100 ms spin). */
                (void)0;
                k_work_reschedule_for_queue(clip_maintenance_workq(),
                                            &owner_handoff_work,
                                            K_SECONDS(5));
                return;
            }
            k_work_reschedule_for_queue(clip_maintenance_workq(),
                                        &owner_handoff_work, K_MSEC(100));
            return;
        }
        if (clip_event_get_state() == CLIP_STATE_WIFI_SYNC) {
            (void)clip_post_event(CLIP_EVENT_WIFI_OFF);
            k_work_reschedule_for_queue(clip_maintenance_workq(),
                                        &owner_handoff_work, K_MSEC(100));
            return;
        }
        owner_off_req_sent = false;
        owner_off_gen = 0;
        owner_handoff_phase = OWNER_OH_CLEAR;
        /* fall through */
    case OWNER_OH_CLEAR:
    default:
        if (!owner_txn_current()) {
            owner_handoff_phase = OWNER_OH_START;
            return;
        }
        (void)wifi_sta_token_clear();
        wifi_set_mode_sta(false);
        {
            struct clip_reset_txn txn;
            enum clip_owner_resume_step step;

            if (!config_reset_txn_get(&txn)) {
                owner_handoff_phase = OWNER_OH_START;
                return;
            }
            step = clip_reset_txn_owner_resume_step(txn.op, txn.phase);
            /* A retry or boot resume at CONFIG/DONE must never re-run the
             * completed credential wipe or regress the strict adjacent
             * chain (DONE -> CONFIG would fail forever). */
            switch (step) {
            case CLIP_OWNER_STEP_CLEAR_AND_ADVANCE:
                err = config_clear_owner_credentials();
                if (err != 0) {
                    break;
                }
                err = config_reset_txn_advance(owner_handoff_gen,
                                               CLIP_RESET_OWNER,
                                               CLIP_RESET_PHASE_CONFIG);
                if (err != 0) {
                    break;
                }
                /* fall through */
            case CLIP_OWNER_STEP_ADVANCE_DONE:
                err = config_reset_txn_advance(owner_handoff_gen,
                                               CLIP_RESET_OWNER,
                                               CLIP_RESET_PHASE_DONE);
                break;
            case CLIP_OWNER_STEP_FINISH:
                /* DONE already persisted: finish only. */
                err = 0;
                break;
            default:
                err = -EINVAL;
                break;
            }
            if (err != 0) {
                break;
            }
        }
        err = config_reset_txn_finish(owner_handoff_gen, CLIP_RESET_OWNER);
        if (err != 0) {
            break;
        }
        owner_handoff_gen = 0;
        owner_handoff_phase = OWNER_OH_START;
        return;
    }
    (void)0;
    k_work_reschedule_for_queue(clip_maintenance_workq(),
                                &owner_handoff_work, K_SECONDS(1));
}

static void owner_handoff_kick(void)
{
    owner_handoff_phase = OWNER_OH_START;
    owner_off_req_sent = false;
    owner_off_gen = 0;
    owner_handoff_gen = 0;
    (void)k_work_reschedule_for_queue(clip_maintenance_workq(),
                                      &owner_handoff_work, K_NO_WAIT);
}
static void owner_prearm_cancel(void)
{
    bool clean = owner_prearm_clean;
    bool resume_udp = owner_prearm_resume_udp;
    uint32_t gen = owner_prearm_gen;

    if (!owner_prearm_active) {
        return;
    }
    owner_prearm_active = false;
    owner_prearm_clean = false;
    owner_prearm_resume_udp = false;
    owner_prearm_gen = 0;
    if (!clean) {
        return;
    }
    int drc = config_reset_txn_disarm(gen, CLIP_RESET_OWNER);

    if (drc != 0) {
        owner_handoff_kick();
        return;
    }
    /* Resume only on the committed operational mode; a state mismatch fails
     * closed rather than downgrading STA to unauthenticated AP. */
    if (resume_udp && wifi_udp_is_running() && wifi_is_operational()) {
        enum wifi_radio_mode mode = wifi_get_mode();
        if (mode == WIFI_RADIO_MODE_STA || mode == WIFI_RADIO_MODE_AP) {
            (void)wifi_udp_start(mode == WIFI_RADIO_MODE_STA);
        }
    }
}

void ble_owner_handoff_resume(void)
{
    struct clip_reset_txn txn;

    if (config_reset_txn_is_quarantined()) {
        return;
    }
    if (config_reset_txn_get(&txn)) {
        if (txn.op != CLIP_RESET_OWNER) {
            /* PAIR/FACTORY is resumed by the reset worker; never hijack. */
            return;
        }
        owner_handoff_kick();
        return;
    }
    if (config_owner_reset_pending() || config_owner_reset_active()) {
        owner_handoff_kick();
    }
}

bool ble_owner_command_allowed(void)
{
    if (ble_ctx.conn == NULL) {
        return false;
    }
    /* Submission is gated separately (cmd_recv_write/at_server); the reply
     * point only requires the bonded current owner at L2 so the reply to
     * the command that armed the handoff still goes out. */
    return ble_owner_cmd_allowed(true, owner_conn_bonded,
                                 bt_conn_get_security(ble_ctx.conn) >=
                                     BT_SECURITY_L2,
                                 false);
}

/* Connection callbacks */
static void connected(struct bt_conn *conn, uint8_t err)
{
    char addr[BT_ADDR_LE_STR_LEN];

    if (err) {
        LOG_WRN("Connection failed: err=%u", err);
        return;
    }

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
    ble_ctx.conn = bt_conn_ref(conn);
    ble_conn_gen_bump();
    mtu_exchanged = false;

    /* Update transport layer with new connection */
    /* Check if CCC was already written (it might have been written before connection callback) */
    if (ble_ctx.notify_enabled) {
        /* CCC already enabled - set transport as ready */
        transport_ble_update_connection(conn, true);
    } else {
        /* CCC not yet written - set transport but not ready */
        transport_ble_update_connection(conn, false);
        LOG_DBG("BLE transport: waiting for CCC");
    }

    /* Snapshot the bonded peers seen at connect time and check whether this
     * peer is one of them (address-based, not bond-count based). */
    owner_conn_bonded = false;
    ble_bond_snapshot_reset(&pairing_bond_snapshot);
    bt_foreach_bond(BT_ID_DEFAULT, bond_snapshot_cb, &pairing_bond_snapshot);
    bond_addr_pack(bt_conn_get_dst(conn), pairing_peer_addr);

    if (ble_bond_snapshot_contains(&pairing_bond_snapshot,
                                   pairing_peer_addr)) {
        owner_conn_bonded = true;
        LOG_INF("conn: %s (bonded)", addr);
        /* Already bonded: notify display immediately (no pairing_complete
         * callback will fire for re-encryption of an existing bond). */
        display_post_event(UI_EVENT_BONDED);
    } else {
        LOG_INF("conn: %s (new)", addr);
    }

    ble_notify_event("ble", "connected");

    /* Immediately require encryption. If no bond exists, this triggers
     * SMP pairing. If a bond exists, it triggers re-encryption with
     * the stored LTK. Devices that refuse will be disconnected in
     * security_changed().
     * Use work queue to avoid blocking in the connection callback.
     */
    k_work_schedule(&security_request_work, K_NO_WAIT);

    /* Delay MTU exchange until after security is established */
    k_work_schedule(&mtu_work, K_MSEC(1000));

    /* Start BLE inactivity timeout */
    k_work_reschedule(&inactivity_work,
		      K_MSEC(BLE_INACTIVITY_TIMEOUT_MS));
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    if (ble_ctx.conn == conn) {
        char addr[BT_ADDR_LE_STR_LEN];

        bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
        bt_conn_unref(ble_ctx.conn);
        ble_ctx.conn = NULL;
        ble_conn_gen_bump();
        ble_ctx.notify_enabled = false;
        ble_ctx.file_data_notify_enabled = false;
        ble_ctx.audio_vis_notify_enabled = false;
        owner_conn_bonded = false;
        rtc_params_active = false;

        /* Cancel security timeout */
        k_work_cancel_delayable(&security_timeout_work);
        k_work_cancel_delayable(&inactivity_work);
        k_work_cancel_delayable(&adv_timeout_work);

        LOG_INF("disc: %s r=0x%02x", addr, reason);

        owner_prearm_cancel();

        /* Any commands queued on the old BLE link must not execute later. */
        at_server_invalidate_pending();

        /* Clear transport layer */
        transport_ble_update_connection(NULL, false);

        /* Notify display that BLE disconnected */
        display_post_event(UI_EVENT_BLE_DISCONNECTED);

        /* Cancel OTA if in progress */
        clip_event_ota_cancel();

        ble_notify_event("ble", "disconnected");

        /* Clean up any ongoing transfer via work queue to avoid stack overflow
         * in BLE RX thread context (transfer_cancel -> storage_set_synced_files
         * requires significant stack space)
         */
        if (transfer_is_active()) {
            k_work_submit(&transfer_cancel_work);
        }

        /* Tear down any RTC session — BLE is the RTC lifeline */
        rtc_stream_ble_disconnected();

        /* Restart advertising via work queue */
        k_work_reschedule(&adv_work, K_NO_WAIT);
    }
}

/* Disconnect any connection that did not reach encryption level 2 */
static void security_changed(struct bt_conn *conn, bt_security_t level,
                             enum bt_security_err err)
{
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    /* Cancel security timeout */
    k_work_cancel_delayable(&security_timeout_work);

    LOG_INF("sec: %s lv=%d err=%d", addr, level, err);

    if (err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING) {
        /* Remote has a stale bond key that we no longer have locally.
         * Do NOT call bt_unpair() here - local bond is already absent,
         * calling it would erase any *other* valid local bonds.
         * Just disconnect; the phone will re-pair on the next connection.
         */
        (void)0;
        bt_conn_disconnect(conn, BT_HCI_ERR_PIN_OR_KEY_MISSING);
        return;
    }

    if (err == BT_SECURITY_ERR_AUTH_REQUIREMENT) {
        /* Re-encryption failed: most often the phone deleted the bond while
         * we still hold it. A single failed re-encryption must NOT delete
         * the owner's legitimate keys (a wrong or racing peer could
         * otherwise evict the owner). Just disconnect; an explicit
         * AT+PAIR=reset clears the bond when the user intends to. */
        (void)0;
        bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
        return;
    }

    if (err) {
        (void)0;
        bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
        return;
    }

    if (level < BT_SECURITY_L2) {
        (void)0;
        bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
        return;
    }

    LOG_INF("sec ok: %s lv=%d", addr, level);
}

/* Auto-confirm Just Works pairing */
static void pairing_confirm(struct bt_conn *conn)
{
	char addr[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

	LOG_INF("Pairing confirm: %s", addr);
	bt_conn_auth_pairing_confirm(conn);
}

static void pairing_cancel(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}

#if IS_ENABLED(CONFIG_BT_SMP_APP_PAIRING_ACCEPT)
/* Runs in SMP before pairing response/key exchange and before the stack's
 * bt_keys_store(). Persist the new-owner marker first; on write failure
 * reject pairing so no new bond can be stored without the marker. */
static enum bt_security_err pairing_accept(
    struct bt_conn *conn, const struct bt_conn_pairing_feat *const feat)
{
    uint8_t peer_addr[BLE_BOND_ADDR_LEN];
    struct ble_pairing_action act;

    if (conn == NULL) {
        return BT_SECURITY_ERR_UNSPECIFIED;
    }
#if IS_ENABLED(CONFIG_BT_BONDING_REQUIRED)
    /* auth_req bit 0 = Bonding_Flags (Core Spec Vol 3 Part H 3.6.1). */
    if (feat == NULL ||
        !ble_pairing_accept_allowed((feat->auth_req & 0x01U) != 0U)) {
        return BT_SECURITY_ERR_UNSPECIFIED;
    }
#else
    ARG_UNUSED(feat);
#endif
    bond_addr_pack(bt_conn_get_dst(conn), peer_addr);
    /* Snapshot the persisted key state BEFORE SMP stores the new keys. A
     * read error fails the pairing closed (cannot prove the write later). */
    {
        struct ble_key_state pre = ble_persisted_key_state(bt_conn_get_dst(conn));

        if (pre.state < 0) {
            (void)0;
            return BT_SECURITY_ERR_UNSPECIFIED;
        }
        pairing_pre_key_present = pre.state > 0;
        pairing_pre_key_len = pre.len;
        pairing_pre_key_hash = pre.hash;
        memcpy(pairing_pre_key_addr, peer_addr, BLE_BOND_ADDR_LEN);
        pairing_pre_key_valid = true;
    }
    ble_bond_pairing_action(&pairing_bond_snapshot, peer_addr, true, &act);
    if (!act.clear_sta_credentials && !act.regenerate_ap_password) {
        return BT_SECURITY_ERR_SUCCESS;
    }
    if (owner_prearm_active) {
        return BT_SECURITY_ERR_SUCCESS;
    }

    bool prior_pending = config_owner_reset_pending();
    bool resume_udp = wifi_udp_is_running();
    uint32_t gen = 0U;
    int err = config_owner_reset_prearm_gen(&gen);

    if (err != 0) {
        (void)0;
        return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
    }
    owner_prearm_active = true;
    owner_prearm_clean = !prior_pending;
    owner_prearm_resume_udp = resume_udp;
    owner_prearm_gen = gen;
    at_server_invalidate_pending();
    wifi_udp_invalidate_requests();
    return BT_SECURITY_ERR_SUCCESS;
}
#endif

static struct bt_conn_auth_cb auth_callbacks = {
    .cancel = pairing_cancel,
    .pairing_confirm = pairing_confirm,
#if IS_ENABLED(CONFIG_BT_SMP_APP_PAIRING_ACCEPT)
    .pairing_accept = pairing_accept,
#endif
};

/* Pairing info callbacks */
static void pairing_complete(struct bt_conn *conn, bool bonded)
{
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
    LOG_INF("paired: %s b=%d", addr, bonded);

    uint8_t peer_addr[BLE_BOND_ADDR_LEN];
    struct ble_pairing_action act;
    struct ble_pair_complete_plan plan;
    bool marker_write_ok = true;
    bool prearmed = owner_prearm_active ||
                    config_owner_reset_active();
    uint32_t pair_gen = owner_prearm_active ? owner_prearm_gen : 0U;

    bond_addr_pack(bt_conn_get_dst(conn), peer_addr);
    ble_bond_pairing_action(&pairing_bond_snapshot, peer_addr, bonded, &act);
    bool new_peer = act.clear_sta_credentials ||
                    act.regenerate_ap_password;

    /* SMP ignores bt_keys_store's return value: independently verify the
     * persisted key record (and the generic save result) before granting
     * owner rights. Any failure fails closed: no owner flag, no handoff
     * acceptance, unpair and disconnect. */
    int save_rc = -EIO;
    bool key_persisted = false;
    if (bonded) {
        for (int i = 0; i < 3; i++) {
            save_rc = settings_save();
            if (save_rc == 0) {
                break;
            }
        }
        struct ble_key_state ks = ble_persisted_key_state(bt_conn_get_dst(conn));
        bool pre_valid = pairing_pre_key_valid &&
                         memcmp(pairing_pre_key_addr, peer_addr,
                                BLE_BOND_ADDR_LEN) == 0;

        key_persisted = ble_key_write_proved(
            ks.state, ks.len, ks.hash, pre_valid && pairing_pre_key_present,
            pairing_pre_key_len, pairing_pre_key_hash);
        pairing_pre_key_valid = false;
        if (ks.state < 0) {
            (void)0;
        }
    }
    bool persist_ok = ble_pairing_persist_ok(bonded, save_rc, key_persisted);

    if (bonded && !persist_ok) {
        (void)0;
        owner_conn_bonded = false;
        at_server_invalidate_pending();
        wifi_udp_block();
        (void)bt_unpair(BT_ID_DEFAULT, bt_conn_get_dst(conn));
        int del_rc = ble_delete_persisted_key(bt_conn_get_dst(conn));
        pairing_pre_key_valid = false;
        owner_prearm_active = false;
        owner_prearm_clean = false;
        owner_prearm_resume_udp = false;
        owner_prearm_gen = 0;
        if (del_rc != 0) {
            (void)0;
        }
        if (new_peer && (prearmed || marker_write_ok || del_rc != 0)) {
            /* The new-owner marker is persisted, or a persisted key could
             * not be proven deleted: keep the gate closed and finish the
             * credential cleanup fail-closed. */
            owner_handoff_kick();
        }
        bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
        return;
    }

    if (bonded && new_peer) {
        int brc = config_owner_reset_begin_gen(&pair_gen);

        marker_write_ok = (brc == 0);
    }
    ble_pair_complete_policy(bonded, new_peer, marker_write_ok, prearmed,
                             &plan);

    if (!plan.accept_connection) {
        owner_conn_bonded = false;
        owner_prearm_active = false;
        owner_prearm_clean = false;
        owner_prearm_resume_udp = false;
        at_server_invalidate_pending();
        wifi_udp_block();
        if (bonded && !marker_write_ok) {
            (void)0;
            (void)bt_unpair(BT_ID_DEFAULT, bt_conn_get_dst(conn));
            int del_rc = ble_delete_persisted_key(bt_conn_get_dst(conn));

            if (del_rc != 0) {
                (void)0;
                owner_handoff_kick();
            }
        }
        if (!bonded) {
            LOG_ERR("pairing completed without bond");
        }
        if (plan.schedule_handoff) {
            /* Fail closed: keep the persisted txn/marker and finish cleanup. */
            owner_handoff_kick();
        }
        bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
        return;
    }

    owner_conn_bonded = plan.owner_conn_valid;
    if (plan.clear_sta_credentials || plan.regenerate_ap_password) {
        owner_prearm_active = false;
        owner_prearm_clean = false;
        owner_prearm_resume_udp = false;
        owner_prearm_gen = 0;
        at_server_invalidate_pending();
        wifi_udp_block();
    } else if (!plan.keep_marker) {
        owner_prearm_cancel();
    } else if (prearmed) {
        owner_handoff_kick();
    }

    if (plan.schedule_handoff) {
        owner_handoff_kick();
    }
    display_post_event(UI_EVENT_BONDED);
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
    (void)0;
    owner_prearm_cancel();
    bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
}

static struct bt_conn_auth_info_cb auth_info_callbacks = {
    .pairing_complete = pairing_complete,
    .pairing_failed = pairing_failed,
};

static struct bt_conn_cb conn_callbacks = {
    .connected = connected,
    .disconnected = disconnected,
    .le_param_updated = le_param_updated,
    .le_param_req = le_param_req,
    .security_changed = security_changed,
};

/* Write callback for command receive */
static ssize_t cmd_recv_write(struct bt_conn *conn,
                              const struct bt_gatt_attr *attr,
                              const void *buf, uint16_t len,
                              uint16_t offset, uint8_t flags)
{
    ARG_UNUSED(attr);
    ARG_UNUSED(flags);

    /* Only the current bonded owner at L2 (and no pending owner-reset
     * handoff) may submit commands; check the connection identity here and
     * again at the reply point. */
    if (conn == NULL || conn != ble_ctx.conn || !owner_conn_bonded ||
        bt_conn_get_security(conn) < BT_SECURITY_L2) {
        return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
    }
    if (config_owner_reset_active()) {
        /* While a reset/handoff gate is active, the bonded owner may still
         * drive only the minimal recovery set; at_server enforces the same
         * allowlist again. Everything else stays locked. USB CDC remains
         * the recovery channel when no bonded connection is up. */
        if (!at_server_is_reset_recovery_cmd(buf, len)) {
            return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
        }
    }

    /* Ignore offset for now */
    if (offset != 0) {
        LOG_DBG("Unexpected offset: %u", offset);
    }

    /* Validate length */
    if (len == 0 || len >= 256) {
        LOG_DBG("Invalid command length: %u", len);
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_PDU);
    }

    /* Submit to AT server queue */
    int ret = at_server_submit_cmd(buf, len, TRANSPORT_TYPE_BLE);
    if (ret != 0) {
        LOG_WRN("AT server submit failed: %d", ret);
        return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
    }

    /* Refresh BLE inactivity timeout on activity */
    ble_activity_refresh();

    return len;
}

/* Public API implementation */
int ble_init(void)
{
    int err;

    /* Generate device name */
    generate_device_name();

    /* Set GAP device name (shown after connection) */
    err = bt_set_name(ble_ctx.device_name);
    if (err) {
        return err;
    }

    /* Build advertising data dynamically */
    adv_flags = BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR;
    ad[0].type = BT_DATA_FLAGS;
    ad[0].data_len = sizeof(adv_flags);
    ad[0].data = &adv_flags;

    ad[1].type = BT_DATA_NAME_COMPLETE;
    ad[1].data_len = strlen(ble_ctx.device_name);
    ad[1].data = (uint8_t *)ble_ctx.device_name;

    /* Build scan response data with service UUID */
    bt_uuid_to_str(&svc_uuid.uuid, (char *)svc_uuid_bytes, sizeof(svc_uuid_bytes));
    sd[0].type = BT_DATA_UUID128_ALL;
    sd[0].data_len = sizeof(svc_uuid_bytes);
    sd[0].data = svc_uuid_bytes;

    /* Initialize work queues */
    k_work_init_delayable(&owner_handoff_work, owner_handoff_work_handler);
    k_work_init_delayable(&security_timeout_work, security_timeout_handler);
    k_work_init_delayable(&security_request_work, security_request_handler);
    k_work_init_delayable(&mtu_work, mtu_work_handler);
    k_work_init(&transfer_cancel_work, transfer_cancel_work_handler);
    k_work_init_delayable(&adv_timeout_work, adv_timeout_handler);
    k_work_init_delayable(&inactivity_work, inactivity_timeout_handler);

    /* Register connection callbacks */
    bt_conn_cb_register(&conn_callbacks);

    /* Register pairing/authentication callbacks. A registration failure
     * must abort BLE init rather than allow unprotected pairing without the
     * pre-persist owner marker / completion handlers. */
    int auth_err = bt_conn_auth_cb_register(&auth_callbacks);
    int info_err = bt_conn_auth_info_cb_register(&auth_info_callbacks);

    if (!owner_auth_registration_ready(auth_err, info_err)) {
        return auth_err != 0 ? auth_err : info_err;
    }

    /* Enable Bluetooth */
    err = bt_enable(NULL);
    if (err) {
        return err;
    }

    /* Load BT settings (bond keys). Guard with the watchdog: a corrupt
     * settings file (e.g. from repeated pair/unpair) blocks ~40s. */
    settings_load_watchdog_arm();
    settings_load_subtree("bt");
    settings_load_watchdog_disarm();

    /* If not bonded, switch display to pairing guide */
    if (!ble_is_bonded()) {
        display_post_event(UI_EVENT_PAIRING_SHOW);
    }

    /* Start advertising - always fast initially */
    (void)bt_le_adv_start(&adv_param_fast, ad, ARRAY_SIZE(ad),
                          sd, ARRAY_SIZE(sd));
    /* And keep it on while no peer is connected (ADV_ENSURE_PERIOD). */
    k_work_reschedule(&adv_work, ADV_ENSURE_PERIOD);

    /* Schedule switch to slow advertising (stays fast if unbonded) */
    k_work_schedule(&adv_timeout_work, K_MSEC(ADV_FAST_TIMEOUT_MS));
    is_fast_adv = true;


    return 0;
}

int ble_register_cmd_callback(ble_cmd_callback_t callback)
{
    if (callback) {
        cmd_callback = callback;
        return 0;
    }
    return -EINVAL;
}

/* Replies and events that are waiting for an ATT buffer. bt_gatt_notify()
 * blocks until a buffer is free, and the transfer thread outranks the AT
 * server thread, so it used to take every buffer as it freed: a command sent
 * during a BLE download was answered only when the download ended.
 * ble_send_file_data() steps aside while this is non-zero. */
static atomic_t g_replies_waiting;

int ble_send(const uint8_t *data, uint16_t len)
{
    int err = 0;
    uint16_t max_len;
    size_t offset = 0;
    int chunk_count = 0;
    struct bt_conn *conn = ble_ctx.conn;
    uint32_t gen;

    if (!conn || !ble_ctx.notify_enabled) {
        return -ENOTCONN;
    }
    /* Pin the original connection for the whole reply: a disconnect or
     * reconnect while the chunks are sent must abort the reply and never
     * write into the new peer. */
    bt_conn_ref(conn);
    gen = ble_conn_generation();

    /* Refresh inactivity timeout on outgoing data */
    ble_activity_refresh();

    /* MTU - 3 bytes ATT header = max notify payload */
    max_len = bt_gatt_get_mtu(conn) - 3;
    if (max_len == 0U || max_len > 512U) {
        max_len = 20U;
    }

    /* Split into chunks if needed */
    atomic_inc(&g_replies_waiting);
    while (offset < len)
    {
        size_t chunk_len = len - offset;

        if (conn != ble_ctx.conn || gen != ble_conn_generation() ||
            !ble_ctx.notify_enabled) {
            err = -ENOTCONN;
            break;
        }
        if (chunk_len > max_len) {
            chunk_len = max_len;
        }

        /* Response Send characteristic value is at attrs[4] */
        err = bt_gatt_notify(conn, &clip_svc.attrs[4],
                             data + offset, chunk_len);
        if (err) {
            break;
        }

        chunk_count++;
        offset += chunk_len;

        /* Small delay between chunks to allow controller to process */
        if (offset < len) {
            k_yield();
        }
    }

    atomic_dec(&g_replies_waiting);
    bt_conn_unref(conn);
    if (err) {
        return err;
    }
    LOG_DBG("Sent %d chunks, total %u bytes", chunk_count, (uint32_t)len);

    return 0;
}

int ble_send_on_gen(uint32_t conn_gen, const uint8_t *data, uint16_t len)
{
    if (conn_gen == 0U || conn_gen != ble_conn_generation() ||
        !ble_owner_command_allowed()) {
        return -ENOTCONN;
    }
    return ble_send(data, len);
}

int ble_notify_state_change(const char *state, const char *session_id, int duration)
{
    char buf[128];
    int len;

    if (!ble_ctx.conn || !ble_ctx.notify_enabled) {
        return -ENOTCONN;
    }

    if (duration >= 0) {
        len = snprintf(buf, sizeof(buf),
                       "{\"event\":\"state\",\"state\":\"%s\","
                       "\"session\":\"%s\",\"duration\":%d}",
                       state, session_id, duration);
    } else {
        len = snprintf(buf, sizeof(buf),
                       "{\"event\":\"state\",\"state\":\"%s\","
                       "\"session\":\"%s\"}",
                       state, session_id);
    }

    return ble_send(buf, len);
}

int ble_notify_mark(const char *session_id, int mark_count)
{
    char buf[96];
    int len;

    if (!ble_ctx.conn || !ble_ctx.notify_enabled) {
        return -ENOTCONN;
    }

    len = snprintf(buf, sizeof(buf),
                   "{\"event\":\"mark\",\"session\":\"%s\","
                   "\"mark_count\":%d}",
                   session_id, mark_count);

    return ble_send(buf, len);
}

int ble_notify_event(const char *name, const char *status)
{
    char buf[96];
    int len;

    if (!ble_ctx.conn || !ble_ctx.notify_enabled) {
        return -ENOTCONN;
    }

    len = snprintf(buf, sizeof(buf),
                   "{\"event\":\"%s\",\"status\":\"%s\"}",
                   name, status);

    LOG_INF("Event: %s=%s", name, status);
    return ble_send(buf, len);
}

int ble_send_file_data(const uint8_t *data, uint16_t len)
{
    int err;
    int retry_count = 0;
    const int max_retries = 3;
    static uint32_t total_sent = 0;
    static int64_t last_log_time = 0;

    if (!ble_ctx.conn) {
        return -ENOTCONN;
    }
    if (!ble_ctx.file_data_notify_enabled) {
        return -ENOTCONN;
    }

    /* Refresh inactivity timeout on outgoing file data */
    ble_activity_refresh();

    /* Let a waiting reply take the next buffer that frees (see
     * g_replies_waiting above). Sleeping, not yielding: this thread has the
     * higher priority. Bounded, so a count that never drops cannot stall the
     * download for good. */
    for (int i = 0; atomic_get(&g_replies_waiting) > 0 && i < 1000; i++) {
        k_sleep(K_MSEC(1));
    }

    /* Log progress every 100KB */
    total_sent += len;
    int64_t now = k_uptime_get();
    if (now - last_log_time >= 1000) {  /* Every 1 second */
        last_log_time = now;
    }

    /* Send as a single notification — protocol frames must not be split */
    retry_count = 0;
    do
    {
        /* File Data characteristic value is at attrs[7] */
        err = bt_gatt_notify(ble_ctx.conn, &clip_svc.attrs[7],
                             data, len);

        if (err == 0) {
            /* Yield to let higher-priority audio thread run */
            k_yield();
            break; /* Success */
        }

        /* Retry on temporary errors */
        if (err == -ENOMEM || err == -EAGAIN || err == -EBUSY) {
            retry_count++;
            if (retry_count < max_retries) {
                LOG_WRN("file notify fail (len=%u err=%d) retry %d/%d",
                        len, err, retry_count, max_retries);
                continue;
            }
        }

        /* Fatal error or retries exhausted */
        return err;

    } while (retry_count < max_retries);

    return 0;
}

int ble_send_stream_data(const uint8_t *data, uint16_t len)
{
    if (!ble_ctx.conn) {
        return -ENOTCONN;
    }
    if (!ble_ctx.file_data_notify_enabled) {
        return -ENOTCONN;
    }

    /* Refresh inactivity timeout on outgoing stream data */
    ble_activity_refresh();

    /* Single notification, no retry: RTC drops frames on TX backpressure
     * instead of blocking the realtime pipeline. File Data characteristic
     * value is at attrs[7]. */
    return bt_gatt_notify(ble_ctx.conn, &clip_svc.attrs[7], data, len);
}

bool ble_is_connected(void)
{
    return ble_ctx.conn != NULL;
}

bool ble_is_notify_enabled(void)
{
    return ble_ctx.notify_enabled;
}

bool ble_is_file_data_notify_enabled(void)
{
    return ble_ctx.file_data_notify_enabled;
}

bool ble_is_bonded(void)
{
    int bond_count = 0;
    bt_foreach_bond(BT_ID_DEFAULT, count_bond_cb, &bond_count);
    return bond_count > 0;
}

bool ble_is_audio_vis_subscribed(void)
{
    return ble_ctx.audio_vis_notify_enabled;
}

static void get_bond_addr_cb(const struct bt_bond_info *info, void *user_data)
{
    char *buf = (char *)user_data;
    if (buf[0] == '\0') {
        bt_addr_le_to_str(&info->addr, buf, 18);
    }
}

int ble_get_bond_addr(char *addr_buf, size_t len)
{
    if (len < 18) {
        return -EINVAL;
    }
    addr_buf[0] = '\0';
    bt_foreach_bond(BT_ID_DEFAULT, get_bond_addr_cb, addr_buf);
    return addr_buf[0] ? 0 : -ENOENT;
}

int ble_get_mac_str(char *buf, size_t len)
{
    if (buf == NULL || len < 18) {
        return -EINVAL;
    }

    /* Own identity (public) address — the MAC the phone sees. */
    bt_addr_le_t addrs[1];
    size_t count = ARRAY_SIZE(addrs);
    bt_id_get(addrs, &count);
    if (count == 0) {
        return -ENODATA;
    }

    bt_addr_le_to_str(&addrs[0], buf, len);   /* "xx:..:xx (public)" */
    char *sp = strchr(buf, ' ');
    if (sp) {
        *sp = '\0';                           /* keep just the MAC */
    }
    return 0;
}

struct ble_bond_collect {
    bt_addr_le_t addrs[CONFIG_BT_MAX_PAIRED];
    uint8_t count;
};

static void bond_collect_cb(const struct bt_bond_info *info, void *user_data)
{
    struct ble_bond_collect *c = (struct ble_bond_collect *)user_data;

    if (c->count < ARRAY_SIZE(c->addrs)) {
        bt_addr_le_copy(&c->addrs[c->count], &info->addr);
        c->count++;
    }
}

int ble_clear_bonds(void)
{
    struct ble_bond_collect bonds;
    int err;

    at_server_invalidate_pending();
    memset(&bonds, 0, sizeof(bonds));
    bt_foreach_bond(BT_ID_DEFAULT, bond_collect_cb, &bonds);
    err = bt_unpair(BT_ID_DEFAULT, NULL);
    if (err != 0) {
        (void)0;
    }
    /* Upstream bt_unpair ignores the settings delete error and clears RAM
     * anyway; explicitly remove and verify every persisted key record. The
     * known-address delete result is kept: a failed delete must fail this
     * call (and the reset worker retries) instead of being discarded. */
    int known_err = 0;

    for (uint8_t i = 0; i < bonds.count; i++) {
        int drc = ble_delete_persisted_key(&bonds.addrs[i]);

        if (drc != 0 && known_err == 0) {
            known_err = drc;
        }
    }
    bool ram_gone = !ble_is_bonded();
    int persist_rc = ble_persist_keys_gone();
    if (known_err != 0) {
        persist_rc = known_err;
    }
    if (!ble_unpair_persist_ok(ram_gone, persist_rc == 0)) {
        (void)0;
        return err != 0 ? err : (persist_rc != 0 ? persist_rc : -EIO);
    }
    return 0;
}

struct bt_conn *ble_get_connection(void)
{
    return ble_ctx.conn;
}

uint16_t ble_get_mtu(struct bt_conn *conn)
{
    if (!conn) {
        return 23;  /* Default BLE ATT MTU */
    }
    return bt_gatt_get_mtu(conn);
}

const char *ble_get_device_name(void)
{
    return ble_ctx.device_name;
}

char *ble_get_response_buffer(void)
{
    return response_buffer;
}

size_t ble_get_response_buffer_size(void)
{
    return sizeof(response_buffer);
}

int ble_send_response_buffer(size_t len)
{
    if (len == 0 || len > sizeof(response_buffer)) {
        return -EINVAL;
    }

    /* Null-terminate for safety */
    response_buffer[len] = '\0';

    return ble_send((uint8_t *)response_buffer, len);
}

int ble_send_audio_vis(const uint8_t *data, uint16_t len)
{
    int err;
    uint16_t max_len;

    if (!ble_ctx.conn) {
        return -ENOTCONN;
    }
    if (!ble_ctx.audio_vis_notify_enabled) {
        return -ENOTCONN;
    }

    /* Refresh inactivity timeout on outgoing audio vis data */
    ble_activity_refresh();

    /* MTU - 3 bytes ATT header = max notify payload */
    max_len = bt_gatt_get_mtu(ble_ctx.conn) - 3;

    if (len > max_len) {
        len = max_len;
    }

    /* Audio Visualization characteristic value is at attrs[10] */
    err = bt_gatt_notify(ble_ctx.conn, &clip_svc.attrs[10], data, len);
    if (err) {
        return err;
    }

    return 0;
}

void ble_adv_restart_fast(void)
{
    if (ble_is_connected()) {
	return;
    }

    /* If already fast advertising, just extend the timeout */
    if (is_fast_adv) {
	k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_FAST_TIMEOUT_MS));
	LOG_INF("fast adv (extend)");
	return;
    }

    bt_le_adv_stop();
    int err = bt_le_adv_start(&adv_param_fast, ad, ARRAY_SIZE(ad),
				      sd, ARRAY_SIZE(sd));
    if (err == 0 || err == -EALREADY) {
	is_fast_adv = true;
    }

    /* Re-schedule switch to slow advertising */
    k_work_reschedule(&adv_timeout_work, K_MSEC(ADV_FAST_TIMEOUT_MS));
}

void ble_activity_refresh(void)
{
    if (ble_ctx.conn) {
	k_work_reschedule(&inactivity_work,
			  K_MSEC(BLE_INACTIVITY_TIMEOUT_MS));
    }
}
