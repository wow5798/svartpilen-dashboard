#pragma once

#include "lvgl.h"

/*
 * Boot summary: at power-on, shows the newest stored ride day (distance,
 * riding time, top / average speed, largest lean per side) on its own
 * screen for 5 s or until tapped, then loads back_screen. The dashboard
 * is powered from the bike, so a summary cannot be shown when the key is
 * turned off; it is shown at the next power-on instead.
 *
 * Shows nothing and returns NULL when no day is stored yet (first boot).
 * Call after ride_history_start(), from the LVGL task only.
 */
lv_obj_t *boot_summary_show(lv_obj_t *back_screen);
