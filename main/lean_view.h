#pragma once

#include <stdbool.h>

#include "lvgl.h"

/*
 * Lean-angle screen: rear-view wireframe of the bike that tilts with the
 * lean angle, on a +/-60 degree scale. Call from the LVGL task only.
 *
 * The lean signal itself is not wired yet: the 0x12B lean bytes still need
 * a riding log to confirm their meaning and scale, so the bike stays
 * upright with "--°" until lean_view_set() is fed real data.
 */

/* Creates the screen; gesture_cb receives LV_EVENT_GESTURE from the area
   below the header. Returns the screen object. */
lv_obj_t *lean_view_create(lv_event_cb_t gesture_cb);

/* Sets the shown angle in degrees, positive = leaning right. valid=false
   shows the bike upright with "--°". Clamped to +/-60. */
void lean_view_set(bool valid, float deg);

/* Raw test mode (0x12B unconfirmed): tilts the bike by lean_raw at a
   provisional 0.1 degree per count and shows lean_raw / tilt_raw as raw
   numbers. valid=false (no fresh 0x12B) shows the bike upright. */
void lean_view_set_raw(bool valid, int lean_raw, int tilt_raw);
