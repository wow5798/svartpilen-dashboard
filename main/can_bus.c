#include "can_bus.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "can_decoder.h"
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

#ifndef CONFIG_SVARTPILEN_CAN_BITRATE
#define CONFIG_SVARTPILEN_CAN_BITRATE 500000
#endif

static can_bus_status_callback_t s_status_callback;
static can_bus_snapshot_t s_snapshot;
static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;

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

static void notify_status(can_bus_state_t state)
{
    if (s_status_callback != NULL) {
        s_status_callback(state);
    }
}

static void log_can_frame(const twai_message_t *message)
{
    char data_text[3 * 8 + 1] = {0};
    size_t offset = 0;

    for (uint8_t i = 0; i < message->data_length_code && i < 8; i++) {
        int written = snprintf(&data_text[offset], sizeof(data_text) - offset,
                               "%s%02X", i == 0 ? "" : " ", message->data[i]);
        if (written <= 0 || (size_t)written >= sizeof(data_text) - offset) {
            break;
        }
        offset += (size_t)written;
    }

    ESP_LOGI(TAG, "RX %s ID=0x%03" PRIX32 " DLC=%u DATA=[%s]",
             message->extd ? "EXT" : "STD",
             message->identifier,
             (unsigned int)message->data_length_code,
             data_text);
}

static void update_snapshot(const twai_message_t *message)
{
    const uint32_t now_ms = esp_log_timestamp();

    portENTER_CRITICAL(&s_snapshot_mux);
    const bool decoded = can_decoder_process(message, &s_snapshot);
    if (decoded) {
        switch (message->identifier) {
        case 0x120: s_snapshot.last_rx_120_ms = now_ms; break;
        case 0x129: s_snapshot.last_rx_129_ms = now_ms; break;
        case 0x12A: s_snapshot.last_rx_12a_ms = now_ms; break;
        case 0x12B: s_snapshot.last_rx_12b_ms = now_ms; break;
        case 0x290: s_snapshot.last_rx_290_ms = now_ms; break;
        case 0x450: s_snapshot.last_rx_450_ms = now_ms; break;
        case 0x540: s_snapshot.last_rx_540_ms = now_ms; break;
        default: break;
        }
    }
    portEXIT_CRITICAL(&s_snapshot_mux);

    if (decoded) {
        ESP_LOGD(TAG, "Decoded CAN ID=0x%03" PRIX32, message->identifier);
    }
}

bool can_bus_get_snapshot(can_bus_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return false;
    }

    portENTER_CRITICAL(&s_snapshot_mux);
    memcpy(snapshot, &s_snapshot, sizeof(*snapshot));
    portEXIT_CRITICAL(&s_snapshot_mux);
    return true;
}

static void can_rx_task(void *argument)
{
    (void)argument;
    twai_message_t message;
    twai_status_info_t status;

    notify_status(CAN_BUS_LISTENING);
    ESP_LOGI(TAG, "Listen Only active: TX=GPIO%d RX=GPIO%d bitrate=%d",
             (int)CAN_TX_GPIO, (int)CAN_RX_GPIO,
             CONFIG_SVARTPILEN_CAN_BITRATE);

    TickType_t last_status_tick = xTaskGetTickCount();

    for (;;) {
        esp_err_t result = twai_receive(&message, pdMS_TO_TICKS(200));
        if (result == ESP_OK) {
            if (!message.rtr) {
                log_can_frame(&message);
                update_snapshot(&message);
            }
        } else if (result != ESP_ERR_TIMEOUT) {
            ESP_LOGE(TAG, "twai_receive failed: %s", esp_err_to_name(result));
            notify_status(CAN_BUS_ERROR);
            vTaskDelay(pdMS_TO_TICKS(500));
        }

        if ((xTaskGetTickCount() - last_status_tick) >= pdMS_TO_TICKS(1000)) {
            last_status_tick = xTaskGetTickCount();
            if (twai_get_status_info(&status) == ESP_OK) {
                if (status.state == TWAI_STATE_BUS_OFF) {
                    notify_status(CAN_BUS_BUS_OFF);
                } else if (status.state == TWAI_STATE_RUNNING) {
                    notify_status(CAN_BUS_LISTENING);
                } else {
                    notify_status(CAN_BUS_ERROR);
                }
            }
        }
    }
}

esp_err_t can_bus_start(can_bus_status_callback_t status_callback)
{
    s_status_callback = status_callback;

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
