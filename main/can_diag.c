#include "can_diag.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

static const char *TAG = "can_diag";

#define DIAG_MAX_KEYS        48
#define DIAG_PERIOD_MS       100
#define DIAG_MIN_INTERVAL_MS 300
#define DIAG_TASK_STACK      3072
#define DIAG_TASK_PRIORITY   2

typedef struct {
    uint32_t id;
    int16_t mux;          /* D0 for multiplexed IDs, -1 otherwise */
    uint8_t dlc;
    uint8_t data[8];
    uint8_t changed;      /* bytes that changed since the last line */
    bool is_new;
    bool dirty;
    uint32_t frames;
    uint32_t last_log_ms;
} diag_entry_t;

static diag_entry_t s_entries[DIAG_MAX_KEYS];
static int s_entry_count;
static uint32_t s_dropped_ids;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool is_multiplexed(uint32_t id)
{
    return id == 0x540 || id == 0x541;
}

/* Bytes that never trigger a line (bit n = Dn): decoded, continuously
   changing values and rolling counters. They are still printed. */
static uint8_t ignore_mask(uint32_t id, int mux)
{
    uint8_t mask = 0x80; /* D7: rolling counter on most IDs */
    switch (id) {
    case 0x120:
        mask |= 0x07; /* RPM D0-D1, throttle D2 */
        break;
    case 0x12B:
        mask |= 0x0F; /* wheel speeds D0-D3 */
        break;
    case 0x540:
        if (mux == 0x02) {
            mask |= 0x46; /* RPM candidate D1-D2, coolant D6(-D7) */
        }
        break;
    default:
        break;
    }
    return mask;
}

void can_diag_record(const twai_message_t *message)
{
    const uint8_t dlc = message->data_length_code > 8 ? 8 : message->data_length_code;
    const int mux = (is_multiplexed(message->identifier) && dlc > 0)
                        ? message->data[0] : -1;

    portENTER_CRITICAL(&s_lock);
    diag_entry_t *entry = NULL;
    for (int i = 0; i < s_entry_count; i++) {
        if (s_entries[i].id == message->identifier && s_entries[i].mux == mux) {
            entry = &s_entries[i];
            break;
        }
    }
    if (entry == NULL) {
        if (s_entry_count < DIAG_MAX_KEYS) {
            entry = &s_entries[s_entry_count++];
            memset(entry, 0, sizeof(*entry));
            entry->id = message->identifier;
            entry->mux = (int16_t)mux;
            entry->dlc = dlc;
            memcpy(entry->data, message->data, dlc);
            entry->is_new = true;
            entry->dirty = true;
        } else {
            s_dropped_ids++;
        }
    } else {
        uint8_t diff = 0;
        for (int b = 0; b < 8; b++) {
            const uint8_t value = b < dlc ? message->data[b] : 0;
            if (value != entry->data[b]) {
                diff |= (uint8_t)(1u << b);
            }
            entry->data[b] = value;
        }
        if (dlc != entry->dlc) {
            entry->dlc = dlc;
            diff |= 0x01;
        }
        diff &= (uint8_t)~ignore_mask(entry->id, entry->mux);
        if (diff != 0) {
            entry->changed |= diff;
            entry->dirty = true;
        }
    }
    if (entry != NULL) {
        entry->frames++;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void log_entry(const diag_entry_t *e)
{
    char key[16];
    if (e->mux >= 0) {
        snprintf(key, sizeof(key), "%03" PRIX32 "/%02X", e->id, (unsigned int)e->mux);
    } else {
        snprintf(key, sizeof(key), "%03" PRIX32, e->id);
    }
    /* "D2 D4" style list of the bytes that changed. */
    char changed[32] = "";
    size_t used = 0;
    for (int b = 0; b < 8 && used < sizeof(changed) - 4; b++) {
        if ((e->changed & (1u << b)) != 0) {
            used += (size_t)snprintf(changed + used, sizeof(changed) - used,
                                     used == 0 ? "D%d" : " D%d", b);
        }
    }
    ESP_LOGI(TAG, "%s %-6s D=[%02X %02X %02X %02X %02X %02X %02X %02X] dlc=%u %s%s",
             e->is_new ? "NEW" : "CHG", key,
             e->data[0], e->data[1], e->data[2], e->data[3],
             e->data[4], e->data[5], e->data[6], e->data[7],
             (unsigned int)e->dlc, e->is_new ? "" : "chg=", changed);
}

static void diag_task(void *argument)
{
    (void)argument;
    static diag_entry_t pending[DIAG_MAX_KEYS]; /* off the task stack */
    uint32_t last_summary_ms = esp_log_timestamp();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(DIAG_PERIOD_MS));
        const uint32_t now_ms = esp_log_timestamp();

        int n = 0;
        portENTER_CRITICAL(&s_lock);
        for (int i = 0; i < s_entry_count; i++) {
            diag_entry_t *e = &s_entries[i];
            if (e->dirty && (e->is_new ||
                             (uint32_t)(now_ms - e->last_log_ms) >= DIAG_MIN_INTERVAL_MS)) {
                pending[n++] = *e;
                e->dirty = false;
                e->is_new = false;
                e->changed = 0;
                e->last_log_ms = now_ms;
            }
        }
        portEXIT_CRITICAL(&s_lock);

        for (int i = 0; i < n; i++) {
            log_entry(&pending[i]);
        }

        /* Once a minute: every ID with its frame count (rate check). */
        if ((uint32_t)(now_ms - last_summary_ms) >= 60000U) {
            last_summary_ms = now_ms;
            int count;
            portENTER_CRITICAL(&s_lock);
            count = s_entry_count;
            memcpy(pending, s_entries, sizeof(diag_entry_t) * (size_t)count);
            portEXIT_CRITICAL(&s_lock);
            for (int i = 0; i < count; i++) {
                if (pending[i].mux >= 0) {
                    ESP_LOGI(TAG, "SUM %03" PRIX32 "/%02X frames=%" PRIu32,
                             pending[i].id, (unsigned int)pending[i].mux, pending[i].frames);
                } else {
                    ESP_LOGI(TAG, "SUM %03" PRIX32 " frames=%" PRIu32,
                             pending[i].id, pending[i].frames);
                }
            }
            if (s_dropped_ids > 0) {
                ESP_LOGW(TAG, "table full: %" PRIu32 " frames of extra IDs ignored",
                         s_dropped_ids);
            }
        }
    }
}

void can_diag_start(void)
{
    /* Stack in PSRAM: internal RAM is short, and this task never writes
       flash (a PSRAM stack must not, the cache is off meanwhile). */
    if (xTaskCreateWithCaps(diag_task, "can_diag", DIAG_TASK_STACK, NULL,
                            DIAG_TASK_PRIORITY, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the diagnostic log task");
        return;
    }
    ESP_LOGI(TAG, "CAN change log active (CHG lines; RPM/throttle/wheel/coolant/D7 do not trigger)");
}
