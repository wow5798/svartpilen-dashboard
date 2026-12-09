#pragma once

#include <stdint.h>

/*
 * Screenshot transfer over BLE (GATT server), for a Web Bluetooth page in
 * the Bluefy browser on the iPhone (docs/shots.html). Read only: lists
 * the JPEGs on the SD card, sends one on request, deletes one.
 *
 * Service 5a1e0001-7b3c-4c8e-9d2f-6a1b2c3d4e5f
 *   LIST 5a1e0002-...  read:   "SS00012.JPG 102345\n" per file, newest first
 *   CTRL 5a1e0003-...  write:  "GET SS00012.JPG" or "DEL SS00012.JPG"
 *   DATA 5a1e0004-...  notify: [uint32 LE offset][bytes]...; offset
 *                              0xFFFFFFFF + uint32 size starts a file,
 *                              0xFFFFFFFE = error (not found / busy),
 *                              0xFFFFFFFD = deleted
 * LIST and CTRL need the passkey-authenticated (paired) link.
 */

/* Adds the service; call before the NimBLE host starts (with the other
   services). Returns 0 or a NimBLE error. */
int ble_shot_register(void);
