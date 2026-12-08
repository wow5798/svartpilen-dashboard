#include "fw_update.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "fw_update";

#define FW_CONFIRM_S   20        /* run this long before the update is kept */
#define CHUNK_SIZE     (16 * 1024)

static volatile int s_progress = -1;

int fw_update_progress(void)
{
    return s_progress;
}

static void confirm_cb(void *arg)
{
    (void)arg;
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "Firmware %s confirmed", esp_app_get_description()->version);
    }
}

void fw_update_confirm_later(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "Running %s %s (%s)", app->project_name, app->version,
             esp_ota_get_running_partition()->label);
    const esp_timer_create_args_t args = {.callback = confirm_cb, .name = "fw_confirm"};
    esp_timer_handle_t timer;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, (uint64_t)FW_CONFIRM_S * 1000000ULL);
    }
}

/* Moves the file aside so it is not applied again. */
static void set_aside(const char *path, const char *to)
{
    unlink(to);
    if (rename(path, to) != 0) {
        unlink(path);
    }
}

esp_err_t fw_update_from_file(const char *path, const char *done_path,
                              const char *bad_path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    /* The app description follows the image and first segment headers. */
    struct {
        esp_image_header_t image;
        esp_image_segment_header_t segment;
        esp_app_desc_t app;
    } __attribute__((packed)) head;
    const esp_app_desc_t *running = esp_app_get_description();
    if (fread(&head, 1, sizeof(head), f) != sizeof(head) ||
        head.image.magic != ESP_IMAGE_HEADER_MAGIC ||
        head.app.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(head.app.project_name, running->project_name,
                sizeof(head.app.project_name)) != 0) {
        fclose(f);
        ESP_LOGW(TAG, "%s is not a firmware for this board: set aside", path);
        set_aside(path, bad_path);
        return ESP_ERR_INVALID_ARG;
    }
    if (memcmp(head.app.app_elf_sha256, running->app_elf_sha256,
               sizeof(running->app_elf_sha256)) == 0) {
        fclose(f);
        ESP_LOGI(TAG, "%s is the running firmware: set aside", path);
        set_aside(path, done_path);
        return ESP_ERR_INVALID_STATE;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL || (size_t)st.st_size > target->size) {
        fclose(f);
        ESP_LOGE(TAG, "No OTA slot for %ld bytes", (long)st.st_size);
        set_aside(path, bad_path);
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "Updating %s -> %s (%s, %ld bytes)", running->version,
             head.app.version, target->label, (long)st.st_size);

    uint8_t *chunk = heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    s_progress = 0;
    esp_ota_handle_t ota;
    /* Sequential writes: erased as it goes, no long blocking erase. */
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (err == ESP_OK) {
        rewind(f);
        size_t done = 0;
        size_t n;
        while ((n = fread(chunk, 1, CHUNK_SIZE, f)) > 0) {
            err = esp_ota_write(ota, chunk, n);
            if (err != ESP_OK) {
                break;
            }
            done += n;
            s_progress = (int)((done * 100) / (size_t)st.st_size);
            vTaskDelay(1);   /* let the UI and the watchdog run */
        }
        if (err == ESP_OK && ferror(f)) {
            err = ESP_FAIL;
        }
        if (err == ESP_OK) {
            err = esp_ota_end(ota);   /* checks the image (hash) */
        } else {
            esp_ota_abort(ota);
        }
    }
    fclose(f);
    free(chunk);

    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(target);
    }
    if (err != ESP_OK) {
        s_progress = -1;
        ESP_LOGE(TAG, "Update failed: %s", esp_err_to_name(err));
        set_aside(path, bad_path);
        return err;
    }
    set_aside(path, done_path);
    s_progress = 100;
    ESP_LOGI(TAG, "Update written, restarting");
    vTaskDelay(pdMS_TO_TICKS(1500));   /* show 100 % */
    esp_restart();
    return ESP_OK;
}
