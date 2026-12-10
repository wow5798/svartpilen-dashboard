#include "ble_gopro.h"
#include "ble_time.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nvs.h"

static const char *TAG = "gopro";

/* Open GoPro: control service 0xFEA6, characteristics GP-0072..0075 =
   b5f9xxxx-aa8d-11e3-9046-0002a5d5c51b. */
#define GOPRO_SERVICE_UUID 0xFEA6
#define GP_UUID(x) BLE_UUID128_INIT(0x1b, 0xc5, 0xd5, 0xa5, 0x02, 0x00, 0x46, 0x90, \
                                    0xe3, 0x11, 0x8d, 0xaa, (x), 0x00, 0xf9, 0xb5)
static const ble_uuid128_t UUID_CMD = GP_UUID(0x72);
static const ble_uuid128_t UUID_CMD_RSP = GP_UUID(0x73);
static const ble_uuid128_t UUID_SET = GP_UUID(0x74);
static const ble_uuid128_t UUID_SET_RSP = GP_UUID(0x75);
static const ble_uuid128_t UUID_QRY = GP_UUID(0x76);
static const ble_uuid128_t UUID_QRY_RSP = GP_UUID(0x77);

/* Command IDs (packet: length, id, parameter length, parameter...). */
#define CMD_SHUTTER      0x01
#define CMD_DATE_TIME    0x0D
#define CMD_PRESET_GROUP 0x3E
#define PRESET_GROUP_VIDEO 1000
#define QRY_STATUS       0x13   /* get status values */
#define STATUS_ENCODING  10     /* 1 = recording */

#define NVS_NAMESPACE "gopro"
#define NVS_KEY_ADDR  "addr"
#define NVS_KEY_MODE  "mode"

#define TICK_MS          1000
#define KEEPALIVE_TICKS  3      /* Open GoPro: keep-alive every 3 s */
#define RSP_TIMEOUT_TICKS 3
#define RECORD_TRIES     10     /* camera busy right after waking */
#define TIME_TRIES       3
#define ENC_TIMEOUT_TICKS 5
#define CLOCK_WAIT_TICKS 5      /* iPhone clock, before recording without it */
#define SKIP_MAX         4      /* unpaired cameras ignored this boot */

typedef struct {
    uint16_t def;
    uint16_t val;
} chr_t;

static uint8_t s_own_addr_type;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static bool s_connecting;

static ble_addr_t s_saved;          /* the remembered camera */
static bool s_have_saved;
static ble_addr_t s_skip[SKIP_MAX]; /* cameras that would not pair */
static int s_skip_count;

static uint16_t s_svc_start, s_svc_end;
static chr_t s_cmd, s_cmd_rsp, s_set, s_set_rsp, s_qry, s_qry_rsp;
#define DEFS_MAX 16
static uint16_t s_defs[DEFS_MAX];   /* every characteristic in the service */
static int s_def_count;
static bool s_encrypted;
static bool s_ready;                /* notifications enabled */

/* This connection: */
static bool s_rec_checked;          /* recording state asked */
static bool s_recorded;             /* recording (already, or started) */
static atomic_int s_state;          /* ble_gopro_state_t, for the screen */
static atomic_int s_mode_sel = -1;  /* settings-screen mode, -1 = none */
static atomic_bool s_mode_dirty;    /* selection changed: apply it again */
static bool s_mode_applied;         /* mode written on this connection */
static int s_mode_step;             /* next setting of the mode to write */
static bool s_mode_alt;             /* current step uses its fallback */
static bool s_mode_retried;         /* current step was sent again once */
static ble_npl_time_t s_mode_hold;  /* no setting before this time */
static bool s_set_inflight;         /* a setting write waits for its reply */
static uint8_t s_set_id;            /* ... its setting id */
static int s_set_ticks;             /* ... ticks since it was sent */
static bool s_encoding;             /* last polled recording state */
/* Mode changed while recording: stop, wait until the camera is idle,
   write the mode, start again (the normal start steps). */
typedef enum { RESTART_NONE, RESTART_STOP, RESTART_WAIT_IDLE } restart_t;
static restart_t s_restart;
static int s_restart_tries;
#define RECORD_PAUSE_MS 5000    /* after RECORD_TRIES refusals, then again */
#define MODE_RETRY_MS   500     /* a rejected setting, sent again once */
#define RESTART_POLL_MS 300     /* recording state while waiting for idle */
#define RESTART_POLLS   30      /* ... about 10 s */
static bool s_preset_done;
static bool s_time_done;            /* this connection */
static int s_time_tries;
static int s_record_tries;
static ble_npl_time_t s_record_hold; /* no start step before this time */

static uint8_t s_pending;           /* command waiting for its response, 0 = none */
static int s_pending_ticks;
static int s_tick;
static int s_ready_tick;            /* s_tick when the camera became ready */

static struct ble_npl_callout s_tick_co;
static struct ble_npl_callout s_kick_co;
static atomic_bool s_co_ready;      /* callouts initialised */
static struct ble_npl_callout s_scan_co;

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_scan(void);
static void run_next(void);
static void kick(int ms);

/* ---- shooting modes ---- */

/* Setting ids and values (Open GoPro spec): profiles 184 (Standard = 0,
   HDR = 1), aspect ratio 108 (16:9 = 1), resolution 2 (1080 = 9, 4K = 1,
   5.3K = 100), fps 3 (240 = 0, 120 = 1, 60 = 5, 30 = 8), lens 121
   (Wide = 0, SuperView = 3), HyperSmooth 135 (AutoBoost = 4). Profiles
   is written first so the explicit settings after it win. SuperView is
   not offered at the high frame rates: where a mode has a fallback, the
   Wide value is sent when the camera rejects SuperView. */
typedef struct {
    uint8_t id;
    uint8_t value;
    int8_t alt;   /* fallback value on rejection, -1 = none */
} set_step_t;

#define MODE_STEPS 6
static const set_step_t MODE_TABLE[GOPRO_MODE_COUNT][MODE_STEPS] = {
    /* 30 fps: HDR, 5.3K, SuperView */
    { { 184, 1, -1 }, { 108, 1, -1 }, { 2, 100, -1 }, { 3, 8, -1 },
      { 121, 3, -1 }, { 135, 4, -1 } },
    /* 60 fps: HDR, 4K, SuperView, else Wide */
    { { 184, 1, -1 }, { 108, 1, -1 }, { 2, 1, -1 }, { 3, 5, -1 },
      { 121, 3, 0 }, { 135, 4, -1 } },
    /* 120 fps: standard, 4K, SuperView, else Wide */
    { { 184, 0, -1 }, { 108, 1, -1 }, { 2, 1, -1 }, { 3, 1, -1 },
      { 121, 3, 0 }, { 135, 4, -1 } },
    /* 240 fps: standard, 1080, SuperView, else Wide */
    { { 184, 0, -1 }, { 108, 1, -1 }, { 2, 9, -1 }, { 3, 0, -1 },
      { 121, 3, 0 }, { 135, 4, -1 } },
};

static void load_mode(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t mode = 0;
    if (nvs_get_u8(h, NVS_KEY_MODE, &mode) == ESP_OK && mode < GOPRO_MODE_COUNT) {
        atomic_store(&s_mode_sel, (int)mode);
    }
    nvs_close(h);
}

/* ---- remembered camera ---- */

static void load_saved(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t size = sizeof(s_saved);
    s_have_saved = nvs_get_blob(h, NVS_KEY_ADDR, &s_saved, &size) == ESP_OK &&
                   size == sizeof(s_saved);
    nvs_close(h);
}

static void save_camera(const ble_addr_t *addr)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_blob(h, NVS_KEY_ADDR, addr, sizeof(*addr)) == ESP_OK) {
        nvs_commit(h);
        s_saved = *addr;
        s_have_saved = true;
        ESP_LOGI(TAG, "Camera remembered: %02X:%02X:%02X:%02X:%02X:%02X",
                 addr->val[5], addr->val[4], addr->val[3], addr->val[2],
                 addr->val[1], addr->val[0]);
    }
    nvs_close(h);
}

static bool skipped(const ble_addr_t *addr)
{
    for (int i = 0; i < s_skip_count; i++) {
        if (ble_addr_cmp(&s_skip[i], addr) == 0) {
            return true;
        }
    }
    return false;
}

static void skip_camera(const ble_addr_t *addr)
{
    if (s_skip_count < SKIP_MAX && !skipped(addr)) {
        s_skip[s_skip_count++] = *addr;
    }
}

/* ---- commands ---- */

static int on_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                    struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    if (error->status != 0) {
        ESP_LOGW(TAG, "Write 0x%02X failed: status=%d", (unsigned)(uintptr_t)arg,
                 error->status);
    }
    return 0;
}

static void send_to(uint16_t handle, const uint8_t *packet, uint16_t len)
{
    const int rc = ble_gattc_write_flat(s_conn, handle, packet, len, on_write,
                                        (void *)(uintptr_t)packet[1]);
    if (rc != 0) {
        ESP_LOGW(TAG, "Command 0x%02X not sent: rc=%d", packet[1], rc);
    }
    s_pending = packet[1];
    s_pending_ticks = 0;
}

static void send_command(const uint8_t *packet, uint16_t len)
{
    send_to(s_cmd.val, packet, len);
}

static void send_encoding_query(void)
{
    static const uint8_t packet[] = { 2, QRY_STATUS, STATUS_ENCODING };
    s_record_tries++;
    send_to(s_qry.val, packet, sizeof(packet));
}

static void send_date_time(void)
{
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);   /* TZ=UTC0: the iPhone's local time */
    const int year = tm.tm_year + 1900;
    const uint8_t packet[] = {
        9, CMD_DATE_TIME, 7, (uint8_t)(year >> 8), (uint8_t)year,
        (uint8_t)(tm.tm_mon + 1), (uint8_t)tm.tm_mday, (uint8_t)tm.tm_hour,
        (uint8_t)tm.tm_min, (uint8_t)tm.tm_sec,
    };
    ESP_LOGI(TAG, "Setting date/time %04d-%02d-%02d %02d:%02d:%02d", year,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    s_time_tries++;
    send_command(packet, sizeof(packet));
}

static void send_preset_video(void)
{
    static const uint8_t packet[] = {
        4, CMD_PRESET_GROUP, 2, PRESET_GROUP_VIDEO >> 8, PRESET_GROUP_VIDEO & 0xFF,
    };
    s_record_tries++;
    send_command(packet, sizeof(packet));
}

static void send_shutter_on(void)
{
    static const uint8_t packet[] = { 3, CMD_SHUTTER, 1, 1 };
    ESP_LOGI(TAG, "Starting recording");
    s_record_tries++;
    send_command(packet, sizeof(packet));
}

static void send_shutter_off(void)
{
    static const uint8_t packet[] = { 3, CMD_SHUTTER, 1, 0 };
    ESP_LOGI(TAG, "Stopping recording to change the mode");
    s_restart_tries++;
    send_command(packet, sizeof(packet));
}

static void send_keepalive(void)
{
    /* Setting 91 (keep alive) = 0x42. */
    static const uint8_t packet[] = { 3, 0x5B, 1, 0x42 };
    ble_gattc_write_flat(s_conn, s_set.val, packet, sizeof(packet), on_write,
                         (void *)(uintptr_t)0x5B);
}

static void mode_step_advance(bool ok)
{
    const int sel = atomic_load(&s_mode_sel);
    if (sel < 0 || sel >= GOPRO_MODE_COUNT) {
        s_mode_applied = true;
        return;
    }
    const set_step_t *step = &MODE_TABLE[sel][s_mode_step];
    if (!ok && !s_mode_retried) {
        /* Often rejected just after a stop or another setting: the same
           value once more, 0.5 s later. */
        s_mode_retried = true;
        s_mode_hold = ble_npl_time_get() + ble_npl_time_ms_to_ticks32(MODE_RETRY_MS);
        kick(MODE_RETRY_MS);
        return;
    }
    if (!ok && step->alt >= 0 && !s_mode_alt) {
        s_mode_alt = true;   /* retry this step with the fallback value */
        return;
    }
    if (!ok) {
        ESP_LOGW(TAG, "Mode setting %u not applied", step->id);
    }
    s_mode_step++;
    s_mode_alt = false;
    s_mode_retried = false;
    if (s_mode_step >= MODE_STEPS) {
        s_mode_applied = true;
        ESP_LOGI(TAG, "Mode %d applied", sel);
    }
}

static void send_setting(uint8_t id, uint8_t value)
{
    const uint8_t packet[] = { 3, id, 1, value };
    const int rc = ble_gattc_write_flat(s_conn, s_set.val, packet,
                                        sizeof(packet), on_write,
                                        (void *)(uintptr_t)id);
    if (rc != 0) {
        ESP_LOGW(TAG, "Setting %u not sent: rc=%d", id, rc);
        mode_step_advance(false);
        return;
    }
    s_set_inflight = true;
    s_set_id = id;
    s_set_ticks = 0;
}

/* Writes the selected mode's settings, one per response. Only while the
   camera is idle: settings are never sent to a recording camera. */
static void mode_drive(void)
{
    const int sel = atomic_load(&s_mode_sel);
    /* After the video preset group: loading it afterwards would replace
       the settings just written. */
    if (!s_ready || sel < 0 || s_mode_applied || !s_rec_checked ||
        s_recorded || !s_preset_done || s_pending != 0 || s_set_inflight ||
        (int32_t)(ble_npl_time_get() - s_record_hold) < 0 ||
        (int32_t)(ble_npl_time_get() - s_mode_hold) < 0) {
        return;
    }
    const set_step_t *step = &MODE_TABLE[sel][s_mode_step];
    send_setting(step->id, s_mode_alt ? (uint8_t)step->alt : step->value);
}

static void on_set_response(const uint8_t *v, uint16_t len)
{
    /* Settings response: length, setting id, status. */
    if (len < 3 || (v[0] & 0xE0) != 0 || !s_set_inflight || v[1] != s_set_id) {
        return;
    }
    s_set_inflight = false;
    if (v[2] != 0) {
        ESP_LOGW(TAG, "Setting %u: status %u", v[1], v[2]);
    }
    mode_step_advance(v[2] == 0);
    mode_drive();   /* the next setting, or */
    run_next();     /* the shutter once the mode is written */
}

/* A step failed (error status or no response): retry on the next tick
   unless it ran out of tries. */
static void step_failed(uint8_t id)
{
    if (s_restart != RESTART_NONE) {
        if (s_restart_tries >= RECORD_TRIES) {
            ESP_LOGE(TAG, "Recording could not be stopped; mode applies next time");
            s_restart = RESTART_NONE;
        }
        return;   /* retried on the next tick */
    }
    if (id == CMD_DATE_TIME && s_time_tries >= TIME_TRIES) {
        ESP_LOGW(TAG, "Date/time not accepted; giving up for this connection");
        s_time_done = true;
    } else if (((id == QRY_STATUS && !s_rec_checked) || id == CMD_PRESET_GROUP || id == CMD_SHUTTER) &&
               s_record_tries >= RECORD_TRIES) {
        /* A camera just woken can refuse for a while: keep trying while
           connected, after a pause (only this start: a recording the
           rider stops later is never restarted). */
        ESP_LOGW(TAG, "Recording not started yet; trying again in %d s",
                 RECORD_PAUSE_MS / 1000);
        s_record_tries = 0;
        s_record_hold = ble_npl_time_get() + ble_npl_time_ms_to_ticks32(RECORD_PAUSE_MS);
    }
}

static void on_response(const uint8_t *v, uint16_t len)
{
    /* General 5-bit header: v[0] = length, then id, status. */
    if (len < 3 || (v[0] & 0xE0) != 0) {
        return;
    }
    const uint8_t id = v[1];
    const uint8_t status = v[2];
    if (id != s_pending) {
        return;
    }
    s_pending = 0;
    if (status != 0) {
        ESP_LOGW(TAG, "Command 0x%02X: status %u", id, status);
        step_failed(id);
        return;   /* retried on the next tick */
    }
    switch (id) {
    case QRY_STATUS:
        /* id, status, then status id, length, value. */
        if (len >= 6 && v[3] == STATUS_ENCODING) {
            s_encoding = v[5] != 0;
            if (s_restart == RESTART_WAIT_IDLE) {
                kick(s_encoding ? RESTART_POLL_MS : 0);
            }
            if (!s_rec_checked) {
                s_rec_checked = true;
                if (s_encoding) {
                    ESP_LOGI(TAG, "Already recording");
                    s_recorded = true;
                }
            }
        }
        break;
    case CMD_DATE_TIME:
        ESP_LOGI(TAG, "Date/time set");
        s_time_done = true;
        break;
    case CMD_PRESET_GROUP:
        s_preset_done = true;
        break;
    case CMD_SHUTTER:
        if (s_restart == RESTART_STOP) {
            s_restart = RESTART_WAIT_IDLE;
            s_restart_tries = 0;
            kick(RESTART_POLL_MS);
            break;
        }
        ESP_LOGI(TAG, "Recording started%s", s_time_done ? "" : " (clock not synced: time not set)");
        s_recorded = true;
        s_encoding = true;
        break;
    default:
        break;
    }
    mode_drive();
    run_next();
}

/* Next step: the recording state first. While recording nothing is sent
   (setting the time then stopped the recording). Otherwise the time,
   waiting up to CLOCK_WAIT_TICKS for the iPhone's clock (skipped if it
   does not come), then the video preset and the shutter. */
static void run_next(void)
{
    if (!s_ready || s_pending != 0 || s_restart != RESTART_NONE) {
        return;
    }
    if (!s_rec_checked) {
        send_encoding_query();
    } else if (s_recorded) {
        return;
    } else if (!s_time_done && ble_time_is_synced()) {
        send_date_time();
    } else if (!s_time_done && s_tick - s_ready_tick < CLOCK_WAIT_TICKS) {
        return;   /* waiting for the clock; tick() calls again */
    } else if ((int32_t)(ble_npl_time_get() - s_record_hold) < 0) {
        return;   /* pausing after refusals; tick() calls again */
    } else if (!s_preset_done) {
        send_preset_video();
    } else if (atomic_load(&s_mode_sel) >= 0 && !s_mode_applied) {
        return;   /* mode_drive() writes the mode before recording starts */
    } else {
        send_shutter_on();
    }
}

/* Mode change and restart steps, then the start steps. Runs from tick()
   and, without waiting for the next tick, from kick(). */
static void service(void)
{
    if (atomic_exchange(&s_mode_dirty, false)) {
        s_mode_applied = false;
        s_mode_step = 0;
        s_mode_alt = false;
        s_mode_retried = false;
        if (s_ready && s_recorded && s_encoding) {
            s_restart = RESTART_STOP;
            s_restart_tries = 0;
        } else if (s_ready && s_rec_checked && s_recorded && s_restart == RESTART_NONE) {
            /* Recording was stopped (by the rider): the start steps write
               the new mode and start recording with it. */
            ESP_LOGI(TAG, "Not recording; applying the new mode and starting");
            s_recorded = false;
            s_record_tries = 0;
            s_time_done = true;
        }
    }
    if (s_restart == RESTART_STOP && s_pending == 0) {
        send_shutter_off();
    } else if (s_restart == RESTART_WAIT_IDLE && s_pending == 0) {
        if (!s_encoding) {
            /* Idle: the start steps write the mode and start recording
               (the time is left as it is: set at the first start). */
            ESP_LOGI(TAG, "Stopped; applying the new mode");
            s_restart = RESTART_NONE;
            s_recorded = false;
            s_record_tries = 0;
            s_time_done = true;
        } else if (++s_restart_tries > RESTART_POLLS) {
            ESP_LOGE(TAG, "Camera still recording; mode applies next time");
            s_restart = RESTART_NONE;
        } else {
            static const uint8_t q[] = { 2, QRY_STATUS, STATUS_ENCODING };
            send_to(s_qry.val, q, sizeof(q));
        }
    }
    mode_drive();
    run_next();
}

static void kick_event(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        service();
    }
}

/* Runs service() in the host task after ms (any task). */
static void kick(int ms)
{
    if (atomic_load(&s_co_ready)) {
        ble_npl_callout_reset(&s_kick_co, ble_npl_time_ms_to_ticks32(ms > 0 ? ms : 1));
    }
}

static void tick(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_conn == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    s_tick++;
    if (!s_encrypted && s_tick >= ENC_TIMEOUT_TICKS) {
        ESP_LOGW(TAG, "Link not encrypted; disconnecting");
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    if (s_ready && !s_set_inflight && s_tick % KEEPALIVE_TICKS == 0) {
        send_keepalive();
        /* Poll the recording state for the screen once the start steps
           are done (it never restarts a recording by itself). */
        if (s_rec_checked && s_recorded && s_pending == 0 &&
            s_restart == RESTART_NONE) {
            static const uint8_t q[] = { 2, QRY_STATUS, STATUS_ENCODING };
            send_to(s_qry.val, q, sizeof(q));
        }
    }
    atomic_store(&s_state, !s_ready ? GOPRO_CONNECTING
                           : s_encoding ? GOPRO_RECORDING : GOPRO_CONNECTED);
    if (s_pending != 0 && ++s_pending_ticks >= RSP_TIMEOUT_TICKS) {
        ESP_LOGW(TAG, "Command 0x%02X: no response", s_pending);
        const uint8_t id = s_pending;
        s_pending = 0;
        step_failed(id);
    }
    if (s_set_inflight && ++s_set_ticks >= RSP_TIMEOUT_TICKS) {
        ESP_LOGW(TAG, "Setting %u: no response", s_set_id);
        s_set_inflight = false;
        mode_step_advance(false);
    }
    service();
    ble_npl_callout_reset(&s_tick_co, ble_npl_time_ms_to_ticks32(TICK_MS));
}

/* ---- discovery ---- */

static void setup_failed(const char *what, int status)
{
    ESP_LOGW(TAG, "%s failed: status=%d", what, status);
    ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

static int on_cccd_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg);

/* Finds the CCCD of a notify characteristic and enables notifications. */
static int on_dsc(uint16_t conn_handle, const struct ble_gatt_error *error,
                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    static uint16_t cccd;
    if (error->status == 0) {
        if (cccd == 0 &&
            ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0) {
            cccd = dsc->handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        setup_failed("Descriptor discovery", error->status);
        return 0;
    }
    if (cccd == 0) {
        setup_failed("CCCD lookup", BLE_HS_ENOENT);
        return 0;
    }
    static const uint8_t enable[2] = { 0x01, 0x00 };
    const int rc = ble_gattc_write_flat(conn_handle, cccd, enable, sizeof(enable),
                                        on_cccd_written, arg);
    cccd = 0;
    if (rc != 0) {
        setup_failed("CCCD write", rc);
    }
    return 0;
}

static void enable_notify(const chr_t *chr, uint16_t end, int which)
{
    const int rc = ble_gattc_disc_all_dscs(s_conn, chr->val, end, on_dsc,
                                           (void *)(intptr_t)which);
    if (rc != 0) {
        setup_failed("Descriptor discovery", rc);
    }
}

/* End handle of a characteristic: before the next one's declaration. */
static uint16_t chr_end(const chr_t *chr)
{
    uint16_t end = s_svc_end;
    for (int i = 0; i < s_def_count; i++) {
        if (s_defs[i] > chr->def && s_defs[i] - 1 < end) {
            end = s_defs[i] - 1;
        }
    }
    return end;
}

static int on_cccd_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    if (error->status != 0) {
        setup_failed("Enable notifications", error->status);
        return 0;
    }
    if ((intptr_t)arg == 0) {
        enable_notify(&s_set_rsp, chr_end(&s_set_rsp), 1);
        return 0;
    }
    if ((intptr_t)arg == 1) {
        enable_notify(&s_qry_rsp, chr_end(&s_qry_rsp), 2);
        return 0;
    }
    ESP_LOGI(TAG, "Camera ready");
    s_ready = true;
    s_ready_tick = s_tick;
    run_next();
    return 0;
}

static int on_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                  const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (error->status == 0) {
        const chr_t c = { chr->def_handle, chr->val_handle };
        if (s_def_count < DEFS_MAX) {
            s_defs[s_def_count++] = chr->def_handle;
        }
        if (ble_uuid_cmp(&chr->uuid.u, &UUID_CMD.u) == 0) {
            s_cmd = c;
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_CMD_RSP.u) == 0) {
            s_cmd_rsp = c;
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_SET.u) == 0) {
            s_set = c;
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_SET_RSP.u) == 0) {
            s_set_rsp = c;
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_QRY.u) == 0) {
            s_qry = c;
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_QRY_RSP.u) == 0) {
            s_qry_rsp = c;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        setup_failed("Characteristic discovery", error->status);
        return 0;
    }
    if (s_cmd.val == 0 || s_cmd_rsp.val == 0 || s_set.val == 0 || s_set_rsp.val == 0 ||
        s_qry.val == 0 || s_qry_rsp.val == 0) {
        setup_failed("GoPro characteristics", BLE_HS_ENOENT);
        return 0;
    }
    enable_notify(&s_cmd_rsp, chr_end(&s_cmd_rsp), 0);
    return 0;
}

static int on_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                  const struct ble_gatt_svc *svc, void *arg)
{
    (void)arg;
    if (error->status == 0) {
        s_svc_start = svc->start_handle;
        s_svc_end = svc->end_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        setup_failed("Service discovery", error->status);
        return 0;
    }
    if (s_svc_start == 0) {
        setup_failed("GoPro service", BLE_HS_ENOENT);
        return 0;
    }
    const int rc = ble_gattc_disc_all_chrs(conn_handle, s_svc_start, s_svc_end, on_chr, NULL);
    if (rc != 0) {
        setup_failed("Characteristic discovery", rc);
    }
    return 0;
}

/* ---- connection ---- */

static void reset_link(void)
{
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_encrypted = false;
    s_ready = false;
    s_svc_start = s_svc_end = 0;
    s_def_count = 0;
    memset(&s_cmd, 0, sizeof(s_cmd));
    memset(&s_cmd_rsp, 0, sizeof(s_cmd_rsp));
    memset(&s_set, 0, sizeof(s_set));
    memset(&s_set_rsp, 0, sizeof(s_set_rsp));
    memset(&s_qry, 0, sizeof(s_qry));
    memset(&s_qry_rsp, 0, sizeof(s_qry_rsp));
    s_rec_checked = false;
    s_recorded = false;
    s_encoding = false;
    atomic_store(&s_state, GOPRO_NONE);
    s_record_tries = 0;
    s_record_hold = ble_npl_time_get();
    s_preset_done = false;
    s_time_done = false;
    s_time_tries = 0;
    s_pending = 0;
    s_tick = 0;
    s_mode_applied = false;
    s_mode_step = 0;
    s_mode_alt = false;
    s_mode_retried = false;
    s_set_inflight = false;
    s_restart = RESTART_NONE;
}

static void scan_later(int ms)
{
    ble_npl_callout_reset(&s_scan_co, ble_npl_time_ms_to_ticks32(ms));
}

static void scan_event(struct ble_npl_event *ev)
{
    (void)ev;
    start_scan();
}

static bool is_gopro(const struct ble_hs_adv_fields *fields)
{
    for (int i = 0; i < fields->num_uuids16; i++) {
        if (ble_uuid_u16(&fields->uuids16[i].u) == GOPRO_SERVICE_UUID) {
            return true;
        }
    }
    return false;
}

static void on_found(const struct ble_gap_disc_desc *disc)
{
    if (s_connecting || s_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data) != 0 ||
        !is_gopro(&fields)) {
        return;
    }
    if (s_have_saved ? ble_addr_cmp(&disc->addr, &s_saved) != 0 : skipped(&disc->addr)) {
        return;
    }
    ble_gap_disc_cancel();
    ESP_LOGI(TAG, "GoPro found (%s); connecting", s_have_saved ? "remembered" : "new");
    const int rc = ble_gap_connect(s_own_addr_type, &disc->addr, 10000, NULL,
                                   gap_event, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Connect failed: rc=%d", rc);
        scan_later(2000);
        return;
    }
    s_connecting = true;
}

static void start_scan(void)
{
    if (s_connecting || s_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    /* Passive, 30 ms every 300 ms: light on the iPhone link. */
    const struct ble_gap_disc_params params = {
        .itvl = 480,
        .window = 48,
        .filter_duplicates = 1,
        .passive = 1,
    };
    const int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Scan failed: rc=%d", rc);
        scan_later(5000);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        on_found(&event->disc);
        return 0;

    case BLE_GAP_EVENT_DISC_COMPLETE:
        scan_later(1000);
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        s_connecting = false;
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "Connection failed: status=%d", event->connect.status);
            scan_later(2000);
            return 0;
        }
        reset_link();
        s_conn = event->connect.conn_handle;
        ESP_LOGI(TAG, "Connected; encrypting");
        /* The camera needs an encrypted link: pairs (Just Works) on the
           first connection, re-encrypts with the bond afterwards. */
        {
            const int rc = ble_gap_security_initiate(s_conn);
            /* The camera often starts the encryption itself at the same
               moment (rc EALREADY / ENOMEM): not fatal. A link still not
               encrypted after ENC_TIMEOUT_TICKS is dropped in tick(). */
            if (rc != 0) {
                ESP_LOGI(TAG, "Security initiate: rc=%d (camera may encrypt itself)", rc);
            }
        }
        ble_npl_callout_reset(&s_tick_co, ble_npl_time_ms_to_ticks32(TICK_MS));
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) != 0) {
            return 0;
        }
        if (event->enc_change.status != 0) {
            ESP_LOGW(TAG, "Encryption failed: status=%d%s", event->enc_change.status,
                     s_have_saved ? "" : " (is the camera in pairing mode?)");
            if (event->enc_change.status == BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING)) {
                /* The camera forgot us: pair again next time. */
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            if (!s_have_saved) {
                skip_camera(&desc.peer_id_addr);
            }
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        s_encrypted = true;
        if (!s_have_saved) {
            save_camera(&desc.peer_id_addr);
        }
        ESP_LOGI(TAG, "Link encrypted; discovering the control service");
        if (ble_gattc_disc_svc_by_uuid(s_conn, BLE_UUID16_DECLARE(GOPRO_SERVICE_UUID),
                                       on_svc, NULL) != 0) {
            setup_failed("Service discovery", -1);
        }
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
        if (event->notify_rx.om != NULL &&
            (event->notify_rx.attr_handle == s_cmd_rsp.val ||
             event->notify_rx.attr_handle == s_qry_rsp.val ||
             event->notify_rx.attr_handle == s_set_rsp.val)) {
            uint8_t v[16];
            uint16_t len = 0;
            ble_hs_mbuf_to_flat(event->notify_rx.om, v, sizeof(v), &len);
            ESP_LOG_BUFFER_HEX_LEVEL(TAG, v, len, ESP_LOG_DEBUG);
            if (event->notify_rx.attr_handle == s_set_rsp.val) {
                on_set_response(v, len);
            } else {
                on_response(v, len);
            }
        }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        /* The camera was reset and pairs anew: drop the old bond. */
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Disconnected: reason=0x%03X", event->disconnect.reason);
        reset_link();
        scan_later(2000);
        return 0;

    default:
        return 0;
    }
}

void ble_gopro_on_sync(uint8_t own_addr_type)
{
    static bool inited;
    s_own_addr_type = own_addr_type;
    if (!inited) {
        inited = true;
        ble_npl_callout_init(&s_tick_co, nimble_port_get_dflt_eventq(), tick, NULL);
        ble_npl_callout_init(&s_scan_co, nimble_port_get_dflt_eventq(), scan_event, NULL);
        ble_npl_callout_init(&s_kick_co, nimble_port_get_dflt_eventq(), kick_event, NULL);
        atomic_store(&s_co_ready, true);
        load_saved();
        load_mode();
        ESP_LOGI(TAG, "Looking for %s GoPro", s_have_saved ? "the remembered" : "a new");
    }
    s_connecting = false;
    start_scan();
}

ble_gopro_state_t ble_gopro_state(void)
{
    return (ble_gopro_state_t)atomic_load(&s_state);
}

int ble_gopro_mode(void)
{
    return atomic_load(&s_mode_sel);
}

void ble_gopro_set_mode(int mode)
{
    if (mode < 0 || mode >= GOPRO_MODE_COUNT || mode == atomic_load(&s_mode_sel)) {
        return;   /* the same mode again: no restart of a recording */
    }
    atomic_store(&s_mode_sel, mode);
    atomic_store(&s_mode_dirty, true);
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_MODE, (uint8_t)mode);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Mode %d selected", mode);
    kick(0);   /* act now, not at the next tick */
}

bool ble_gopro_forget(void)
{
    if (!s_have_saved) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_ADDR);
        nvs_commit(h);
        nvs_close(h);
    }
    ble_store_util_delete_peer(&s_saved);
    s_have_saved = false;
    memset(&s_saved, 0, sizeof(s_saved));
    ESP_LOGI(TAG, "Camera forgotten; the next GoPro found pairs as new");
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    } else if (!s_connecting) {
        ble_gap_disc_cancel();
        scan_later(500);
    }
    return true;
}
