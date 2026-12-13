#pragma once

#include <stdbool.h>
#include <stdint.h>

/* GoPro auto-recording (Open GoPro, BLE).
 *
 * While the iPhone link runs, this module also acts as a BLE central:
 * it scans for a GoPro (control service 0xFEA6), pairs with the first
 * one it finds and remembers it, and on every connection asks for the
 * preset list, loads the preset chosen on the settings screen and
 * starts recording. Recording is stopped by this module only to change
 * the preset or from the DI0 toggle on the settings screen; otherwise
 * the camera stops when the bike's power goes.
 *
 * ble_gopro_on_sync() is called from the BLE sync callback (the own
 * address type is only known there). All other entry points are safe
 * to call from any task.
 */

typedef enum {
    GOPRO_NONE = 0,     /* no camera connected */
    GOPRO_CONNECTING,   /* connected, setup in progress */
    GOPRO_CONNECTED,    /* connected, not recording */
    GOPRO_RECORDING,    /* recording */
} ble_gopro_state_t;

/* One video-group preset as shown on the settings screen. */
#define GOPRO_PRESETS_MAX 12

typedef struct {
    int32_t id;         /* preset id (Load Preset parameter) */
    char title[28];     /* factory title or the camera's custom name */
    char spec[20];      /* e.g. "5.3K 30 FPS", empty when unknown */
} gopro_preset_info_t;

void ble_gopro_on_sync(uint8_t own_addr_type);
ble_gopro_state_t ble_gopro_state(void);

/* The remembered camera's video-group presets, fetched on connection.
   ble_gopro_presets_gen() changes whenever the list is rebuilt, so the
   settings screen can tell when to redraw its buttons. */
int ble_gopro_preset_count(void);
bool ble_gopro_preset_info(int index, gopro_preset_info_t *out);
uint32_t ble_gopro_presets_gen(void);

/* The video group's currently active preset id, -1 when unknown. */
int32_t ble_gopro_preset_active(void);

/* The preset chosen on the settings screen (persisted), -1 = use the
   camera's own current preset. Selecting takes effect at once: before
   recording starts, or by restarting a recording in progress. While
   stopped, any preset tap (the same one too) starts recording. */
int32_t ble_gopro_preset_selected(void);
void ble_gopro_select_preset(int32_t id);

/* DI0 on the settings screen: flips recording. While recording (or on
   its way there) it stops and holds recording off; while stopped it
   starts again with the chosen preset. Choosing a preset also ends the
   hold and starts recording. The hold is per connection: a reconnect
   records as usual. With no camera connected it scans hard for 30 s
   instead; the connection then sets the time and starts recording.
   Safe to call from any task. */
void ble_gopro_toggle_recording(void);

/* DI0 on the settings screen: selects the next preset in the camera's
   list (wrapping), which stops a recording, loads it and records again,
   or starts recording when stopped. With no camera connected it starts
   the 30 s connect search like ble_gopro_toggle_recording(). */
void ble_gopro_next_preset(void);

/* True while the 30 s connect search from the DI0 press runs. */
bool ble_gopro_searching(void);

/* True while recording is held off by the DI0 toggle. */
bool ble_gopro_recording_held(void);

/* Forgets the remembered camera (address, bond and preset choice) and
   rescans, so the next GoPro found pairs as new. Returns false when no
   camera was remembered. */
bool ble_gopro_forget(void);
