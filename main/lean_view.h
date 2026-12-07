#pragma once

#include <stdint.h>

#include <stdbool.h>

#include "lvgl.h"

/*
 * Lean-angle screen: rear-view wireframe of the bike that tilts with the
 * lean angle, on a +/-60 degree scale. Call from the LVGL task only.
 * The angle comes from the MPU-6050 (imu_lean); two buttons run its
 * calibration.
 */

/* Creates the screen; gesture_cb receives LV_EVENT_GESTURE from the area
   below the header, cal_cb LV_EVENT_CLICKED from the calibration buttons
   with user data 1 (UPRIGHT), 2 (LEAN R) or 3 (MAX RESET). Returns the screen object. */
lv_obj_t *lean_view_create(lv_event_cb_t gesture_cb, lv_event_cb_t cal_cb);

/* Sets the shown angle in degrees, positive = leaning right. valid=false
   shows the bike upright with "--°". Clamped to +/-60. */
void lean_view_set(bool valid, float deg);

/* Peak lean: grey pointer on the scale and "MAX L/R" labels; magnitudes
   in degrees, below 3 hides that side. */
void lean_view_set_peaks(float left_deg, float right_deg);

/* Speed (km/h, < 0 = unknown) and RPM (0 = none) when each peak was set,
   shown above the peak numbers. */
void lean_view_set_peak_context(float left_kmh, uint16_t left_rpm, float right_kmh,
                                uint16_t right_rpm);

/* Status / calibration hint line under the title. */
void lean_view_set_status(const char *text);
