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

/* The bike at a record moment (top speed, largest lean). */
typedef struct {
    bool valid;       /* false: not recorded (days before 2026-12-09) */
    int8_t gear;      /* 0 = N, 1..6, -1 = unknown */
    uint16_t rpm;     /* 0 = engine off / no data */
    float kmh;        /* wheel speed, < 0 = unknown */
    float lean;       /* deg, + = right; NAN = unknown */
} ride_moment_t;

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
    ride_moment_t at_max_kmh;     /* gear / rpm / lean at the top speed */
    ride_moment_t at_peak_left;   /* gear / rpm / speed at the largest lean */
    ride_moment_t at_peak_right;
} ride_day_t;

#define RIDE_HISTORY_MIN_M 100   /* shorter days are not kept */

/* The path around a largest lean, dead-reckoned from the gyro yaw rate
   and the wheel speed (no GPS: the shape of the corner, not a map).
   RIDE_TRACK_POINTS samples at RIDE_TRACK_HZ, about 10 s before and after
   the peak. */
#define RIDE_TRACK_HZ      5
#define RIDE_TRACK_POINTS  100
#define RIDE_TRACK_DAYS    30    /* days whose tracks are kept */

typedef struct {
    uint8_t valid;
    uint8_t peak_index;                    /* point of the peak */
    uint8_t heading[RIDE_TRACK_POINTS];    /* 360/256 deg steps from the first
                                              point, + = turned left */
    uint8_t kmh[RIDE_TRACK_POINTS];
    int8_t lean[RIDE_TRACK_POINTS];        /* deg, + = right */
} ride_track_t;

typedef struct {
    ride_track_t left;    /* around the largest left lean */
    ride_track_t right;
} ride_tracks_t;

/* Opens the partition and loads the days into RAM. */
esp_err_t ride_history_start(void);

/* Stores (replaces) a finished day. Days under RIDE_HISTORY_MIN_M (shown
   as 0.0 km) are not kept. Safe from any task except an ISR. */
void ride_history_record(const ride_day_t *day);

/* Stores the tracks of a day (only the RIDE_TRACK_DAYS newest days keep
   theirs). */
void ride_history_record_tracks(uint32_t date, const ride_tracks_t *tracks);

/* Reads the tracks of a stored day; false if there are none. */
bool ride_history_get_tracks(uint32_t date, ride_tracks_t *tracks);

/* Removes a stored day (RAM and flash). Returns false if not found. */
bool ride_history_delete(uint32_t date);

/* Number of stored days. */
int ride_history_count(void);

/* Copies up to max days, newest first, starting at index first. Returns
   the number copied. */
int ride_history_get(int first, ride_day_t *out, int max);

/* Sums (and largest peaks) over the stored days of month yyyymm. */
void ride_history_month_total(uint32_t yyyymm, ride_day_t *total);

/* Adds day into total: sums, and the larger of the peaks (with their
   moments). */
void ride_history_accumulate(ride_day_t *total, const ride_day_t *day);
