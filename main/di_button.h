#pragma once

#include "esp_err.h"

/*
 * Push button on the isolated digital input DI0 (wired DI0 - GND, COM open:
 * dry contact). DI0 reaches the ESP32 through the CH422G expander (EXIO0):
 * EXIO0 reads 0 while the button is pressed (optocoupler on, 4.7 k pull-up
 * otherwise). Over BLE HID, a short press sends "next track" (on release)
 * and a press held for 0.7 s sends "previous track".
 *
 * Call after the LCD/I2C init (waveshare_esp32_s3_rgb_lcd_init) so the I2C
 * bus and the CH422G are set up.
 */
esp_err_t di_button_start(void);

#include <stdbool.h>

/* Optional hook for a short press, called from the button task. Return
   true to consume the press (no "next track" is sent). Must not touch
   LVGL. */
typedef bool (*di_button_short_hook_t)(void);
void di_button_set_short_hook(di_button_short_hook_t hook);

/* Push button on DI1 (EXIO5, wired like DI0): the hook is called from the
   button task on each press (debounced). Must not touch LVGL. */
typedef void (*di_button_press_hook_t)(void);
void di_button_set_di1_hook(di_button_press_hook_t hook);
