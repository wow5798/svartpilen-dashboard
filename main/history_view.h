#pragma once

#include "lvgl.h"

/*
 * Ride history screen (swipe left from the dashboard): today and the past
 * days, newest first, with distance and riding time, plus this month's
 * total. Swipe up / down pages through older / newer days, swipe right
 * returns to back_screen. Call from the LVGL task only.
 */
lv_obj_t *history_view_create(lv_obj_t *back_screen);
