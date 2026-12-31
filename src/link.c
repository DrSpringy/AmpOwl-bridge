/* Copyright (c) 2026 DrSpringy. SPDX-License-Identifier: Apache-2.0 */
/*
 * Switching, settings, history and trends through the bridge.
 *
 * Victron's own protocol for these runs between the app and the device. The bridge only makes the paired connection
 * and carries the messages, so it knows nothing about switching and never writes anything of its own.
 *
 * Who may use it: the app has to give the device's own Bluetooth PIN every time, and the device checks it, just as it
 * does for a phone right next to it. The PIN isn't kept: nothing is bonded with the device. The phone's connection has
 * to be encrypted, so the PIN can't be overheard. After three wrong PINs in a row the bridge refuses for a minute.
 */

#include "link.h"

#include <string.h>

#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include "packet.h"

#define VICTRON_UUID(n) BT_UUID_128_ENCODE(0x306B0000 + (n), 0xB081, 0x4037, 0x83DC, 0xE59FCC3CDFD0ULL)

#define OPEN_LEN 12
#define FRAME_MAX (CONFIG_BT_L2CAP_TX_MTU - 3)
#define SETUP_MS (25 * 1000)
/* The app says something every few seconds while it needs the device. */
#define IDLE_MS (60 * 1000)
#define PIN_TRIES 3
#define LOCK_MS (60 * 1000)

static const struct bt_uuid_128 service_uuid = BT_UUID_INIT_128(VICTRON_UUID(1));
static const struct bt_uuid_128 channel_uuid[] = {
	BT_UUID_INIT_128(VICTRON_UUID(2)),
	BT_UUID_INIT_128(VICTRON_UUID(3)),
	BT_UUID_INIT_128(VICTRON_UUID(4)),
};

enum state { IDLE, CONNECTING, PAIRING, SETTING_UP, READY, CLOSING };

/* Everything for a phone goes through one queue, so it stays in order. */
struct frame {
	struct bt_conn *to;
	uint8_t kind;
	uint8_t len;
	uint8_t data[FRAME_MAX];
};
K_MSGQ_DEFINE(frames, sizeof(struct frame), 16, 4);
static K_SEM_DEFINE(work, 0, 1);

/* Guards what's below. Never held while calling into Bluetooth. */
static K_MUTEX_DEFINE(lock);
static enum state state;
static struct bt_conn *phone;
static struct bt_conn *victron;
static uint32_t pin;
static int64_t deadline;
/* An open that waits for the previous device to hang up. */
static struct {
	bool waiting;
	struct bt_conn *phone;
	uint8_t address[6];
	uint32_t pin;
} next;
static bool close_wanted;
static enum link_reason close_reason;

static int wrong_pins;
static int64_t locked_until;

static uint16_t value_handle[3], ccc_handle[3];
static struct bt_gatt_subscribe_params subscriptions[3];
static int subscribed;
static struct bt_gatt_exchange_params mtu_params;
static struct bt_gatt_discover_params discover_params;
static struct bt_gatt_read_params read_params;

/* ---- To the phone ---- */

/* False if the phone can't keep up. Waiting here holds the device back, which is what should happen. */
static bool tell(struct bt_conn *to, uint8_t kind, const void *data, uint16_t len, k_timeout_t wait)
{
	/* Only the Bluetooth thread and the link's thread get here, each with its own. */
	struct frame frame = {.kind = kind, .len = MIN(len, FRAME_MAX)};

	if (to == NULL) {
		return true;
	}
	if (len > 0) {
		memcpy(frame.data, data, frame.len);
	}
	frame.to = bt_conn_ref(to);
	if (k_msgq_put(&frames, &frame, wait) != 0) {
		bt_conn_unref(frame.to);
		return false;
	}
	k_sem_give(&work);
	return true;
}

static void tell_code(struct bt_conn *to, uint8_t kind, uint8_t code)
{
	tell(to, kind, &code, 1, K_MSEC(500));
}

extern const struct bt_gatt_attr *link_attr(void);

static void send_frame(struct frame *frame)
{
	static uint8_t out[FRAME_MAX + 1];
	uint16_t mtu = bt_gatt_get_mtu(frame->to);
	uint16_t room = MIN(mtu > 4 ? mtu - 4 : 0, FRAME_MAX);
	uint16_t at = 0;

	if (room == 0) {
		return;
	}
	do {
		uint16_t n = MIN(room, frame->len - at);
		bool more = at + n < frame->len;

		out[0] = frame->kind | (more ? LINK_MORE : 0);
		memcpy(&out[1], &frame->data[at], n);
		if (bt_gatt_notify(frame->to, link_attr(), out, n + 1) != 0) {
			return;
		}
		at += n;
	} while (at < frame->len);
}

/* ---- Ending ---- */

/* Asks the link's thread to hang up and say why. The first reason counts. */
static void end(enum link_reason reason)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (state != IDLE && state != CLOSING && !close_wanted) {
		close_wanted = true;
		close_reason = reason;
	}
	k_mutex_unlock(&lock);
	k_sem_give(&work);
}

/* ---- Setting up the connection to the device ---- */

static uint8_t notified(struct bt_conn *conn, struct bt_gatt_subscribe_params *params, const void *data, uint16_t len)
{
	if (data == NULL) {
		return BT_GATT_ITER_STOP;
	}
	if (conn == victron && !tell(phone, params - subscriptions, data, len, K_SECONDS(5))) {
		end(REASON_TOO_SLOW);
	}
	return BT_GATT_ITER_CONTINUE;
}

static void subscribe_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params);

static void subscribe_next(void)
{
	struct bt_gatt_subscribe_params *params = &subscriptions[subscribed];

	*params = (struct bt_gatt_subscribe_params){
		.notify = notified,
		.subscribe = subscribe_done,
		.value = BT_GATT_CCC_NOTIFY,
		.value_handle = value_handle[subscribed],
		.ccc_handle = ccc_handle[subscribed],
	};
	atomic_set_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);
	if (bt_gatt_subscribe(victron, params) != 0) {
		end(REASON_UNSUPPORTED);
	}
}

static void subscribe_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	if (conn != victron || state != SETTING_UP) {
		return;
	}
	if (err) {
		end(REASON_UNSUPPORTED);
		return;
	}
	if (++subscribed < 3) {
		subscribe_next();
		return;
	}
	k_mutex_lock(&lock, K_FOREVER);
	state = READY;
	deadline = k_uptime_get() + IDLE_MS;
	k_mutex_unlock(&lock);
	tell(phone, LINK_READY, NULL, 0, K_SECONDS(1));
}

static uint8_t control_read(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params, const void *data,
			    uint16_t len)
{
	if (conn != victron || state != SETTING_UP) {
		return BT_GATT_ITER_STOP;
	}
	if (err || data == NULL) {
		end(REASON_UNSUPPORTED);
		return BT_GATT_ITER_STOP;
	}
	/* The app needs this before the first notification. */
	tell(phone, LINK_CONTROL_INFO, data, len, K_SECONDS(1));
	subscribed = 0;
	subscribe_next();
	return BT_GATT_ITER_STOP;
}

static uint8_t found_attribute(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			       struct bt_gatt_discover_params *params)
{
	static int channel;

	if (conn != victron || state != SETTING_UP) {
		return BT_GATT_ITER_STOP;
	}
	if (params->type == BT_GATT_DISCOVER_PRIMARY) {
		if (attr == NULL) {
			end(REASON_UNSUPPORTED);
			return BT_GATT_ITER_STOP;
		}
		const struct bt_gatt_service_val *service = attr->user_data;

		channel = -1;
		params->uuid = NULL;
		params->type = BT_GATT_DISCOVER_ATTRIBUTE;
		params->start_handle = attr->handle + 1;
		params->end_handle = service->end_handle;
		if (bt_gatt_discover(conn, params) != 0) {
			end(REASON_UNSUPPORTED);
		}
		return BT_GATT_ITER_STOP;
	}
	if (attr != NULL) {
		for (int i = 0; i < 3; i++) {
			if (bt_uuid_cmp(attr->uuid, &channel_uuid[i].uuid) == 0) {
				value_handle[i] = attr->handle;
				channel = i;
			}
		}
		if (channel >= 0 && bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CCC) == 0) {
			ccc_handle[channel] = attr->handle;
		}
		return BT_GATT_ITER_CONTINUE;
	}
	for (int i = 0; i < 3; i++) {
		if (value_handle[i] == 0 || ccc_handle[i] == 0) {
			end(REASON_UNSUPPORTED);
			return BT_GATT_ITER_STOP;
		}
	}
	read_params = (struct bt_gatt_read_params){
		.func = control_read,
		.handle_count = 1,
		.single = {.handle = value_handle[0], .offset = 0},
	};
	if (bt_gatt_read(conn, &read_params) != 0) {
		end(REASON_UNSUPPORTED);
	}
	return BT_GATT_ITER_STOP;
}

static void mtu_done(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	if (conn != victron || state != SETTING_UP) {
		return;
	}
	/* If the device doesn't want larger messages, the smallest work too. */
	memset(value_handle, 0, sizeof(value_handle));
	memset(ccc_handle, 0, sizeof(ccc_handle));
	discover_params = (struct bt_gatt_discover_params){
		.uuid = &service_uuid.uuid,
		.func = found_attribute,
		.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
		.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
		.type = BT_GATT_DISCOVER_PRIMARY,
	};
	if (bt_gatt_discover(conn, &discover_params) != 0) {
		end(REASON_UNSUPPORTED);
	}
}

static void passkey_entry(struct bt_conn *conn)
{
	if (conn == victron) {
		bt_conn_auth_passkey_entry(conn, pin);
	} else {
		bt_conn_auth_cancel(conn);
	}
}

static void pairing_cancelled(struct bt_conn *conn)
{
}

/* Only for the device. Phones pair without a code, as the bridge has no screen to show one. */
static const struct bt_conn_auth_cb device_pairing = {
	.passkey_entry = passkey_entry,
	.cancel = pairing_cancelled,
};

bool link_owns(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_CENTRAL;
}

void link_connected(struct bt_conn *conn, uint8_t err)
{
	hold_listening(false);
	if (err) {
		end(REASON_NO_CONNECTION);
		return;
	}
	k_mutex_lock(&lock, K_FOREVER);
	bool wanted = state == CONNECTING && !close_wanted;

	if (wanted) {
		state = PAIRING;
	}
	k_mutex_unlock(&lock);
	if (!wanted) {
		/* The link's thread hangs up. */
		k_sem_give(&work);
		return;
	}
	tell_code(phone, LINK_STEP, STEP_PAIRING);
	/* The PIN is asked for every time, so nothing is kept. */
	bt_conn_set_bondable(conn, false);
	if (bt_conn_auth_cb_overlay(conn, &device_pairing) != 0 || bt_conn_set_security(conn, BT_SECURITY_L3) != 0) {
		end(REASON_NO_CONNECTION);
	}
}

static void count_wrong_pin(void)
{
	if (++wrong_pins >= PIN_TRIES) {
		locked_until = k_uptime_get() + LOCK_MS;
		wrong_pins = 0;
	}
}

void link_security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	if (conn != victron || state != PAIRING) {
		return;
	}
	if (err == BT_SECURITY_ERR_AUTH_FAIL) {
		count_wrong_pin();
		end(REASON_PIN);
		return;
	}
	if (err == BT_SECURITY_ERR_UNSPECIFIED) {
		/* Also what's reported when the connection is lost half-way, which says nothing about the PIN. */
		return;
	}
	if (err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L3) {
		end(REASON_UNSUPPORTED);
		return;
	}
	wrong_pins = 0;
	k_mutex_lock(&lock, K_FOREVER);
	state = SETTING_UP;
	k_mutex_unlock(&lock);
	tell_code(phone, LINK_STEP, STEP_STARTING);
	mtu_params.func = mtu_done;
	if (bt_gatt_exchange_mtu(conn, &mtu_params) != 0) {
		end(REASON_NO_CONNECTION);
	}
}

void link_disconnected(struct bt_conn *conn, uint8_t reason)
{
	k_mutex_lock(&lock, K_FOREVER);
	bool ours = conn == victron;
	/* It may hang up on a wrong PIN without saying why. Fading away is something else. */
	bool refused = state == PAIRING && !close_wanted &&
		       (reason == BT_HCI_ERR_REMOTE_USER_TERM_CONN || reason == BT_HCI_ERR_AUTH_FAIL);
	enum link_reason why = close_wanted ? close_reason : refused ? REASON_PIN : REASON_LOST;
	bool tells = ours && state != CLOSING;
	struct bt_conn *to = phone;

	if (ours) {
		state = IDLE;
		phone = NULL;
		victron = NULL;
		close_wanted = false;
		pin = 0;
	}
	k_mutex_unlock(&lock);
	if (!ours) {
		return;
	}
	if (refused) {
		count_wrong_pin();
	}
	if (tells && why != 0) {
		tell_code(to, LINK_CLOSED, why);
	}
	if (to != NULL) {
		bt_conn_unref(to);
	}
	bt_conn_unref(conn);
	k_sem_give(&work);
}

/* ---- The link's own thread ---- */

static void open_next(void)
{
	static const struct bt_conn_le_create_param create = {
		.options = BT_CONN_LE_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_INTERVAL,
		/* 10 seconds */
		.timeout = 1000,
	};
	/* 10 ms apart, as pairing with a PIN takes over a hundred messages. 4 s of silence before it counts as lost. */
	static const struct bt_le_conn_param params = {
		.interval_min = 8, .interval_max = 8, .latency = 0, .timeout = 400};
	bt_addr_le_t address;
	enum link_reason problem = 0;

	k_mutex_lock(&lock, K_FOREVER);
	if (!next.waiting || state != IDLE) {
		k_mutex_unlock(&lock);
		return;
	}
	next.waiting = false;
	struct bt_conn *to = next.phone;

	next.phone = NULL;
	if (k_uptime_get() < locked_until) {
		problem = REASON_LOCKED;
	} else if (!find_heard(next.address, &address)) {
		problem = REASON_NOT_HEARD;
	} else {
		state = CONNECTING;
		phone = to;
		pin = next.pin;
		close_wanted = false;
		deadline = k_uptime_get() + SETUP_MS;
	}
	next.pin = 0;
	k_mutex_unlock(&lock);
	if (problem) {
		tell_code(to, LINK_CLOSED, problem);
		bt_conn_unref(to);
		return;
	}
	tell_code(to, LINK_STEP, STEP_CONNECTING);
	hold_listening(true);

	struct bt_conn *conn = NULL;
	int err = bt_conn_le_create(&address, &create, &params, &conn);

	if (err) {
		hold_listening(false);
		k_mutex_lock(&lock, K_FOREVER);
		state = IDLE;
		phone = NULL;
		pin = 0;
		k_mutex_unlock(&lock);
		tell_code(to, LINK_CLOSED, REASON_NO_CONNECTION);
		bt_conn_unref(to);
		return;
	}
	victron = conn;
}

static void hang_up(void)
{
	struct bt_conn *to = NULL, *conn = NULL;
	enum link_reason reason = 0;

	k_mutex_lock(&lock, K_FOREVER);
	if (state != IDLE && state != CLOSING && k_uptime_get() > deadline && !close_wanted) {
		close_wanted = true;
		close_reason = state == READY ? REASON_LOST : REASON_NO_CONNECTION;
	}
	if (close_wanted && state != IDLE && state != CLOSING && victron != NULL) {
		struct bt_conn_info info;
		/* A connection that never came up doesn't report its end. */
		bool gone = bt_conn_get_info(victron, &info) != 0 || info.state == BT_CONN_STATE_DISCONNECTED;

		to = phone;
		conn = victron;
		reason = close_reason;
		close_wanted = false;
		phone = NULL;
		if (gone) {
			victron = NULL;
			state = IDLE;
		} else {
			state = CLOSING;
		}
		k_mutex_unlock(&lock);
		if (gone) {
			hold_listening(false);
			bt_conn_unref(conn);
		} else {
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		if (reason != 0) {
			tell_code(to, LINK_CLOSED, reason);
		}
		if (to != NULL) {
			bt_conn_unref(to);
		}
		return;
	}
	k_mutex_unlock(&lock);
}

static void link_thread(void *a, void *b, void *c)
{
	static struct frame frame;

	while (true) {
		k_sem_take(&work, state == IDLE ? K_FOREVER : K_MSEC(500));
		while (k_msgq_get(&frames, &frame, K_NO_WAIT) == 0) {
			send_frame(&frame);
			bt_conn_unref(frame.to);
		}
		hang_up();
		open_next();
	}
}

K_THREAD_STACK_DEFINE(link_stack, 2560);
static struct k_thread link_thread_data;

void link_start(void)
{
	k_thread_create(&link_thread_data, link_stack, K_THREAD_STACK_SIZEOF(link_stack), link_thread, NULL, NULL, NULL,
			K_PRIO_PREEMPT(7), 0, K_NO_WAIT);
}

/* ---- From the phone ---- */

void link_phone_gone(struct bt_conn *conn)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (next.waiting && next.phone == conn) {
		next.waiting = false;
		next.phone = NULL;
		next.pin = 0;
		bt_conn_unref(conn);
	}
	bool ours = phone == conn;

	k_mutex_unlock(&lock);
	if (ours) {
		end(0);
	}
}

static uint8_t asks_open(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	if (len != OPEN_LEN || data[1] != 1 || sys_get_le32(&data[8]) > 999999) {
		return BT_ATT_ERR_VALUE_NOT_ALLOWED;
	}
	k_mutex_lock(&lock, K_FOREVER);
	bool busy = next.waiting || (state != IDLE && state != CLOSING);

	/* The same phone asking again gave up on the last one. */
	if (busy && !next.waiting && phone == conn) {
		close_wanted = true;
		close_reason = 0;
		busy = false;
	}
	if (!busy) {
		next.waiting = true;
		next.phone = bt_conn_ref(conn);
		memcpy(next.address, &data[2], 6);
		next.pin = sys_get_le32(&data[8]);
	}
	k_mutex_unlock(&lock);
	if (busy) {
		tell_code(conn, LINK_CLOSED, REASON_BUSY);
	}
	k_sem_give(&work);
	return 0;
}

ssize_t link_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len, uint16_t offset,
		   uint8_t flags)
{
	const uint8_t *data = buf;

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (flags & BT_GATT_WRITE_FLAG_PREPARE) {
		return BT_GATT_ERR(BT_ATT_ERR_NOT_SUPPORTED);
	}
	if (len < 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (data[0] == LINK_OPEN) {
		uint8_t err = asks_open(conn, data, len);

		return err ? BT_GATT_ERR(err) : len;
	}
	if (conn != phone) {
		/* Closing something that has already ended is fine. */
		return data[0] == LINK_CLOSE ? len : BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}
	if (data[0] == LINK_CLOSE) {
		end(0);
		return len;
	}
	if (data[0] > LINK_CHANNEL_MAX || len < 2) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	if (state != READY || victron == NULL || len - 1 > bt_gatt_get_mtu(victron) - 3) {
		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}
	deadline = k_uptime_get() + IDLE_MS;
	/* As the app does it itself: Victron's messages have their own flow control and answers. */
	if (bt_gatt_write_without_response(victron, value_handle[data[0]], &data[1], len - 1, false) != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}
	return len;
}
