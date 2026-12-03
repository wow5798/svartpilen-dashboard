#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "host/ble_hs.h"

/*
 * Apple Media Service (AMS) client: the iPhone sends the title of the track
 * now playing. No app is needed; AMS is an iOS system service available on
 * the bonded, encrypted link that ble_time.c already holds.
 *
 * Flow per connection: discover AMS, find Entity Update, enable its
 * notifications, then register for Player / PlaybackInfo and Track / Title +
 * Duration. Each change arrives as an Entity Update notification.
 */

/* Starts the AMS discovery chain on an encrypted connection. Call when no
   other GATT procedure is running on it (after the CTS chain). */
void ble_ams_start(uint16_t conn_handle);

/* Forwarded from BLE_GAP_EVENT_NOTIFY_RX. Ignores other handles. */
void ble_ams_on_notify(uint16_t attr_handle, struct os_mbuf *om);

/* Forwarded from BLE_GAP_EVENT_DISCONNECT: clears the title. */
void ble_ams_on_disconnect(void);

/* Remaining time of the current track in whole seconds, extrapolated
   between iOS playback updates (stops while paused). False when there is no
   title, duration or playback info. Thread-safe. */
bool ble_ams_get_remaining(int *seconds);

/* Copies the current title (UTF-8, "" when none) and returns a counter that
   changes whenever the title changes. Thread-safe. */
uint32_t ble_ams_get_title(char *buf, size_t size);
