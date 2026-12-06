#include "can_bus.h"

#include <inttypes.h>
#include <string.h>

#include "can_decoder.h"
#include "can_diag.h"
#include "driver/gpio.h"
#include "driver/twai.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "svartpilen_can";

#define CAN_TX_GPIO GPIO_NUM_15
#define CAN_RX_GPIO GPIO_NUM_16
#define CAN_RX_TASK_STACK_SIZE 4096
#define CAN_RX_TASK_PRIORITY 8
#define CAN_RX_TIMEOUT_MS 200
#define CAN_STATUS_PERIOD_MS 1000
#define CAN_STATS_PERIOD_MS 10000
#define CAN_LOG_12B_PERIOD_MS 250
#define CAN_LOG_540_PERIOD_MS 1000

#ifndef CONFIG_SVARTPILEN_CAN_BITRATE
#define CONFIG_SVARTPILEN_CAN_BITRATE 500000
#endif

static can_bus_status_callback_t s_status_callback;
static can_bus_frame_observer_t s_frame_observer;
static can_bus_state_t s_last_state = CAN_BUS_STOPPED;
static bool s_state_notified;

/* Shared with the UI. Written only under s_snapshot_mux. */
static can_bus_snapshot_t s_snapshot;
static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;

/* Owned by the CAN RX task only. Decoding happens here without a lock. */
static can_bus_snapshot_t s_work;

static twai_timing_config_t can_timing_config(void)
{
#if CONFIG_SVARTPILEN_CAN_BITRATE == 125000
    twai_timing_config_t config = TWAI_TIMING_CONFIG_125KBITS();
#elif CONFIG_SVARTPILEN_CAN_BITRATE == 250000
    twai_timing_config_t config = TWAI_TIMING_CONFIG_250KBITS();
#elif CONFIG_SVARTPILEN_CAN_BITRATE == 500000
    twai_timing_config_t config = TWAI_TIMING_CONFIG_500KBITS();
#else
#error "Unsupported CONFIG_SVARTPILEN_CAN_BITRATE"
#endif
    return config;
}

/* Notifies only on state change so the callback is not called every second. */
static void notify_status(can_bus_state_t state)
{
    if (s_state_notified && state == s_last_state) {
        return;
    }
    s_last_state = state;
    s_state_notified = true;

    if (s_status_callback != NULL) {
        s_status_callback(state);
    }
}

static void stamp_frame(uint32_t id, uint32_t now_ms)
{
    switch (id) {
    case 0x120: s_work.last_rx_120_ms = now_ms; break;
    case 0x129: s_work.last_rx_129_ms = now_ms; break;
    case 0x12A: s_work.last_rx_12a_ms = now_ms; break;
    case 0x12B: s_work.last_rx_12b_ms = now_ms; break;
    case 0x290: s_work.last_rx_290_ms = now_ms; break;
    case 0x450: s_work.last_rx_450_ms = now_ms; break;
    case 0x540: s_work.last_rx_540_ms = now_ms; break;
    default: break;
    }
}

/* Returns true when the frame belonged to a known ID. No logging here. */
static bool update_snapshot(const twai_message_t *message)
{
    const uint32_t flags = can_decoder_process(message, &s_work);
    if (flags == CAN_DECODE_NONE) {
        return false;
    }

    const uint32_t now_ms = esp_log_timestamp();
    stamp_frame(message->identifier, now_ms);
    if ((flags & CAN_DECODE_RPM_NONZERO) != 0) {
        s_work.last_rpm_nonzero_ms = now_ms;
    }
    if ((flags & CAN_DECODE_COOLANT) != 0) {
        s_work.last_coolant_ms = now_ms;
    }

    /* Critical section holds only a small struct copy. */
    portENTER_CRITICAL(&s_snapshot_mux);
    s_snapshot = s_work;
    portEXIT_CRITICAL(&s_snapshot_mux);
    return true;
}

bool can_bus_get_snapshot(can_bus_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return false;
    }

    portENTER_CRITICAL(&s_snapshot_mux);
    *snapshot = s_snapshot;
    portEXIT_CRITICAL(&s_snapshot_mux);
    return true;
}

static void check_bus_status(void)
{
    twai_status_info_t status;
    if (twai_get_status_info(&status) != ESP_OK) {
        return;
    }

    if (status.state == TWAI_STATE_BUS_OFF) {
        notify_status(CAN_BUS_BUS_OFF);
    } else if (status.state == TWAI_STATE_RUNNING) {
        notify_status(CAN_BUS_LISTENING);
    } else {
        notify_status(CAN_BUS_ERROR);
    }
}

static void log_stats(uint32_t rx_total, uint32_t rx_decoded)
{
    twai_status_info_t status;
    if (twai_get_status_info(&status) == ESP_OK) {
        ESP_LOGI(TAG, "stats %ds: rx=%" PRIu32 " decoded=%" PRIu32
                 " missed=%" PRIu32 " overrun=%" PRIu32 " bus_err=%" PRIu32,
                 CAN_STATS_PERIOD_MS / 1000, rx_total, rx_decoded,
                 status.rx_missed_count, status.rx_overrun_count,
                 status.bus_error_count);
    } else {
        ESP_LOGI(TAG, "stats %ds: rx=%" PRIu32 " decoded=%" PRIu32,
                 CAN_STATS_PERIOD_MS / 1000, rx_total, rx_decoded);
    }
}

#if CONFIG_SVARTPILEN_CAN_LOG_12B
/* Diagnostic only: logs the latest 0x12B frame, rate-limited by the caller.
   Never call this per frame (see CAN_DATASHEET.md section 7). */
static void log_12b(const uint8_t *d, uint32_t frames)
{
    ESP_LOGI(TAG, "12B n=%" PRIu32 " D=[%02X %02X %02X %02X %02X %02X %02X %02X]"
             " lean_raw=%d tilt_raw=%d",
             frames, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
             (int)s_work.lean_raw, (int)s_work.tilt_raw);
}
#endif

#if CONFIG_SVARTPILEN_CAN_LOG_540
/* Diagnostic only: the latest 0x540 frame of each mux (D0 = 0x02 / 0x04),
   once per second, to find which bytes track coolant temperature. */
static void log_540(const uint8_t *d02, uint32_t n02, const uint8_t *d04,
                    uint32_t n04)
{
    ESP_LOGI(TAG, "540 02 n=%" PRIu32 " D=[%02X %02X %02X %02X %02X %02X %02X %02X]"
             " | 04 n=%" PRIu32 " D=[%02X %02X %02X %02X %02X %02X %02X %02X]",
             n02, d02[0], d02[1], d02[2], d02[3], d02[4], d02[5], d02[6], d02[7],
             n04, d04[0], d04[1], d04[2], d04[3], d04[4], d04[5], d04[6], d04[7]);
}
#endif

static void can_rx_task(void *argument)
{
    (void)argument;
    twai_message_t message;

    notify_status(CAN_BUS_LISTENING);
    ESP_LOGI(TAG, "Listen Only active: TX=GPIO%d RX=GPIO%d bitrate=%d",
             (int)CAN_TX_GPIO, (int)CAN_RX_GPIO,
             CONFIG_SVARTPILEN_CAN_BITRATE);

    TickType_t last_status_tick = xTaskGetTickCount();
    TickType_t last_stats_tick = last_status_tick;
    uint32_t rx_total = 0;
    uint32_t rx_decoded = 0;
#if CONFIG_SVARTPILEN_CAN_LOG_12B
    TickType_t last_12b_tick = last_status_tick;
    uint8_t last_12b[8] = {0};
    uint32_t frames_12b = 0;
#endif
#if CONFIG_SVARTPILEN_CAN_LOG_540
    TickType_t last_540_tick = last_status_tick;
    uint8_t last_540_02[8] = {0};
    uint8_t last_540_04[8] = {0};
    uint32_t frames_540_02 = 0;
    uint32_t frames_540_04 = 0;
#endif

    for (;;) {
        /* Blocks up to CAN_RX_TIMEOUT_MS; the task sleeps while idle. */
        const esp_err_t result =
            twai_receive(&message, pdMS_TO_TICKS(CAN_RX_TIMEOUT_MS));
        if (result == ESP_OK) {
            rx_total++;
            if (!message.rtr && s_frame_observer != NULL) {
                s_frame_observer(&message);
            }
#if CONFIG_SVARTPILEN_CAN_DIAG_LOG
            if (!message.rtr) {
                can_diag_record(&message);
            }
#endif
            if (!message.rtr && update_snapshot(&message)) {
                rx_decoded++;
            }
#if CONFIG_SVARTPILEN_CAN_LOG_12B
            if (!message.rtr && !message.extd && message.identifier == 0x12B &&
                message.data_length_code == 8) {
                memcpy(last_12b, message.data, sizeof(last_12b));
                frames_12b++;
            }
#endif
#if CONFIG_SVARTPILEN_CAN_LOG_540
            if (!message.rtr && !message.extd && message.identifier == 0x540 &&
                message.data_length_code == 8) {
                if (message.data[0] == 0x02) {
                    memcpy(last_540_02, message.data, sizeof(last_540_02));
                    frames_540_02++;
                } else if (message.data[0] == 0x04) {
                    memcpy(last_540_04, message.data, sizeof(last_540_04));
                    frames_540_04++;
                }
            }
#endif
        } else if (result != ESP_ERR_TIMEOUT) {
            ESP_LOGE(TAG, "twai_receive failed: %s", esp_err_to_name(result));
            notify_status(CAN_BUS_ERROR);
            vTaskDelay(pdMS_TO_TICKS(500));
        }

        const TickType_t now_tick = xTaskGetTickCount();
        if ((now_tick - last_status_tick) >= pdMS_TO_TICKS(CAN_STATUS_PERIOD_MS)) {
            last_status_tick = now_tick;
            check_bus_status();
        }
        if ((now_tick - last_stats_tick) >= pdMS_TO_TICKS(CAN_STATS_PERIOD_MS)) {
            last_stats_tick = now_tick;
            log_stats(rx_total, rx_decoded);
            rx_total = 0;
            rx_decoded = 0;
        }
#if CONFIG_SVARTPILEN_CAN_LOG_12B
        if ((now_tick - last_12b_tick) >= pdMS_TO_TICKS(CAN_LOG_12B_PERIOD_MS)) {
            last_12b_tick = now_tick;
            if (frames_12b > 0) {
                log_12b(last_12b, frames_12b);
                frames_12b = 0;
            }
        }
#endif
#if CONFIG_SVARTPILEN_CAN_LOG_540
        if ((now_tick - last_540_tick) >= pdMS_TO_TICKS(CAN_LOG_540_PERIOD_MS)) {
            last_540_tick = now_tick;
            if (frames_540_02 > 0 || frames_540_04 > 0) {
                log_540(last_540_02, frames_540_02, last_540_04, frames_540_04);
                frames_540_02 = 0;
                frames_540_04 = 0;
            }
        }
#endif
    }
}

void can_bus_set_frame_observer(can_bus_frame_observer_t observer)
{
    s_frame_observer = observer;
}

esp_err_t can_bus_start(can_bus_status_callback_t status_callback)
{
    s_status_callback = status_callback;
    memset(&s_work, 0, sizeof(s_work));

    const twai_general_config_t general_config =
        TWAI_GENERAL_CONFIG_DEFAULT(CAN_TX_GPIO, CAN_RX_GPIO,
                                    TWAI_MODE_LISTEN_ONLY);
    const twai_timing_config_t timing_config = can_timing_config();
    const twai_filter_config_t filter_config = TWAI_FILTER_CONFIG_ACCEPT_ALL();

    esp_err_t result = twai_driver_install(&general_config,
                                           &timing_config,
                                           &filter_config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "twai_driver_install failed: %s", esp_err_to_name(result));
        notify_status(CAN_BUS_ERROR);
        return result;
    }

#if CONFIG_SVARTPILEN_CAN_DIAG_LOG
    can_diag_start();
#endif

    result = twai_start();
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "twai_start failed: %s", esp_err_to_name(result));
        twai_driver_uninstall();
        notify_status(CAN_BUS_ERROR);
        return result;
    }

    BaseType_t task_result = xTaskCreate(can_rx_task, "can_rx",
                                         CAN_RX_TASK_STACK_SIZE, NULL,
                                         CAN_RX_TASK_PRIORITY, NULL);
    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create CAN RX task");
        twai_stop();
        twai_driver_uninstall();
        notify_status(CAN_BUS_ERROR);
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}
