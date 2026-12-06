#include "trip_odometer.h"

#include <inttypes.h>
#include <string.h>
#include <time.h>

#include "ble_time.h"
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

#define NVS_NAMESPACE         "trip"
#define NVS_KEY               "state"
#define STATE_VERSION         3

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
} trip_state_t;

/* Version 1 (distance only) is still loaded, with riding time 0. */
#define STATE_V1_SIZE         16
#define STATE_V2_SIZE         24
#define MOVING_KMH            3.0     /* moving time counts at or above this */

/* Owned by the trip task only (written before the task starts, then only
   by the task). */
static uint32_t s_date;
static double s_day_m;
static double s_unsynced_m;
static double s_day_ride_s;
static double s_unsynced_ride_s;
static double s_day_move_s;
static double s_unsynced_move_s;
static bool s_date_known;

/* Published copy for the UI. Only plain copies happen under s_mux. */
static trip_odometer_view_t s_view;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void publish_view(void)
{
    const trip_odometer_view_t view = {
        .calibrated = TRIP_KMH_PER_WHEEL_RAW > 0.0,
        .date_known = s_date_known,
        .date = s_date_known ? s_date : 0,
        .km = (s_day_m + s_unsynced_m) / 1000.0,
        .ride_s = (uint32_t)(s_day_ride_s + s_unsynced_ride_s),
        .move_s = (uint32_t)(s_day_move_s + s_unsynced_move_s),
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

    const bool v3 = size == sizeof(state) && state.version == STATE_VERSION;
    const bool v2 = size == STATE_V2_SIZE && state.version == 2;
    const bool v1 = size == STATE_V1_SIZE && state.version == 1;
    if (err != ESP_OK || (!v1 && !v2 && !v3)) {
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
    s_day_move_s = v3 ? state.day_move_s : s_day_ride_s;
    s_unsynced_move_s = v3 ? state.unsynced_move_s : s_unsynced_ride_s;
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
        } else {
            ESP_LOGI(TAG, "New day %" PRIu32 " (saved day %" PRIu32 ")", today, s_date);
            /* The saved day is over: keep it in the history. */
            ride_history_record(s_date, (uint32_t)s_day_m, (uint32_t)s_day_ride_s,
                                (uint32_t)s_day_move_s);
            s_day_m = s_unsynced_m;
            s_day_ride_s = s_unsynced_ride_s;
            s_day_move_s = s_unsynced_move_s;
        }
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
        ride_history_record(s_date, (uint32_t)s_day_m, (uint32_t)s_day_ride_s,
                            (uint32_t)s_day_move_s);
        s_date = today;
        s_day_m = 0.0;
        s_day_ride_s = 0.0;
        s_day_move_s = 0.0;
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
        const double delta_ride_s = running ? dt_s : 0.0;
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
