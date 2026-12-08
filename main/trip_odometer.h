#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ride_history.h"

/*
 * Today's riding distance (integrated from the CAN wheel speed) and riding
 * time (wheel speed >= 1 km/h), kept in NVS so they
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
    uint32_t ride_s;   /* today's riding time (wheel speed >= 1 km/h), s */
    uint32_t move_s;   /* today's moving time (wheel speed >= 3 km/h), s */
    /* Today's lean (IMU), counted at >= 10 km/h: see ride_day_t. */
    float lean_l_deg_s; /* per side: integral of the lean while >= 5 deg */
    uint32_t lean_l_s;  /* per side: time leaned >= 5 deg */
    float lean_r_deg_s;
    uint32_t lean_r_s;
    float peak_left;   /* today's largest left / right lean, deg */
    float peak_right;
    uint32_t fast_m;   /* today's distance / time at >= 50 km/h */
    uint32_t fast_s;
    float max_kmh;     /* today's top speed */
    ride_moment_t at_max_kmh;     /* the bike at today's records */
    ride_moment_t at_peak_left;
    ride_moment_t at_peak_right;
} trip_odometer_view_t;

void trip_odometer_get(trip_odometer_view_t *view);

/* Today's tracks around the largest left / right lean (valid = 0: none). */
void trip_odometer_get_tracks(ride_tracks_t *tracks);

/* Clears today's values (distance, times, lean and speed figures) and
   saves. Done by the trip task within about 100 ms. */
void trip_odometer_clear_today(void);

/* Current speed from the 0x12B wheel speed (front, or rear while the front
   reads 0). False while uncalibrated or without fresh 0x12B frames. */
bool trip_odometer_speed_kmh(double *kmh);
