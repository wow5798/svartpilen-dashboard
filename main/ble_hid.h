#pragma once

/*
 * Minimal HID-over-GATT (HOGP) server so iOS treats the dashboard as a HID
 * accessory and reconnects to it automatically, like other BLE remotes.
 *
 * It declares a consumer-control device (volume up/down only, not a
 * keyboard, so the iOS on-screen keyboard is unaffected) and NEVER sends an
 * input report. Includes the Device Information (PnP ID) and Battery
 * services that HOGP requires.
 *
 * Call after ble_svc_gap_init()/ble_svc_gatt_init() and before the NimBLE
 * host task starts. Returns 0 on success (NimBLE error code otherwise).
 */
int ble_hid_register(void);
