#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ride_history.h"

/*
 * Lean angle from an IMU on the board I2C bus (external connector):
 * an LSM6DSOX (0x6A/0x6B, preferred) or an MPU-6050 (0x68/0x69),
 * auto-detected at start. Each sensor has its own stored calibration.
 *
 * The sensor can be mounted in any orientation: a two-step calibration on
 * the lean screen teaches it the bike's axes (stored in NVS).
 *   1. Bike upright and still  -> imu_lean_calibrate(IMU_CAL_UPRIGHT)
 *   2. Bike leaned to the LEFT (side stand side)
 *                               -> imu_lean_calibrate(IMU_CAL_LEAN_LEFT)
 *
 * Lean = integrated roll rate (gyro), pulled slowly towards a reference:
 * the gravity tilt when stopped, or atan(speed * yaw rate / g) when moving
 * (speed from the CAN wheel speed). Positive = leaning right.
 */

typedef enum {
    IMU_CAL_UPRIGHT = 1,
    IMU_CAL_LEAN_LEFT = 2,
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
   bus is up. Returns ESP_ERR_NOT_FOUND when neither sensor answers. */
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

/* The corner with the largest held peak to one side since boot / reset,
   for the lean screen. A corner runs from 1.6 s
   before the lean passed IMU_CORNER_START_DEG to 1.6 s after it fell
   below IMU_CORNER_END_DEG (at most IMU_CORNER_POINTS points, 5 Hz),
   with its held peak (as the MAX values) and speed / RPM / gear there. */
#define IMU_CORNER_POINTS    160
#define IMU_CORNER_HZ        5
#define IMU_CORNER_START_DEG 15.0f
#define IMU_CORNER_END_DEG   5.0f

typedef struct {
    bool valid;
    float deg;              /* held peak, deg (>= IMU_CORNER_START_DEG) */
    float kmh;              /* at the peak; < 0 = unknown */
    uint16_t rpm;           /* 0 = engine off / no data */
    int8_t gear;            /* 0 = N, 1..6, -1 = unknown */
    uint16_t count;         /* points */
    uint16_t peak_index;
    float heading[IMU_CORNER_POINTS];   /* deg, integrated yaw, + = left */
    uint8_t kmh_pts[IMU_CORNER_POINTS];
    int8_t lean[IMU_CORNER_POINTS];     /* deg, + = right */
} imu_corner_t;

/* Copies the largest corner of side 0 = left, 1 = right into out when its
   sequence number differs from known_seq; returns the current one (0 =
   none yet). A reset clears it (valid = false, new number). */
uint32_t imu_lean_get_corner(int side, imu_corner_t *out, uint32_t known_seq);

/* Requests a calibration step; it averages about 1 s of samples. */
void imu_lean_calibrate(imu_cal_step_t step);

/* Clears the left/right peak lean and the largest corners. */
void imu_lean_reset_peaks(void);
