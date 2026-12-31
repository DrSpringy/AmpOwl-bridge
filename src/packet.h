/* Copyright (c) 2026 DrSpringy. SPDX-License-Identifier: Apache-2.0 */
/* What the bridge and the app say to each other. Also in the AmpOwl app (Bridge.swift and
 * BridgeLink.swift). Keep them in step. */

#pragma once

#include <zephyr/bluetooth/uuid.h>

#define BRIDGE_UUID(n) BT_UUID_128_ENCODE(0x9E1A0000 + (n), 0x6F77, 0x4C0A, 0x9D51, 0x416D704F776CULL)

/* On the link characteristic, the first byte says what follows. */
enum link_kind {
	/* Both ways: a message on one of Victron's three channels (0 control, 1 last data, 2 data). */
	LINK_CHANNEL_MAX = 2,
	/* To the app, with a channel: more of this message follows. */
	LINK_MORE = 0x40,

	/* From the app: version 1, the device's address (6 bytes, front first), its PIN (4 bytes, low byte first). */
	LINK_OPEN = 0x80,
	LINK_CLOSE = 0x81,

	/* To the app. */
	LINK_CONTROL_INFO = 0x90,
	LINK_STEP = 0x91,
	LINK_READY = 0x92,
	LINK_CLOSED = 0x93,
};

enum link_step { STEP_CONNECTING = 1, STEP_PAIRING = 2, STEP_STARTING = 3 };

enum link_reason {
	REASON_LOST = 1,
	REASON_NOT_HEARD = 2,
	REASON_NO_CONNECTION = 3,
	REASON_PIN = 4,
	REASON_LOCKED = 5,
	REASON_UNSUPPORTED = 6,
	REASON_BUSY = 7,
	REASON_TOO_SLOW = 8,
};
