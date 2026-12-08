#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ride_history.h"

/*
 * Lean angle from an MPU-6050 on the board I2C bus (external connector,
 * address 0x68 or 0x69).
 *
 * The sensor can be mounted in any orientation: a two-step calibration on
 * the lean screen teaches it the bike's axes (stored in NVS).
 *   1. Bike upright and still  -> imu_lean_calibrate(IMU_CAL_UPRIGHT)
 *   2. Bike leaned to the RIGHT -> imu_lean_calibrate(IMU_CAL_LEAN_RIGHT)
 *
 * Lean = integrated roll rate (gyro), pulled slowly towards a reference:
 * the gravity tilt when stopped, or atan(speed * yaw rate / g) when moving
 * (speed from the CAN wheel speed). Positive = leaning right.
 */

typedef enum {
    IMU_CAL_UPRIGHT = 1,
    IMU_CAL_LEAN_RIGHT = 2,
} imu_cal_step_t;

typedef struct {
    bool detected;     /* sensor answered on I2C */
    bool calibrated;   /* axes known (both steps done) */
    bool valid;        /* lean value usable */
    float lean_deg;    /* positive = right */
    /* Largest lean held for 0.2 s at >= 10 km/h since boot / reset, deg. */
    float peak_left;
    float peak_right;  /* largest right lean, deg (>= 0) */
    /* Wheel speed (km/h, -1 = unknown), RPM (0 = engine off or no data)
       and gear at the moment each peak was set. */
    float peak_left_kmh;
    float peak_right_kmh;
    uint16_t peak_left_rpm;
    uint16_t peak_right_rpm;
    int8_t peak_left_gear;   /* 0 = N, 1..6, -1 = unknown */
    int8_t peak_right_gear;
    const char *message; /* status / calibration hint for the screen */
} imu_lean_view_t;

/* Probes the sensor and starts the 100 Hz task. Call after the board I2C
   bus is up. Returns ESP_ERR_NOT_FOUND when no MPU-6050 answers. */
esp_err_t imu_lean_start(void);

void imu_lean_get(imu_lean_view_t *view);

/* A held peak and the bike at that moment. */
typedef struct {
    float deg;      /* 0 = none */
    float kmh;      /* < 0 = unknown */
    uint16_t rpm;   /* 0 = engine off / no data */
    int8_t gear;    /* 0 = N, 1..6, -1 = unknown */
} imu_held_peak_t;

/* Largest left / right lean held for 0.2 s at >= 10 km/h since the last
   call (deg 0 = none), with speed / RPM / gear when it was reached, then
   starts over. For the ride history. */
void imu_lean_take_held_peaks(imu_held_peak_t *left, imu_held_peak_t *right);

/* Track capture: a held lean above the floor (the day's largest so far,
   set by the trip odometer) starts recording the path around it; the
   track is ready RIDE_TRACK_POINTS / 2 samples (10 s) after the peak. */
void imu_lean_set_track_floor(float left_deg, float right_deg);

/* A finished track for side 0 = left, 1 = right, and its peak (deg).
   Returns false when none is ready; a ready one is handed out once. */
bool imu_lean_take_track(int side, ride_track_t *track, float *peak_deg);

/* Requests a calibration step; it averages about 1 s of samples. */
void imu_lean_calibrate(imu_cal_step_t step);

/* Clears the left/right peak lean. */
void imu_lean_reset_peaks(void);
