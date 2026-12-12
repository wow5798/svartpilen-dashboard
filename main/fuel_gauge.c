#include "fuel_gauge.h"

#include <inttypes.h>
#include <string.h>

#include "can_bus.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "fuel";

/*
 * Tank capacity after the fuel-tank recall remedy (HTB2012): the
 * thicker-walled replacement tank 21007013100 holds approx. 11.2 L,
 * 0.8 L less than the original 12 L tank.
 */
#define FUEL_CAPACITY_ML      11200
#define FUEL_LOW_ML           2000    /* low-fuel warning threshold */

/*
 * Flow model coefficient. NOT CALIBRATED; the default is chosen so that
 * steady cruising lands near 24 km/L, and it is then learned from the
 * pump amounts entered at each fill-up (see fuel_gauge_reset_full()).
 *   flow [L/h] = coeff * (rpm / 1000) * (0.10 + 0.90 * throttle / 255)
 */
#define FUEL_COEFF_DEFAULT    1.64f
#define FUEL_COEFF_MIN        0.8f
#define FUEL_COEFF_MAX        3.2f
#define FUEL_LEARN_RATE       0.5f    /* move halfway to the fitted value */
/* The first learning (coefficient still the untested default) takes the
   fitted value in full; later ones move halfway, to smooth out pump
   amounts from fill-ups that were not quite full. */
#define FUEL_LEARN_RATE_FIRST 1.0f
#define FUEL_LEARN_MIN_ML     2000    /* learn only above this consumption */

#define THROTTLE_CLOSED_RAW   10      /* 0x120 D2 at a closed throttle */
#define IDLE_MAX_RPM          2000    /* at/below: fixed idle flow */
#define IDLE_FLOW_LPH         0.55f
#define FUEL_CUT_MIN_RPM      2600    /* at/above + closed: fuel cut, 0 */

#define FUEL_TASK_PERIOD_MS   100
#define FUEL_TASK_STACK_SIZE  4096
#define FUEL_TASK_PRIORITY    3
#define RPM_RUNNING_HOLD_MS   500U    /* same rule as trip_odometer */
#define THROTTLE_TIMEOUT_MS   300U    /* same rule as the THROTTLE display */
#define MAX_STEP_S            0.5     /* cap one integration step */

#define SAVE_PERIOD_MS        60000U  /* periodic save, at most this often */
#define SAVE_MIN_DELTA_ML     20      /* periodic save only after this */
#define STOP_SAVE_DELAY_MS    5000U   /* save after this long engine-off */

#define NVS_NAMESPACE         "fuel"
#define NVS_KEY               "state"
#define STATE_VERSION         1

typedef struct {
    uint16_t version;
    uint16_t learned;       /* fill-ups learned from (was reserved: 0) */
    uint32_t remaining_ml;
    uint32_t consumed_ml;   /* estimated consumption since the last reset */
    uint32_t coeff_milli;   /* model coefficient * 1000 */
} fuel_state_t;

/* Owned by the fuel task only (written before the task starts, then only
   by the task). Millilitres are kept as double for integration accuracy
   and rounded only when stored. */
static double s_remaining_ml;
static double s_consumed_ml;
static float s_coeff = FUEL_COEFF_DEFAULT;
static uint16_t s_learned;     /* fill-ups the coefficient learned from */
static bool s_started;

/* Published copy for the UI. Only plain copies happen under s_mux. */
static fuel_gauge_view_t s_view;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Fill-up request from the UI task, applied by the fuel task. */
static bool s_reset_pending;
static float s_reset_added_l;

static void publish_view(bool running)
{
    const fuel_gauge_view_t view = {
        .valid = s_started,
        .remaining_l = (float)(s_remaining_ml / 1000.0),
        .capacity_l = (float)(FUEL_CAPACITY_ML / 1000.0),
        .consumed_l = (float)(s_consumed_ml / 1000.0),
        .coeff = s_coeff,
        .low = s_remaining_ml <= FUEL_LOW_ML,
        .running = running,
    };
    portENTER_CRITICAL(&s_mux);
    s_view = view;
    portEXIT_CRITICAL(&s_mux);
}

static void load_state(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        ESP_LOGI(TAG, "No saved fuel state; shows empty until the first "
                      "SET FULL after a fill-up");
        return;
    }
    fuel_state_t state;
    memset(&state, 0, sizeof(state));
    size_t size = sizeof(state);
    const esp_err_t err = nvs_get_blob(handle, NVS_KEY, &state, &size);
    nvs_close(handle);

    if (err != ESP_OK || size != sizeof(state) ||
        state.version != STATE_VERSION) {
        ESP_LOGW(TAG, "Saved fuel state not usable (%s, size=%u)",
                 esp_err_to_name(err), (unsigned int)size);
        return;
    }
    s_remaining_ml = state.remaining_ml;
    s_consumed_ml = state.consumed_ml;
    s_coeff = state.coeff_milli / 1000.0f;
    s_learned = state.learned;
    if (s_coeff < FUEL_COEFF_MIN || s_coeff > FUEL_COEFF_MAX) {
        s_coeff = FUEL_COEFF_DEFAULT;
    }
    ESP_LOGI(TAG, "Restored: remaining=%" PRIu32 " ml consumed=%" PRIu32
             " ml coeff=%.3f learned=%u", state.remaining_ml,
             state.consumed_ml, (double)s_coeff, (unsigned int)s_learned);
}

/* One blob per save: NVS keeps either the old or the new value if power is
   lost during the write. */
static bool save_state(void)
{
    const fuel_state_t state = {
        .version = STATE_VERSION,
        .remaining_ml = (uint32_t)(s_remaining_ml + 0.5),
        .consumed_ml = (uint32_t)(s_consumed_ml + 0.5),
        .coeff_milli = (uint32_t)(s_coeff * 1000.0f + 0.5f),
        .learned = s_learned,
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
    ESP_LOGI(TAG, "Saved: remaining=%" PRIu32 " ml consumed=%" PRIu32
             " ml coeff=%.3f", state.remaining_ml, state.consumed_ml,
             (double)s_coeff);
    return true;
}

/* Engine running: a non-zero 0x120 RPM candidate received within
   RPM_RUNNING_HOLD_MS (the same rule as trip_odometer). */
static bool engine_running(const can_bus_snapshot_t *data, uint32_t now_ms)
{
    return data->seen_rpm_nonzero &&
           (uint32_t)(now_ms - data->last_rpm_nonzero_ms) <=
               RPM_RUNNING_HOLD_MS;
}

/* Fuel flow in L/h from the current snapshot; 0 when the engine is off. */
static float flow_lph(const can_bus_snapshot_t *data, uint32_t now_ms)
{
    if (!engine_running(data, now_ms)) {
        return 0.0f;
    }
    /* A stale throttle reads as closed rather than freezing the model at
       the last open position. */
    const uint32_t throttle_raw =
        (data->seen_120 &&
         (uint32_t)(now_ms - data->last_rx_120_ms) <= THROTTLE_TIMEOUT_MS)
            ? data->throttle_raw
            : 0;
    const uint32_t rpm = data->rpm_120;

    if (throttle_raw <= THROTTLE_CLOSED_RAW) {
        if (rpm >= FUEL_CUT_MIN_RPM) {
            return 0.0f;              /* deceleration fuel cut */
        }
        if (rpm <= IDLE_MAX_RPM) {
            return IDLE_FLOW_LPH;     /* idle / just off idle */
        }
    }
    const float throttle = throttle_raw / 255.0f;
    return s_coeff * (rpm / 1000.0f) * (0.10f + 0.90f * throttle);
}

/* Applies a pending fill-up request. Returns true when state was reset
   (the caller saves immediately). */
static bool apply_pending_reset(void)
{
    bool pending;
    float added_l;
    portENTER_CRITICAL(&s_mux);
    pending = s_reset_pending;
    added_l = s_reset_added_l;
    s_reset_pending = false;
    portEXIT_CRITICAL(&s_mux);
    if (!pending) {
        return false;
    }

    if (added_l > 0.0f && s_consumed_ml >= FUEL_LEARN_MIN_ML) {
        const float estimated_l = (float)(s_consumed_ml / 1000.0);
        const float fitted = s_coeff * (added_l / estimated_l);
        const float rate = s_learned == 0 ? FUEL_LEARN_RATE_FIRST
                                          : FUEL_LEARN_RATE;
        float learned = s_coeff + (fitted - s_coeff) * rate;
        if (learned < FUEL_COEFF_MIN) {
            learned = FUEL_COEFF_MIN;
        }
        if (learned > FUEL_COEFF_MAX) {
            learned = FUEL_COEFF_MAX;
        }
        ESP_LOGI(TAG, "Learn #%u: estimated %.2f L, pump %.2f L, coeff "
                 "%.3f -> %.3f", (unsigned int)(s_learned + 1),
                 (double)estimated_l, (double)added_l,
                 (double)s_coeff, (double)learned);
        s_coeff = learned;
        if (s_learned < UINT16_MAX) {
            s_learned++;
        }
    } else {
        ESP_LOGI(TAG, "Reset without learning (added=%.2f L, "
                 "estimated=%.2f L)", (double)added_l,
                 (double)(s_consumed_ml / 1000.0));
    }
    s_remaining_ml = FUEL_CAPACITY_ML;
    s_consumed_ml = 0.0;
    return true;
}

static void fuel_task(void *argument)
{
    (void)argument;

    int64_t last_us = esp_timer_get_time();
    uint32_t last_save_ms = esp_log_timestamp();
    uint32_t stopped_since_ms = last_save_ms;
    double saved_remaining_ml = s_remaining_ml;
    bool ran_since_save = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(FUEL_TASK_PERIOD_MS));

        const int64_t now_us = esp_timer_get_time();
        double dt_s = (double)(now_us - last_us) / 1e6;
        last_us = now_us;
        if (dt_s > MAX_STEP_S) {
            dt_s = MAX_STEP_S;
        }
        const uint32_t now_ms = esp_log_timestamp();

        const bool reset_done = apply_pending_reset();

        can_bus_snapshot_t data;
        const bool have_data = can_bus_get_snapshot(&data);
        const bool running = have_data && engine_running(&data, now_ms);
        const float flow = have_data ? flow_lph(&data, now_ms) : 0.0f;

        if (flow > 0.0f) {
            const double used_ml = flow * dt_s / 3600.0 * 1000.0;
            s_remaining_ml -= used_ml;
            if (s_remaining_ml < 0.0) {
                s_remaining_ml = 0.0;
            }
            s_consumed_ml += used_ml;
        }
        publish_view(running);

        if (running) {
            stopped_since_ms = now_ms;
            ran_since_save = true;
        }

        const double unsaved_ml = saved_remaining_ml - s_remaining_ml;
        const bool periodic = (now_ms - last_save_ms) >= SAVE_PERIOD_MS &&
                              unsaved_ml >= SAVE_MIN_DELTA_ML;
        const bool stopped = ran_since_save &&
                             (now_ms - stopped_since_ms) >=
                                 STOP_SAVE_DELAY_MS;

        if (reset_done || periodic || stopped) {
            if (save_state()) {
                saved_remaining_ml = s_remaining_ml;
            }
            /* Also on failure: retry at the next periodic save instead of
               every 100 ms. */
            last_save_ms = now_ms;
            ran_since_save = false;
        }
    }
}

void fuel_gauge_get(fuel_gauge_view_t *view)
{
    if (view == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *view = s_view;
    portEXIT_CRITICAL(&s_mux);
}

void fuel_gauge_reset_full(float actual_added_l)
{
    portENTER_CRITICAL(&s_mux);
    s_reset_pending = true;
    s_reset_added_l = actual_added_l;
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t fuel_gauge_start(void)
{
    /* Safe if BLE or the trip module already initialised NVS: a second
       init returns ESP_OK. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }

    load_state();
    s_started = true;
    publish_view(false);

    if (xTaskCreate(fuel_task, "fuel", FUEL_TASK_STACK_SIZE, NULL,
                    FUEL_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create fuel task");
        s_started = false;
        publish_view(false);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
