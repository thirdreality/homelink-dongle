/*
 * HomeLink-616 extensions to the ported ble_server (NOT part of upstream ble_server.h).
 * Test/diagnostic accessors only; product code keeps using ble_server.h.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* TX notifications currently enabled by the connected client. */
bool hl_ble_server_subscribed(void);
/* Current ATT MTU (23 when not connected). */
uint16_t hl_ble_server_mtu(void);
/* One raw notification on TX under the TX lock, without chunk framing or the 50 ms pacing.
 * For coexistence stress only (P4.4). false when not connected/subscribed or the stack refused. */
bool hl_ble_server_notify_raw(const uint8_t *data, size_t len);
