#include "trip_odometer.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "ble_time.h"
#include "imu_lean.h"
#include "ride_history.h"
#include "can_bus.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "trip";

/*
 * Wheel speed scale: km/h per raw unit of 0x12B wheel speed (front D0-D1,
 * rear D2-D3, same unit assumed). Fitted 2026-12-06 on a ride: 15 readings
 * of the stock speedometer (30-90 km/h) against this dashboard at the old
 * provisional 20/256.7 gave a constant ratio of 0.734, so the scale is
 * 0.0572 km/h per count (about 1/17.49). Matches the stock meter, which may
 * read a little high. 0 disables speed/distance.
 */
#define TRIP_KMH_PER_WHEEL_RAW (1.0 / 17.49)

#define TRIP_TASK_PERIOD_MS   100
#define TRIP_TASK_STACK_SIZE  4096
#define TRIP_TASK_PRIORITY    3
#define SPEED_TIMEOUT_MS      300U    /* 0x12B older than this: speed 0 */
#define SPEED_MAX_KMH         300.0   /* larger values are treated as invalid */
#define MAX_STEP_S            0.5     /* cap one integration step */

#define SAVE_PERIOD_MS        60000U  /* periodic save, at most this often */
#define SAVE_MIN_DELTA_M      100.0   /* periodic save only after this much */
#define STOP_SAVE_DELAY_MS    5000U   /* save after this long stopped */
#define SAVE_MIN_DELTA_RIDE_S 60.0    /* periodic save only after this much */
#define RPM_RUNNING_HOLD_MS   500U    /* engine running: non-zero RPM this recent */
#define GEAR_FRESH_MS         300U    /* 0x129 this recent (as the GEAR display) */

#define NVS_NAMESPACE         "trip"
#define NVS_KEY               "state"
#define STATE_VERSION         6

typedef struct {
    uint16_t version;
    uint16_t reserved;
    uint32_t date;            /* yyyymmdd of the day values, 0 = none */
    uint32_t day_m;           /* distance of that date, metres */
    uint32_t unsynced_m;      /* distance not yet assigned to a date, metres */
    uint32_t day_ride_s;      /* riding time of that date, seconds */
    uint32_t unsynced_ride_s; /* riding time not yet assigned to a date */
    uint32_t day_move_s;      /* moving time (>= MOVING_KMH) of that date */
    uint32_t unsynced_move_s; /* moving time not yet assigned to a date */
    float day_lean_deg_s;     /* left lean of that date (see extra_acc_t) */
    float day_lean_s;
    float day_peak_left;
    float day_peak_right;
    float unsynced_lean_deg_s;
    float unsynced_lean_s;
    float unsynced_peak_left;
    float unsynced_peak_right;
    float day_fast_m;         /* distance / time at >= FAST_KMH */
    float day_fast_s;
    float day_max_kmh;
    float unsynced_fast_m;
    float unsynced_fast_s;
    float unsynced_max_kmh;
    float day_lean_r_deg_s;   /* v5: day_lean_* above are the left side */
    float day_lean_r_s;
    float unsynced_lean_r_deg_s;
    float unsynced_lean_r_s;
    ride_moment_t day_at_max_kmh;       /* v6: the bike at each record */
    ride_moment_t day_at_peak_left;
    ride_moment_t day_at_peak_right;
    ride_moment_t unsynced_at_max_kmh;
    ride_moment_t unsynced_at_peak_left;
    ride_moment_t unsynced_at_peak_right;
} trip_state_t;
_Static_assert(sizeof(ride_moment_t) == 12, "ride_moment_t layout");
_Static_assert(sizeof(trip_state_t) == 176, "trip_state_t v6 layout");

/* Version 1 (distance only) is still loaded, with riding time 0. */
#define STATE_V1_SIZE         16
#define STATE_V2_SIZE         24
#define STATE_V3_SIZE         32
#define STATE_V4_SIZE         88      /* one lean average for both sides */
#define STATE_V5_SIZE         104     /* before the record moments */
#define MOVING_KMH            3.0     /* moving time counts at or above this */
#define RIDING_KMH            1.0     /* riding time counts at or above this */
#define LEAN_MIN_KMH          10.0    /* lean counts at or above this speed */
#define LEAN_AVG_MIN_DEG      5.0f    /* average lean: only while leaned this much */
#define FAST_KMH              50.0    /* average speed: only at or above this */
#define MAX_SPEED_ALPHA       0.2     /* smoothing (100 ms steps) for the day's max */

/* Lean and speed figures of a day (or of the unsynced bucket). */
typedef struct {
    double l_deg_s;    /* per side: integral of the lean while >= LEAN_AVG_MIN_DEG */
    double l_s;        /* per side: time leaned >= LEAN_AVG_MIN_DEG */
    double r_deg_s;
    double r_s;
    float peak_left;
    float peak_right;
    double fast_m;     /* distance at >= FAST_KMH */
    double fast_s;     /* time at >= FAST_KMH */
    float max_kmh;     /* top speed (smoothed) */
    ride_moment_t at_max_kmh;     /* the bike at each record */
    ride_moment_t at_peak_left;
    ride_moment_t at_peak_right;
} extra_acc_t;

/* Owned by the trip task only (written before the task starts, then only
   by the task). */
static uint32_t s_date;
static double s_day_m;
static double s_unsynced_m;
static double s_day_ride_s;
static double s_unsynced_ride_s;
static double s_day_move_s;
static double s_unsynced_move_s;
static extra_acc_t s_day_extra;
static extra_acc_t s_unsynced_extra;
static bool s_date_known;
static volatile bool s_clear_request;

static void extra_merge(extra_acc_t *into, const extra_acc_t *from)
{
    into->l_deg_s += from->l_deg_s;
    into->l_s += from->l_s;
    into->r_deg_s += from->r_deg_s;
    into->r_s += from->r_s;
    if (from->peak_left > into->peak_left) {
        into->peak_left = from->peak_left;
        into->at_peak_left = from->at_peak_left;
    }
    if (from->peak_right > into->peak_right) {
        into->peak_right = from->peak_right;
        into->at_peak_right = from->at_peak_right;
    }
    into->fast_m += from->fast_m;
    into->fast_s += from->fast_s;
    if (from->max_kmh > into->max_kmh) {
        into->max_kmh = from->max_kmh;
        into->at_max_kmh = from->at_max_kmh;
    }
}

/* Tracks around the largest leans (see ride_track_t), per bucket; the
   trip task owns them. Saved in their own key, only when they change. */
#define NVS_KEY_TRACKS "tracks"
static ride_tracks_t s_day_tracks;
static ride_tracks_t s_unsynced_tracks;
static ride_tracks_t s_pub_tracks;   /* the larger of each, under s_mux */

/* Published copy for the UI. Only plain copies happen under s_mux. */
static trip_odometer_view_t s_view;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The record moment of whichever bucket holds the larger value. */
static ride_moment_t pick_moment(float day_value, const ride_moment_t *day,
                                 float unsynced_value, const ride_moment_t *unsynced)
{
    return unsynced_value > day_value ? *unsynced : *day;
}

static void publish_tracks(void);

static void publish_view(void)
{
    const trip_odometer_view_t view = {
        .calibrated = TRIP_KMH_PER_WHEEL_RAW > 0.0,
        .date_known = s_date_known,
        .date = s_date_known ? s_date : 0,
        .km = (s_day_m + s_unsynced_m) / 1000.0,
        .ride_s = (uint32_t)(s_day_ride_s + s_unsynced_ride_s),
        .move_s = (uint32_t)(s_day_move_s + s_unsynced_move_s),
        .lean_l_deg_s = (float)(s_day_extra.l_deg_s + s_unsynced_extra.l_deg_s),
        .lean_l_s = (uint32_t)(s_day_extra.l_s + s_unsynced_extra.l_s),
        .lean_r_deg_s = (float)(s_day_extra.r_deg_s + s_unsynced_extra.r_deg_s),
        .lean_r_s = (uint32_t)(s_day_extra.r_s + s_unsynced_extra.r_s),
        .peak_left = fmaxf(s_day_extra.peak_left, s_unsynced_extra.peak_left),
        .peak_right = fmaxf(s_day_extra.peak_right, s_unsynced_extra.peak_right),
        .fast_m = (uint32_t)(s_day_extra.fast_m + s_unsynced_extra.fast_m),
        .fast_s = (uint32_t)(s_day_extra.fast_s + s_unsynced_extra.fast_s),
        .max_kmh = fmaxf(s_day_extra.max_kmh, s_unsynced_extra.max_kmh),
        .at_max_kmh = pick_moment(s_day_extra.max_kmh, &s_day_extra.at_max_kmh,
                                  s_unsynced_extra.max_kmh, &s_unsynced_extra.at_max_kmh),
        .at_peak_left = pick_moment(s_day_extra.peak_left, &s_day_extra.at_peak_left,
                                    s_unsynced_extra.peak_left,
                                    &s_unsynced_extra.at_peak_left),
        .at_peak_right = pick_moment(s_day_extra.peak_right, &s_day_extra.at_peak_right,
                                     s_unsynced_extra.peak_right,
                                     &s_unsynced_extra.at_peak_right),
    };
    portENTER_CRITICAL(&s_mux);
    s_view = view;
    portEXIT_CRITICAL(&s_mux);
}

static bool is_calibrated(void)
{
    return TRIP_KMH_PER_WHEEL_RAW > 0.0;
}

static uint32_t today_yyyymmdd(void)
{
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);   /* TZ=UTC0 holds the iPhone (JST) time */
    return (uint32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 +
                      tm.tm_mday);
}

static void load_state(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        ESP_LOGI(TAG, "No saved trip state");
        return;
    }
    trip_state_t state;
    memset(&state, 0, sizeof(state));
    size_t size = sizeof(state);
    const esp_err_t err = nvs_get_blob(handle, NVS_KEY, &state, &size);
    nvs_close(handle);

    const bool v6 = size == sizeof(state) && state.version == STATE_VERSION;
    const bool v5 = (size == STATE_V5_SIZE && state.version == 5) || v6;
    const bool v4 = size == STATE_V4_SIZE && state.version == 4;
    const bool v3 = size == STATE_V3_SIZE && state.version == 3;
    const bool v2 = size == STATE_V2_SIZE && state.version == 2;
    const bool v1 = size == STATE_V1_SIZE && state.version == 1;
    if (err != ESP_OK || (!v1 && !v2 && !v3 && !v4 && !v5)) {
        ESP_LOGW(TAG, "Saved trip state not usable (%s, size=%u)",
                 esp_err_to_name(err), (unsigned int)size);
        return;
    }
    s_date = state.date;
    s_day_m = state.day_m;
    s_unsynced_m = state.unsynced_m;
    s_day_ride_s = v1 ? 0 : state.day_ride_s;
    s_unsynced_ride_s = v1 ? 0 : state.unsynced_ride_s;
    /* Before v3 there was no moving time: start it from the riding time
       (engine on), which keeps that day's average a little low instead of
       absurdly high. */
    s_day_move_s = v1 || v2 ? s_day_ride_s : state.day_move_s;
    s_unsynced_move_s = v1 || v2 ? s_unsynced_ride_s : state.unsynced_move_s;
    /* Before v4: no lean or speed figures (the memset struct reads 0).
       v4 had one lean average for both sides: not split, dropped. */
    s_day_extra = (extra_acc_t){
        .l_deg_s = v5 ? state.day_lean_deg_s : 0.0,
        .l_s = v5 ? state.day_lean_s : 0.0,
        .r_deg_s = state.day_lean_r_deg_s,
        .r_s = state.day_lean_r_s,
        .peak_left = state.day_peak_left,
        .peak_right = state.day_peak_right,
        .fast_m = state.day_fast_m,
        .fast_s = state.day_fast_s,
        .max_kmh = state.day_max_kmh,
        /* Before v6: zeros, valid = false. */
        .at_max_kmh = state.day_at_max_kmh,
        .at_peak_left = state.day_at_peak_left,
        .at_peak_right = state.day_at_peak_right,
    };
    s_unsynced_extra = (extra_acc_t){
        .l_deg_s = v5 ? state.unsynced_lean_deg_s : 0.0,
        .l_s = v5 ? state.unsynced_lean_s : 0.0,
        .r_deg_s = state.unsynced_lean_r_deg_s,
        .r_s = state.unsynced_lean_r_s,
        .peak_left = state.unsynced_peak_left,
        .peak_right = state.unsynced_peak_right,
        .fast_m = state.unsynced_fast_m,
        .fast_s = state.unsynced_fast_s,
        .max_kmh = state.unsynced_max_kmh,
        .at_max_kmh = state.unsynced_at_max_kmh,
        .at_peak_left = state.unsynced_at_peak_left,
        .at_peak_right = state.unsynced_at_peak_right,
    };
    ESP_LOGI(TAG, "Restored (v%u): date=%" PRIu32 " day=%" PRIu32 " m/%" PRIu32
             " s unsynced=%" PRIu32 " m/%" PRIu32 " s",
             state.version, state.date, state.day_m, (uint32_t)s_day_ride_s,
             state.unsynced_m, (uint32_t)s_unsynced_ride_s);
}

/* One blob per save: NVS keeps either the old or the new value if power is
   lost during the write. */
static bool save_state(void)
{
    const trip_state_t state = {
        .version = STATE_VERSION,
        .date = s_date,
        .day_m = (uint32_t)s_day_m,
        .unsynced_m = (uint32_t)s_unsynced_m,
        .day_ride_s = (uint32_t)s_day_ride_s,
        .unsynced_ride_s = (uint32_t)s_unsynced_ride_s,
        .day_move_s = (uint32_t)s_day_move_s,
        .unsynced_move_s = (uint32_t)s_unsynced_move_s,
        .day_lean_deg_s = (float)s_day_extra.l_deg_s,
        .day_lean_s = (float)s_day_extra.l_s,
        .day_lean_r_deg_s = (float)s_day_extra.r_deg_s,
        .day_lean_r_s = (float)s_day_extra.r_s,
        .day_peak_left = s_day_extra.peak_left,
        .day_peak_right = s_day_extra.peak_right,
        .unsynced_lean_deg_s = (float)s_unsynced_extra.l_deg_s,
        .unsynced_lean_s = (float)s_unsynced_extra.l_s,
        .unsynced_lean_r_deg_s = (float)s_unsynced_extra.r_deg_s,
        .unsynced_lean_r_s = (float)s_unsynced_extra.r_s,
        .unsynced_peak_left = s_unsynced_extra.peak_left,
        .unsynced_peak_right = s_unsynced_extra.peak_right,
        .day_fast_m = (float)s_day_extra.fast_m,
        .day_fast_s = (float)s_day_extra.fast_s,
        .day_max_kmh = s_day_extra.max_kmh,
        .unsynced_fast_m = (float)s_unsynced_extra.fast_m,
        .unsynced_fast_s = (float)s_unsynced_extra.fast_s,
        .unsynced_max_kmh = s_unsynced_extra.max_kmh,
        .day_at_max_kmh = s_day_extra.at_max_kmh,
        .day_at_peak_left = s_day_extra.at_peak_left,
        .day_at_peak_right = s_day_extra.at_peak_right,
        .unsynced_at_max_kmh = s_unsynced_extra.at_max_kmh,
        .unsynced_at_peak_left = s_unsynced_extra.at_peak_left,
        .unsynced_at_peak_right = s_unsynced_extra.at_peak_right,
    };

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, NVS_KEY, &state, sizeof(state));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Save failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "Saved: date=%" PRIu32 " day=%" PRIu32 " m/%" PRIu32
             " s unsynced=%" PRIu32 " m/%" PRIu32 " s",
             state.date, state.day_m, state.day_ride_s,
             state.unsynced_m, state.unsynced_ride_s);
    return true;
}

typedef struct {
    ride_tracks_t day;
    ride_tracks_t unsynced;
} saved_tracks_t;

static void publish_tracks(void)
{
    ride_tracks_t pub;
    pub.left = s_unsynced_extra.peak_left > s_day_extra.peak_left ? s_unsynced_tracks.left
                                                                   : s_day_tracks.left;
    pub.right = s_unsynced_extra.peak_right > s_day_extra.peak_right ? s_unsynced_tracks.right
                                                                      : s_day_tracks.right;
    portENTER_CRITICAL(&s_mux);
    s_pub_tracks = pub;
    portEXIT_CRITICAL(&s_mux);
}

static void save_tracks(void)
{
    static saved_tracks_t saved;   /* 1.2 KB: off the task stack */
    saved.day = s_day_tracks;
    saved.unsynced = s_unsynced_tracks;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, NVS_KEY_TRACKS, &saved, sizeof(saved));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saving tracks failed: %s", esp_err_to_name(err));
    }
    publish_tracks();
}

static void load_tracks(void)
{
    static saved_tracks_t saved;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    size_t size = sizeof(saved);
    if (nvs_get_blob(handle, NVS_KEY_TRACKS, &saved, &size) == ESP_OK &&
        size == sizeof(saved)) {
        s_day_tracks = saved.day;
        s_unsynced_tracks = saved.unsynced;
    }
    nvs_close(handle);
    publish_tracks();
}

/* Unsynced bucket into the day (date matched): each side keeps the track
   of the larger peak. Before extra_merge. */
static void merge_tracks(void)
{
    if (s_unsynced_extra.peak_left > s_day_extra.peak_left) {
        s_day_tracks.left = s_unsynced_tracks.left;
    }
    if (s_unsynced_extra.peak_right > s_day_extra.peak_right) {
        s_day_tracks.right = s_unsynced_tracks.right;
    }
}

void trip_odometer_get_tracks(ride_tracks_t *tracks)
{
    portENTER_CRITICAL(&s_mux);
    *tracks = s_pub_tracks;
    portEXIT_CRITICAL(&s_mux);
}

/* Returns km/h, or 0 when the speed is stale, invalid or not calibrated. */
/* Speed from 0x12B: the front wheel, or the rear while the front reads 0
   (rear wheel on a stand). False when uncalibrated, 0x12B is stale, or
   the value is implausible. */
static bool read_speed_kmh(uint32_t now_ms, double *kmh)
{
    if (!is_calibrated()) {
        return false;
    }
    can_bus_snapshot_t data;
    if (!can_bus_get_snapshot(&data) || !data.seen_12b ||
        (uint32_t)(now_ms - data.last_rx_12b_ms) > SPEED_TIMEOUT_MS) {
        return false;
    }
    const uint16_t raw = data.front_wheel_raw != 0 ? data.front_wheel_raw
                                                   : data.rear_wheel_raw;
    const double value = raw * TRIP_KMH_PER_WHEEL_RAW;
    if (value > SPEED_MAX_KMH) {
        return false;
    }
    *kmh = value;
    return true;
}

static double current_speed_kmh(uint32_t now_ms)
{
    double kmh = 0.0;
    return read_speed_kmh(now_ms, &kmh) ? kmh : 0.0;
}

bool trip_odometer_speed_kmh(double *kmh)
{
    return read_speed_kmh(esp_log_timestamp(), kmh);
}

/* Riding time counts while the engine runs: a non-zero 0x120 RPM candidate
   received within RPM_RUNNING_HOLD_MS (the 0x120 zero frames are ignored,
   as for the RPM display). */
static bool engine_running(uint32_t now_ms)
{
    can_bus_snapshot_t data;
    return can_bus_get_snapshot(&data) && data.seen_rpm_nonzero &&
           (uint32_t)(now_ms - data.last_rpm_nonzero_ms) <= RPM_RUNNING_HOLD_MS;
}

/* The saved day is over: keep it in the history. */
static void record_day(void)
{
    const ride_day_t day = {
        .date = s_date,
        .meters = (uint32_t)s_day_m,
        .ride_s = (uint32_t)s_day_ride_s,
        .move_s = (uint32_t)s_day_move_s,
        .lean_l_deg_s = (float)s_day_extra.l_deg_s,
        .lean_l_s = (uint32_t)s_day_extra.l_s,
        .lean_r_deg_s = (float)s_day_extra.r_deg_s,
        .lean_r_s = (uint32_t)s_day_extra.r_s,
        .peak_left = s_day_extra.peak_left,
        .peak_right = s_day_extra.peak_right,
        .fast_m = (uint32_t)s_day_extra.fast_m,
        .fast_s = (uint32_t)s_day_extra.fast_s,
        .max_kmh = s_day_extra.max_kmh,
        .at_max_kmh = s_day_extra.at_max_kmh,
        .at_peak_left = s_day_extra.at_peak_left,
        .at_peak_right = s_day_extra.at_peak_right,
    };
    ride_history_record(&day);
    if (day.meters >= RIDE_HISTORY_MIN_M) {
        ride_history_record_tracks(s_date, &s_day_tracks);
    }
}

static ride_moment_t held_moment(const imu_held_peak_t *peak, float lean)
{
    return (ride_moment_t){
        .valid = true,
        .gear = peak->gear,
        .rpm = peak->rpm,
        .kmh = peak->kmh,
        .lean = lean,
    };
}

/* The bike now (for the top speed): RPM and gear as the main screen
   shows them, and the lean angle. */
static ride_moment_t moment_now(float kmh)
{
    ride_moment_t m = {.valid = true, .gear = -1, .kmh = kmh, .lean = NAN};
    can_bus_snapshot_t data;
    const uint32_t now = esp_log_timestamp();
    if (can_bus_get_snapshot(&data)) {
        if (data.seen_rpm_nonzero &&
            (uint32_t)(now - data.last_rpm_nonzero_ms) <= RPM_RUNNING_HOLD_MS) {
            m.rpm = data.rpm_120;
        }
        if (data.seen_129 && (uint32_t)(now - data.last_rx_129_ms) <= GEAR_FRESH_MS &&
            data.gear_129 <= 6) {
            m.gear = (int8_t)data.gear_129;
        }
    }
    imu_lean_view_t imu;
    imu_lean_get(&imu);
    if (imu.valid) {
        m.lean = imu.lean_deg;
    }
    return m;
}

/* Lean while riding at >= LEAN_MIN_KMH: peaks, and the time and |angle|
   integral while leaned LEAN_AVG_MIN_DEG or more (straight riding is left
   out of the average). Standstill is skipped: side stand, parking tilt. */
static void add_lean(double kmh, double dt_s)
{
    /* Peaks: only angles held for 0.2 s at >= 10 km/h (no spikes from
       bumps), judged by imu_lean. Taken every call so none carry over. */
    imu_held_peak_t held_left;
    imu_held_peak_t held_right;
    imu_lean_take_held_peaks(&held_left, &held_right);

    /* Tracks: the IMU records the path around each new largest lean and
       hands it over 10 s later; kept if it is still the day's peak. */
    {
        extra_acc_t *bucket = s_date_known ? &s_day_extra : &s_unsynced_extra;
        ride_tracks_t *tracks = s_date_known ? &s_day_tracks : &s_unsynced_tracks;
        imu_lean_set_track_floor(fmaxf(bucket->peak_left, held_left.deg),
                                 fmaxf(bucket->peak_right, held_right.deg));
        bool changed = false;
        for (int side = 0; side < 2; side++) {
            static ride_track_t track;   /* 300 B: off the task stack */
            float deg;
            const float peak = side == 0 ? bucket->peak_left : bucket->peak_right;
            if (imu_lean_take_track(side, &track, &deg) && deg >= peak - 0.05f) {
                if (side == 0) {
                    tracks->left = track;
                } else {
                    tracks->right = track;
                }
                changed = true;
            }
        }
        if (changed) {
            save_tracks();
        }
    }
    if (kmh < LEAN_MIN_KMH) {
        return;
    }
    imu_lean_view_t imu;
    imu_lean_get(&imu);
    if (!imu.valid) {
        return;
    }
    extra_acc_t *acc = s_date_known ? &s_day_extra : &s_unsynced_extra;
    const float deg = imu.lean_deg;
    if (held_left.deg > acc->peak_left) {
        acc->peak_left = held_left.deg;
        acc->at_peak_left = held_moment(&held_left, -held_left.deg);
    }
    if (held_right.deg > acc->peak_right) {
        acc->peak_right = held_right.deg;
        acc->at_peak_right = held_moment(&held_right, held_right.deg);
    }
    if (deg >= LEAN_AVG_MIN_DEG) {
        acc->r_deg_s += deg * dt_s;
        acc->r_s += dt_s;
    } else if (deg <= -LEAN_AVG_MIN_DEG) {
        acc->l_deg_s += -deg * dt_s;
        acc->l_s += dt_s;
    }
}

/* Speed figures: distance and time at >= FAST_KMH for the average, and
   the top speed after light smoothing (a single odd 0x12B value is not a
   record). */
static void add_speed(double kmh, double delta_m, double dt_s)
{
    static double smoothed;
    smoothed += (kmh - smoothed) * MAX_SPEED_ALPHA;
    extra_acc_t *acc = s_date_known ? &s_day_extra : &s_unsynced_extra;
    if (smoothed > acc->max_kmh) {
        acc->max_kmh = (float)smoothed;
        acc->at_max_kmh = moment_now((float)smoothed);
    }
    if (kmh >= FAST_KMH) {
        acc->fast_m += delta_m;
        acc->fast_s += dt_s;
    }
}

/* Assigns the date once the clock is synced, and starts a new day at
   midnight. Returns true when the state should be saved now. */
static bool update_date(void)
{
    if (!ble_time_is_synced()) {
        return false;
    }
    const uint32_t today = today_yyyymmdd();

    if (!s_date_known) {
        if (today == s_date) {
            s_day_m += s_unsynced_m;
            s_day_ride_s += s_unsynced_ride_s;
            s_day_move_s += s_unsynced_move_s;
            merge_tracks();
            extra_merge(&s_day_extra, &s_unsynced_extra);
        } else {
            ESP_LOGI(TAG, "New day %" PRIu32 " (saved day %" PRIu32 ")", today, s_date);
            record_day();
            s_day_m = s_unsynced_m;
            s_day_ride_s = s_unsynced_ride_s;
            s_day_move_s = s_unsynced_move_s;
            s_day_extra = s_unsynced_extra;
            s_day_tracks = s_unsynced_tracks;
        }
        s_unsynced_extra = (extra_acc_t){0};
        s_unsynced_tracks = (ride_tracks_t){0};
        save_tracks();
        s_unsynced_m = 0.0;
        s_unsynced_ride_s = 0.0;
        s_unsynced_move_s = 0.0;
        s_date = today;
        s_date_known = true;
        return true;
    }

    if (today != s_date) {
        ESP_LOGI(TAG, "Midnight: day %" PRIu32 " ended at %.0f m, %.0f s",
                 s_date, s_day_m, s_day_ride_s);
        record_day();
        s_date = today;
        s_day_tracks = (ride_tracks_t){0};
        save_tracks();
        s_day_m = 0.0;
        s_day_ride_s = 0.0;
        s_day_move_s = 0.0;
        s_day_extra = (extra_acc_t){0};
        return true;
    }
    return false;
}

static void trip_task(void *argument)
{
    (void)argument;

    int64_t last_us = esp_timer_get_time();
    uint32_t last_save_ms = esp_log_timestamp();
    uint32_t stopped_since_ms = last_save_ms;
    double saved_total_m = s_day_m + s_unsynced_m;
    double saved_ride_s = s_day_ride_s + s_unsynced_ride_s;
    bool moved_since_save = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TRIP_TASK_PERIOD_MS));

        if (s_clear_request) {
            s_clear_request = false;
            ESP_LOGI(TAG, "Clearing today (%.0f m, %.0f s)", s_day_m + s_unsynced_m,
                     s_day_ride_s + s_unsynced_ride_s);
            s_day_m = s_unsynced_m = 0.0;
            s_day_ride_s = s_unsynced_ride_s = 0.0;
            s_day_move_s = s_unsynced_move_s = 0.0;
            s_day_extra = (extra_acc_t){0};
            s_unsynced_extra = (extra_acc_t){0};
            s_day_tracks = (ride_tracks_t){0};
            s_unsynced_tracks = (ride_tracks_t){0};
            save_tracks();
            save_state();
            publish_view();
            saved_total_m = 0.0;
            saved_ride_s = 0.0;
            moved_since_save = false;
        }

        const int64_t now_us = esp_timer_get_time();
        double dt_s = (double)(now_us - last_us) / 1e6;
        last_us = now_us;
        if (dt_s > MAX_STEP_S) {
            dt_s = MAX_STEP_S;
        }
        const uint32_t now_ms = esp_log_timestamp();

        const double kmh = current_speed_kmh(now_ms);
        const double delta_m = kmh / 3.6 * dt_s;
        const bool running = engine_running(now_ms);
        /* Riding time: wheel speed >= RIDING_KMH (idling does not count;
           the engine state is still used for the stop save below). */
        const double delta_ride_s = kmh >= RIDING_KMH ? dt_s : 0.0;
        const double delta_move_s = kmh >= MOVING_KMH ? dt_s : 0.0;

        const bool save_now = update_date();
        if (s_date_known) {
            s_day_m += delta_m;
            s_day_ride_s += delta_ride_s;
            s_day_move_s += delta_move_s;
        } else {
            s_unsynced_m += delta_m;
            s_unsynced_ride_s += delta_ride_s;
            s_unsynced_move_s += delta_move_s;
        }
        add_lean(kmh, dt_s);
        add_speed(kmh, delta_m, dt_s);
        const double total_m = s_day_m + s_unsynced_m;
        const double total_ride_s = s_day_ride_s + s_unsynced_ride_s;
        publish_view();

        /* "Stopped" = not moving and engine off; saved 5 s after that. */
        if (kmh > 0.0 || running) {
            stopped_since_ms = now_ms;
            moved_since_save = true;
        }

        const double unsaved_m = total_m - saved_total_m;
        const double unsaved_ride_s = total_ride_s - saved_ride_s;
        const bool periodic = (now_ms - last_save_ms) >= SAVE_PERIOD_MS &&
                              (unsaved_m >= SAVE_MIN_DELTA_M ||
                               unsaved_ride_s >= SAVE_MIN_DELTA_RIDE_S);
        const bool stopped = moved_since_save &&
                             (now_ms - stopped_since_ms) >= STOP_SAVE_DELAY_MS;

        if (save_now || periodic || stopped) {
            if (save_state()) {
                saved_total_m = total_m;
                saved_ride_s = total_ride_s;
            }
            /* Also on failure: retry at the next periodic save instead of
               every 100 ms. */
            last_save_ms = now_ms;
            moved_since_save = false;
        }
    }
}

void trip_odometer_clear_today(void)
{
    s_clear_request = true;
}

void trip_odometer_get(trip_odometer_view_t *view)
{
    if (view == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *view = s_view;
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t trip_odometer_start(void)
{
    /* Safe if BLE already initialised NVS: a second init returns ESP_OK. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }

    load_state();
    load_tracks();
    publish_view();
    if (!is_calibrated()) {
        ESP_LOGW(TAG, "Wheel speed scale not calibrated; distance is not integrated");
    }

    if (xTaskCreate(trip_task, "trip", TRIP_TASK_STACK_SIZE, NULL,
                    TRIP_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create trip task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
