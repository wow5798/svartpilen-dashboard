#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "host/ble_hs.h"

/*
 * Apple Notification Center Service (ANCS) client. Every new iPhone
 * notification is logged (app identifier, title, message), and two kinds
 * are also published for the dashboard notice area: incoming calls (shown
 * while ringing) and LINE messages (latest one). See the getters below.
 *
 * iOS only forwards notifications after the user turns on "Share System
 * Notifications" for the accessory in Settings > Bluetooth; that switch
 * appears once the accessory subscribes to ANCS.
 */

/* Starts discovery on an encrypted connection when no other GATT procedure
   runs on it (called at the end of the AMS chain). */
void ble_ancs_start(uint16_t conn_handle);

/* Forwarded from BLE_GAP_EVENT_NOTIFY_RX. Ignores other handles. */
void ble_ancs_on_notify(uint16_t conn_handle, uint16_t attr_handle, struct os_mbuf *om);

/* Forwarded from BLE_GAP_EVENT_DISCONNECT. */
void ble_ancs_on_disconnect(void);

/* True while an incoming-call notification is present on the iPhone
   (ringing; cleared when the notification is removed, i.e. the call is
   answered, declined or ends). Copies the caller name/number into name
   ("" until the notification attributes arrive). Thread-safe. */
bool ble_ancs_call_active(char *name, size_t size);

/* Copies the latest LINE message as "sender: message" ("" once that
   notification is removed on the iPhone, i.e. read or cleared) and
   returns a counter that changes with every new or removed LINE message
   (0 = none since connect). When received_ms is non-NULL it receives the arrival time
   in esp_log_timestamp() milliseconds. Thread-safe. */
uint32_t ble_ancs_get_line(char *buf, size_t size, uint32_t *received_ms);

/* Counter for the most recent incoming call that has ended (answered,
   declined or missed; 0 = none since connect, or the missed-call
   notification was cleared on the iPhone). Copies the caller name into
   name and the number fallback (the notification's subtitle, else its
   message) into alt; either may be "". The record stays until a newer
   call ends. Thread-safe. */
uint32_t ble_ancs_get_last_call(char *name, size_t name_size,
                                char *alt, size_t alt_size);
