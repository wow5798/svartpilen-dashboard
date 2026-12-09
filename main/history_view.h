#pragma once

#include "lvgl.h"

/*
 * Ride history screen (swipe left from the dashboard): today and the past
 * days, newest first, with distance and riding time, plus this month's
 * total. Swipe up pages to older days (after the last page, back to
 * today), swipe right returns to back_screen, swipe down calls
 * screenshot (also on the detail and track views). Call from the LVGL
 * task only.
 */
lv_obj_t *history_view_create(lv_obj_t *back_screen, void (*screenshot)(void));

/* Screen reached by swiping left from the history (the settings screen).
   NULL (the default) leaves the left swipe unhandled. */
void history_view_set_forward(lv_obj_t *screen);
