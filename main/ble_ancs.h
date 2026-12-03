#pragma once

#include <stdint.h>

#include "host/ble_hs.h"

/*
 * Apple Notification Center Service (ANCS) client, verification build:
 * logs every new iPhone notification (app identifier, title, message) to
 * check what apps such as Google Maps send during navigation. Nothing is
 * shown on screen yet.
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
