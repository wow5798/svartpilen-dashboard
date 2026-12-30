#include "sd_card.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "fw_update.h"
#include "ride_history.h"
#include "sdmmc_cmd.h"
#include "waveshare_rgb_lcd_port.h"

static const char *TAG = "sd_card";

#define SD_MOUNT_POINT "/sdcard"
/* 8.3 names: FATFS is built without long file names. */
#define HISTORY_CSV    SD_MOUNT_POINT "/RIDES.CSV"
#define HISTORY_TMP    SD_MOUNT_POINT "/RIDES.TMP"
#define UPDATE_BIN     SD_MOUNT_POINT "/UPDATE.BIN"
#define UPDATE_DONE    SD_MOUNT_POINT "/UPDATED.BIN"
#define UPDATE_BAD     SD_MOUNT_POINT "/UPDATE.BAD"
#define SHOT_DIR       SD_MOUNT_POINT "/SHOTS"
#define LEAN_DIR       SD_MOUNT_POINT "/LEAN"

#define SD_SPI_HOST    SPI2_HOST
#define SD_PIN_MOSI    GPIO_NUM_11
#define SD_PIN_SCK     GPIO_NUM_12
#define SD_PIN_MISO    GPIO_NUM_13

#define SD_TASK_STACK    6144
#define SD_TASK_PRIORITY 2         /* below the UI and the trip task */
#define EXIO_LOCK_MS     1000
#define EXPORT_CHUNK     32

static TaskHandle_t s_task;
static sdmmc_card_t *s_card;
static volatile bool s_mounted;
static ride_day_t s_chunk[EXPORT_CHUNK];   /* SD task only */

#define NOTIFY_EXPORT  0x01
#define NOTIFY_SHOT    0x02

/* Lean diagnostic log: rows queue from the IMU task, the SD task
   appends them to LEAN/LEANnnnn.CSV (new file each boot). The file
   stays open; rows are flushed and fsync'd every LEAN_FLUSH_MS, so a
   key-off power cut loses at most that much (2 s) while the card sees
   one small write burst per flush instead of one per row. */
#define LEAN_QUEUE_LEN 16
#define LEAN_FLUSH_MS  2000
static QueueHandle_t s_lean_queue;
static FILE *s_lean_file;        /* SD task only */

/* Raw IMU log (100 Hz): queued from the IMU task, appended by the SD task
   at each lean flush. The file is opened and closed per flush, so it never
   holds one of the two FATFS file slots (max_files) between flushes. The
   queue holds 4 s and lives in PSRAM: internal RAM is short. */
#define RAW_QUEUE_LEN  400
static QueueHandle_t s_raw_queue;
static StaticQueue_t s_raw_queue_ctl;
static char s_raw_path[32];      /* SD task only; "" = raw log off */
static volatile uint32_t s_raw_dropped;
static char s_raw_note[192];     /* under s_note_lock */
static uint32_t s_raw_note_seq;  /* under s_note_lock */
static uint32_t s_raw_note_done; /* SD task only */
static portMUX_TYPE s_note_lock = portMUX_INITIALIZER_UNLOCKED;

/* Screenshot handed over by the LVGL task (owned by the SD task until
   it is written and freed). */
static uint16_t *volatile s_shot_px;
static int s_shot_w;
static int s_shot_h;
static int s_next_shot = 1;       /* SS00001.JPG ... */
static volatile int s_shot_result;   /* number saved, -1 failed, 0 none */

void sd_card_lean_log(const sd_lean_row_t *row)
{
    if (s_lean_queue != NULL) {
        xQueueSend(s_lean_queue, row, 0);
    }
}

void sd_card_raw_log(const sd_raw_row_t *row)
{
    if (s_raw_queue != NULL && xQueueSend(s_raw_queue, row, 0) != pdTRUE) {
        s_raw_dropped++;
    }
}

void sd_card_raw_note(const char *text)
{
    portENTER_CRITICAL(&s_note_lock);
    strlcpy(s_raw_note, text, sizeof(s_raw_note));
    s_raw_note_seq++;
    portEXIT_CRITICAL(&s_note_lock);
}

bool sd_card_mounted(void)
{
    return s_mounted;
}

void sd_card_request_export(void)
{
    if (s_task != NULL) {
        xTaskNotify(s_task, NOTIFY_EXPORT, eSetBits);
    }
}

bool sd_card_save_screenshot(uint16_t *pixels, int width, int height)
{
    if (!s_mounted || s_task == NULL || s_shot_px != NULL) {
        return false;
    }
    s_shot_w = width;
    s_shot_h = height;
    s_shot_px = pixels;
    xTaskNotify(s_task, NOTIFY_SHOT, eSetBits);
    return true;
}

int sd_card_take_screenshot_result(void)
{
    const int result = s_shot_result;
    s_shot_result = 0;
    return result;
}

/* Newest screenshots for the BLE list ("SS00012.JPG 102345\n" per file,
   newest first), rebuilt on mount and after each save. */
#define SHOT_LIST_MAX 480
static char s_shot_list[SHOT_LIST_MAX + 1];
static portMUX_TYPE s_list_lock = portMUX_INITIALIZER_UNLOCKED;

void sd_card_shot_list(char *out, size_t size)
{
    portENTER_CRITICAL(&s_list_lock);
    strlcpy(out, s_shot_list, size);
    portEXIT_CRITICAL(&s_list_lock);
}

static int compare_desc(const void *a, const void *b)
{
    return *(const int *)b - *(const int *)a;
}

/* Scans SHOTS: next free number, and the list of JPEGs. Caller holds
   the EXIO lock. */
static void scan_shots(void)
{
    mkdir(SHOT_DIR, 0775);
    DIR *dir = opendir(SHOT_DIR);
    if (dir == NULL) {
        return;
    }
    static int numbers[512];
    int count = 0;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        int n;
        char ext[4] = "";
        if (sscanf(e->d_name, "SS%5d.%3s", &n, ext) == 2) {
            if (n >= s_next_shot) {
                s_next_shot = n + 1;
            }
            if (strcmp(ext, "JPG") == 0 && count < (int)(sizeof(numbers) / sizeof(numbers[0]))) {
                numbers[count++] = n;
            }
        }
    }
    closedir(dir);
    qsort(numbers, (size_t)count, sizeof(int), compare_desc);

    char list[SHOT_LIST_MAX + 1];
    size_t used = 0;
    list[0] = '\0';
    for (int i = 0; i < count; i++) {
        char path[48];
        snprintf(path, sizeof(path), SHOT_DIR "/SS%05d.JPG", numbers[i]);
        struct stat st;
        if (stat(path, &st) != 0) {
            continue;
        }
        char line[40];
        const int len = snprintf(line, sizeof(line), "SS%05d.JPG %ld\n", numbers[i],
                                 (long)st.st_size);
        if (used + (size_t)len > SHOT_LIST_MAX) {
            break;
        }
        memcpy(&list[used], line, (size_t)len + 1);
        used += (size_t)len;
    }
    portENTER_CRITICAL(&s_list_lock);
    memcpy(s_shot_list, list, used + 1);
    portEXIT_CRITICAL(&s_list_lock);
}

esp_err_t sd_card_read_shot(const char *name, uint8_t **data, size_t *len)
{
    int n;
    if (!s_mounted || sscanf(name, "SS%5d.JPG", &n) != 1) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[48];
    snprintf(path, sizeof(path), SHOT_DIR "/SS%05d.JPG", n);
    if (!waveshare_exio_lock(2000)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        struct stat st;
        uint8_t *buf = NULL;
        if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size < 2 * 1024 * 1024) {
            buf = heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (buf == NULL) {
            err = ESP_ERR_NO_MEM;
        } else if (fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
            *data = buf;
            *len = (size_t)st.st_size;
            err = ESP_OK;
        } else {
            heap_caps_free(buf);
            err = ESP_FAIL;
        }
        fclose(f);
    }
    waveshare_exio_unlock();
    return err;
}

esp_err_t sd_card_delete_shot(const char *name)
{
    int n;
    if (!s_mounted || sscanf(name, "SS%5d.JPG", &n) != 1 || n <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[48];
    snprintf(path, sizeof(path), SHOT_DIR "/SS%05d.JPG", n);
    if (!waveshare_exio_lock(2000)) {
        return ESP_ERR_TIMEOUT;
    }
    struct stat st;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (stat(path, &st) == 0) {
        err = unlink(path) == 0 ? ESP_OK : ESP_FAIL;
    }
    /* The next number is kept: a new shot never reuses a deleted name. */
    scan_shots();
    waveshare_exio_unlock();
    ESP_LOGI(TAG, "delete %s: %s", path, esp_err_to_name(err));
    return err;
}

/* RGB565 screen -> SHOTS/SSnnnnn.JPG. Caller holds the EXIO lock. */
static int write_screenshot(const uint16_t *px, int w, int h)
{
    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = w;
    cfg.height = h;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = 90;
    jpeg_enc_handle_t enc = NULL;
    const size_t out_size = 400 * 1024;
    uint8_t *out = heap_caps_malloc(out_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int jpeg_len = 0;
    jpeg_error_t jerr = out == NULL ? JPEG_ERR_NO_MEM : jpeg_enc_open(&cfg, &enc);
    if (jerr == JPEG_ERR_OK) {
        jerr = jpeg_enc_process(enc, (const uint8_t *)px, w * h * 2, out, (int)out_size,
                                &jpeg_len);
        jpeg_enc_close(enc);
    }
    if (jerr != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "JPEG encode failed: %d", (int)jerr);
        heap_caps_free(out);
        return -1;
    }

    char path[48];
    snprintf(path, sizeof(path), SHOT_DIR "/SS%05d.JPG", s_next_shot);
    FILE *f = fopen(path, "wb");
    bool ok = f != NULL && fwrite(out, 1, (size_t)jpeg_len, f) == (size_t)jpeg_len;
    if (f != NULL && fclose(f) != 0) {
        ok = false;
    }
    heap_caps_free(out);
    if (!ok) {
        ESP_LOGW(TAG, "Writing %s failed", path);
        unlink(path);
        return -1;
    }
    ESP_LOGI(TAG, "Screenshot %s (%d bytes)", path, jpeg_len);
    const int number = s_next_shot++;
    scan_shots();
    return number;
}

/* SPI-mode reset without a CS pin: deselect (CS high via the expander),
   clock 80 cycles with MOSI high so the card drops any half-received
   command, then select it again. The card then starts byte-aligned. */
static void card_resync(void)
{
    waveshare_exio_set_output(waveshare_exio_output() | WAVESHARE_EXIO_SD_CS);
    vTaskDelay(pdMS_TO_TICKS(2));
    const spi_device_interface_config_t cfg = {
        .clock_speed_hz = 400 * 1000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    spi_device_handle_t dev;
    if (spi_bus_add_device(SD_SPI_HOST, &cfg, &dev) == ESP_OK) {
        uint8_t ones[10];
        memset(ones, 0xFF, sizeof(ones));
        spi_transaction_t t = {.length = sizeof(ones) * 8, .tx_buffer = ones};
        spi_device_polling_transmit(dev, &t);
        spi_bus_remove_device(dev);
    }
    waveshare_exio_set_output(waveshare_exio_output() & ~WAVESHARE_EXIO_SD_CS);
    vTaskDelay(pdMS_TO_TICKS(2));
}

/* CS (EXIO4) is held low from here on: the SD driver runs without a CS
   pin. Caller holds the EXIO lock. */
static bool mount(void)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = SD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(SD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus: %s", esp_err_to_name(err));
        return false;
    }

    /* MISO idles high; the slot has no pull-up of its own. Without it
       the card's replies read with CRC errors. */
    gpio_set_pull_mode(SD_PIN_MISO, GPIO_PULLUP_ONLY);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_SPI_HOST;
    host.max_freq_khz = 10000;   /* margin on the unshielded slot wiring */
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SD_SPI_HOST;
    slot.gpio_cs = SDSPI_SLOT_NO_CS;
    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,   /* never wipe the user's card */
        .max_files = 2,
        .allocation_unit_size = 16 * 1024,
    };
    for (int attempt = 1; attempt <= 3; attempt++) {
        card_resync();
        err = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
        ESP_LOGI(TAG, "mount attempt %d: %s", attempt, esp_err_to_name(err));
        if (err == ESP_OK || err == ESP_FAIL) {   /* ESP_FAIL: no FAT */
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No SD card mounted: %s", esp_err_to_name(err));
        waveshare_exio_set_output(waveshare_exio_output() | WAVESHARE_EXIO_SD_CS);
        spi_bus_free(SD_SPI_HOST);
        return false;
    }
    ESP_LOGI(TAG, "SD card: %s, %" PRIu64 " MB", s_card->cid.name,
             ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) / (1024 * 1024));
    return true;
}

static const char *weekday_name(uint32_t date)
{
    static const char *const names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const int offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int y = (int)(date / 10000);
    const int m = (int)((date / 100) % 100);
    const int d = (int)(date % 100);
    if (m < 1 || m > 12) {
        return "";
    }
    if (m < 3) {
        y--;
    }
    return names[(y + y / 4 - y / 100 + y / 400 + offsets[m - 1] + d) % 7];
}

/* ",gear,rpm,lean" (speed record) or ",gear,rpm,kmh" (lean record);
   empty fields when unknown. Gear 0 is written as N. */
static void write_moment(FILE *f, const ride_moment_t *m, bool has, bool want_kmh)
{
    if (!has || !m->valid) {
        fputs(",,,", f);
        return;
    }
    fputc(',', f);
    if (m->gear == 0) {
        fputc('N', f);
    } else if (m->gear > 0) {
        fprintf(f, "%d", m->gear);
    }
    fputc(',', f);
    if (m->rpm > 0) {
        fprintf(f, "%u", (unsigned int)m->rpm);
    }
    fputc(',', f);
    if (want_kmh) {
        if (m->kmh >= 0.0f) {
            fprintf(f, "%.0f", m->kmh);
        }
    } else if (!isnan(m->lean)) {
        fprintf(f, "%.0f", m->lean);
    }
}

/* One day as a CSV line. Empty fields follow the history screen's "--". */
static void write_day(FILE *f, const ride_day_t *day)
{
    fprintf(f, "%04" PRIu32 "-%02" PRIu32 "-%02" PRIu32 ",%s,%.1f,%" PRIu32 ",",
            day->date / 10000, (day->date / 100) % 100, day->date % 100,
            weekday_name(day->date), day->meters / 1000.0, (day->ride_s + 30) / 60);
    if (day->fast_s >= 60) {
        fprintf(f, "%.0f", (day->fast_m * 3.6) / day->fast_s);
    }
    fputc(',', f);
    if (day->max_kmh > 0.0f) {
        fprintf(f, "%.0f", day->max_kmh);
    }
    fputc(',', f);
    if (day->lean_l_s >= 10) {
        fprintf(f, "%.0f", day->lean_l_deg_s / day->lean_l_s);
    }
    fputc(',', f);
    if (day->lean_r_s >= 10) {
        fprintf(f, "%.0f", day->lean_r_deg_s / day->lean_r_s);
    }
    fputc(',', f);
    if (day->peak_left > 0.0f || day->peak_right > 0.0f) {
        fprintf(f, "%.0f,%.0f", day->peak_left, day->peak_right);
    } else {
        fputc(',', f);
    }
    /* The bike at the top speed and at each largest lean. */
    write_moment(f, &day->at_max_kmh, day->max_kmh > 0.0f, false);
    write_moment(f, &day->at_peak_left, day->peak_left > 0.0f, true);
    write_moment(f, &day->at_peak_right, day->peak_right > 0.0f, true);
    fputc('\n', f);
}

/* Rewrites RIDES.CSV (newest day first) via a temporary file, so a power
   cut leaves the previous file. Caller holds the EXIO lock. */
static bool export_history(void)
{
    FILE *f = fopen(HISTORY_TMP, "w");
    if (f == NULL) {
        ESP_LOGW(TAG, "Cannot create %s", HISTORY_TMP);
        return false;
    }
    fputs("date,weekday,distance_km,ride_time_min,avg_speed_kmh,max_speed_kmh,"
          "avg_lean_l_deg,avg_lean_r_deg,max_lean_l_deg,max_lean_r_deg,"
          "max_speed_gear,max_speed_rpm,max_speed_lean_deg,"
          "max_lean_l_gear,max_lean_l_rpm,max_lean_l_kmh,"
          "max_lean_r_gear,max_lean_r_rpm,max_lean_r_kmh\n", f);
    int written = 0;
    for (;;) {
        const int n = ride_history_get(written, s_chunk, EXPORT_CHUNK);
        for (int i = 0; i < n; i++) {
            write_day(f, &s_chunk[i]);
        }
        written += n;
        if (n < EXPORT_CHUNK) {
            break;
        }
    }
    const bool ok = ferror(f) == 0;
    if (fclose(f) != 0 || !ok) {
        ESP_LOGW(TAG, "Writing %s failed", HISTORY_TMP);
        unlink(HISTORY_TMP);
        return false;
    }
    unlink(HISTORY_CSV);
    if (rename(HISTORY_TMP, HISTORY_CSV) != 0) {
        ESP_LOGW(TAG, "Renaming to %s failed", HISTORY_CSV);
        return false;
    }
    ESP_LOGI(TAG, "%s: %d days", HISTORY_CSV, written);
    return true;
}

/* Opens LEAN/LEANnnnn.CSV with the next free number and writes the
   header. Caller holds the EXIO lock. Failure leaves s_lean_file NULL
   and the log silently off. */
static void lean_log_open(void)
{
    mkdir(LEAN_DIR, 0775);
    int next = 1;
    DIR *dir = opendir(LEAN_DIR);
    if (dir != NULL) {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL) {
            int n;
            char ext[4] = "";
            if (sscanf(e->d_name, "LEAN%4d.%3s", &n, ext) == 2 &&
                strcmp(ext, "CSV") == 0 && n >= next) {
                next = n + 1;
            }
        }
        closedir(dir);
    }
    char path[48];
    snprintf(path, sizeof(path), LEAN_DIR "/LEAN%04d.CSV", next);
    s_lean_file = fopen(path, "w");
    if (s_lean_file == NULL) {
        ESP_LOGW(TAG, "Cannot create %s", path);
        return;
    }
    fputs("timestamp_ms,lean,acc,ref,roll,yaw,speed_kmh,bias_u,str,"
          "yaw_s,roll_s,acc_s,acc_norm_s,gyro_mag_s,still\n", s_lean_file);
    fflush(s_lean_file);
    fsync(fileno(s_lean_file));
    ESP_LOGI(TAG, "Lean log %s", path);

    snprintf(s_raw_path, sizeof(s_raw_path), LEAN_DIR "/RAW%04d.CSV", next);
    FILE *raw = fopen(s_raw_path, "w");
    if (raw == NULL) {
        ESP_LOGW(TAG, "Cannot create %s", s_raw_path);
        s_raw_path[0] = '\0';
        return;
    }
    fputs("timestamp_ms,ax_g,ay_g,az_g,gx_dps,gy_dps,gz_dps,lean,speed_kmh,rpm\n", raw);
    fclose(raw);
    ESP_LOGI(TAG, "Raw IMU log %s", s_raw_path);
}

/* Appends queued raw samples (and a changed note) to the raw log.
   Caller holds the EXIO lock. */
static void raw_log_drain(void)
{
    if (s_raw_queue == NULL) {
        return;
    }
    sd_raw_row_t r;
    if (s_raw_path[0] == '\0') {
        while (xQueueReceive(s_raw_queue, &r, 0) == pdTRUE) {
        }
        return;
    }
    char note[sizeof(s_raw_note)];
    portENTER_CRITICAL(&s_note_lock);
    const uint32_t note_seq = s_raw_note_seq;
    if (note_seq != s_raw_note_done) {
        memcpy(note, s_raw_note, sizeof(note));
    }
    portEXIT_CRITICAL(&s_note_lock);
    const uint32_t dropped = s_raw_dropped;
    if (note_seq == s_raw_note_done && dropped == 0 &&
        uxQueueMessagesWaiting(s_raw_queue) == 0) {
        return;
    }

    FILE *f = fopen(s_raw_path, "a");
    if (f == NULL) {
        ESP_LOGW(TAG, "Cannot append %s", s_raw_path);
        return;   /* the queue fills and drops; retried next flush */
    }
    if (note_seq != s_raw_note_done) {
        fprintf(f, "# %s\n", note);
        s_raw_note_done = note_seq;
    }
    if (dropped > 0) {
        s_raw_dropped -= dropped;
        fprintf(f, "# dropped %" PRIu32 " samples\n", dropped);
    }
    while (xQueueReceive(s_raw_queue, &r, 0) == pdTRUE) {
        fprintf(f, "%" PRIu32 ",%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,%.2f,%.1f,%u\n",
                r.timestamp_ms, r.acc[0], r.acc[1], r.acc[2],
                r.gyro[0], r.gyro[1], r.gyro[2], r.lean, r.speed_kmh,
                (unsigned)r.rpm);
    }
    fclose(f);
}

/* Appends queued rows and syncs. Caller holds the EXIO lock. */
static void lean_log_drain(void)
{
    if (s_lean_file == NULL) {
        sd_lean_row_t drop;
        while (xQueueReceive(s_lean_queue, &drop, 0) == pdTRUE) {
        }
        return;
    }
    sd_lean_row_t r;
    bool wrote = false;
    while (xQueueReceive(s_lean_queue, &r, 0) == pdTRUE) {
        fprintf(s_lean_file,
                "%" PRIu32 ",%.1f,%.1f,%.1f,%.1f,%.1f,%.0f,%.2f,%.1f,"
                "%.2f,%.2f,%.1f,%.2f,%.1f,%.1f\n",
                r.timestamp_ms, r.lean, r.acc, r.ref, r.roll, r.yaw,
                r.speed_kmh, r.bias_u, r.str_s, r.yaw_s, r.roll_s,
                r.acc_s, r.acc_norm_s, r.gyro_mag_s, r.still_s);
        wrote = true;
    }
    if (wrote) {
        fflush(s_lean_file);
        fsync(fileno(s_lean_file));
    }
}

static void sd_task(void *arg)
{
    (void)arg;
    if (!waveshare_exio_lock(portMAX_DELAY)) {
        vTaskDelete(NULL);
        return;
    }
    s_mounted = mount();
    if (s_mounted) {
        /* Restarts into the new firmware if UPDATE.BIN is there. */
        fw_update_from_file(UPDATE_BIN, UPDATE_DONE, UPDATE_BAD);
        export_history();
        scan_shots();
        lean_log_open();
    }
    waveshare_exio_unlock();
    if (!s_mounted) {
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(LEAN_FLUSH_MS));
        if (bits == 0) {
            /* Periodic lean-log flush. */
            if (waveshare_exio_lock(EXIO_LOCK_MS)) {
                lean_log_drain();
                raw_log_drain();
                waveshare_exio_unlock();
            }
            continue;
        }
        if (bits & NOTIFY_EXPORT) {
            /* Let a burst of changes (several deletes) settle into one write. */
            vTaskDelay(pdMS_TO_TICKS(500));
            uint32_t more = 0;
            xTaskNotifyWait(0, NOTIFY_EXPORT, &more, 0);
            bits |= more;
        }
        if (!waveshare_exio_lock(EXIO_LOCK_MS)) {
            ESP_LOGW(TAG, "EXIO busy, retried later");
            vTaskDelay(pdMS_TO_TICKS(1000));
            xTaskNotify(s_task, bits, eSetBits);
            continue;
        }
        if (bits & NOTIFY_SHOT) {
            uint16_t *px = s_shot_px;
            if (px != NULL) {
                s_shot_result = write_screenshot(px, s_shot_w, s_shot_h);
                heap_caps_free(px);
                s_shot_px = NULL;
            }
        }
        if (bits & NOTIFY_EXPORT) {
            export_history();
        }
        lean_log_drain();
        raw_log_drain();
        waveshare_exio_unlock();
    }
}

esp_err_t sd_card_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (s_lean_queue == NULL) {
        s_lean_queue = xQueueCreate(LEAN_QUEUE_LEN, sizeof(sd_lean_row_t));
        if (s_lean_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_raw_queue == NULL) {
        uint8_t *storage = heap_caps_malloc(RAW_QUEUE_LEN * sizeof(sd_raw_row_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (storage != NULL) {   /* without it only the raw log is off */
            s_raw_queue = xQueueCreateStatic(RAW_QUEUE_LEN, sizeof(sd_raw_row_t),
                                             storage, &s_raw_queue_ctl);
        }
    }
    if (xTaskCreate(sd_task, "sd_card", SD_TASK_STACK, NULL, SD_TASK_PRIORITY,
                    &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
