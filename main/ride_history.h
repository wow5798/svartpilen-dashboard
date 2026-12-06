#pragma once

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
    uint32_t ride_s;  /* engine running */
    uint32_t move_s;  /* moving (>= 3 km/h): for the average speed */
} ride_day_t;

/* Opens the partition and loads the days into RAM. */
esp_err_t ride_history_start(void);

/* Stores (replaces) a finished day. Days with no distance and no riding
   time are ignored. Safe from any task except an ISR. */
void ride_history_record(uint32_t date, uint32_t meters, uint32_t ride_s,
                         uint32_t move_s);

/* Number of stored days. */
int ride_history_count(void);

/* Copies up to max days, newest first, starting at index first. Returns
   the number copied. */
int ride_history_get(int first, ride_day_t *out, int max);

/* Sum over the stored days whose date is in month yyyymm. */
void ride_history_month_total(uint32_t yyyymm, uint32_t *meters, uint32_t *ride_s,
                              uint32_t *move_s);
