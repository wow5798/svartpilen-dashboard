#include "ble_ancs.h"

#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "ble_ancs";

/* ANCS UUIDs (little-endian byte order). */
/* 7905F431-B5CE-4E99-A40F-4B1E122D00D0 */
static const ble_uuid128_t ANCS_SERVICE_UUID = BLE_UUID128_INIT(
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4,
    0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79);
/* Notification Source 9FBF120D-6301-42D9-8C58-25E699A21DBD */
static const ble_uuid128_t ANCS_NOTIF_SOURCE_UUID = BLE_UUID128_INIT(
    0xBD, 0x1D, 0xA2, 0x99, 0xE6, 0x25, 0x58, 0x8C,
    0xD9, 0x42, 0x01, 0x63, 0x0D, 0x12, 0xBF, 0x9F);
/* Control Point 69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9 */
static const ble_uuid128_t ANCS_CONTROL_POINT_UUID = BLE_UUID128_INIT(
    0xD9, 0xD9, 0xAA, 0xFD, 0xBD, 0x9B, 0x21, 0x98,
    0xA8, 0x49, 0xE1, 0x45, 0xF3, 0xD8, 0xD1, 0x69);
/* Data Source 22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB */
static const ble_uuid128_t ANCS_DATA_SOURCE_UUID = BLE_UUID128_INIT(
    0xFB, 0x7B, 0x7C, 0xCE, 0x6A, 0xB3, 0x44, 0xBE,
    0xB5, 0x4B, 0xD6, 0x24, 0xE9, 0xC6, 0xEA, 0x22);

#define EVENT_ADDED            0
#define EVENT_REMOVED          2
#define EVENT_FLAG_PREEXISTING 0x04
#define CATEGORY_INCOMING_CALL 1
#define CATEGORY_MISSED_CALL   2
#define CMD_GET_NOTIF_ATTRS    0
#define ATTR_APP_ID            0
#define ATTR_TITLE             1
#define ATTR_SUBTITLE          2
#define ATTR_MESSAGE           3
#define TITLE_MAX_LEN          64
#define SUBTITLE_MAX_LEN       64
#define MESSAGE_MAX_LEN        160

/* Notice display: LINE is identified by its iOS app identifier. */
#define LINE_APP_ID            "jp.naver.line"
#define CALLER_MAX_LEN         64
#define LINE_TEXT_MAX_LEN      192

#define MAX_CHRS               8
#define PENDING_MAX            8
#define RESPONSE_MAX           512

typedef struct {
    uint16_t def_handle;
    uint16_t val_handle;
} chr_info_t;

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_svc_start;
static uint16_t s_svc_end;
static chr_info_t s_chrs[MAX_CHRS];
static int s_chr_count;
static uint16_t s_notif_source;
static uint16_t s_control_point;
static uint16_t s_data_source;

/* New-notification UIDs waiting for an attribute request (one at a time),
   with the category from the Notification Source packet. */
typedef struct {
    uint32_t uid;
    uint8_t category;
} pending_t;

static pending_t s_pending[PENDING_MAX];
static int s_pending_count;
static bool s_request_active;
static uint32_t s_request_uid;
static uint8_t s_request_category;
static uint8_t s_response[RESPONSE_MAX];
static size_t s_response_len;
static uint32_t s_preexisting_count;

/* Notice display state, published for ble_ancs_call_active() and
   ble_ancs_get_line(). Guarded by the spinlock; only plain copies inside. */
static portMUX_TYPE s_disp_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_call_ringing;
static uint32_t s_call_uid;
static char s_call_name[CALLER_MAX_LEN];
static char s_call_alt[CALLER_MAX_LEN];   /* subtitle/message: number fallback */
static char s_last_call_name[CALLER_MAX_LEN];
static char s_last_call_alt[CALLER_MAX_LEN];
static uint32_t s_last_call_seq;
/* Latest MissedCall notification: the last-call record is shown only
   while it is on the iPhone. Only touched in the BLE host task. */
static uint32_t s_missed_uid;
static bool s_missed_valid;
static uint32_t s_missed_ms;
/* The call that stopped ringing last, kept briefly so the MissedCall
   notification that follows can be shown with its caller name. BLE host
   task only. */
static char s_ended_name[CALLER_MAX_LEN];
static char s_ended_alt[CALLER_MAX_LEN];
static uint32_t s_ended_ms;
#define CALL_PAIR_MS 5000   /* ringing end <-> MissedCall added */
static char s_line_text[LINE_TEXT_MAX_LEN];
static uint32_t s_line_seq;
static uint32_t s_line_uid;   /* ANCS uid of the LINE message shown */
static uint32_t s_line_ms;

static const char *category_name(uint8_t id)
{
    static const char *const names[] = {
        "Other", "IncomingCall", "MissedCall", "Voicemail", "Social",
        "Schedule", "Email", "News", "HealthAndFitness",
        "BusinessAndFinance", "Location", "Entertainment",
    };
    return id < sizeof(names) / sizeof(names[0]) ? names[id] : "?";
}

/* End handle of the characteristic whose value handle is val_handle. */
static uint16_t chr_end_handle(uint16_t val_handle)
{
    uint16_t end = s_svc_end;
    for (int i = 0; i < s_chr_count; i++) {
        if (s_chrs[i].def_handle > val_handle && s_chrs[i].def_handle - 1 < end) {
            end = s_chrs[i].def_handle - 1;
        }
    }
    return end;
}

static void request_next(void);

static int on_request_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    (void)arg;
    if (error->status != 0) {
        ESP_LOGW(TAG, "Get attributes for uid=%" PRIu32 " failed: status=%d",
                 s_request_uid, error->status);
        s_request_active = false;
        request_next();
    }
    return 0;
}

static void request_next(void)
{
    if (s_request_active || s_pending_count == 0 || s_control_point == 0 ||
        s_conn == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    s_request_uid = s_pending[0].uid;
    s_request_category = s_pending[0].category;
    memmove(&s_pending[0], &s_pending[1], (size_t)(s_pending_count - 1) * sizeof(s_pending[0]));
    s_pending_count--;

    const uint32_t uid = s_request_uid;
    const uint8_t command[] = {
        CMD_GET_NOTIF_ATTRS,
        (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16), (uint8_t)(uid >> 24),
        ATTR_APP_ID,
        ATTR_TITLE, TITLE_MAX_LEN & 0xFF, TITLE_MAX_LEN >> 8,
        ATTR_SUBTITLE, SUBTITLE_MAX_LEN & 0xFF, SUBTITLE_MAX_LEN >> 8,
        ATTR_MESSAGE, MESSAGE_MAX_LEN & 0xFF, MESSAGE_MAX_LEN >> 8,
    };
    s_response_len = 0;
    s_request_active = true;
    const int rc = ble_gattc_write_flat(s_conn, s_control_point, command, sizeof(command),
                                        on_request_written, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Control Point write failed: rc=%d", rc);
        s_request_active = false;
    }
}

/* Parses "cmd, uid, {attr id, u16 len, data}..." once all three requested
   attributes have arrived (Data Source may split the response). */
static void try_parse_response(void)
{
    if (s_response_len < 5) {
        return;
    }
    const uint8_t *app = NULL, *title = NULL, *subtitle = NULL, *message = NULL;
    uint16_t app_len = 0, title_len = 0, subtitle_len = 0, message_len = 0;
    size_t pos = 5;
    int found = 0;
    while (found < 4) {
        if (pos + 3 > s_response_len) {
            return;                       /* wait for more fragments */
        }
        const uint8_t id = s_response[pos];
        const uint16_t len = (uint16_t)(s_response[pos + 1] | (s_response[pos + 2] << 8));
        if (pos + 3 + len > s_response_len) {
            return;
        }
        const uint8_t *data = &s_response[pos + 3];
        if (id == ATTR_APP_ID) { app = data; app_len = len; }
        else if (id == ATTR_TITLE) { title = data; title_len = len; }
        else if (id == ATTR_SUBTITLE) { subtitle = data; subtitle_len = len; }
        else if (id == ATTR_MESSAGE) { message = data; message_len = len; }
        pos += 3 + len;
        found++;
    }
    ESP_LOGI(TAG, "uid=%" PRIu32 " app=%.*s | title=%.*s | message=%.*s", s_request_uid,
             app_len, app ? (const char *)app : "", title_len, title ? (const char *)title : "",
             message_len, message ? (const char *)message : "");

    /* Publish the two kinds the dashboard notice shows. */
    char app_buf[64], title_buf[TITLE_MAX_LEN + 1], sub_buf[SUBTITLE_MAX_LEN + 1],
         msg_buf[MESSAGE_MAX_LEN + 1];
    const size_t app_n = app_len < sizeof(app_buf) - 1 ? app_len : sizeof(app_buf) - 1;
    const size_t title_n = title_len < TITLE_MAX_LEN ? title_len : TITLE_MAX_LEN;
    const size_t sub_n = subtitle_len < SUBTITLE_MAX_LEN ? subtitle_len : SUBTITLE_MAX_LEN;
    const size_t msg_n = message_len < MESSAGE_MAX_LEN ? message_len : MESSAGE_MAX_LEN;
    memcpy(app_buf, app ? app : (const uint8_t *)"", app_n);
    app_buf[app_n] = '\0';
    memcpy(title_buf, title ? title : (const uint8_t *)"", title_n);
    title_buf[title_n] = '\0';
    memcpy(sub_buf, subtitle ? subtitle : (const uint8_t *)"", sub_n);
    sub_buf[sub_n] = '\0';
    memcpy(msg_buf, message ? message : (const uint8_t *)"", msg_n);
    msg_buf[msg_n] = '\0';
    if (s_request_category == CATEGORY_INCOMING_CALL) {
        portENTER_CRITICAL(&s_disp_mux);
        if (s_call_ringing && s_request_uid == s_call_uid) {
            strlcpy(s_call_name, title_buf, sizeof(s_call_name));
            /* Number fallback for the last-call record: the subtitle if
               iOS provided one, otherwise the message field. */
            strlcpy(s_call_alt, sub_buf[0] != '\0' ? sub_buf : msg_buf,
                    sizeof(s_call_alt));
        }
        portEXIT_CRITICAL(&s_disp_mux);
    } else if (s_request_category == CATEGORY_MISSED_CALL) {
        /* Caller from the MissedCall notification itself when the
           ringing call did not give one. */
        portENTER_CRITICAL(&s_disp_mux);
        if (s_missed_valid && s_request_uid == s_missed_uid &&
            s_last_call_seq != 0 && s_last_call_name[0] == '\0' &&
            s_last_call_alt[0] == '\0') {
            strlcpy(s_last_call_name, title_buf, sizeof(s_last_call_name));
            strlcpy(s_last_call_alt, sub_buf[0] != '\0' ? sub_buf : msg_buf,
                    sizeof(s_last_call_alt));
            s_last_call_seq++;
        }
        portEXIT_CRITICAL(&s_disp_mux);
    } else if (strcmp(app_buf, LINE_APP_ID) == 0) {
        char text[LINE_TEXT_MAX_LEN];
        /* Long LINE messages are cut to the notice buffer on purpose. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
        if (title_buf[0] != '\0' && msg_buf[0] != '\0') {
            snprintf(text, sizeof(text), "%s: %s", title_buf, msg_buf);
        } else {
            snprintf(text, sizeof(text), "%s%s", title_buf, msg_buf);
        }
#pragma GCC diagnostic pop
        portENTER_CRITICAL(&s_disp_mux);
        strlcpy(s_line_text, text, sizeof(s_line_text));
        s_line_seq++;
        s_line_uid = s_request_uid;
        s_line_ms = esp_log_timestamp();
        portEXIT_CRITICAL(&s_disp_mux);
    }
    s_request_active = false;
    s_response_len = 0;
    request_next();
}

void ble_ancs_on_notify(uint16_t conn_handle, uint16_t attr_handle, struct os_mbuf *om)
{
    if (om == NULL || attr_handle == 0) {
        return;
    }
    if (attr_handle == s_notif_source) {
        uint8_t ev[8];
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(om, ev, sizeof(ev), &len) != 0 || len < 8) {
            return;
        }
        const uint32_t uid = (uint32_t)ev[4] | ((uint32_t)ev[5] << 8) |
                             ((uint32_t)ev[6] << 16) | ((uint32_t)ev[7] << 24);
        if (ev[0] == EVENT_REMOVED) {
            /* A removed incoming call has been answered, declined or has
               ended; a removed LINE message was read or cleared on the
               iPhone: stop showing it, and drop its queued request. */
            for (int i = 0; i < s_pending_count; i++) {
                if (s_pending[i].uid == uid) {
                    memmove(&s_pending[i], &s_pending[i + 1],
                            (size_t)(s_pending_count - i - 1) * sizeof(s_pending[0]));
                    s_pending_count--;
                    break;
                }
            }
            const uint32_t now = esp_log_timestamp();
            portENTER_CRITICAL(&s_disp_mux);
            if (s_call_ringing && uid == s_call_uid) {
                /* Answered, declined or missed: nothing stays on screen
                   unless a MissedCall notification follows (or has just
                   been added; iOS may send the two in either order). */
                strlcpy(s_ended_name, s_call_name, sizeof(s_ended_name));
                strlcpy(s_ended_alt, s_call_alt, sizeof(s_ended_alt));
                s_ended_ms = now;
                if (s_missed_valid && now - s_missed_ms < CALL_PAIR_MS &&
                    (s_ended_name[0] != '\0' || s_ended_alt[0] != '\0')) {
                    strlcpy(s_last_call_name, s_ended_name, sizeof(s_last_call_name));
                    strlcpy(s_last_call_alt, s_ended_alt, sizeof(s_last_call_alt));
                    s_last_call_seq++;
                }
                s_call_ringing = false;
                s_call_name[0] = '\0';
                s_call_alt[0] = '\0';
            }
            if (s_missed_valid && uid == s_missed_uid) {
                /* The missed-call notification was cleared on the iPhone:
                   drop the last-call record too. */
                s_last_call_name[0] = '\0';
                s_last_call_alt[0] = '\0';
                s_last_call_seq = 0;
                s_missed_valid = false;
            }
            if (s_line_text[0] != '\0' && uid == s_line_uid) {
                s_line_text[0] = '\0';
                s_line_seq++;
            }
            portEXIT_CRITICAL(&s_disp_mux);
            return;
        }
        if (ev[0] != EVENT_ADDED) {
            return;                       /* modified: not needed */
        }
        if (ev[1] & EVENT_FLAG_PREEXISTING) {
            s_preexisting_count++;        /* old notifications sent on connect */
            return;
        }
        ESP_LOGI(TAG, "New notification uid=%" PRIu32 " category=%s flags=0x%02X",
                 uid, category_name(ev[2]), ev[1]);
        if (ev[2] == CATEGORY_INCOMING_CALL) {
            /* Show the call at once; the caller name follows with the
               attributes. */
            portENTER_CRITICAL(&s_disp_mux);
            s_call_ringing = true;
            s_call_uid = uid;
            s_call_name[0] = '\0';
            s_call_alt[0] = '\0';
            portEXIT_CRITICAL(&s_disp_mux);
        }
        if (ev[2] == CATEGORY_MISSED_CALL) {
            /* Show the missed call while this notification is on the
               iPhone, with the caller of the call that just stopped
               ringing (else from its own attributes, which follow). */
            const uint32_t now = esp_log_timestamp();
            const bool paired = s_ended_ms != 0 && now - s_ended_ms < CALL_PAIR_MS;
            s_missed_uid = uid;
            s_missed_valid = true;
            s_missed_ms = now;
            portENTER_CRITICAL(&s_disp_mux);
            strlcpy(s_last_call_name, paired ? s_ended_name : "", sizeof(s_last_call_name));
            strlcpy(s_last_call_alt, paired ? s_ended_alt : "", sizeof(s_last_call_alt));
            s_last_call_seq++;
            portEXIT_CRITICAL(&s_disp_mux);
        }
        if (s_pending_count < PENDING_MAX) {
            s_pending[s_pending_count].uid = uid;
            s_pending[s_pending_count].category = ev[2];
            s_pending_count++;
        } else {
            ESP_LOGW(TAG, "Pending queue full, uid=%" PRIu32 " skipped", uid);
        }
        s_conn = conn_handle;
        request_next();
        return;
    }
    if (attr_handle == s_data_source && s_request_active) {
        const uint16_t len = OS_MBUF_PKTLEN(om);
        if (s_response_len + len > sizeof(s_response)) {
            ESP_LOGW(TAG, "Response too long; dropped");
            s_request_active = false;
            s_response_len = 0;
            request_next();
            return;
        }
        uint16_t copied = 0;
        ble_hs_mbuf_to_flat(om, &s_response[s_response_len], len, &copied);
        s_response_len += copied;
        try_parse_response();
    }
}

void ble_ancs_on_disconnect(void)
{
    if (s_preexisting_count > 0) {
        ESP_LOGI(TAG, "Skipped %" PRIu32 " pre-existing notifications", s_preexisting_count);
    }
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_notif_source = s_control_point = s_data_source = 0;
    s_pending_count = 0;
    s_request_active = false;
    s_response_len = 0;
    s_preexisting_count = 0;
    portENTER_CRITICAL(&s_disp_mux);
    s_call_ringing = false;
    s_call_name[0] = '\0';
    s_call_alt[0] = '\0';
    s_last_call_name[0] = '\0';
    s_last_call_alt[0] = '\0';
    s_last_call_seq = 0;
    s_missed_valid = false;
    s_ended_ms = 0;
    s_line_text[0] = '\0';
    s_line_seq = 0;
    s_line_ms = 0;
    portEXIT_CRITICAL(&s_disp_mux);
}

bool ble_ancs_call_active(char *name, size_t size)
{
    portENTER_CRITICAL(&s_disp_mux);
    const bool active = s_call_ringing;
    if (name != NULL && size > 0) {
        strlcpy(name, s_call_name, size);
    }
    portEXIT_CRITICAL(&s_disp_mux);
    return active;
}

uint32_t ble_ancs_get_line(char *buf, size_t size, uint32_t *received_ms)
{
    portENTER_CRITICAL(&s_disp_mux);
    const uint32_t seq = s_line_seq;
    if (buf != NULL && size > 0) {
        strlcpy(buf, s_line_text, size);
    }
    if (received_ms != NULL) {
        *received_ms = s_line_ms;
    }
    portEXIT_CRITICAL(&s_disp_mux);
    return seq;
}

uint32_t ble_ancs_get_last_call(char *name, size_t name_size,
                                char *alt, size_t alt_size)
{
    portENTER_CRITICAL(&s_disp_mux);
    const uint32_t seq = s_last_call_seq;
    if (name != NULL && name_size > 0) {
        strlcpy(name, s_last_call_name, name_size);
    }
    if (alt != NULL && alt_size > 0) {
        strlcpy(alt, s_last_call_alt, alt_size);
    }
    portEXIT_CRITICAL(&s_disp_mux);
    return seq;
}

/* ---- Discovery and subscription: Data Source first, then Notification
        Source (Apple's recommended order). ---- */

static void subscribe(uint16_t val_handle, ble_gatt_attr_fn *cb);

static int on_ns_subscribed(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    (void)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "Subscribed to ANCS: new notifications will be logged");
    } else {
        /* Typically insufficient authorization until "Share System
           Notifications" is on; reconnect after turning it on. */
        ESP_LOGW(TAG, "Notification Source subscribe failed: status=%d "
                 "(turn on Share System Notifications, then reconnect)", error->status);
    }
    return 0;
}

static int on_ds_subscribed(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    (void)arg;
    if (error->status != 0) {
        ESP_LOGW(TAG, "Data Source subscribe failed: status=%d "
                 "(turn on Share System Notifications, then reconnect)", error->status);
        return 0;
    }
    subscribe(s_notif_source, on_ns_subscribed);
    return 0;
}

typedef struct {
    ble_gatt_attr_fn *done;
    bool written;
} dsc_ctx_t;

static int on_dsc(uint16_t conn_handle, const struct ble_gatt_error *error,
                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    dsc_ctx_t *ctx = (dsc_ctx_t *)arg;
    (void)chr_val_handle;
    if (error->status == 0 && dsc != NULL) {
        if (!ctx->written && ble_uuid_cmp(&dsc->uuid.u,
                                          BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0) {
            ctx->written = true;
            static const uint8_t enable_notify[2] = { 0x01, 0x00 };
            const int rc = ble_gattc_write_flat(conn_handle, dsc->handle, enable_notify,
                                                sizeof(enable_notify), ctx->done, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "CCCD write failed: rc=%d", rc);
            }
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE && !ctx->written) {
        ESP_LOGW(TAG, "No CCCD found");
    } else if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Descriptor discovery failed: status=%d", error->status);
    }
    return 0;
}

static void subscribe(uint16_t val_handle, ble_gatt_attr_fn *cb)
{
    static dsc_ctx_t ctx;
    ctx.done = cb;
    ctx.written = false;
    const int rc = ble_gattc_disc_all_dscs(s_conn, val_handle, chr_end_handle(val_handle),
                                           on_dsc, &ctx);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_all_dscs failed: rc=%d", rc);
    }
}

static int on_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                  const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (error->status == 0 && chr != NULL) {
        if (s_chr_count < MAX_CHRS) {
            s_chrs[s_chr_count].def_handle = chr->def_handle;
            s_chrs[s_chr_count].val_handle = chr->val_handle;
            s_chr_count++;
        }
        if (ble_uuid_cmp(&chr->uuid.u, &ANCS_NOTIF_SOURCE_UUID.u) == 0) {
            s_notif_source = chr->val_handle;
        } else if (ble_uuid_cmp(&chr->uuid.u, &ANCS_CONTROL_POINT_UUID.u) == 0) {
            s_control_point = chr->val_handle;
        } else if (ble_uuid_cmp(&chr->uuid.u, &ANCS_DATA_SOURCE_UUID.u) == 0) {
            s_data_source = chr->val_handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Characteristic discovery failed: status=%d", error->status);
        return 0;
    }
    if (s_notif_source == 0 || s_control_point == 0 || s_data_source == 0) {
        ESP_LOGW(TAG, "ANCS characteristics missing (ns=%u cp=%u ds=%u)",
                 s_notif_source, s_control_point, s_data_source);
        return 0;
    }
    subscribe(s_data_source, on_ds_subscribed);
    return 0;
}

static int on_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                  const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    if (error->status == 0 && service != NULL) {
        s_svc_start = service->start_handle;
        s_svc_end = service->end_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "ANCS discovery failed: status=%d", error->status);
        return 0;
    }
    if (s_svc_start == 0) {
        ESP_LOGW(TAG, "iPhone does not expose ANCS on this connection");
        return 0;
    }
    ESP_LOGI(TAG, "Found ANCS: handles %u-%u", s_svc_start, s_svc_end);
    s_chr_count = 0;
    const int rc = ble_gattc_disc_all_chrs(conn_handle, s_svc_start, s_svc_end, on_chr, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_all_chrs failed: rc=%d", rc);
    }
    return 0;
}

void ble_ancs_start(uint16_t conn_handle)
{
    ble_ancs_on_disconnect();
    s_conn = conn_handle;
    s_svc_start = 0;
    s_svc_end = 0;
    const int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &ANCS_SERVICE_UUID.u, on_svc, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_svc_by_uuid failed: rc=%d", rc);
    }
}
