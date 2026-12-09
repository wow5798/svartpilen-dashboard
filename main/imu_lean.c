#include "imu_lean.h"

#include <math.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "can_bus.h"
#include "trip_odometer.h"
#include "waveshare_rgb_lcd_port.h"

static const char *TAG = "imu";

/* MPU-6050 registers */
#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_GYRO_CONFIG  0x1B
#define REG_ACCEL_CONFIG 0x1C
#define REG_ACCEL_XOUT_H 0x3B
#define REG_PWR_MGMT_1   0x6B
#define REG_WHO_AM_I     0x75

#define ACCEL_LSB_PER_G   8192.0f  /* +/-4 g */
#define GYRO_LSB_PER_DPS  65.5f    /* +/-500 deg/s */

#define IMU_PERIOD_MS     10       /* 100 Hz */
#define IMU_I2C_TIMEOUT   20
#define IMU_TASK_STACK    4096
#define IMU_TASK_PRIORITY 4

#define CAL_SAMPLES       100      /* 1 s */
#define CAL_MAX_GYRO_DPS  4.0f     /* "still" during calibration */
#define CAL_MIN_LEAN_DEG  5.0f     /* step 2 must be leaned at least this */

#define TAU_STOPPED_S     0.5f     /* pull to gravity tilt when stopped */
#define TAU_MOVING_S      2.0f     /* pull to the turn reference when moving */
#define MOVING_KMH        5.0
#define G_MS2             9.80665f
#define DEG               (180.0f / (float)M_PI)

#define NVS_NAMESPACE     "imu"
#define NVS_KEY           "cal"
#define CAL_VERSION       1

typedef struct {
    uint32_t version;
    float up[3];
    float left[3];
    float fwd[3];
    float gyro_bias[3];
} imu_cal_t;

static i2c_master_dev_handle_t s_dev;
static imu_cal_t s_cal;
static bool s_calibrated;
static bool s_have_upright;       /* step 1 done (this session or stored) */
static volatile int s_cal_request;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static imu_lean_view_t s_view = {.message = "IMU NOT FOUND"};

/* Speed / RPM of the current sample, stored with a new peak. Written and
   read by the IMU task only. */
static float s_sample_kmh = -1.0f;
static uint16_t s_sample_rpm;
static int8_t s_sample_gear = -1;

#define RPM_FRESH_MS 500U   /* non-zero 0x120 RPM this recent: engine running */
#define GEAR_FRESH_MS 300U  /* 0x129 this recent (as the GEAR display) */
#define PEAK_MIN_KMH 10.0f  /* peaks only while riding (as the ride history) */

/* A peak counts only once the angle has been held for 0.2 s (20 samples
   at 100 Hz): the held angle is the smallest lean to that side over the
   last 0.2 s, so a one-off spike from a bump is not a record. */
#define PEAK_HOLD_SAMPLES 20
static float s_hold_buf[PEAK_HOLD_SAMPLES];  /* IMU task only */
static int s_hold_pos;
static int s_hold_run;   /* consecutive valid samples at >= PEAK_MIN_KMH */
/* Largest held angles since the last imu_lean_take_held_peaks() (ride
   history), under s_lock. */
static imu_held_peak_t s_taken_left;
static imu_held_peak_t s_taken_right;

/* ---- Track around a peak (IMU task, except the ready copies). ---- */
#define TRACK_DECIMATE   (1000 / IMU_PERIOD_MS / RIDE_TRACK_HZ)   /* samples per point */
#define TRACK_PRE        (RIDE_TRACK_POINTS / 2)

typedef struct {
    float heading;   /* deg, integrated yaw (+ = left) */
    float kmh;
    float lean;
} track_point_t;

static track_point_t s_ring[TRACK_PRE];   /* the last TRACK_PRE points */
static int s_ring_pos;
static int s_ring_count;
static int s_decimate;
static float s_heading;                  /* deg, since boot */
static float s_last_held[2];             /* from set_view: [0] left, [1] right */

typedef struct {
    bool active;
    float deg;
    int count;                           /* points filled */
    track_point_t pts[RIDE_TRACK_POINTS];
} capture_t;
static capture_t s_capture[2];
static volatile float s_track_floor[2];

/* Ready tracks, under s_lock. */
static ride_track_t s_ready_track[2];
static float s_ready_deg[2];
static bool s_ready[2];

void imu_lean_set_track_floor(float left_deg, float right_deg)
{
    s_track_floor[0] = left_deg;
    s_track_floor[1] = right_deg;
}

bool imu_lean_take_track(int side, ride_track_t *track, float *peak_deg)
{
    bool ok = false;
    portENTER_CRITICAL(&s_lock);
    if (s_ready[side]) {
        *track = s_ready_track[side];
        *peak_deg = s_ready_deg[side];
        s_ready[side] = false;
        ok = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

static void finish_capture(int side)
{
    capture_t *c = &s_capture[side];
    ride_track_t track = {.valid = 1, .peak_index = TRACK_PRE};
    const float h0 = c->pts[0].heading;
    for (int i = 0; i < RIDE_TRACK_POINTS; i++) {
        const track_point_t *p = &c->pts[i];
        track.heading[i] = (uint8_t)(lroundf((p->heading - h0) * 256.0f / 360.0f) & 0xFF);
        track.kmh[i] = (uint8_t)(p->kmh < 0.0f ? 0 : p->kmh > 255.0f ? 255 : lroundf(p->kmh));
        track.lean[i] = (int8_t)(p->lean > 90.0f ? 90 : p->lean < -90.0f ? -90
                                                     : lroundf(p->lean));
    }
    portENTER_CRITICAL(&s_lock);
    s_ready_track[side] = track;
    s_ready_deg[side] = c->deg;
    s_ready[side] = true;
    portEXIT_CRITICAL(&s_lock);
    c->active = false;
}

static void corner_sample(void);
static void corner_point(const track_point_t *point);

/* Every sample: integrates the heading; every TRACK_DECIMATE samples adds
   a point to the ring and to running captures. A held peak above the
   floor (and above a running capture's) restarts that side's capture
   around it. */
static void track_update(float yaw_dps, float dt, float kmh, float lean)
{
    s_heading += yaw_dps * dt;
    corner_sample();

    for (int side = 0; side < 2; side++) {
        const float held = s_last_held[side];
        capture_t *c = &s_capture[side];
        if (held > 0.0f && held > s_track_floor[side] &&
            (!c->active || held > c->deg)) {
            /* Pre-peak part: the ring, oldest first; padded with the
               oldest point (no movement) right after boot. */
            c->active = true;
            c->deg = held;
            c->count = TRACK_PRE;
            for (int i = 0; i < TRACK_PRE; i++) {
                const int have = s_ring_count;
                const int from = i - (TRACK_PRE - have);
                track_point_t p;
                if (have == 0) {
                    p = (track_point_t){s_heading, 0.0f, lean};
                } else if (from < 0) {
                    p = s_ring[(s_ring_pos - have + TRACK_PRE) % TRACK_PRE];
                    p.kmh = 0.0f;
                } else {
                    p = s_ring[(s_ring_pos - have + from + TRACK_PRE) % TRACK_PRE];
                }
                c->pts[i] = p;
            }
        }
    }

    if (++s_decimate < TRACK_DECIMATE) {
        return;
    }
    s_decimate = 0;
    const track_point_t point = {s_heading, kmh, lean};
    s_ring[s_ring_pos] = point;
    s_ring_pos = (s_ring_pos + 1) % TRACK_PRE;
    if (s_ring_count < TRACK_PRE) {
        s_ring_count++;
    }
    corner_point(&point);
    for (int side = 0; side < 2; side++) {
        capture_t *c = &s_capture[side];
        if (c->active) {
            c->pts[c->count++] = point;
            if (c->count >= RIDE_TRACK_POINTS) {
                finish_capture(side);
            }
        }
    }
}

/* ---- Largest corner per side, for the lean screen (IMU task, except the
        published copies). ---- */
#define CORNER_PRE  8    /* points (1.6 s) before the start */
#define CORNER_POST 8    /* points (1.6 s) after the end */

typedef struct {
    bool active;
    int below;           /* points below the end angle so far */
    imu_corner_t c;
} corner_cap_t;
static corner_cap_t s_corner_cap[2];
/* Published, under s_lock. */
static imu_corner_t s_corner[2];
static uint32_t s_corner_seq[2];

/* Keeps the finished corner if it beats the side's largest so far. */
static void corner_publish(int side)
{
    portENTER_CRITICAL(&s_lock);
    if (!s_corner[side].valid || s_corner_cap[side].c.deg > s_corner[side].deg) {
        s_corner[side] = s_corner_cap[side].c;
        s_corner[side].valid = true;
        s_corner_seq[side]++;
    }
    portEXIT_CRITICAL(&s_lock);
}

uint32_t imu_lean_get_corner(int side, imu_corner_t *out, uint32_t known_seq)
{
    portENTER_CRITICAL(&s_lock);
    const uint32_t seq = s_corner_seq[side];
    if (seq != known_seq) {
        *out = s_corner[side];
    }
    portEXIT_CRITICAL(&s_lock);
    return seq;
}

/* Every sample: follows the held peak of a running corner. */
static void corner_sample(void)
{
    for (int side = 0; side < 2; side++) {
        corner_cap_t *cap = &s_corner_cap[side];
        const float held = s_last_held[side];
        if (cap->active && held > cap->c.deg && cap->c.count > 0) {
            cap->c.deg = held;
            cap->c.kmh = s_sample_kmh;
            cap->c.rpm = s_sample_rpm;
            cap->c.gear = s_sample_gear;
            cap->c.peak_index = (uint16_t)(cap->c.count - 1);
        }
    }
}

/* Every point (5 Hz), after it went into the ring: starts, extends and
   ends the corners. One with a held peak under the start angle (a short
   flick) is dropped. */
static void corner_point(const track_point_t *point)
{
    for (int side = 0; side < 2; side++) {
        corner_cap_t *cap = &s_corner_cap[side];
        const float side_lean = side == 0 ? -point->lean : point->lean;
        const bool riding = point->kmh >= PEAK_MIN_KMH;
        if (!cap->active) {
            if (!riding || side_lean < IMU_CORNER_START_DEG) {
                continue;
            }
            cap->active = true;
            cap->below = 0;
            cap->c = (imu_corner_t){.kmh = -1.0f, .gear = -1};
            const int pre = s_ring_count < CORNER_PRE + 1 ? s_ring_count : CORNER_PRE + 1;
            for (int i = 0; i < pre; i++) {   /* the newest is this point */
                const track_point_t *p =
                    &s_ring[(s_ring_pos - pre + i + 2 * TRACK_PRE) % TRACK_PRE];
                const int n = cap->c.count++;
                cap->c.heading[n] = p->heading;
                cap->c.kmh_pts[n] = (uint8_t)(p->kmh < 0.0f ? 0 : p->kmh > 255.0f ? 255
                                              : lroundf(p->kmh));
                cap->c.lean[n] = (int8_t)(p->lean > 90.0f ? 90 : p->lean < -90.0f ? -90
                                          : lroundf(p->lean));
            }
            continue;
        }
        const int n = cap->c.count++;
        cap->c.heading[n] = point->heading;
        cap->c.kmh_pts[n] = (uint8_t)(point->kmh < 0.0f ? 0 : point->kmh > 255.0f ? 255
                                      : lroundf(point->kmh));
        cap->c.lean[n] = (int8_t)(point->lean > 90.0f ? 90 : point->lean < -90.0f ? -90
                                  : lroundf(point->lean));
        cap->below = (side_lean < IMU_CORNER_END_DEG || !riding) ? cap->below + 1 : 0;
        if (cap->below >= CORNER_POST || cap->c.count >= IMU_CORNER_POINTS) {
            if (cap->c.deg >= IMU_CORNER_START_DEG) {
                corner_publish(side);
            }
            cap->active = false;
        }
    }
}

/* Held angles after adding deg; 0 until 0.2 s of riding samples. */
static void hold_update(bool riding, float deg, float *left, float *right)
{
    *left = 0.0f;
    *right = 0.0f;
    if (!riding) {
        s_hold_run = 0;
        return;
    }
    s_hold_buf[s_hold_pos] = deg;
    s_hold_pos = (s_hold_pos + 1) % PEAK_HOLD_SAMPLES;
    if (s_hold_run < PEAK_HOLD_SAMPLES) {
        s_hold_run++;
    }
    if (s_hold_run < PEAK_HOLD_SAMPLES) {
        return;
    }
    float lo = s_hold_buf[0];
    float hi = s_hold_buf[0];
    for (int i = 1; i < PEAK_HOLD_SAMPLES; i++) {
        lo = fminf(lo, s_hold_buf[i]);
        hi = fmaxf(hi, s_hold_buf[i]);
    }
    *right = lo > 0.0f ? lo : 0.0f;   /* right the whole time, at least lo */
    *left = hi < 0.0f ? -hi : 0.0f;
}

/* RPM (0 = engine off / no data) and gear (0 = N, 1..6, -1 = unknown)
   of the current CAN snapshot. */
static void current_rpm_gear(uint16_t *rpm, int8_t *gear)
{
    *rpm = 0;
    *gear = -1;
    can_bus_snapshot_t data;
    if (!can_bus_get_snapshot(&data)) {
        return;
    }
    const uint32_t now = esp_log_timestamp();
    if (data.seen_rpm_nonzero && (uint32_t)(now - data.last_rpm_nonzero_ms) <= RPM_FRESH_MS) {
        *rpm = data.rpm_120;
    }
    if (data.seen_129 && (uint32_t)(now - data.last_rx_129_ms) <= GEAR_FRESH_MS &&
        data.gear_129 <= 6) {
        *gear = (int8_t)data.gear_129;
    }
}

static void set_view(bool valid, float deg, const char *message)
{
    float held_left;
    float held_right;
    hold_update(valid && s_sample_kmh >= PEAK_MIN_KMH, deg, &held_left, &held_right);
    s_last_held[0] = held_left;
    s_last_held[1] = held_right;
    portENTER_CRITICAL(&s_lock);
    s_view.valid = valid;
    s_view.lean_deg = deg;
    if (held_right > s_view.peak_right) {
        s_view.peak_right = held_right;
        s_view.peak_right_kmh = s_sample_kmh;
        s_view.peak_right_rpm = s_sample_rpm;
        s_view.peak_right_gear = s_sample_gear;
    }
    if (held_left > s_view.peak_left) {
        s_view.peak_left = held_left;
        s_view.peak_left_kmh = s_sample_kmh;
        s_view.peak_left_rpm = s_sample_rpm;
        s_view.peak_left_gear = s_sample_gear;
    }
    if (held_left > s_taken_left.deg) {
        s_taken_left = (imu_held_peak_t){held_left, s_sample_kmh, s_sample_rpm, s_sample_gear};
    }
    if (held_right > s_taken_right.deg) {
        s_taken_right = (imu_held_peak_t){held_right, s_sample_kmh, s_sample_rpm, s_sample_gear};
    }
    s_view.calibrated = s_calibrated;
    if (message != NULL) {
        s_view.message = message;
    }
    portEXIT_CRITICAL(&s_lock);
}

void imu_lean_get(imu_lean_view_t *view)
{
    portENTER_CRITICAL(&s_lock);
    *view = s_view;
    portEXIT_CRITICAL(&s_lock);
}

void imu_lean_take_held_peaks(imu_held_peak_t *left, imu_held_peak_t *right)
{
    portENTER_CRITICAL(&s_lock);
    *left = s_taken_left;
    *right = s_taken_right;
    s_taken_left = (imu_held_peak_t){0};
    s_taken_right = (imu_held_peak_t){0};
    portEXIT_CRITICAL(&s_lock);
}

void imu_lean_calibrate(imu_cal_step_t step)
{
    s_cal_request = (int)step;
}

void imu_lean_reset_peaks(void)
{
    portENTER_CRITICAL(&s_lock);
    s_view.peak_left = 0.0f;
    s_view.peak_right = 0.0f;
    s_view.peak_left_kmh = s_view.peak_right_kmh = -1.0f;
    s_view.peak_left_rpm = s_view.peak_right_rpm = 0;
    s_view.peak_left_gear = s_view.peak_right_gear = -1;
    for (int side = 0; side < 2; side++) {
        s_corner[side].valid = false;
        s_corner_seq[side]++;
    }
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), IMU_I2C_TIMEOUT);
}

static esp_err_t read_regs(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, IMU_I2C_TIMEOUT);
}

/* Accel in g and gyro in deg/s, sensor axes. */
static esp_err_t read_sample(float acc[3], float gyro[3])
{
    uint8_t raw[14];
    const esp_err_t err = read_regs(REG_ACCEL_XOUT_H, raw, sizeof(raw));
    if (err != ESP_OK) {
        return err;
    }
    for (int i = 0; i < 3; i++) {
        const int16_t a = (int16_t)((raw[2 * i] << 8) | raw[2 * i + 1]);
        const int16_t g = (int16_t)((raw[8 + 2 * i] << 8) | raw[8 + 2 * i + 1]);
        acc[i] = (float)a / ACCEL_LSB_PER_G;
        gyro[i] = (float)g / GYRO_LSB_PER_DPS;
    }
    return ESP_OK;
}

static float dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static bool normalize3(float v[3])
{
    const float n = sqrtf(dot3(v, v));
    if (n < 1e-6f) {
        return false;
    }
    v[0] /= n;
    v[1] /= n;
    v[2] /= n;
    return true;
}

static void load_cal(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    imu_cal_t cal;
    size_t size = sizeof(cal);
    if (nvs_get_blob(nvs, NVS_KEY, &cal, &size) == ESP_OK &&
        size == sizeof(cal) && cal.version == CAL_VERSION) {
        s_cal = cal;
        s_calibrated = true;
        s_have_upright = true;
        ESP_LOGI(TAG, "Calibration loaded: up=(%.2f %.2f %.2f) fwd=(%.2f %.2f %.2f)",
                 cal.up[0], cal.up[1], cal.up[2], cal.fwd[0], cal.fwd[1], cal.fwd[2]);
    }
    nvs_close(nvs);
}

static void save_cal(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGW(TAG, "Calibration not saved (NVS open failed)");
        return;
    }
    s_cal.version = CAL_VERSION;
    if (nvs_set_blob(nvs, NVS_KEY, &s_cal, sizeof(s_cal)) != ESP_OK ||
        nvs_commit(nvs) != ESP_OK) {
        ESP_LOGW(TAG, "Calibration not saved (NVS write failed)");
    }
    nvs_close(nvs);
}

/* Averages CAL_SAMPLES samples. False if the bike moved meanwhile. */
static bool average_still(float acc_avg[3], float gyro_avg[3])
{
    float acc[3];
    float gyro[3];
    memset(acc_avg, 0, sizeof(float) * 3);
    memset(gyro_avg, 0, sizeof(float) * 3);
    TickType_t wake = xTaskGetTickCount();
    for (int n = 0; n < CAL_SAMPLES; n++) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(IMU_PERIOD_MS));
        if (read_sample(acc, gyro) != ESP_OK) {
            return false;
        }
        for (int i = 0; i < 3; i++) {
            acc_avg[i] += acc[i] / CAL_SAMPLES;
            gyro_avg[i] += gyro[i] / CAL_SAMPLES;
        }
        const float g_raw[3] = {gyro[0] - s_cal.gyro_bias[0],
                                gyro[1] - s_cal.gyro_bias[1],
                                gyro[2] - s_cal.gyro_bias[2]};
        if (s_have_upright && sqrtf(dot3(g_raw, g_raw)) > CAL_MAX_GYRO_DPS * 3.0f) {
            return false;
        }
    }
    return true;
}

static void run_calibration(int step)
{
    float acc[3];
    float gyro[3];
    set_view(false, 0.0f, "CALIBRATING... HOLD STILL");
    if (!average_still(acc, gyro)) {
        set_view(false, 0.0f, "CAL FAILED: KEEP THE BIKE STILL");
        return;
    }

    if (step == IMU_CAL_UPRIGHT) {
        float up[3] = {acc[0], acc[1], acc[2]};
        if (!normalize3(up)) {
            set_view(false, 0.0f, "CAL FAILED: NO GRAVITY READING");
            return;
        }
        memcpy(s_cal.up, up, sizeof(up));
        memcpy(s_cal.gyro_bias, gyro, sizeof(s_cal.gyro_bias));
        s_have_upright = true;
        s_calibrated = false;
        ESP_LOGI(TAG, "Upright: up=(%.3f %.3f %.3f) gyro bias=(%.2f %.2f %.2f)",
                 up[0], up[1], up[2], gyro[0], gyro[1], gyro[2]);
        set_view(false, 0.0f, "STEP 2: LEAN THE BIKE RIGHT, TAP LEAN R");
        return;
    }

    if (!s_have_upright) {
        set_view(false, 0.0f, "DO STEP 1 FIRST: UPRIGHT");
        return;
    }
    /* Leaned right, the true vertical appears towards the bike's left. */
    float left[3];
    const float a_up = dot3(acc, s_cal.up);
    for (int i = 0; i < 3; i++) {
        left[i] = acc[i] - a_up * s_cal.up[i];
    }
    const float side = sqrtf(dot3(left, left));
    const float tilt_deg = atan2f(side, a_up) * DEG;
    if (tilt_deg < CAL_MIN_LEAN_DEG || !normalize3(left)) {
        set_view(false, 0.0f, "CAL FAILED: LEAN THE BIKE MORE (5 DEG+)");
        return;
    }
    float fwd[3];
    cross3(left, s_cal.up, fwd);
    normalize3(fwd);
    cross3(s_cal.up, fwd, left); /* exact orthogonal left */
    memcpy(s_cal.left, left, sizeof(left));
    memcpy(s_cal.fwd, fwd, sizeof(fwd));
    s_calibrated = true;
    save_cal();
    ESP_LOGI(TAG, "Lean right %.1f deg: fwd=(%.3f %.3f %.3f) left=(%.3f %.3f %.3f)",
             tilt_deg, fwd[0], fwd[1], fwd[2], left[0], left[1], left[2]);
    set_view(false, 0.0f, "CALIBRATED");
}

static void imu_task(void *argument)
{
    (void)argument;
    float lean = 0.0f;   /* deg, positive right */
    bool lean_init = false;
    float still_s = 0.0f;
    uint32_t errors = 0;
    TickType_t wake = xTaskGetTickCount();
    TickType_t last_log = wake;
    const float dt = IMU_PERIOD_MS / 1000.0f;

    set_view(false, 0.0f, s_calibrated ? "" : "STEP 1: BIKE UPRIGHT, TAP UPRIGHT");

    for (;;) {
        const int request = s_cal_request;
        if (request != 0) {
            s_cal_request = 0;
            run_calibration(request);
            lean_init = false;
            wake = xTaskGetTickCount();
            continue;
        }

        vTaskDelayUntil(&wake, pdMS_TO_TICKS(IMU_PERIOD_MS));
        float acc[3];
        float gyro[3];
        if (read_sample(acc, gyro) != ESP_OK) {
            if (++errors % 100 == 1) {
                ESP_LOGW(TAG, "read failed (%lu)", (unsigned long)errors);
            }
            set_view(false, 0.0f, "IMU READ ERROR");
            continue;
        }
        if (!s_calibrated) {
            continue;
        }

        float g[3];
        for (int i = 0; i < 3; i++) {
            g[i] = gyro[i] - s_cal.gyro_bias[i];
        }
        /* Bike frame: x forward, y left, z up. */
        const float a_l = dot3(acc, s_cal.left);
        const float a_u = dot3(acc, s_cal.up);
        const float a_f = dot3(acc, s_cal.fwd);
        const float roll_rate = dot3(g, s_cal.fwd);   /* + = towards right */
        const float g_l = dot3(g, s_cal.left);
        const float g_u = dot3(g, s_cal.up);

        const float lean_acc = atan2f(a_l, a_u) * DEG;
        if (!lean_init) {
            lean = lean_acc;
            lean_init = true;
        }

        double speed_kmh = 0.0;
        const bool have_speed = trip_odometer_speed_kmh(&speed_kmh);
        const bool moving = have_speed && speed_kmh >= MOVING_KMH;

        /* Gyro: integrate the roll rate. */
        lean += roll_rate * dt;

        /* Reference: gravity when stopped, turn balance when moving. */
        float reference;
        float tau;
        if (moving) {
            const float lr = lean / DEG;
            /* Yaw rate about the true vertical (+ = turning left). */
            const float yaw = g_l * sinf(lr) + g_u * cosf(lr);
            const float v = (float)(speed_kmh / 3.6);
            reference = atan2f(-v * yaw / DEG, G_MS2) * DEG;
            tau = TAU_MOVING_S;
        } else {
            reference = lean_acc;
            tau = TAU_STOPPED_S;
        }
        lean += (reference - lean) * (dt / tau);

        /* Gyro bias: track it slowly while stopped and still. */
        const float acc_norm = sqrtf(a_f * a_f + a_l * a_l + a_u * a_u);
        const bool still = !moving && fabsf(acc_norm - 1.0f) < 0.05f &&
                           sqrtf(dot3(g, g)) < CAL_MAX_GYRO_DPS;
        still_s = still ? still_s + dt : 0.0f;
        if (still_s > 2.0f) {
            for (int i = 0; i < 3; i++) {
                s_cal.gyro_bias[i] += (gyro[i] - s_cal.gyro_bias[i]) * 0.01f;
            }
        }

        s_sample_kmh = have_speed ? (float)speed_kmh : -1.0f;
        current_rpm_gear(&s_sample_rpm, &s_sample_gear);
        set_view(true, lean, "");

        /* Path for the peak tracks: yaw about the true vertical. */
        const float lr_now = lean / DEG;
        track_update(g_l * sinf(lr_now) + g_u * cosf(lr_now), dt,
                     have_speed ? (float)speed_kmh : 0.0f, lean);

        const TickType_t now = xTaskGetTickCount();
        if ((now - last_log) >= pdMS_TO_TICKS(1000)) {
            last_log = now;
            ESP_LOGI(TAG, "lean=%+.1f acc=%+.1f ref=%+.1f roll=%+.1f yaw=%+.1f v=%.0f",
                     lean, lean_acc, reference, roll_rate, g_u,
                     have_speed ? speed_kmh : -1.0);
        }
    }
}

esp_err_t imu_lean_start(void)
{
    i2c_master_bus_handle_t bus = waveshare_i2c_bus();
    if (bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t address = 0;
    if (i2c_master_probe(bus, 0x68, 50) == ESP_OK) {
        address = 0x68;
    } else if (i2c_master_probe(bus, 0x69, 50) == ESP_OK) {
        address = 0x69;
    } else {
        ESP_LOGW(TAG, "No MPU-6050 at 0x68/0x69");
        set_view(false, 0.0f, "IMU NOT FOUND");
        return ESP_ERR_NOT_FOUND;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = 400000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t who = 0;
    err = read_regs(REG_WHO_AM_I, &who, 1);
    ESP_LOGI(TAG, "MPU-6050 at 0x%02X, WHO_AM_I=0x%02X (%s)", address, who,
             esp_err_to_name(err));
    if (err != ESP_OK) {
        return err;
    }

    /* Wake, PLL on gyro X; 100 Hz; DLPF 21 Hz; +/-500 dps; +/-4 g. */
    if ((err = write_reg(REG_PWR_MGMT_1, 0x01)) != ESP_OK ||
        (err = write_reg(REG_SMPLRT_DIV, 9)) != ESP_OK ||
        (err = write_reg(REG_CONFIG, 0x04)) != ESP_OK ||
        (err = write_reg(REG_GYRO_CONFIG, 0x08)) != ESP_OK ||
        (err = write_reg(REG_ACCEL_CONFIG, 0x08)) != ESP_OK) {
        ESP_LOGE(TAG, "MPU-6050 setup failed: %s", esp_err_to_name(err));
        return err;
    }

    portENTER_CRITICAL(&s_lock);
    s_view.detected = true;
    portEXIT_CRITICAL(&s_lock);
    load_cal();

    if (xTaskCreate(imu_task, "imu", IMU_TASK_STACK, NULL, IMU_TASK_PRIORITY,
                    NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
