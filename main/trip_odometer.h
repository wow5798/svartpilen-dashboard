#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Today's riding distance (integrated from the CAN wheel speed) and riding
 * time (engine running, from the 0x120 RPM candidate), kept in NVS so they
 * survive power loss.
 *
 * - The day boundary follows the clock synced from the iPhone (CTS local
 *   time, taken as JST).
 * - Until the clock is synced after boot, distance and time go to an
 *   "unsynced" bucket. On sync it is added to the saved day if the date matches, or
 *   starts the new day otherwise.
 * - NVS is written at most every 60 s (and only after 100 m or 60 s of
 *   riding time), plus when the bike stops or the engine stops, and when
 *   the date is resolved or changes.
 */
esp_err_t trip_odometer_start(void);

typedef struct {
    bool calibrated;   /* false: speed scale unknown, distance not integrated */
    bool date_known;   /* false: before the first clock sync since boot */
    uint32_t date;     /* yyyymmdd of today's values, 0 while !date_known */
    double km;         /* today's distance (provisional while !date_known) */
    uint32_t ride_s;   /* today's engine-running time, seconds (same rule) */
    uint32_t move_s;   /* today's moving time (wheel speed >= 3 km/h), s */
} trip_odometer_view_t;

void trip_odometer_get(trip_odometer_view_t *view);

/* Current speed from the 0x12B wheel speed (front, or rear while the front
   reads 0). False while uncalibrated or without fresh 0x12B frames. */
bool trip_odometer_speed_kmh(double *kmh);
