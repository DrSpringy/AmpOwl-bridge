/* Copyright (c) 2026 DrSpringy. SPDX-License-Identifier: Apache-2.0 */
/* A connection to one Victron device at a time, on behalf of a phone. */

#pragma once

#include <stdbool.h>
#include <sys/types.h>
#include <zephyr/bluetooth/conn.h>

/* The address of a device heard lately, with its type. False if it isn't one. */
bool find_heard(const uint8_t address[6], bt_addr_le_t *found);

/* The link needs the radio for a moment to connect: no listening until it's done. */
void hold_listening(bool hold);

void link_start(void);
void link_phone_gone(struct bt_conn *phone);
/* True if this connection is the link's own, to a Victron device. */
bool link_owns(struct bt_conn *conn);
void link_connected(struct bt_conn *conn, uint8_t err);
void link_disconnected(struct bt_conn *conn, uint8_t reason);
void link_security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err);

struct bt_gatt_attr;
ssize_t link_write(struct bt_conn *phone, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
		   uint16_t offset, uint8_t flags);
