#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * Gets the date and time from an iPhone over BLE, with no dedicated app.
 *
 * The ESP32 advertises as a GAP peripheral. When the iPhone connects and
 * pairs (from iOS Settings > Bluetooth), the ESP32 acts as a GATT client on
 * that connection and reads Current Time Service 0x1805, characteristic
 * Current Time 0x2A2B. The value is written to the system clock with
 * settimeofday(), so the clock keeps running after disconnect. Every new
 * connection reads it again.
 *
 * CTS Current Time is the iPhone's local time. It is stored as-is with
 * TZ=UTC0, so localtime_r() returns the iPhone's local time for display.
 */
esp_err_t ble_time_start(void);

/* True once at least one valid Current Time value has been applied. */
bool ble_time_is_synced(void);

/* Pairing uses a 6-digit passkey shown on the dashboard and typed on the
   iPhone (MITM protection); unauthenticated links are refused. Returns
   the passkey to show while a pairing waits for it, -1 otherwise. */
int ble_time_pairing_passkey(void);
