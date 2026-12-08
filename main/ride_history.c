#include "ride_history.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sd_card.h"

static const char *TAG = "history";

#define HISTORY_PARTITION "history"
#define HISTORY_NAMESPACE "days"
#define TRACK_NAMESPACE   "tracks"   /* same partition, key yyyymmdd */
#define HISTORY_MAX_DAYS  2000   /* RAM copy, PSRAM (24 KB) */

/* ride_moment_t, packed (8 bytes). */
typedef struct {
    uint16_t kmh_x10;   /* 0xFFFF = unknown */
    int16_t lean_x10;   /* INT16_MIN = unknown */
    uint16_t rpm;
    int8_t gear;
    uint8_t valid;
} stored_moment_t;
_Static_assert(sizeof(stored_moment_t) == 8, "stored_moment_t layout");

typedef struct {
    uint32_t meters;
    uint32_t ride_s;
    uint32_t move_s;
    uint32_t lean_l_s;        /* both sides together in the 36-byte v3 */
    float lean_l_deg_s;
    uint16_t peak_left_x10;   /* deg * 10 */
    uint16_t peak_right_x10;
    uint32_t fast_m;
    uint32_t fast_s;
    uint16_t max_kmh_x10;
    uint16_t reserved;
    uint32_t lean_r_s;
    float lean_r_deg_s;
    stored_moment_t at_max_kmh;   /* v5 */
    stored_moment_t at_peak_left;
    stored_moment_t at_peak_right;
} stored_day_t;
_Static_assert(sizeof(stored_day_t) == 68, "stored_day_t layout");

#define STORED_V1_SIZE 8   /* meters + ride_s, before move_s */
#define STORED_V2_SIZE 12  /* + move_s, before the lean values */
#define STORED_V3_SIZE 36  /* lean average of both sides together */
#define STORED_V4_SIZE 44  /* before the record moments */

static stored_moment_t pack_moment(const ride_moment_t *m)
{
    stored_moment_t s = {
        .kmh_x10 = 0xFFFF,
        .lean_x10 = INT16_MIN,
        .rpm = m->rpm,
        .gear = m->gear,
        .valid = m->valid ? 1 : 0,
    };
    if (m->kmh >= 0.0f && m->kmh < 6000.0f) {
        s.kmh_x10 = (uint16_t)(m->kmh * 10.0f + 0.5f);
    }
    if (!isnan(m->lean) && fabsf(m->lean) < 3000.0f) {
        s.lean_x10 = (int16_t)lroundf(m->lean * 10.0f);
    }
    return s;
}

static ride_moment_t unpack_moment(const stored_moment_t *s)
{
    return (ride_moment_t){
        .valid = s->valid != 0,
        .gear = s->valid ? s->gear : -1,
        .rpm = s->rpm,
        .kmh = s->kmh_x10 == 0xFFFF ? -1.0f : s->kmh_x10 / 10.0f,
        .lean = s->lean_x10 == INT16_MIN ? NAN : s->lean_x10 / 10.0f,
    };
}

/* Sorted newest first. */
static ride_day_t *s_days;
static int s_count;
static bool s_ready;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static int compare_newest_first(const void *a, const void *b)
{
    const uint32_t da = ((const ride_day_t *)a)->date;
    const uint32_t db = ((const ride_day_t *)b)->date;
    return da < db ? 1 : da > db ? -1 : 0;
}

/* Inserts or replaces in the sorted RAM copy. Caller holds s_lock. */
static void upsert_locked(const ride_day_t *day)
{
    int i = 0;
    while (i < s_count && s_days[i].date > day->date) {
        i++;
    }
    if (i < s_count && s_days[i].date == day->date) {
        s_days[i] = *day;
        return;
    }
    if (s_count >= HISTORY_MAX_DAYS) {
        if (i >= s_count) {
            return; /* older than everything kept */
        }
        s_count--;  /* drop the oldest */
    }
    memmove(&s_days[i + 1], &s_days[i], sizeof(ride_day_t) * (size_t)(s_count - i));
    s_days[i] = *day;
    s_count++;
}

esp_err_t ride_history_start(void)
{
    s_days = heap_caps_calloc(HISTORY_MAX_DAYS, sizeof(ride_day_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_days == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nvs_flash_init_partition(HISTORY_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Formatting the history partition (%s)", esp_err_to_name(err));
        nvs_flash_erase_partition(HISTORY_PARTITION);
        err = nvs_flash_init_partition(HISTORY_PARTITION);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "History partition unavailable: %s", esp_err_to_name(err));
        return err;
    }

    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find(HISTORY_PARTITION, HISTORY_NAMESPACE,
                                   NVS_TYPE_BLOB, &it);
    nvs_handle_t handle;
    const bool opened = nvs_open_from_partition(HISTORY_PARTITION, HISTORY_NAMESPACE,
                                                NVS_READONLY, &handle) == ESP_OK;
    while (res == ESP_OK && opened && s_count < HISTORY_MAX_DAYS) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        stored_day_t stored = {0};
        size_t size = sizeof(stored);
        if (nvs_get_blob(handle, info.key, &stored, &size) == ESP_OK &&
            (size == sizeof(stored) || size == STORED_V4_SIZE ||
             size == STORED_V3_SIZE || size == STORED_V2_SIZE ||
             size == STORED_V1_SIZE)) {
            /* Missing fields read as 0 (calloc'd struct): no lean data. */
            ride_day_t *day = &s_days[s_count];
            day->date = (uint32_t)strtoul(info.key, NULL, 10);
            day->meters = stored.meters;
            day->ride_s = stored.ride_s;
            day->move_s = size == STORED_V1_SIZE ? stored.ride_s : stored.move_s;
            /* v3 had one average for both sides: not split, dropped. */
            if (size >= STORED_V4_SIZE) {
                day->lean_l_s = stored.lean_l_s;
                day->lean_l_deg_s = stored.lean_l_deg_s;
                day->lean_r_s = stored.lean_r_s;
                day->lean_r_deg_s = stored.lean_r_deg_s;
            }
            day->peak_left = stored.peak_left_x10 / 10.0f;
            day->peak_right = stored.peak_right_x10 / 10.0f;
            day->fast_m = stored.fast_m;
            day->fast_s = stored.fast_s;
            day->max_kmh = stored.max_kmh_x10 / 10.0f;
            /* Before v5 the moments read as zeros: valid = 0. */
            day->at_max_kmh = unpack_moment(&stored.at_max_kmh);
            day->at_peak_left = unpack_moment(&stored.at_peak_left);
            day->at_peak_right = unpack_moment(&stored.at_peak_right);
            s_count++;
        }
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    if (opened) {
        nvs_close(handle);
    }
    qsort(s_days, (size_t)s_count, sizeof(ride_day_t), compare_newest_first);
    s_ready = true;

    /* Days without distance (shown as 0.0 km) are not kept: drop any that
       were stored before this rule. */
    for (int i = s_count - 1; i >= 0; i--) {
        if (s_days[i].meters < RIDE_HISTORY_MIN_M) {
            ride_history_delete(s_days[i].date);
        }
    }
    ESP_LOGI(TAG, "Loaded %d days", s_count);
    return ESP_OK;
}

/* Degrees or km/h, x10. */
static uint16_t deg_x10(float deg)
{
    const float v = deg * 10.0f + 0.5f;
    return v <= 0.0f ? 0 : v >= 65535.0f ? 65535 : (uint16_t)v;
}

void ride_history_record(const ride_day_t *day)
{
    if (!s_ready || day->date == 0 || day->meters < RIDE_HISTORY_MIN_M) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    upsert_locked(day);
    portEXIT_CRITICAL(&s_lock);

    char key[16];
    snprintf(key, sizeof(key), "%08" PRIu32, day->date);
    const stored_day_t stored = {
        .meters = day->meters,
        .ride_s = day->ride_s,
        .move_s = day->move_s,
        .lean_l_s = day->lean_l_s,
        .lean_l_deg_s = day->lean_l_deg_s,
        .lean_r_s = day->lean_r_s,
        .lean_r_deg_s = day->lean_r_deg_s,
        .peak_left_x10 = deg_x10(day->peak_left),
        .peak_right_x10 = deg_x10(day->peak_right),
        .fast_m = day->fast_m,
        .fast_s = day->fast_s,
        .max_kmh_x10 = deg_x10(day->max_kmh),
        .at_max_kmh = pack_moment(&day->at_max_kmh),
        .at_peak_left = pack_moment(&day->at_peak_left),
        .at_peak_right = pack_moment(&day->at_peak_right),
    };
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(HISTORY_PARTITION, HISTORY_NAMESPACE,
                                            NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, key, &stored, sizeof(stored));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saving %s failed: %s", key, esp_err_to_name(err));
        return;
    }
    sd_card_request_export();
    ESP_LOGI(TAG, "Day %" PRIu32 ": %" PRIu32 " m, %" PRIu32 " s, lean %" PRIu32
             " s, peak L %.1f R %.1f", day->date, day->meters, day->ride_s,
             day->lean_l_s + day->lean_r_s, day->peak_left, day->peak_right);
}

static void erase_track(nvs_handle_t handle, uint32_t date)
{
    char key[16];
    snprintf(key, sizeof(key), "%08" PRIu32, date);
    nvs_erase_key(handle, key);   /* ESP_ERR_NVS_NOT_FOUND: had none */
}

void ride_history_record_tracks(uint32_t date, const ride_tracks_t *tracks)
{
    if (!s_ready || date == 0 || (!tracks->left.valid && !tracks->right.valid)) {
        return;
    }
    /* Only for a kept day; drop the tracks of days past the newest
       RIDE_TRACK_DAYS. */
    bool kept = false;
    uint32_t old_dates[16];
    int old = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) {
        if (s_days[i].date == date) {
            kept = i < RIDE_TRACK_DAYS;
        } else if (i >= RIDE_TRACK_DAYS && old < 16) {
            old_dates[old++] = s_days[i].date;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(HISTORY_PARTITION, TRACK_NAMESPACE,
                                            NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Tracks: %s", esp_err_to_name(err));
        return;
    }
    if (kept) {
        char key[16];
        snprintf(key, sizeof(key), "%08" PRIu32, date);
        err = nvs_set_blob(handle, key, tracks, sizeof(*tracks));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Saving tracks %s failed: %s", key, esp_err_to_name(err));
        }
    }
    /* Older days, a few per call (one day closes at a time). */
    for (int i = 0; i < old; i++) {
        erase_track(handle, old_dates[i]);
    }
    nvs_commit(handle);
    nvs_close(handle);
}

bool ride_history_get_tracks(uint32_t date, ride_tracks_t *tracks)
{
    nvs_handle_t handle;
    if (date == 0 || nvs_open_from_partition(HISTORY_PARTITION, TRACK_NAMESPACE,
                                             NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    char key[16];
    snprintf(key, sizeof(key), "%08" PRIu32, date);
    size_t size = sizeof(*tracks);
    const esp_err_t err = nvs_get_blob(handle, key, tracks, &size);
    nvs_close(handle);
    return err == ESP_OK && size == sizeof(*tracks);
}

bool ride_history_delete(uint32_t date)
{
    bool found = false;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) {
        if (s_days[i].date == date) {
            memmove(&s_days[i], &s_days[i + 1],
                    sizeof(ride_day_t) * (size_t)(s_count - i - 1));
            s_count--;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    if (!found) {
        return false;
    }

    char key[16];
    snprintf(key, sizeof(key), "%08" PRIu32, date);
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(HISTORY_PARTITION, HISTORY_NAMESPACE,
                                            NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_erase_key(handle, key);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (nvs_open_from_partition(HISTORY_PARTITION, TRACK_NAMESPACE, NVS_READWRITE,
                                &handle) == ESP_OK) {
        erase_track(handle, date);
        nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Deleting %s failed: %s", key, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Deleted day %s", key);
    }
    sd_card_request_export();
    return true;
}

int ride_history_count(void)
{
    portENTER_CRITICAL(&s_lock);
    const int count = s_count;
    portEXIT_CRITICAL(&s_lock);
    return count;
}

int ride_history_get(int first, ride_day_t *out, int max)
{
    int n = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = first; i < s_count && n < max; i++) {
        out[n++] = s_days[i];
    }
    portEXIT_CRITICAL(&s_lock);
    return n;
}

void ride_history_accumulate(ride_day_t *total, const ride_day_t *day)
{
    total->meters += day->meters;
    total->ride_s += day->ride_s;
    total->move_s += day->move_s;
    total->lean_l_s += day->lean_l_s;
    total->lean_l_deg_s += day->lean_l_deg_s;
    total->lean_r_s += day->lean_r_s;
    total->lean_r_deg_s += day->lean_r_deg_s;
    if (day->peak_left > total->peak_left) {
        total->peak_left = day->peak_left;
        total->at_peak_left = day->at_peak_left;
    }
    if (day->peak_right > total->peak_right) {
        total->peak_right = day->peak_right;
        total->at_peak_right = day->at_peak_right;
    }
    total->fast_m += day->fast_m;
    total->fast_s += day->fast_s;
    if (day->max_kmh > total->max_kmh) {
        total->max_kmh = day->max_kmh;
        total->at_max_kmh = day->at_max_kmh;
    }
}

void ride_history_month_total(uint32_t yyyymm, ride_day_t *total)
{
    ride_day_t sum = {.date = yyyymm};
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) {
        if (s_days[i].date / 100 == yyyymm) {
            ride_history_accumulate(&sum, &s_days[i]);
        }
    }
    portEXIT_CRITICAL(&s_lock);
    *total = sum;
}
