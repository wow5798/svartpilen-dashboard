#include "ble_ams.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "ble_ams";

/* AMS UUIDs (little-endian byte order). */
/* 89D3502B-0F36-433A-8EF4-C502AD55F8DC */
static const ble_uuid128_t AMS_SERVICE_UUID = BLE_UUID128_INIT(
    0xDC, 0xF8, 0x55, 0xAD, 0x02, 0xC5, 0xF4, 0x8E,
    0x3A, 0x43, 0x36, 0x0F, 0x2B, 0x50, 0xD3, 0x89);
/* Entity Update 2F7CABCE-808D-411F-9A0C-BB92BA96C102 */
static const ble_uuid128_t AMS_ENTITY_UPDATE_UUID = BLE_UUID128_INIT(
    0x02, 0xC1, 0x96, 0xBA, 0x92, 0xBB, 0x0C, 0x9A,
    0x1F, 0x41, 0x8D, 0x80, 0xCE, 0xAB, 0x7C, 0x2F);

#define AMS_ENTITY_TRACK       2
#define AMS_TRACK_ATTR_TITLE   2
#define AMS_FLAG_TRUNCATED     0x01

#define TITLE_MAX              160   /* bytes, UTF-8, incl. terminator */

static uint16_t s_svc_start;
static uint16_t s_svc_end;
static uint16_t s_entity_update_handle;   /* 0 = not found */

static char s_title[TITLE_MAX];
static uint32_t s_title_seq;
static portMUX_TYPE s_title_mux = portMUX_INITIALIZER_UNLOCKED;

static void set_title(const char *text, size_t len)
{
    char tmp[TITLE_MAX];
    if (len > sizeof(tmp) - 1) {
        len = sizeof(tmp) - 1;
    }
    memcpy(tmp, text, len);
    tmp[len] = '\0';

    portENTER_CRITICAL(&s_title_mux);
    if (strcmp(tmp, s_title) != 0) {
        memcpy(s_title, tmp, len + 1);
        s_title_seq++;
    }
    portEXIT_CRITICAL(&s_title_mux);
}

uint32_t ble_ams_get_title(char *buf, size_t size)
{
    uint32_t seq;
    portENTER_CRITICAL(&s_title_mux);
    if (buf != NULL && size > 0) {
        strncpy(buf, s_title, size - 1);
        buf[size - 1] = '\0';
    }
    seq = s_title_seq;
    portEXIT_CRITICAL(&s_title_mux);
    return seq;
}

/* Cuts a UTF-8 string at len bytes without splitting a multi-byte char. */
static size_t utf8_trim(const uint8_t *s, size_t len)
{
    size_t i = len;
    while (i > 0 && (s[i - 1] & 0xC0) == 0x80) {
        i--;                         /* continuation bytes */
    }
    if (i > 0) {
        const uint8_t lead = s[i - 1];
        const size_t need = (lead & 0xE0) == 0xC0 ? 2 :
                            (lead & 0xF0) == 0xE0 ? 3 :
                            (lead & 0xF8) == 0xF0 ? 4 : 1;
        if (len - (i - 1) < need) {
            return i - 1;            /* last char incomplete: drop it */
        }
    }
    return len;
}

void ble_ams_on_notify(uint16_t attr_handle, struct os_mbuf *om)
{
    if (s_entity_update_handle == 0 || attr_handle != s_entity_update_handle ||
        om == NULL) {
        return;
    }

    uint8_t data[TITLE_MAX + 3];
    uint16_t len = 0;
    const int rc = ble_hs_mbuf_to_flat(om, data, sizeof(data), &len);
    if ((rc != 0 && rc != BLE_HS_EMSGSIZE) || len < 3) {
        return;
    }
    if (data[0] != AMS_ENTITY_TRACK || data[1] != AMS_TRACK_ATTR_TITLE) {
        return;
    }

    const bool truncated = (data[2] & AMS_FLAG_TRUNCATED) != 0 ||
                           rc == BLE_HS_EMSGSIZE;
    size_t value_len = utf8_trim(&data[3], len - 3);

    char text[TITLE_MAX];
    size_t room = sizeof(text) - 1 - (truncated ? 3 : 0);
    if (value_len > room) {
        value_len = utf8_trim(&data[3], room);
    }
    memcpy(text, &data[3], value_len);
    if (truncated) {
        memcpy(&text[value_len], "\xE2\x80\xA6", 3);   /* U+2026 ellipsis */
        value_len += 3;
    }
    set_title(text, value_len);
    ESP_LOGI(TAG, "Title (%u bytes%s): %.*s", (unsigned int)(len - 3),
             truncated ? ", truncated" : "", (int)value_len, text);
}

void ble_ams_on_disconnect(void)
{
    s_entity_update_handle = 0;
    set_title("", 0);
}

static int on_register_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                               struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    (void)attr;
    (void)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "Registered for track title updates");
    } else {
        ESP_LOGW(TAG, "Track title register failed: status=%d", error->status);
    }
    return 0;
}

static int on_cccd_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    (void)arg;
    if (error->status != 0) {
        ESP_LOGW(TAG, "Entity Update subscribe failed: status=%d", error->status);
        return 0;
    }
    /* Ask for Track / Title. iOS then notifies the current title and every
       change. */
    static const uint8_t command[] = { AMS_ENTITY_TRACK, AMS_TRACK_ATTR_TITLE };
    const int rc = ble_gattc_write_flat(conn_handle, s_entity_update_handle,
                                        command, sizeof(command),
                                        on_register_written, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Entity Update write failed: rc=%d", rc);
    }
    return 0;
}

static int on_dsc_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                             uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                             void *arg)
{
    bool *done = (bool *)arg;
    (void)chr_val_handle;

    if (error->status == 0 && dsc != NULL) {
        if (!*done && ble_uuid_cmp(&dsc->uuid.u,
                                   BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0) {
            *done = true;
            static const uint8_t enable_notify[2] = { 0x01, 0x00 };
            const int rc = ble_gattc_write_flat(conn_handle, dsc->handle,
                                                enable_notify, sizeof(enable_notify),
                                                on_cccd_written, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "CCCD write failed: rc=%d", rc);
            }
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE && !*done) {
        ESP_LOGW(TAG, "Entity Update has no CCCD");
    } else if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Descriptor discovery failed: status=%d", error->status);
    }
    return 0;
}

static int on_chr_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (error->status == 0 && chr != NULL) {
        s_entity_update_handle = chr->val_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Characteristic discovery failed: status=%d", error->status);
        return 0;
    }
    if (s_entity_update_handle == 0) {
        ESP_LOGW(TAG, "AMS has no Entity Update characteristic");
        return 0;
    }
    static bool done;
    done = false;
    const int rc = ble_gattc_disc_all_dscs(conn_handle, s_entity_update_handle,
                                           s_svc_end, on_dsc_discovered, &done);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_all_dscs failed: rc=%d", rc);
    }
    return 0;
}

static int on_svc_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                             const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    if (error->status == 0 && service != NULL) {
        s_svc_start = service->start_handle;
        s_svc_end = service->end_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "AMS discovery failed: status=%d", error->status);
        return 0;
    }
    if (s_svc_start == 0) {
        ESP_LOGW(TAG, "iPhone does not expose AMS on this connection");
        return 0;
    }
    ESP_LOGI(TAG, "Found AMS: handles %u-%u", s_svc_start, s_svc_end);
    const int rc = ble_gattc_disc_chrs_by_uuid(conn_handle, s_svc_start, s_svc_end,
                                               &AMS_ENTITY_UPDATE_UUID.u,
                                               on_chr_discovered, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_chrs_by_uuid failed: rc=%d", rc);
    }
    return 0;
}

void ble_ams_start(uint16_t conn_handle)
{
    s_svc_start = 0;
    s_svc_end = 0;
    s_entity_update_handle = 0;
    const int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &AMS_SERVICE_UUID.u,
                                              on_svc_discovered, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_svc_by_uuid failed: rc=%d", rc);
    }
}
