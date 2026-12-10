#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * GoPro (HERO12/13, Open GoPro BLE API): at power-on the dashboard finds
 * the camera, connects to it as a BLE central (alongside the iPhone link),
 * sets the camera's date/time from the dashboard clock and starts video
 * recording. Recording is never stopped from here (the dashboard loses
 * power with the key); the camera stops it.
 *
 * First use: put the camera in pairing mode (Preferences > Wireless
 * Connections > Connect Device > GoPro Quik App). The first GoPro that
 * pairs is remembered (NVS) and later only that camera is used.
 *
 * On every connection the camera's recording state is asked first. While
 * it records nothing is sent (setting the time stops a recording).
 * Otherwise the date/time is set (waiting up to 5 s for the iPhone's
 * clock; skipped if it does not come) and recording is started.
 */

typedef enum {
    GOPRO_NONE,        /* not connected */
    GOPRO_CONNECTING,  /* connected, setting up */
    GOPRO_CONNECTED,   /* ready, not recording */
    GOPRO_RECORDING,
} ble_gopro_state_t;

/* State for the header badge; recording is polled every 3 s. Any task. */
ble_gopro_state_t ble_gopro_state(void);

/* Called from ble_time.c's sync callback (NimBLE host task). */
void ble_gopro_on_sync(uint8_t own_addr_type);

/* Forgets the remembered camera: erases its stored address, deletes the
   bond, disconnects it if connected and resumes scanning, so the next
   GoPro found pairs as a new camera. Returns false when no camera was
   remembered. Called from the settings screen (LVGL task). */
bool ble_gopro_forget(void);

/* Shooting modes (settings screen). The selected mode's settings are
   written to the camera on every connection, after the video preset
   group is loaded and before recording starts. A mode chosen while the
   camera records stops the recording, writes the mode and starts it
   again (a new file, a few seconds not recorded); one chosen while a
   connected camera is stopped is written and recording starts with it.
   The selection is kept in NVS. */
#define GOPRO_MODE_COUNT 4
int ble_gopro_mode(void);            /* selected mode 0..3, -1 = none */
void ble_gopro_set_mode(int mode);   /* 0..GOPRO_MODE_COUNT-1 */
