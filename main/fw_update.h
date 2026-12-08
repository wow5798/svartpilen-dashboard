#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * Firmware update from the microSD card: UPDATE.BIN (the build's
 * lvgl_v9_demo.bin) in the card's root is written to the other OTA slot
 * at boot, renamed to UPDATED.BIN and the board restarts into it.
 *
 * Rollback: the new firmware has to run FW_CONFIRM_S seconds before it is
 * marked good; a reset or crash before that boots the previous one again
 * (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE).
 */

/* Applies path if it is a firmware for this project and differs from the
   running one. Returns ESP_OK without return when it restarts; otherwise
   the reason it did not. The SD card must be mounted (EXIO lock held). */
esp_err_t fw_update_from_file(const char *path, const char *done_path,
                              const char *bad_path);

/* Update progress for the screen: -1 = none, 0..100 = writing. */
int fw_update_progress(void);

/* Marks the running firmware good after it has run a while. Call once at
   boot. */
void fw_update_confirm_later(void);
