#include "can_unknown.h"

#include <string.h>

#include "can_bus.h"
#include "driver/twai.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "can_unknown";

#define UNKNOWN_TASK_PERIOD_MS 200
#define UNKNOWN_TASK_STACK_SIZE 4096
#define UNKNOWN_TASK_PRIORITY 3
#define SILENCE_RESET_MS 10000U  /* auto-reset after this much CAN silence */

typedef struct {
    uint16_t id;
    uint8_t index;
} track_def_t;

/* Every byte the decoder does not fully consume, in display order
   (the screen fills column 1 with the first half, column 2 with the
   rest). Partly decoded bytes are tracked whole. */
static const track_def_t TRACKED[CAN_UNKNOWN_TRACKED_COUNT] = {
    {0x120, 3}, {0x120, 4}, {0x120, 5}, {0x120, 6}, {0x120, 7},
    {0x129, 1}, {0x129, 2}, {0x129, 3}, {0x129, 4}, {0x129, 5},
    {0x129, 6}, {0x129, 7},
    {0x12A, 0}, {0x12A, 1}, {0x12A, 2}, {0x12A, 3}, {0x12A, 4},
    {0x12A, 5}, {0x12A, 6}, {0x12A, 7},
    {0x12B, 4},
    {0x290, 2}, {0x290, 3}, {0x290, 4}, {0x290, 5}, {0x290, 6},
    {0x290, 7},
    {0x450, 0}, {0x450, 1}, {0x450, 2}, {0x450, 3}, {0x450, 4},
    {0x450, 5}, {0x450, 6}, {0x450, 7},
    {0x540, 0}, {0x540, 1}, {0x540, 3}, {0x540, 4}, {0x540, 5},
    {0x540, 6}, {0x540, 7},
};

static const uint16_t KNOWN_IDS[] = {
    0x120, 0x129, 0x12A, 0x12B, 0x290, 0x450, 0x540,
};

/* Written by the CAN RX task (observer) and the unknown task, read by
   the UI. All access happens under s_mux. */
static can_unknown_byte_t s_bytes[CAN_UNKNOWN_TRACKED_COUNT];
static can_unknown_id_t s_other[CAN_UNKNOWN_OTHER_MAX];
static int s_other_count;
static uint32_t s_total_frames;
static uint32_t s_window_frames;  /* frames since the last FPS sample */
static uint32_t s_frames_per_sec;
static uint32_t s_last_frame_ms;
static bool s_any_frame;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Published copy for the UI. Only plain copies happen under s_view_mux. */
static can_unknown_view_t s_view;
static portMUX_TYPE s_view_mux = portMUX_INITIALIZER_UNLOCKED;

static bool is_known_id(uint16_t id)
{
    for (size_t i = 0; i < sizeof(KNOWN_IDS) / sizeof(KNOWN_IDS[0]); i++) {
        if (KNOWN_IDS[i] == id) {
            return true;
        }
    }
    return false;
}

/* Caller holds s_mux. */
static void reset_locked(void)
{
    for (int i = 0; i < CAN_UNKNOWN_TRACKED_COUNT; i++) {
        s_bytes[i].min = s_bytes[i].cur;
        s_bytes[i].max = s_bytes[i].cur;
        s_bytes[i].changes = 0;
    }
    s_other_count = 0;
    memset(s_other, 0, sizeof(s_other));
}

/* Called from the CAN RX task for every received non-RTR frame. */
static void observe_frame(const twai_message_t *message)
{
    if (message->extd) {
        return;
    }
    const uint16_t id = (uint16_t)message->identifier;
    const uint32_t now_ms = esp_log_timestamp();

    portENTER_CRITICAL(&s_mux);
    s_total_frames++;
    s_window_frames++;
    s_last_frame_ms = now_ms;
    s_any_frame = true;

    if (is_known_id(id)) {
        if (message->data_length_code == 8) {
            for (int i = 0; i < CAN_UNKNOWN_TRACKED_COUNT; i++) {
                if (TRACKED[i].id != id) {
                    continue;
                }
                can_unknown_byte_t *byte = &s_bytes[i];
                const uint8_t value = message->data[TRACKED[i].index];
                if (!byte->seen) {
                    byte->seen = true;
                    byte->cur = value;
                    byte->min = value;
                    byte->max = value;
                } else {
                    if (value != byte->cur) {
                        byte->cur = value;
                        byte->changes++;
                        byte->last_change_ms = now_ms;
                    }
                    if (value < byte->min) {
                        byte->min = value;
                    }
                    if (value > byte->max) {
                        byte->max = value;
                    }
                }
            }
        }
    } else {
        int slot = -1;
        for (int i = 0; i < s_other_count; i++) {
            if (s_other[i].id == id) {
                slot = i;
                break;
            }
        }
        if (slot < 0 && s_other_count < CAN_UNKNOWN_OTHER_MAX) {
            slot = s_other_count++;
            s_other[slot].id = id;
            s_other[slot].count = 0;
        }
        if (slot >= 0) {
            s_other[slot].count++;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

static void publish_view(uint32_t now_ms)
{
    can_unknown_view_t view;
    portENTER_CRITICAL(&s_mux);
    memcpy(view.bytes, s_bytes, sizeof(view.bytes));
    memcpy(view.other_ids, s_other, sizeof(view.other_ids));
    view.other_count = s_other_count;
    view.frames_per_sec = s_frames_per_sec;
    view.total_frames = s_total_frames;
    view.can_active = s_any_frame &&
                      (uint32_t)(now_ms - s_last_frame_ms) <= 1000U;
    portEXIT_CRITICAL(&s_mux);

    portENTER_CRITICAL(&s_view_mux);
    s_view = view;
    portEXIT_CRITICAL(&s_view_mux);
}

static void unknown_task(void *argument)
{
    (void)argument;

    uint32_t last_fps_ms = esp_log_timestamp();
    bool silence_reset_done = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(UNKNOWN_TASK_PERIOD_MS));
        const uint32_t now_ms = esp_log_timestamp();

        portENTER_CRITICAL(&s_mux);
        /* FPS over the elapsed window (nominally 1 s). */
        const uint32_t elapsed_ms = now_ms - last_fps_ms;
        if (elapsed_ms >= 1000U) {
            s_frames_per_sec = (uint32_t)(
                (uint64_t)s_window_frames * 1000U / elapsed_ms);
            s_window_frames = 0;
            last_fps_ms = now_ms;
        }
        /* End of a ride leg: 10 s without any frame restarts MIN/MAX so
           the next leg is measured fresh. Once per silence period. */
        if (s_any_frame &&
            (uint32_t)(now_ms - s_last_frame_ms) >= SILENCE_RESET_MS) {
            if (!silence_reset_done) {
                reset_locked();
                silence_reset_done = true;
                ESP_LOGI(TAG, "CAN silent for %u ms: MIN/MAX reset",
                         (unsigned int)SILENCE_RESET_MS);
            }
        } else {
            silence_reset_done = false;
        }
        portEXIT_CRITICAL(&s_mux);

        publish_view(now_ms);
    }
}

void can_unknown_get(can_unknown_view_t *view)
{
    if (view == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_view_mux);
    *view = s_view;
    portEXIT_CRITICAL(&s_view_mux);
}

void can_unknown_reset(void)
{
    portENTER_CRITICAL(&s_mux);
    reset_locked();
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "MIN/MAX reset by request");
}

esp_err_t can_unknown_start(void)
{
    for (int i = 0; i < CAN_UNKNOWN_TRACKED_COUNT; i++) {
        s_bytes[i].id = TRACKED[i].id;
        s_bytes[i].index = TRACKED[i].index;
    }
    publish_view(esp_log_timestamp());

    can_bus_set_frame_observer(observe_frame);

    if (xTaskCreate(unknown_task, "can_unknown", UNKNOWN_TASK_STACK_SIZE,
                    NULL, UNKNOWN_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create unknown task");
        can_bus_set_frame_observer(NULL);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
