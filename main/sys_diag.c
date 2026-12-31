#include "sys_diag.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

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
                 "trip=%d di_button=%d swdraw=%d | internal heap free=%u min=%u | "
                 "psram free=%u min=%u",
                 stack_free("nimble_host"), stack_free("lvgl"), stack_free("can_rx"),
                 stack_free("trip"), stack_free("di_button"), stack_free("swdraw"),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned int)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    }
}

static bool is_abnormal(esp_reset_reason_t reason)
{
    return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
           reason == ESP_RST_BROWNOUT;
}

/* Keeps a count and the latest abnormal reset in NVS, so it survives the
   reset that opening the serial port causes. */
static void record_reset(esp_reset_reason_t reason)
{
    esp_err_t err = nvs_flash_init();   /* second init elsewhere is a no-op */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS unavailable: %s", esp_err_to_name(err));
        return;
    }
    nvs_handle_t handle;
    if (nvs_open("diag", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    uint32_t count = 0;
    uint8_t last = 0;
    nvs_get_u32(handle, "abn_cnt", &count);
    nvs_get_u8(handle, "abn_last", &last);
    if (is_abnormal(reason)) {
        count++;
        last = (uint8_t)reason;
        nvs_set_u32(handle, "abn_cnt", count);
        nvs_set_u8(handle, "abn_last", last);
        nvs_commit(handle);
    }
    nvs_close(handle);
    if (count > 0) {
        ESP_LOGW(TAG, "Abnormal resets recorded: %" PRIu32 " (latest: %s)",
                 count, reset_reason_name((esp_reset_reason_t)last));
    }
}

/* If the last crash left a core dump in flash, log its summary: task, PC,
   exception cause/address and the backtrace (decode with addr2line or
   "idf.py coredump-info"). The dump is kept until erased. */
static void log_core_dump(void)
{
    if (esp_core_dump_image_check() != ESP_OK) {
        return;
    }
    esp_core_dump_summary_t *summary = malloc(sizeof(*summary));
    if (summary == NULL) {
        return;
    }
    if (esp_core_dump_get_summary(summary) == ESP_OK) {
        char bt[16 * 11 + 1];
        size_t pos = 0;
        for (uint32_t i = 0; i < summary->exc_bt_info.depth && i < 16; i++) {
            pos += snprintf(&bt[pos], sizeof(bt) - pos, " 0x%08" PRIx32,
                            summary->exc_bt_info.bt[i]);
        }
        bt[pos] = '\0';
        ESP_LOGE(TAG, "Core dump in flash: task=%s pc=0x%08" PRIx32
                 " exccause=%" PRIu32 " excvaddr=0x%08" PRIx32 " elf=%.8s%s",
                 summary->exc_task, summary->exc_pc, summary->ex_info.exc_cause,
                 summary->ex_info.exc_vaddr, (const char *)summary->app_elf_sha256,
                 summary->exc_bt_info.corrupted ? " (backtrace corrupted)" : "");
        ESP_LOGE(TAG, "Core dump backtrace:%s", bt);
    }
    free(summary);
}

void sys_diag_start(void)
{
    const esp_reset_reason_t reason = esp_reset_reason();
    if (is_abnormal(reason)) {
        ESP_LOGE(TAG, "Last reset: %s", reset_reason_name(reason));
    } else {
        ESP_LOGI(TAG, "Last reset: %s", reset_reason_name(reason));
    }
    record_reset(reason);
    log_core_dump();
    xTaskCreate(diag_task, "sys_diag", DIAG_STACK_SIZE, NULL, DIAG_PRIORITY, NULL);
}
