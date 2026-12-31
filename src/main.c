/* Copyright (c) 2026 DrSpringy. SPDX-License-Identifier: Apache-2.0 */
/*
 * AmpOwl Bridge
 *
 * Listens to Victron Instant Readout broadcasts and passes them on, still encrypted, to up to three
 * iPhones or iPads that are connected to it. It holds no keys. For switching, settings, history and trends
 * it makes a paired connection to a device when a phone gives the device's PIN (link.c).
 * It listens only while someone wants the readings, so it uses very little the rest of the time.
 *
 * The packet and the UUIDs are also in the AmpOwl app (Bridge.swift). Keep them in step.
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

#include "link.h"
#include "packet.h"

#if DT_NODE_EXISTS(DT_NODELABEL(lora))
#include <zephyr/drivers/spi.h>
#endif

#define PACKET_VERSION 1
#define HEADER_LEN 9
/* Manufacturer data, with the company ID. A whole broadcast is 31 bytes. */
#define ADVERT_MAX 29
#define MAX_DEVICES 24
/* A device not heard for this long gives up its place, and isn't passed on any more. */
#define FORGET_MS (30 * 1000)
/* The same values again, so the app knows the device is still there. */
#define REPEAT_MS (15 * 1000)
#define TICK_MS 250
#define WATCHDOG_MS (60 * 1000)

/* The other connection is for a Victron device. */
#define MAX_PHONES (CONFIG_BT_MAX_CONN - 1)

static const struct bt_uuid_128 service_uuid = BT_UUID_INIT_128(BRIDGE_UUID(1));
static const struct bt_uuid_128 readings_uuid = BT_UUID_INIT_128(BRIDGE_UUID(2));
static const struct bt_uuid_128 period_uuid = BT_UUID_INIT_128(BRIDGE_UUID(3));
static const struct bt_uuid_128 link_uuid = BT_UUID_INIT_128(BRIDGE_UUID(4));

/* What was sent about a device to one phone. */
struct sent {
	int64_t at;
	uint32_t change;
};

struct device_slot {
	bool used;
	bt_addr_le_t addr;
	int8_t rssi;
	uint8_t len;
	uint8_t data[ADVERT_MAX];
	int64_t heard;
	/* Goes up each time the broadcast changes. Starts at 1. */
	uint32_t change;
	struct sent sent[CONFIG_BT_MAX_CONN];
};

static struct device_slot slots[MAX_DEVICES];
static uint8_t period_s[CONFIG_BT_MAX_CONN];
/* The Bluetooth thread fills the slots and the main thread sends them. */
static K_MUTEX_DEFINE(slots_lock);
static K_SEM_DEFINE(wake, 0, 1);

/* ---- Bluetooth service ---- */

static void subscription_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	k_sem_give(&wake);
}

static ssize_t write_period(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
			    uint16_t offset, uint8_t flags)
{
	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	uint8_t seconds = ((const uint8_t *)buf)[0];

	if (seconds < 1 || seconds > 60) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	period_s[bt_conn_index(conn)] = seconds;
	return len;
}

BT_GATT_SERVICE_DEFINE(bridge_service,
	BT_GATT_PRIMARY_SERVICE(&service_uuid),
	BT_GATT_CHARACTERISTIC(&readings_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(subscription_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(&period_uuid.uuid, BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE, NULL, write_period, NULL),
	/* Carries PINs, so only over an encrypted connection. iOS asks to pair the first time. */
	BT_GATT_CHARACTERISTIC(&link_uuid.uuid, BT_GATT_CHRC_WRITE | BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_WRITE_ENCRYPT, NULL,
			       link_write, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE_ENCRYPT),
);

const struct bt_gatt_attr *link_attr(void)
{
	return &bridge_service.attrs[7];
}

#define READINGS_ATTR (&bridge_service.attrs[2])

/* ---- Being found ---- */

static const struct bt_data advert[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BRIDGE_UUID(1)),
};

static atomic_t phones;

static int advertise(void)
{
	/* 546.25 ms: one of the intervals that Apple says iOS finds quickly. */
	struct bt_le_adv_param param = BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONN, 874, 890, NULL);
	struct bt_data scan_response[] = {
		BT_DATA(BT_DATA_NAME_COMPLETE, bt_get_name(), strlen(bt_get_name())),
	};
	int err = bt_le_adv_start(&param, advert, ARRAY_SIZE(advert), scan_response, ARRAY_SIZE(scan_response));

	return err == -EALREADY ? 0 : err;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (link_owns(conn)) {
		link_connected(conn, err);
		k_sem_give(&wake);
		return;
	}
	if (err) {
		k_sem_give(&wake);
		return;
	}
	uint8_t index = bt_conn_index(conn);

	period_s[index] = 1;
	k_mutex_lock(&slots_lock, K_FOREVER);
	for (int i = 0; i < MAX_DEVICES; i++) {
		slots[i].sent[index] = (struct sent){0};
	}
	k_mutex_unlock(&slots_lock);
	atomic_inc(&phones);
	k_sem_give(&wake);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (link_owns(conn)) {
		link_disconnected(conn, reason);
	} else {
		link_phone_gone(conn);
		atomic_dec(&phones);
	}
	k_sem_give(&wake);
}

static void recycled(void)
{
	/* Only now is the place free for another phone. */
	k_sem_give(&wake);
}

BT_CONN_CB_DEFINE(connection_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
	.security_changed = link_security_changed,
};

/* ---- Listening ---- */

struct found {
	const uint8_t *data;
	uint8_t len;
};

static bool find_victron(struct bt_data *item, void *user_data)
{
	struct found *found = user_data;

	/* Company 0x02E1, and 0x10 for a product's broadcast. */
	if (item->type == BT_DATA_MANUFACTURER_DATA && item->data_len >= 11 && item->data_len <= ADVERT_MAX &&
	    item->data[0] == 0xE1 && item->data[1] == 0x02 && item->data[2] == 0x10) {
		found->data = item->data;
		found->len = item->data_len;
		return false;
	}
	return true;
}

static void heard(const bt_addr_le_t *addr, int8_t rssi, uint8_t type, struct net_buf_simple *buf)
{
	struct found found = {0};

	bt_data_parse(buf, find_victron, &found);
	if (found.data == NULL) {
		return;
	}
	int64_t now = k_uptime_get();
	struct device_slot *slot = NULL, *free_slot = NULL, *weakest = NULL;

	k_mutex_lock(&slots_lock, K_FOREVER);
	for (int i = 0; i < MAX_DEVICES; i++) {
		if (slots[i].used && bt_addr_le_eq(&slots[i].addr, addr)) {
			slot = &slots[i];
			break;
		}
		if (free_slot == NULL && (!slots[i].used || now - slots[i].heard > FORGET_MS)) {
			free_slot = &slots[i];
		}
		if (weakest == NULL || slots[i].rssi < weakest->rssi) {
			weakest = &slots[i];
		}
	}
	/* On a crowded camp site, the vehicle's own devices are the near ones. */
	if (slot == NULL && free_slot == NULL && rssi >= weakest->rssi + 10) {
		free_slot = weakest;
	}
	if (slot == NULL && free_slot != NULL) {
		slot = free_slot;
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		bt_addr_le_copy(&slot->addr, addr);
	}
	if (slot != NULL) {
		if (slot->len != found.len || memcmp(slot->data, found.data, found.len) != 0) {
			memcpy(slot->data, found.data, found.len);
			slot->len = found.len;
			slot->change++;
		}
		slot->rssi = rssi;
		slot->heard = now;
	}
	k_mutex_unlock(&slots_lock);
}

bool find_heard(const uint8_t address[6], bt_addr_le_t *found)
{
	bool is_heard = false;

	k_mutex_lock(&slots_lock, K_FOREVER);
	for (int i = 0; i < MAX_DEVICES && !is_heard; i++) {
		if (!slots[i].used || k_uptime_get() - slots[i].heard > 2 * FORGET_MS) {
			continue;
		}
		is_heard = true;
		for (int b = 0; b < 6; b++) {
			is_heard = is_heard && slots[i].addr.a.val[5 - b] == address[b];
		}
		if (is_heard) {
			bt_addr_le_copy(found, &slots[i].addr);
		}
	}
	k_mutex_unlock(&slots_lock);
	return is_heard;
}

static K_MUTEX_DEFINE(listen_lock);
static bool is_listening;
static bool is_held;

static void listen(bool on)
{
	static const struct bt_le_scan_param param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		/* Without a pause, as each device sends only now and then. */
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_INTERVAL,
	};

	k_mutex_lock(&listen_lock, K_FOREVER);
	on = on && !is_held;
	if (on == is_listening) {
		k_mutex_unlock(&listen_lock);
		return;
	}
	int err = on ? bt_le_scan_start(&param, heard) : bt_le_scan_stop();

	if (err == 0 || err == -EALREADY) {
		is_listening = on;
	}
	k_mutex_unlock(&listen_lock);
}

void hold_listening(bool hold)
{
	is_held = hold;
	if (hold) {
		listen(false);
	} else {
		/* The main thread starts it again if it's wanted. */
		k_sem_give(&wake);
	}
}

/* ---- Passing on ---- */

struct tally {
	bool wanted;
};

static void count_wanted(struct bt_conn *conn, void *user_data)
{
	struct tally *tally = user_data;
	struct bt_conn_info info;

	if (bt_conn_get_info(conn, &info) == 0 && info.state == BT_CONN_STATE_CONNECTED &&
	    bt_gatt_is_subscribed(conn, READINGS_ATTR, BT_GATT_CCC_NOTIFY)) {
		tally->wanted = true;
	}
}

static void send_to(struct bt_conn *conn, void *user_data)
{
	struct bt_conn_info info;

	if (bt_conn_get_info(conn, &info) != 0 || info.state != BT_CONN_STATE_CONNECTED ||
	    !bt_gatt_is_subscribed(conn, READINGS_ATTR, BT_GATT_CCC_NOTIFY)) {
		return;
	}
	uint8_t index = bt_conn_index(conn);
	int64_t period_ms = period_s[index] * 1000;

	for (int i = 0; i < MAX_DEVICES; i++) {
		uint8_t packet[HEADER_LEN + ADVERT_MAX];
		uint16_t len = 0;
		uint32_t change = 0;
		int64_t now = k_uptime_get();

		k_mutex_lock(&slots_lock, K_FOREVER);
		struct device_slot *slot = &slots[i];
		struct sent *sent = &slot->sent[index];
		int64_t since = now - sent->at;

		if (slot->used && now - slot->heard < FORGET_MS &&
		    (sent->change == 0 || (slot->change != sent->change && since >= period_ms) ||
		     (slot->heard > sent->at && since >= MAX(period_ms, REPEAT_MS)))) {
			packet[0] = PACKET_VERSION;
			/* Bluetooth keeps addresses back to front. */
			for (int b = 0; b < 6; b++) {
				packet[1 + b] = slot->addr.a.val[5 - b];
			}
			packet[7] = (uint8_t)slot->rssi;
			packet[8] = (uint8_t)((now - slot->heard) / 1000);
			memcpy(&packet[HEADER_LEN], slot->data, slot->len);
			len = HEADER_LEN + slot->len;
			change = slot->change;
		}
		k_mutex_unlock(&slots_lock);

		if (len == 0) {
			continue;
		}
		/* iOS agrees on a larger size right after connecting. Until then, wait. */
		if (bt_gatt_get_mtu(conn) < len + 3) {
			return;
		}
		if (bt_gatt_notify(conn, READINGS_ATTR, packet, len) != 0) {
			return;
		}
		k_mutex_lock(&slots_lock, K_FOREVER);
		if (slot->used && slot->change >= change) {
			sent->at = now;
			sent->change = change;
		}
		k_mutex_unlock(&slots_lock);
	}
}

/* ---- The board ---- */

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

static void blink(int times)
{
	for (int i = 0; i < times; i++) {
		gpio_pin_set_dt(&led, 1);
		k_msleep(80);
		gpio_pin_set_dt(&led, 0);
		k_msleep(200);
	}
}

#if DT_NODE_EXISTS(DT_NODELABEL(lora))
/* The LoRa radio isn't used, but it starts awake and would use more than the rest of the board. */
static void sleep_lora(void)
{
	static const struct spi_dt_spec bus =
		SPI_DT_SPEC_GET(DT_NODELABEL(lora), SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB, 0);
	static const struct gpio_dt_spec busy = GPIO_DT_SPEC_GET(DT_NODELABEL(lora), busy_gpios);
	static const struct gpio_dt_spec reset = GPIO_DT_SPEC_GET(DT_NODELABEL(lora), reset_gpios);
	/* SetSleep, without keeping its settings. */
	uint8_t command[] = {0x84, 0x00};
	const struct spi_buf buf = {.buf = command, .len = sizeof(command)};
	const struct spi_buf_set tx = {.buffers = &buf, .count = 1};

	if (!spi_is_ready_dt(&bus) || !gpio_is_ready_dt(&busy) || !gpio_is_ready_dt(&reset)) {
		return;
	}
	gpio_pin_configure_dt(&busy, GPIO_INPUT);
	gpio_pin_configure_dt(&reset, GPIO_OUTPUT_ACTIVE);
	k_msleep(1);
	gpio_pin_set_dt(&reset, 0);
	for (int i = 0; i < 50 && (i < 5 || gpio_pin_get_dt(&busy)); i++) {
		k_msleep(1);
	}
	spi_write_dt(&bus, &tx);
}
#endif

static const struct device *const watchdog = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int watchdog_channel = -1;

static void start_watchdog(void)
{
	const struct wdt_timeout_cfg config = {
		.window = {.min = 0, .max = WATCHDOG_MS},
		.flags = WDT_FLAG_RESET_SOC,
	};

	if (!device_is_ready(watchdog)) {
		return;
	}
	watchdog_channel = wdt_install_timeout(watchdog, &config);
	if (watchdog_channel >= 0 && wdt_setup(watchdog, WDT_OPT_PAUSE_HALTED_BY_DBG) != 0) {
		watchdog_channel = -1;
	}
}

/* Phones stay paired after a restart. Before Bluetooth starts, as that needs the storage. */
static void open_storage(void)
{
	const struct flash_area *area;

	if (settings_subsys_init() == 0) {
		return;
	}
	/* Something else left its files here, such as the software the board came with. */
	if (flash_area_open(FIXED_PARTITION_ID(storage_partition), &area) == 0) {
		flash_area_flatten(area, 0, area->fa_size);
		flash_area_close(area);
	}
	sys_reboot(SYS_REBOOT_COLD);
}

/* "AmpOwl Bridge 3F2A", so two of them can be told apart. */
static void set_name(void)
{
	uint8_t id[8] = {0};
	char name[CONFIG_BT_DEVICE_NAME_MAX + 1];

	hwinfo_get_device_id(id, sizeof(id));
	snprintf(name, sizeof(name), "AmpOwl Bridge %02X%02X", id[6], id[7]);
	bt_set_name(name);
}

int main(void)
{
	if (gpio_is_ready_dt(&led)) {
		gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	}
#if DT_NODE_EXISTS(DT_NODELABEL(lora))
	sleep_lora();
#endif
	start_watchdog();
	open_storage();
	if (bt_enable(NULL) != 0) {
		blink(10);
		sys_reboot(SYS_REBOOT_COLD);
	}
	settings_load();
	set_name();
	link_start();
	/* Three blinks: it's running. */
	blink(3);

	while (true) {
		if (watchdog_channel >= 0) {
			wdt_feed(watchdog, watchdog_channel);
		}
		if (atomic_get(&phones) < MAX_PHONES) {
			/* Stops by itself with each connection. If it can't start yet, the next round tries again. */
			advertise();
		}
		struct tally tally = {0};

		bt_conn_foreach(BT_CONN_TYPE_LE, count_wanted, &tally);
		listen(tally.wanted);
		if (tally.wanted) {
			bt_conn_foreach(BT_CONN_TYPE_LE, send_to, NULL);
		}
		k_sem_take(&wake, tally.wanted ? K_MSEC(TICK_MS) : K_SECONDS(10));
	}
}
