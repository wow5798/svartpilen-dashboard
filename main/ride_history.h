#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Daily ride history: distance and riding time per past day, kept in the
 * "history" NVS partition (one key per day, so a day is written once when
 * it closes and never rewrites the others). The current day lives in
 * trip_odometer until midnight / the next sync on a later date.
 */

typedef struct {
    uint32_t date;    /* yyyymmdd */
    uint32_t meters;
    uint32_t ride_s;  /* riding (>= 1 km/h; engine running before 2026-12-07) */
    uint32_t move_s;  /* moving (>= 3 km/h): for the average speed */
    /* Lean, counted only at >= 10 km/h (no side stand / parking tilt).
       Average lean per side = deg_s / s over the time leaned 5 deg or more
       to that side. */
    float lean_l_deg_s; /* integral of the left lean while >= 5 deg, deg*s */
    uint32_t lean_l_s;  /* time leaned left >= 5 deg, s */
    float lean_r_deg_s;
    uint32_t lean_r_s;
    float peak_left;  /* largest left lean of the day, deg (0 = none) */
    float peak_right; /* largest right lean of the day, deg */
    /* Average speed = fast_m / fast_s, only while at >= 50 km/h. */
    uint32_t fast_m;  /* distance at >= 50 km/h */
    uint32_t fast_s;  /* time at >= 50 km/h */
    float max_kmh;    /* top speed of the day (0 = none) */
} ride_day_t;

#define RIDE_HISTORY_MIN_M 100   /* shorter days are not kept */

/* Opens the partition and loads the days into RAM. */
esp_err_t ride_history_start(void);

/* Stores (replaces) a finished day. Days under RIDE_HISTORY_MIN_M (shown
   as 0.0 km) are not kept. Safe from any task except an ISR. */
void ride_history_record(const ride_day_t *day);

/* Removes a stored day (RAM and flash). Returns false if not found. */
bool ride_history_delete(uint32_t date);

/* Number of stored days. */
int ride_history_count(void);

/* Copies up to max days, newest first, starting at index first. Returns
   the number copied. */
int ride_history_get(int first, ride_day_t *out, int max);

/* Sums (and largest peaks) over the stored days of month yyyymm. */
void ride_history_month_total(uint32_t yyyymm, ride_day_t *total);

/* Adds day into total: sums, and the larger of the peaks. */
void ride_history_accumulate(ride_day_t *total, const ride_day_t *day);
