#pragma once

#include "lvgl.h"

/*
 * Settings screen: swipe left twice from the dashboard (dashboard ->
 * history -> settings). Holds the GoPro controls: forget the remembered
 * camera, and choose from the camera's own presets (fetched on
 * connection) the one applied before each recording starts. Swipe
 * right returns to back_screen, swipe down calls screenshot. Call
 * from the LVGL task only.
 */
lv_obj_t *settings_view_create(lv_obj_t *back_screen, void (*screenshot)(void));
