#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Minimal HID-over-GATT (HOGP) server so iOS treats the dashboard as a HID
 * accessory and reconnects to it automatically, like other BLE remotes.
 *
 * It declares a consumer-control device (volume up/down, next and previous
 * track; not a keyboard, so the iOS on-screen keyboard is unaffected). The
 * only reports ever sent are Next / Previous Track, from the DI0 button. Includes the Device
 * Information (PnP ID) and Battery services that HOGP requires.
 *
 * Call after ble_svc_gap_init()/ble_svc_gatt_init() and before the NimBLE
 * host task starts. Returns 0 on success (NimBLE error code otherwise).
 */
int ble_hid_register(void);

/* Connection tracking, called from the GAP event handler (ble_time.c). */
void ble_hid_on_encrypted(uint16_t conn_handle);
void ble_hid_on_disconnect(void);
void ble_hid_on_subscribe(uint16_t attr_handle, bool notify);

typedef enum {
    BLE_HID_KEY_NEXT_TRACK,
    BLE_HID_KEY_PREV_TRACK,
} ble_hid_media_key_t;

/* Sends the key (press + release) to the connected iPhone. Returns false
   when no HID host is connected/subscribed. Thread-safe. */
bool ble_hid_press_media_key(ble_hid_media_key_t key);
