#include "ride_history.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "history";

#define HISTORY_PARTITION "history"
#define HISTORY_NAMESPACE "days"
#define HISTORY_MAX_DAYS  2000   /* RAM copy, PSRAM (24 KB) */

typedef struct {
    uint32_t meters;
    uint32_t ride_s;
    uint32_t move_s;
} stored_day_t;

#define STORED_V1_SIZE 8   /* meters + ride_s, before move_s */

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
            (size == sizeof(stored) || size == STORED_V1_SIZE)) {
            s_days[s_count].date = (uint32_t)strtoul(info.key, NULL, 10);
            s_days[s_count].meters = stored.meters;
            s_days[s_count].ride_s = stored.ride_s;
            s_days[s_count].move_s = size == sizeof(stored) ? stored.move_s
                                                            : stored.ride_s;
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
    ESP_LOGI(TAG, "Loaded %d days", s_count);
    return ESP_OK;
}

void ride_history_record(uint32_t date, uint32_t meters, uint32_t ride_s,
                         uint32_t move_s)
{
    if (!s_ready || date == 0 || (meters == 0 && ride_s == 0)) {
        return;
    }
    const ride_day_t day = {.date = date, .meters = meters, .ride_s = ride_s,
                            .move_s = move_s};
    portENTER_CRITICAL(&s_lock);
    upsert_locked(&day);
    portEXIT_CRITICAL(&s_lock);

    char key[16];
    snprintf(key, sizeof(key), "%08" PRIu32, date);
    const stored_day_t stored = {.meters = meters, .ride_s = ride_s, .move_s = move_s};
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
    ESP_LOGI(TAG, "Day %" PRIu32 ": %" PRIu32 " m, %" PRIu32 " s", date, meters, ride_s);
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

void ride_history_month_total(uint32_t yyyymm, uint32_t *meters, uint32_t *ride_s,
                              uint32_t *move_s)
{
    uint32_t m = 0;
    uint32_t s = 0;
    uint32_t mv = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_count; i++) {
        if (s_days[i].date / 100 == yyyymm) {
            m += s_days[i].meters;
            s += s_days[i].ride_s;
            mv += s_days[i].move_s;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    *meters = m;
    *ride_s = s;
    *move_s = mv;
}
