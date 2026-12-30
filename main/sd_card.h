#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * microSD card in the board's TF slot (SPI: MOSI GPIO11, SCK GPIO12, MISO
 * GPIO13, CS on CH422G EXIO4), FAT, mounted at /sdcard. Holds a CSV copy
 * of the ride history (RIDES.CSV; the history partition in flash stays
 * the primary copy), screenshots (SHOTS/) and firmware updates
 * (UPDATE.BIN, see fw_update.h) and the 1 Hz lean-angle diagnostic
 * log (LEAN/LEANnnnn.CSV, one file per boot; see
 * docs/lean-log-guide.md). Without a card everything else runs as before.
 */

/* Starts the SD task: mounts the card and writes RIDES.CSV from the
   stored days. Call after ride_history_start(). */
esp_err_t sd_card_start(void);

/* Asks for RIDES.CSV to be rewritten (a day was recorded or deleted).
   Returns at once; the SD task does the writing. Safe from any task. */
void sd_card_request_export(void);

/* Hands an RGB565 screen image (heap_caps_malloc'd) to the SD task,
   which writes SHOTS/SSnnnnn.JPG and frees it. The buffer must be
   16-byte aligned (JPEG encoder input). Returns false (pixels
   still the caller's) without a card or while the previous one is being
   written. */
bool sd_card_save_screenshot(uint16_t *pixels, int width, int height);

/* Result of the last screenshot once written: its number, -1 = failed,
   0 = nothing new. Clears it. */
int sd_card_take_screenshot_result(void);

/* Screenshots for the BLE transfer: "SS00012.JPG 102345\n" per file,
   newest first (as many as fit in about 480 bytes). */
void sd_card_shot_list(char *out, size_t size);

/* Reads SHOTS/<name> (SSnnnnn.JPG) into a PSRAM buffer the caller frees
   with heap_caps_free. Blocks while the card is busy. */
esp_err_t sd_card_read_shot(const char *name, uint8_t **data, size_t *len);

/* Deletes SHOTS/<name> (SSnnnnn.JPG only) and refreshes the list.
   Blocks while the card is busy. ESP_ERR_NOT_FOUND when it is not there. */
esp_err_t sd_card_delete_shot(const char *name);

/* One 1 Hz lean-angle diagnostic row. Angles in degrees (+ = right),
   rates in deg/s, acc_norm in g, speed_kmh -1 when unknown. */
typedef struct {
    uint32_t timestamp_ms;   /* since boot */
    float lean, acc, ref, roll, yaw, speed_kmh, bias_u, str_s;
    float yaw_s, roll_s, acc_s, acc_norm_s, gyro_mag_s, still_s;
} sd_lean_row_t;

/* Queues a diagnostic row for the SD task (never blocks; rows are
   dropped without a card or when the queue is full). Safe from any task. */
void sd_card_lean_log(const sd_lean_row_t *row);

/* One raw IMU sample per IMU cycle (100 Hz) for replaying the lean filter
   after a ride: sensor axes, before calibration and bias removal. */
typedef struct {
    uint32_t timestamp_ms;   /* since boot */
    float acc[3];            /* g */
    float gyro[3];           /* deg/s, bias not removed */
    float lean;              /* filter output, deg, + = right */
    float speed_kmh;         /* -1 when unknown */
    uint16_t rpm;            /* 0 = engine off / no data */
} sd_raw_row_t;

/* Queues a raw sample for LEAN/RAWnnnn.CSV (same number as the LEAN file).
   Never blocks; dropped without a card or when the queue is full (the
   file then gets a "# dropped" line). Safe from any task. */
void sd_card_raw_log(const sd_raw_row_t *row);

/* Sets a description (sensor, calibration axes, gyro bias) written to the
   raw log as a "# ..." line when it opens and whenever it changes. */
void sd_card_raw_note(const char *text);

/* Card mounted. */
bool sd_card_mounted(void);
