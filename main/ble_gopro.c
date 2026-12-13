#include "ble_gopro.h"
#include "ble_time.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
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
#define CMD_LOAD_PRESET  0x40
#define PRESET_GROUP_VIDEO 1000
#define QRY_STATUS       0x13   /* get status values */
#define STATUS_ENCODING  10     /* 1 = recording */
#define STATUS_ACTIVE_PRESET 97 /* current preset id (int32) */

/* Preset status is a protobuf message on the query channel:
   [length][feature 0xF5][action][protobuf]. Asking sets
   use_constant_setting_ids so the setting ids in the reply are the
   functional ones (2 = resolution, 3 = fps). */
#define PROTO_FEATURE_QUERY   0xF5
#define PROTO_GET_PRESET_STATUS 0x72
#define PROTO_PRESET_STATUS_RSP 0xF2
#define PROTO_PRESET_MODIFIED   0xF3

#define NVS_NAMESPACE "gopro"
#define NVS_KEY_ADDR  "addr"
#define NVS_KEY_MODE  "mode"    /* legacy fixed-mode selection, unused */
#define NVS_KEY_PRESET "preset"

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
static bool s_encoding;             /* last polled recording state */

/* DI0 toggle on the settings screen: while the hold is on, recording
   stays stopped (the start steps prime the preset but never start)
   until the button is pressed again. Per connection: a reconnect
   records as usual. */
static atomic_bool s_manual_hold;
static atomic_bool s_toggle_req;    /* DI0 pressed: flip in service() */
static bool s_stop_sent;            /* manual shutter-off in flight */
static int s_stop_tries;
/* The camera answers the shutter-off at once but reports encoding for a
   few more seconds while it finishes the file. Until this time the
   polled "encoding" is ignored, so the stop is not sent again. */
#define STOP_SETTLE_MS 10000
static bool s_stop_settling;
static ble_npl_time_t s_stop_settle_until;

/* Camera presets (the video group), fetched once per connection. */
static atomic_int s_preset_sel = -1; /* chosen preset id, -1 = camera's own */
static atomic_bool s_preset_dirty;   /* selection changed: apply it again */
static bool s_preset_applied;        /* chosen preset loaded this connection */
static int s_preset_tries;
typedef enum { PSTAT_NONE, PSTAT_SENT, PSTAT_DONE, PSTAT_FAILED } pstat_t;
static pstat_t s_pstat;              /* preset status fetch, this connection */
static int s_pstat_ticks;
static gopro_preset_info_t s_presets[GOPRO_PRESETS_MAX];
static atomic_int s_preset_count;
static atomic_int s_active_preset = -1; /* video group's active preset id */
static atomic_uint s_presets_gen;       /* bumps when the list changes */

/* Preset changed while recording: stop, wait until the camera is idle,
   load the preset, start again (the normal start steps). */
typedef enum { RESTART_NONE, RESTART_STOP, RESTART_WAIT_IDLE } restart_t;
static restart_t s_restart;
static int s_restart_tries;
#define RECORD_PAUSE_MS 5000    /* after RECORD_TRIES refusals, then again */
#define PRESET_TRIES    3       /* load-preset refusals before giving up */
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
/* DI0 on the settings screen while no camera is connected: scan at a
   high duty for BOOST_SCAN_MS (a sleeping camera advertises slowly),
   then back to the light background scan. A connection runs the usual
   start steps: date/time, preset and recording. */
#define BOOST_SCAN_MS 30000
static atomic_bool s_boost_req;
static atomic_bool s_boosting;
static struct ble_npl_callout s_scan_co;

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_scan(void);
static void run_next(void);
static void kick(int ms);

/* ---- camera presets ---- */

/* Factory preset titles (EnumPresetTitle in the Open GoPro spec). A
   preset the user named on the camera carries that name instead. */
static const char *preset_title(int32_t title_id)
{
    switch (title_id) {
    case 0: return "ACTIVITY";
    case 1: return "STANDARD";
    case 2: return "CINEMATIC";
    case 3: case 13: return "PHOTO";
    case 4: return "LIVE BURST";
    case 5: return "BURST";
    case 6: return "NIGHT";
    case 7: case 16: return "TIME WARP";
    case 8: return "TIME LAPSE";
    case 9: return "NIGHT LAPSE";
    case 10: return "VIDEO";
    case 11: return "SLOMO";
    case 14: return "PANORAMA";
    case 19: return "AIR";
    case 20: return "BIKE";
    case 21: return "EPIC";
    case 22: return "INDOOR";
    case 23: return "MOTOR";
    case 24: return "MOUNTED";
    case 25: return "OUTDOOR";
    case 26: return "POV";
    case 27: return "SELFIE";
    case 28: return "SKATE";
    case 29: return "SNOW";
    case 30: return "TRAIL";
    case 31: return "TRAVEL";
    case 32: return "WATER";
    case 33: return "LOOPING";
    case 34: return "STARS";
    case 35: return "ACTION";
    case 36: return "FOLLOW CAM";
    case 37: return "SURF";
    case 38: return "CITY";
    case 39: return "SHAKY";
    case 40: return "CHESTY";
    case 41: return "HELMET";
    default: return NULL;
    }
}

#define TITLE_CUSTOM 18   /* EnumPresetTitle PRESET_TITLE_CUSTOM */

/* Spec line from the preset's own settings: resolution (id 2) and fps
   (id 3), constant ids as requested. Only the values verified against
   the Open GoPro spec are named; anything else is left out. */
static void preset_spec(char *out, size_t size, int32_t res, int32_t fps)
{
    const char *r = NULL;
    const char *f = NULL;
    switch (res) {
    case 9: r = "1080"; break;
    case 1: r = "4K"; break;
    case 100: r = "5.3K"; break;
    default: break;
    }
    switch (fps) {
    case 0: f = "240"; break;
    case 1: f = "120"; break;
    case 5: f = "60"; break;
    case 8: f = "30"; break;
    default: break;
    }
    if (r != NULL && f != NULL) {
        snprintf(out, size, "%s %s FPS", r, f);
    } else if (r != NULL) {
        snprintf(out, size, "%s", r);
    } else if (f != NULL) {
        snprintf(out, size, "%s FPS", f);
    } else {
        out[0] = '\0';
    }
}

/* ---- minimal protobuf reader (varint + length-delimited only) ---- */

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} pb_t;

static bool pb_varint(pb_t *b, uint64_t *out)
{
    uint64_t v = 0;
    for (int i = 0; i < 10; i++) {
        if (b->p >= b->end) {
            return false;
        }
        const uint8_t c = *b->p++;
        v |= (uint64_t)(c & 0x7F) << (7 * i);
        if ((c & 0x80) == 0) {
            *out = v;
            return true;
        }
    }
    return false;
}

/* Reads one field header; for wire type 2, *len gets the byte count. */
static bool pb_field(pb_t *b, uint32_t *num, uint32_t *wire, uint64_t *val)
{
    uint64_t tag;
    if (!pb_varint(b, &tag)) {
        return false;
    }
    *num = (uint32_t)(tag >> 3);
    *wire = (uint32_t)(tag & 7);
    switch (*wire) {
    case 0:
        return pb_varint(b, val);
    case 2: {
        uint64_t n;
        if (!pb_varint(b, &n) || n > (uint64_t)(b->end - b->p)) {
            return false;
        }
        *val = n;
        return true;
    }
    case 1:
        if (b->end - b->p < 8) return false;
        *val = 0;
        return true;
    case 5:
        if (b->end - b->p < 4) return false;
        *val = 0;
        return true;
    default:
        return false;
    }
}

static bool pb_skip(pb_t *b, uint32_t wire, uint64_t val)
{
    switch (wire) {
    case 0: return true;
    case 2: b->p += (size_t)val; return b->p <= b->end;
    case 1: b->p += 8; return b->p <= b->end;
    case 5: b->p += 4; return b->p <= b->end;
    default: return false;
    }
}

/* Parses one Preset message into a list entry; false drops the preset. */
static bool pb_preset(pb_t *b, gopro_preset_info_t *out)
{
    int32_t id = -1, title_id = -1, title_num = 0, res = -1, fps = -1;
    bool visible = true;
    char custom[sizeof(out->title)] = "";
    while (b->p < b->end) {
        uint32_t num, wire;
        uint64_t val;
        if (!pb_field(b, &num, &wire, &val)) {
            return false;
        }
        if (wire == 2 && num == 7) {          /* setting_array */
            pb_t sub = { b->p, b->p + (size_t)val };
            int32_t sid = -1, sval = -1;
            pb_t s = sub;
            while (s.p < s.end) {
                uint32_t n2, w2;
                uint64_t v2;
                if (!pb_field(&s, &n2, &w2, &v2)) {
                    break;
                }
                if (w2 == 0 && n2 == 1) sid = (int32_t)v2;
                else if (w2 == 0 && n2 == 2) sval = (int32_t)v2;
                else if (!pb_skip(&s, w2, v2)) break;
            }
            if (sid == 2) res = sval;
            else if (sid == 3) fps = sval;
            b->p += (size_t)val;
        } else if (wire == 2 && num == 10) {  /* custom_name */
            size_t n = (size_t)val;
            if (n >= sizeof(custom)) {
                n = sizeof(custom) - 1;
                /* do not split a UTF-8 sequence at the cut */
                while (n > 0 && (b->p[n] & 0xC0) == 0x80) {
                    n--;
                }
            }
            memcpy(custom, b->p, n);
            custom[n] = '\0';
            b->p += (size_t)val;
        } else if (wire == 0 && num == 1) {
            id = (int32_t)val;
            if (!pb_skip(b, wire, val)) return false;
        } else if (wire == 0 && num == 3) {
            title_id = (int32_t)val;
            if (!pb_skip(b, wire, val)) return false;
        } else if (wire == 0 && num == 4) {
            title_num = (int32_t)val;
            if (!pb_skip(b, wire, val)) return false;
        } else if (wire == 0 && num == 11) {
            visible = val != 0;
            if (!pb_skip(b, wire, val)) return false;
        } else if (!pb_skip(b, wire, val)) {
            return false;
        }
    }
    if (id < 0 || !visible) {
        return false;
    }
    out->id = id;
    if (custom[0] != '\0') {
        snprintf(out->title, sizeof(out->title), "%s", custom);
    } else if (title_id == TITLE_CUSTOM) {
        if (title_num > 0) {
            snprintf(out->title, sizeof(out->title), "CUSTOM %d", (int)title_num);
        } else {
            snprintf(out->title, sizeof(out->title), "CUSTOM");
        }
    } else {
        const char *t = preset_title(title_id);
        snprintf(out->title, sizeof(out->title), "%s", t != NULL ? t : "PRESET");
    }
    preset_spec(out->spec, sizeof(out->spec), res, fps);
    return true;
}

/* Parses a NotifyPresetStatus payload (without the feature/action
   bytes) and replaces the stored video-group preset list. */
static void parse_preset_status(const uint8_t *data, size_t len)
{
    gopro_preset_info_t found[GOPRO_PRESETS_MAX];
    int count = 0;
    int32_t active = -1;
    pb_t b = { data, data + len };
    while (b.p < b.end) {
        uint32_t num, wire;
        uint64_t val;
        if (!pb_field(&b, &num, &wire, &val)) {
            break;
        }
        if (wire != 2 || num != 1) {          /* preset_group_array */
            if (!pb_skip(&b, wire, val)) break;
            continue;
        }
        pb_t g = { b.p, b.p + (size_t)val };
        b.p += (size_t)val;
        int32_t group_id = -1;
        int32_t group_active = -1;
        gopro_preset_info_t group_presets[GOPRO_PRESETS_MAX];
        int group_count = 0;
        while (g.p < g.end) {
            uint32_t n2, w2;
            uint64_t v2;
            if (!pb_field(&g, &n2, &w2, &v2)) {
                break;
            }
            if (w2 == 2 && n2 == 2) {         /* preset_array */
                pb_t p = { g.p, g.p + (size_t)v2 };
                gopro_preset_info_t entry;
                if (pb_preset(&p, &entry) && group_count < GOPRO_PRESETS_MAX) {
                    group_presets[group_count++] = entry;
                }
                g.p += (size_t)v2;
            } else if (w2 == 0 && n2 == 1) {
                group_id = (int32_t)v2;
            } else if (w2 == 0 && n2 == 7) {
                group_active = (int32_t)v2;
            } else if (!pb_skip(&g, w2, v2)) {
                break;
            }
        }
        if (group_id == PRESET_GROUP_VIDEO) {
            memcpy(found, group_presets, sizeof(group_presets));
            count = group_count;
            active = group_active;
        }
    }
    memcpy(s_presets, found, sizeof(found));
    atomic_store(&s_preset_count, count);
    if (active >= 0) {   /* the list has no active field: status 97 sets it */
        atomic_store(&s_active_preset, (int)active);
    }
    atomic_fetch_add(&s_presets_gen, 1);
    ESP_LOGI(TAG, "Presets: %d in the video group", count);
    for (int i = 0; i < count; i++) {
        ESP_LOGI(TAG, "  preset %d: %s (%s)", (int)found[i].id, found[i].title,
                 found[i].spec);
    }
}

static void load_selection(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t preset = -1;
    if (nvs_get_i32(h, NVS_KEY_PRESET, &preset) == ESP_OK && preset >= 0) {
        atomic_store(&s_preset_sel, (int)preset);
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
    static const uint8_t packet[] = { 3, QRY_STATUS, STATUS_ENCODING, STATUS_ACTIVE_PRESET };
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

static void send_shutter_off(bool manual)
{
    static const uint8_t packet[] = { 3, CMD_SHUTTER, 1, 0 };
    if (manual) {
        ESP_LOGI(TAG, "Stopping recording (DI0)");
        s_stop_sent = true;
        s_stop_tries++;
    } else {
        ESP_LOGI(TAG, "Stopping recording to change the preset");
        s_restart_tries++;
    }
    send_command(packet, sizeof(packet));
}

static void send_load_preset(int32_t id)
{
    const uint8_t packet[] = {
        6, CMD_LOAD_PRESET, 4,
        (uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8),
        (uint8_t)id,
    };
    ESP_LOGI(TAG, "Loading preset %d", (int)id);
    s_preset_tries++;
    send_command(packet, sizeof(packet));
}

/* Asks for the preset status (protobuf on the query channel). The
   reply is reassembled by pstat_feed(); it does not use s_pending. */
static void send_preset_status_query(void)
{
    static const uint8_t packet[] = {
        4, PROTO_FEATURE_QUERY, PROTO_GET_PRESET_STATUS, 0x18, 0x01,
    };
    const int rc = ble_gattc_write_flat(s_conn, s_qry.val, packet,
                                        sizeof(packet), on_write,
                                        (void *)(uintptr_t)PROTO_GET_PRESET_STATUS);
    if (rc != 0) {
        ESP_LOGW(TAG, "Preset status query not sent: rc=%d", rc);
        s_pstat = PSTAT_FAILED;
        return;
    }
    s_pstat = PSTAT_SENT;
    s_pstat_ticks = 0;
}

static void send_keepalive(void)
{
    /* Setting 91 (keep alive) = 0x42. */
    static const uint8_t packet[] = { 3, 0x5B, 1, 0x42 };
    ble_gattc_write_flat(s_conn, s_set.val, packet, sizeof(packet), on_write,
                         (void *)(uintptr_t)0x5B);
}

/* ---- preset status reply reassembly ---- */

/* The reply is fragmented with the general packet header: a first
   packet carries a 5-bit length (type 0), a 13-bit length (type 1) or
   a 16-bit length (type 2); continuation packets have bit 7 set. */
#define PSTAT_BUF_MAX 2048
static uint8_t s_pstat_buf[PSTAT_BUF_MAX];
static uint16_t s_pstat_len;    /* bytes accumulated */
static uint16_t s_pstat_want;   /* message length from the header */
static bool s_pstat_open;       /* a fragmented message is in progress */

static void pstat_complete(void)
{
    if (s_pstat_len >= 2 && s_pstat_buf[0] == PROTO_FEATURE_QUERY &&
        (s_pstat_buf[1] == PROTO_PRESET_STATUS_RSP ||
         s_pstat_buf[1] == PROTO_PRESET_MODIFIED)) {
        parse_preset_status(s_pstat_buf + 2, s_pstat_len - 2);
        if (s_pstat == PSTAT_SENT) {
            s_pstat = PSTAT_DONE;
        }
    } else {
        ESP_LOGW(TAG, "Preset status reply: unexpected %u bytes", s_pstat_len);
        if (s_pstat == PSTAT_SENT) {
            s_pstat = PSTAT_FAILED;
        }
    }
    s_pstat_open = false;
    s_pstat_len = 0;
    run_next();
}

/* Feeds one query-channel notification. Returns true when the packet
   belonged to a protobuf message (not a TLV status reply). */
static bool pstat_feed(const uint8_t *v, uint16_t len)
{
    if (len == 0) {
        return false;
    }
    if ((v[0] & 0x80) != 0) {                 /* continuation packet */
        if (!s_pstat_open) {
            return false;
        }
        if (s_pstat_len + len - 1 <= PSTAT_BUF_MAX) {
            memcpy(s_pstat_buf + s_pstat_len, v + 1, len - 1);
            s_pstat_len += len - 1;
        } else {
            s_pstat_open = false;             /* too large: drop it */
            s_pstat_len = 0;
            if (s_pstat == PSTAT_SENT) {
                s_pstat = PSTAT_FAILED;
            }
            return true;
        }
        if (s_pstat_len >= s_pstat_want) {
            pstat_complete();
        }
        return true;
    }
    const uint8_t hdr = (v[0] & 0x60) >> 5;
    if (hdr == 0) {
        /* A complete short message: ours only if it is protobuf. */
        if (len >= 3 && v[1] == PROTO_FEATURE_QUERY) {
            if (len - 1 <= PSTAT_BUF_MAX) {
                memcpy(s_pstat_buf, v + 1, len - 1);
                s_pstat_len = len - 1;
                pstat_complete();
            }
            return true;
        }
        return false;                         /* a TLV status reply */
    }
    uint16_t want;
    uint16_t head;
    if (hdr == 1) {                           /* 13-bit length */
        if (len < 2) return true;
        want = (uint16_t)(((v[0] & 0x1F) << 8) | v[1]);
        head = 2;
    } else if (hdr == 2) {                    /* 16-bit length */
        if (len < 3) return true;
        want = (uint16_t)((v[1] << 8) | v[2]);
        head = 3;
    } else {
        return false;
    }
    s_pstat_want = want;
    s_pstat_len = 0;
    s_pstat_open = true;
    if (len - head <= PSTAT_BUF_MAX) {
        memcpy(s_pstat_buf, v + head, len - head);
        s_pstat_len = len - head;
    } else {
        s_pstat_open = false;
        if (s_pstat == PSTAT_SENT) {
            s_pstat = PSTAT_FAILED;
        }
        return true;
    }
    if (s_pstat_len >= s_pstat_want) {
        pstat_complete();
    }
    return true;
}

/* A step failed (error status or no response): retry on the next tick
   unless it ran out of tries. */
static void step_failed(uint8_t id)
{
    if (id == CMD_SHUTTER && s_stop_sent) {
        s_stop_sent = false;
        if (s_stop_tries >= RECORD_TRIES) {
            ESP_LOGE(TAG, "Recording could not be stopped");
        }
        return;   /* service() retries while the hold is on */
    }
    if (s_restart != RESTART_NONE) {
        if (s_restart_tries >= RECORD_TRIES) {
            ESP_LOGE(TAG, "Recording could not be stopped; preset applies next time");
            s_restart = RESTART_NONE;
        }
        return;   /* retried on the next tick */
    }
    if (id == CMD_LOAD_PRESET) {
        /* A preset the camera no longer has must not block recording:
           a few tries, then start with the camera's own preset. */
        if (s_preset_tries >= PRESET_TRIES) {
            ESP_LOGW(TAG, "Preset %d not loaded; using the camera's preset",
                     atomic_load(&s_preset_sel));
            s_preset_applied = true;
        }
        return;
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
        /* id, status, then (status id, length, big-endian value)... */
        for (uint16_t i = 3; i + 2 <= len && i + 2 + v[i + 1] <= len; i += 2 + v[i + 1]) {
            if (v[i] != STATUS_ACTIVE_PRESET || v[i + 1] == 0 || v[i + 1] > 4) {
                continue;
            }
            int32_t id = 0;
            for (int k = 0; k < v[i + 1]; k++) {
                id = (int32_t)(((uint32_t)id << 8) | v[i + 2 + k]);
            }
            if (id != atomic_load(&s_active_preset)) {
                ESP_LOGI(TAG, "Active preset %d", (int)id);
                atomic_store(&s_active_preset, (int)id);
                atomic_fetch_add(&s_presets_gen, 1);
            }
        }
        if (len >= 6 && v[3] == STATUS_ENCODING) {
            /* Debug: every change of the camera's encoding status, with
               the raw response (the DI0 hold stopped a recording again
               24 s after a stop; is the camera really recording?). */
            static int s_last_raw = -1;
            if (v[5] != s_last_raw) {
                ESP_LOGI(TAG, "Encoding %d -> %d (status %d, settling %d)",
                         s_last_raw, v[5], v[2], s_stop_settling);
                ESP_LOG_BUFFER_HEX(TAG, v, len);
                s_last_raw = v[5];
            }
            s_encoding = v[5] != 0;
            if (s_stop_settling) {
                if ((int32_t)(ble_npl_time_get() - s_stop_settle_until) < 0 &&
                    s_encoding) {
                    s_encoding = false;   /* still finishing the file */
                } else {
                    s_stop_settling = false;
                }
            }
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
    case CMD_LOAD_PRESET:
        ESP_LOGI(TAG, "Preset %d active", atomic_load(&s_preset_sel));
        atomic_store(&s_active_preset, atomic_load(&s_preset_sel));
        atomic_fetch_add(&s_presets_gen, 1);
        s_preset_applied = true;
        break;
    case CMD_SHUTTER:
        if (s_stop_sent) {
            s_stop_sent = false;
            s_encoding = false;
            s_stop_settling = true;
            ble_npl_time_ms_to_ticks(STOP_SETTLE_MS, &s_stop_settle_until);
            s_stop_settle_until += ble_npl_time_get();
            ESP_LOGI(TAG, "Recording stopped");
            break;
        }
        if (s_restart == RESTART_STOP) {
            s_restart = RESTART_WAIT_IDLE;
            s_restart_tries = 0;
            kick(RESTART_POLL_MS);
            break;
        }
        ESP_LOGI(TAG, "Recording started%s", s_time_done ? "" : " (clock not synced: time not set)");
        s_recorded = true;
        s_encoding = true;
        s_stop_settling = false;
        break;
    default:
        break;
    }
    run_next();
}

/* Next step: the recording state first. While recording nothing is sent
   (setting the time then stopped the recording). Otherwise the time,
   waiting up to CLOCK_WAIT_TICKS for the iPhone's clock (skipped if it
   does not come), then the video preset group, the chosen preset, and
   the shutter. The preset list is asked right after the recording state,
   whether recording or not. */
static void run_next(void)
{
    if (!s_ready || s_pending != 0 || s_restart != RESTART_NONE) {
        return;
    }
    if (!s_rec_checked) {
        send_encoding_query();
    } else if (s_pstat == PSTAT_NONE) {
        /* The preset list on every connection, also while recording (a
           read-only query), so the settings screen has its buttons. */
        send_preset_status_query();
    } else if (s_pstat == PSTAT_SENT) {
        return;   /* the reply (or its timeout) calls again */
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
    } else if (atomic_load(&s_preset_sel) >= 0 && !s_preset_applied &&
               atomic_load(&s_preset_sel) != atomic_load(&s_active_preset)) {
        send_load_preset(atomic_load(&s_preset_sel));
    } else if (atomic_load(&s_manual_hold)) {
        return;   /* stopped by hand (DI0): primed, waiting for the button */
    } else {
        s_preset_applied = true;   /* nothing to load: the camera's preset */
        send_shutter_on();
    }
}

/* DI0 toggle, preset change and restart steps, then the start steps.
   Runs from tick() and, without waiting for the next tick, from kick(). */
static void service(void)
{
    if (atomic_exchange(&s_toggle_req, false)) {
        if (!s_ready || !s_rec_checked) {
            ESP_LOGI(TAG, "DI0 toggle ignored: camera not ready");
        } else if (s_encoding ||
                   (!atomic_load(&s_manual_hold) && !s_recorded)) {
            /* Recording, or on its way there: stop and stay stopped. */
            ESP_LOGI(TAG, "DI0: stop recording");
            atomic_store(&s_manual_hold, true);
            s_stop_tries = 0;
            s_restart = RESTART_NONE;
        } else {
            /* Stopped (held, or stopped on the camera): start again. */
            ESP_LOGI(TAG, "DI0: start recording");
            atomic_store(&s_manual_hold, false);
            s_recorded = false;
            s_record_tries = 0;
            s_preset_applied = false;
            s_preset_tries = 0;
        }
    }
    if (atomic_exchange(&s_preset_dirty, false)) {
        s_preset_applied = false;
        s_preset_tries = 0;
        /* A preset tap ends the DI0 hold: the new preset records. */
        bool released = atomic_exchange(&s_manual_hold, false);
        if (released) {
            ESP_LOGI(TAG, "Preset chosen: DI0 hold released");
        }
        if (released && s_stop_sent) {
            /* The DI0 stop is still in flight: once it is answered, the
               start steps load the new preset and start recording. */
            s_recorded = false;
            s_record_tries = 0;
            s_time_done = true;
        } else if (s_ready && s_recorded && s_encoding) {
            s_restart = RESTART_STOP;
            s_restart_tries = 0;
        } else if (s_ready && s_rec_checked && s_recorded && s_restart == RESTART_NONE) {
            /* Recording was stopped (by the rider): the start steps load
               the new preset and start recording with it. */
            ESP_LOGI(TAG, "Not recording; applying the new preset and starting");
            s_recorded = false;
            s_record_tries = 0;
            s_time_done = true;
        }
    }
    if (atomic_load(&s_manual_hold) && s_encoding && s_pending == 0 &&
        s_restart == RESTART_NONE && !s_stop_sent &&
        s_stop_tries < RECORD_TRIES) {
        send_shutter_off(true);
    }
    if (s_restart == RESTART_STOP && s_pending == 0) {
        send_shutter_off(false);
    } else if (s_restart == RESTART_WAIT_IDLE && s_pending == 0) {
        if (!s_encoding) {
            /* Idle: the start steps load the preset and start recording
               (the time is left as it is: set at the first start). */
            ESP_LOGI(TAG, "Stopped; applying the new preset");
            s_restart = RESTART_NONE;
            s_recorded = false;
            s_record_tries = 0;
            s_time_done = true;
        } else if (++s_restart_tries > RESTART_POLLS) {
            ESP_LOGE(TAG, "Camera still recording; preset applies next time");
            s_restart = RESTART_NONE;
        } else {
            static const uint8_t q[] = { 3, QRY_STATUS, STATUS_ENCODING, STATUS_ACTIVE_PRESET };
            send_to(s_qry.val, q, sizeof(q));
        }
    }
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
    if (s_ready && s_tick % KEEPALIVE_TICKS == 0) {
        send_keepalive();
        /* Poll the recording state for the screen once the start steps
           are done (it never restarts a recording by itself). */
        if (s_rec_checked && s_recorded && s_pending == 0 &&
            s_restart == RESTART_NONE) {
            static const uint8_t q[] = { 3, QRY_STATUS, STATUS_ENCODING, STATUS_ACTIVE_PRESET };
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
    if (s_pstat == PSTAT_SENT && ++s_pstat_ticks >= RSP_TIMEOUT_TICKS) {
        ESP_LOGW(TAG, "Preset status: no response");
        s_pstat = PSTAT_FAILED;
        s_pstat_open = false;
        s_pstat_len = 0;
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
    atomic_store(&s_manual_hold, false);
    atomic_store(&s_toggle_req, false);
    s_stop_sent = false;
    s_stop_tries = 0;
    s_stop_settling = false;
    atomic_store(&s_state, GOPRO_NONE);
    s_record_tries = 0;
    s_record_hold = ble_npl_time_get();
    s_preset_done = false;
    s_time_done = false;
    s_time_tries = 0;
    s_pending = 0;
    s_tick = 0;
    s_preset_applied = false;
    s_preset_tries = 0;
    s_pstat = PSTAT_NONE;
    s_pstat_open = false;
    s_pstat_len = 0;
    if (atomic_load(&s_preset_count) != 0) {
        atomic_store(&s_preset_count, 0);
        atomic_fetch_add(&s_presets_gen, 1);
    }
    atomic_store(&s_active_preset, -1);
    s_restart = RESTART_NONE;
}

static void scan_later(int ms)
{
    ble_npl_callout_reset(&s_scan_co, ble_npl_time_ms_to_ticks32(ms));
}

static void scan_event(struct ble_npl_event *ev)
{
    (void)ev;
    if (atomic_exchange(&s_boost_req, false) && !s_connecting &&
        s_conn == BLE_HS_CONN_HANDLE_NONE) {
        /* Passive, 30 ms every 37.5 ms (80 %); a new scan also clears
           the duplicate filter, so a camera seen before is reported. */
        const struct ble_gap_disc_params params = {
            .itvl = 60,
            .window = 48,
            .filter_duplicates = 1,
            .passive = 1,
        };
        ble_gap_disc_cancel();
        const int rc = ble_gap_disc(s_own_addr_type, BOOST_SCAN_MS, &params,
                                    gap_event, NULL);
        if (rc == 0) {
            ESP_LOGI(TAG, "Connect requested (DI0): scanning for %d s",
                     BOOST_SCAN_MS / 1000);
            atomic_store(&s_boosting, true);
            return;
        }
        ESP_LOGW(TAG, "Boost scan failed: rc=%d", rc);
    }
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
    atomic_store(&s_boosting, false);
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
        if (atomic_exchange(&s_boosting, false)) {
            ESP_LOGI(TAG, "Connect request: no camera found");
        }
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
            event->notify_rx.attr_handle == s_qry_rsp.val) {
            /* Query channel: TLV status replies and the fragmented
               protobuf preset status share it. */
            static uint8_t v[512];
            uint16_t len = 0;
            if (ble_hs_mbuf_to_flat(event->notify_rx.om, v, sizeof(v), &len) == 0) {
                ESP_LOG_BUFFER_HEX_LEVEL(TAG, v, len, ESP_LOG_DEBUG);
                if (!pstat_feed(v, len)) {
                    on_response(v, len);
                }
            }
        } else if (event->notify_rx.om != NULL &&
                   (event->notify_rx.attr_handle == s_cmd_rsp.val ||
                    event->notify_rx.attr_handle == s_set_rsp.val)) {
            uint8_t v[16];
            uint16_t len = 0;
            ble_hs_mbuf_to_flat(event->notify_rx.om, v, sizeof(v), &len);
            ESP_LOG_BUFFER_HEX_LEVEL(TAG, v, len, ESP_LOG_DEBUG);
            if (event->notify_rx.attr_handle == s_cmd_rsp.val) {
                on_response(v, len);
            }
            /* Settings responses are not used any more. */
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
        load_selection();
        ESP_LOGI(TAG, "Looking for %s GoPro", s_have_saved ? "the remembered" : "a new");
    }
    s_connecting = false;
    start_scan();
}

ble_gopro_state_t ble_gopro_state(void)
{
    return (ble_gopro_state_t)atomic_load(&s_state);
}

int ble_gopro_preset_count(void)
{
    return atomic_load(&s_preset_count);
}

bool ble_gopro_preset_info(int index, gopro_preset_info_t *out)
{
    if (index < 0 || index >= atomic_load(&s_preset_count) || out == NULL) {
        return false;
    }
    *out = s_presets[index];
    return true;
}

int32_t ble_gopro_preset_active(void)
{
    return atomic_load(&s_active_preset);
}

int32_t ble_gopro_preset_selected(void)
{
    return atomic_load(&s_preset_sel);
}

uint32_t ble_gopro_presets_gen(void)
{
    return atomic_load(&s_presets_gen);
}

void ble_gopro_toggle_recording(void)
{
    if (atomic_load(&s_state) == GOPRO_NONE) {
        /* No camera: look for it hard; the connection then sets the
           time and starts recording as usual. */
        if (atomic_load(&s_co_ready) && !atomic_load(&s_boosting)) {
            atomic_store(&s_boost_req, true);
            ble_npl_callout_reset(&s_scan_co, 1);
        }
        return;
    }
    atomic_store(&s_toggle_req, true);
    kick(0);   /* act now, not at the next tick */
}

bool ble_gopro_searching(void)
{
    return atomic_load(&s_boosting) || atomic_load(&s_boost_req);
}

bool ble_gopro_recording_held(void)
{
    return atomic_load(&s_manual_hold);
}

void ble_gopro_select_preset(int32_t id)
{
    if (id < 0) {
        return;
    }
    if (id == atomic_load(&s_preset_sel)) {
        /* The same preset again: no restart of a recording, but while
           stopped it starts recording (and ends a DI0 hold). */
        if (atomic_load(&s_state) == GOPRO_CONNECTED) {
            atomic_store(&s_preset_dirty, true);
            kick(0);
        }
        return;
    }
    atomic_store(&s_preset_sel, (int)id);
    atomic_store(&s_preset_dirty, true);
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, NVS_KEY_PRESET, id);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Preset %d selected", (int)id);
    kick(0);   /* act now, not at the next tick */
}

void ble_gopro_next_preset(void)
{
    const ble_gopro_state_t st = (ble_gopro_state_t)atomic_load(&s_state);
    if (st == GOPRO_NONE) {
        ble_gopro_toggle_recording();   /* no camera: search for it */
        return;
    }
    const int count = ble_gopro_preset_count();
    if (st == GOPRO_CONNECTING || count == 0) {
        ESP_LOGI(TAG, "DI0 next preset ignored: camera not ready");
        return;
    }
    const int32_t cur = atomic_load(&s_preset_sel) >= 0
                            ? atomic_load(&s_preset_sel)
                            : atomic_load(&s_active_preset);
    int index = -1;
    gopro_preset_info_t info;
    for (int i = 0; i < count; i++) {
        if (ble_gopro_preset_info(i, &info) && info.id == cur) {
            index = i;
            break;
        }
    }
    if (!ble_gopro_preset_info((index + 1) % count, &info)) {
        return;
    }
    ESP_LOGI(TAG, "DI0: next preset %d (%s)", (int)info.id, info.title);
    ble_gopro_select_preset(info.id);
}

bool ble_gopro_forget(void)
{
    if (!s_have_saved) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_ADDR);
        nvs_erase_key(h, NVS_KEY_PRESET);   /* preset ids are per camera */
        nvs_erase_key(h, NVS_KEY_MODE);
        nvs_commit(h);
        nvs_close(h);
    }
    atomic_store(&s_preset_sel, -1);
    atomic_store(&s_preset_dirty, false);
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
