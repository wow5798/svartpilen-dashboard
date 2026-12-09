#pragma once

#include <stdint.h>

#include <stdbool.h>

#include "imu_lean.h"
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
   shows the bike upright without the pointer. Clamped to +/-60. */
void lean_view_set(bool valid, float deg);

/* Peak lean since boot / MAX RESET: grey pointers on the scale;
   magnitudes in degrees, below 3 hides that side. */
void lean_view_set_peaks(float left_deg, float right_deg);

/* Largest corner to side 0 = left / 1 = right: its line (start heading
   up, coloured by lean) in a box above, its peak as "MAX L/R" with speed,
   RPM and gear beside it. NULL or !valid clears that side. */
void lean_view_set_corner(int side, const imu_corner_t *corner);

/* RPM bar and gear (0 = N, 1..6) top left, speed (km/h) under the
   buttons top right; invalid values show an empty bar / "-" / "--". */
void lean_view_set_engine(bool rpm_valid, uint32_t rpm, bool gear_valid, int gear,
                          bool speed_valid, float kmh);

/* Status / calibration hint line under the title. */
void lean_view_set_status(const char *text);
