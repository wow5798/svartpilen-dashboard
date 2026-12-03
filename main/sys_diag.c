#include "sys_diag.h"

#include <inttypes.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sys_diag";

#define DIAG_PERIOD_MS   30000
#define DIAG_STACK_SIZE  3072
#define DIAG_PRIORITY    1

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "PANIC (crash)";
    case ESP_RST_INT_WDT:   return "INTERRUPT WATCHDOG";
    case ESP_RST_TASK_WDT:  return "TASK WATCHDOG";
    case ESP_RST_WDT:       return "OTHER WATCHDOG";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (supply voltage dropped)";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB (serial port / flashing)";
    case ESP_RST_JTAG:      return "JTAG";
    default:                return "unknown";
    }
}

/* Free stack (bytes, lowest ever) of a task by name; -1 if not found. */
static int stack_free(const char *name)
{
    TaskHandle_t task = xTaskGetHandle(name);
    return task != NULL ? (int)uxTaskGetStackHighWaterMark(task) : -1;
}

static void diag_task(void *argument)
{
    (void)argument;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(DIAG_PERIOD_MS));
        ESP_LOGI(TAG, "stack free (min, bytes): nimble_host=%d lvgl=%d can_rx=%d "
                 "trip=%d di_button=%d | internal heap free=%u min=%u",
                 stack_free("nimble_host"), stack_free("lvgl"), stack_free("can_rx"),
                 stack_free("trip"), stack_free("di_button"),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    }
}

void sys_diag_start(void)
{
    const esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
        reason == ESP_RST_BROWNOUT) {
        ESP_LOGE(TAG, "Last reset: %s", reset_reason_name(reason));
    } else {
        ESP_LOGI(TAG, "Last reset: %s", reset_reason_name(reason));
    }
    xTaskCreate(diag_task, "sys_diag", DIAG_STACK_SIZE, NULL, DIAG_PRIORITY, NULL);
}
