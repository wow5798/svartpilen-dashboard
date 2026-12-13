#include "di_button.h"

#include <stdbool.h>
#include <stdint.h>

#include "ble_hid.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "waveshare_rgb_lcd_port.h"

static volatile di_button_short_hook_t s_short_hook;
static volatile di_button_press_hook_t s_di1_hook;

static const char *TAG = "di_button";

/*
 * CH422G: each command is its own I2C address.
 *   0x24 system parameter (bit0 IO_OE: 1 = EXIO0-7 outputs, 0 = inputs)
 *   0x38 EXIO0-7 output latch
 *   0x26 EXIO0-7 input read
 * The direction is shared by all eight EXIO pins, and the board keeps them as
 * outputs (backlight EXIO2, touch reset EXIO1, SD CS EXIO4). To read DI0
 * (EXIO0), the bank is switched to input for one read and straight back to
 * output, with the output latch rewritten (well under 1 ms). Per the board
 * schematic, DISP and SD_CS have pull-ups, so they hold during that window;
 * the touch reset line keeps its level over such a short time.
 * SD card access holds the EXIO lock, so a read never lands inside an SPI
 * transfer (the CS line would rise for that moment); the sample is then
 * skipped.
 *
 * The backlight (EXIO2) is only held by its pull-up while the bank is an
 * input, and the screen dimmed for a moment while riding: this task runs
 * at a low priority, so the CAN / IMU / trip tasks could preempt it inside
 * the window and stretch it. The window now runs at WINDOW_PRIORITY
 * (above CAN rx), and its length is measured and logged.
 */
#define CH422G_ADDR_SYSTEM     0x24
#define CH422G_ADDR_OUTPUT     0x38
#define CH422G_ADDR_INPUT      0x26
#define CH422G_SYSTEM_OUTPUT   0x01
#define CH422G_SYSTEM_INPUT    0x00
#define DI0_BIT                0x01   /* EXIO0 */
#define DI1_BIT                0x20   /* EXIO5 */

#define SAMPLE_PERIOD_MS       20
#define DEBOUNCE_SAMPLES       3      /* 60 ms stable */
#define LONG_PRESS_MS          700    /* held this long: previous track */
#define I2C_TIMEOUT_MS         100
#define TASK_STACK_SIZE        3584   /* 3072 left 820 B with DI1 */
#define TASK_PRIORITY          2
#define WINDOW_PRIORITY        10     /* above can_rx (8): no preemption */
#define WINDOW_WARN_US         2000   /* log such a window at once */
#define WINDOW_REPORT_SAMPLES  3000   /* max window logged every ~60 s */

static int64_t s_window_max_us;

static esp_err_t ch422g_write(uint8_t addr, uint8_t value)
{
    return waveshare_ch422g_write(addr, value, I2C_TIMEOUT_MS);
}

typedef enum { EXIO_READ_OK, EXIO_READ_FAILED, EXIO_READ_BUSY } exio_read_t;

/* Reads the raw EXIO0-7 levels. Always restores the outputs, even after a
   failed read. BUSY: the SD card holds the EXIO lock, sample skipped. */
static exio_read_t read_exio(uint8_t *levels)
{
    if (!waveshare_exio_lock(SAMPLE_PERIOD_MS)) {
        return EXIO_READ_BUSY;
    }
    vTaskPrioritySet(NULL, WINDOW_PRIORITY);
    const int64_t start = esp_timer_get_time();
    esp_err_t err = ch422g_write(CH422G_ADDR_SYSTEM, CH422G_SYSTEM_INPUT);
    if (err == ESP_OK) {
        err = waveshare_ch422g_read_input(levels, I2C_TIMEOUT_MS);
    }
    const esp_err_t restore1 = ch422g_write(CH422G_ADDR_SYSTEM, CH422G_SYSTEM_OUTPUT);
    const esp_err_t restore2 = ch422g_write(CH422G_ADDR_OUTPUT, waveshare_exio_output());
    const int64_t window_us = esp_timer_get_time() - start;
    vTaskPrioritySet(NULL, TASK_PRIORITY);
    waveshare_exio_unlock();
    if (window_us > s_window_max_us) {
        s_window_max_us = window_us;
    }
    if (window_us >= WINDOW_WARN_US) {
        ESP_LOGW(TAG, "EXIO input window %lld us (backlight on pull-up)",
                 (long long)window_us);
    }
    if (restore1 != ESP_OK || restore2 != ESP_OK) {
        ESP_LOGW(TAG, "CH422G output restore failed: %s / %s",
                 esp_err_to_name(restore1), esp_err_to_name(restore2));
    }
    return err == ESP_OK ? EXIO_READ_OK : EXIO_READ_FAILED;
}

static void di_button_task(void *argument)
{
    (void)argument;

    bool stable_pressed = false;
    bool candidate = false;
    int same_count = 0;
    uint32_t errors = 0;
    TickType_t pressed_at = 0;
    bool long_sent = false;
    /* DI1: debounced like DI0; acts on the press. */
    bool di1_stable = false;
    bool di1_candidate = false;
    int di1_same = 0;

    uint32_t samples = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
        if (++samples >= WINDOW_REPORT_SAMPLES) {
            samples = 0;
            ESP_LOGI(TAG, "EXIO input window max %lld us",
                     (long long)s_window_max_us);
            s_window_max_us = 0;
        }

        uint8_t levels = 0xFF;
        const exio_read_t read = read_exio(&levels);
        if (read == EXIO_READ_BUSY) {
            continue;
        }
        if (read != EXIO_READ_OK) {
            if ((errors++ % 250) == 0) {   /* at most every ~5 s */
                ESP_LOGW(TAG, "CH422G read failed");
            }
            continue;
        }

        const bool di1 = (levels & DI1_BIT) == 0;
        if (di1 == di1_candidate) {
            if (di1_same < DEBOUNCE_SAMPLES) {
                di1_same++;
            }
        } else {
            di1_candidate = di1;
            di1_same = 1;
        }
        if (di1_same >= DEBOUNCE_SAMPLES && di1_candidate != di1_stable) {
            di1_stable = di1_candidate;
            ESP_LOGI(TAG, "DI1 %s", di1_stable ? "pressed" : "released");
            const di_button_press_hook_t hook = s_di1_hook;
            if (di1_stable && hook != NULL) {
                hook();
            }
        }

        const bool pressed = (levels & DI0_BIT) == 0;
        if (pressed == candidate) {
            if (same_count < DEBOUNCE_SAMPLES) {
                same_count++;
            }
        } else {
            candidate = pressed;
            same_count = 1;
        }

        /* Short press (released before LONG_PRESS_MS): next track, sent on
           release. Long press: previous track, sent as soon as the hold
           reaches LONG_PRESS_MS; the release then sends nothing. */
        if (same_count >= DEBOUNCE_SAMPLES && candidate != stable_pressed) {
            stable_pressed = candidate;
            ESP_LOGI(TAG, "DI0 %s", stable_pressed ? "pressed" : "released");
            if (stable_pressed) {
                pressed_at = xTaskGetTickCount();
                long_sent = false;
            } else if (!long_sent) {
                const di_button_short_hook_t hook = s_short_hook;
                if (hook == NULL || !hook()) {
                    ble_hid_press_media_key(BLE_HID_KEY_NEXT_TRACK);
                }
            }
        }
        if (stable_pressed && !long_sent &&
            (xTaskGetTickCount() - pressed_at) >= pdMS_TO_TICKS(LONG_PRESS_MS)) {
            long_sent = true;
            ESP_LOGI(TAG, "DI0 long press");
            ble_hid_press_media_key(BLE_HID_KEY_PREV_TRACK);
        }
    }
}

void di_button_set_short_hook(di_button_short_hook_t hook)
{
    s_short_hook = hook;
}

void di_button_set_di1_hook(di_button_press_hook_t hook)
{
    s_di1_hook = hook;
}

esp_err_t di_button_start(void)
{
    if (xTaskCreate(di_button_task, "di_button", TASK_STACK_SIZE, NULL,
                    TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create DI0 button task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
