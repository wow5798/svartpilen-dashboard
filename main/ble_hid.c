#include "ble_hid.h"

#include <stdatomic.h>
#include <stdint.h>

#include "esp_log.h"
#include "host/ble_hs.h"

static const char *TAG = "ble_hid";

/* Consumer control: report ID 1, four 1-bit usages (Volume Up, Volume
   Down, Scan Next Track, Scan Previous Track) plus 4 bits of padding. Only
   Next / Previous Track are ever sent (from the DI0 button). */
static const uint8_t REPORT_MAP[] = {
    0x05, 0x0C,        /* Usage Page (Consumer) */
    0x09, 0x01,        /* Usage (Consumer Control) */
    0xA1, 0x01,        /* Collection (Application) */
    0x85, 0x01,        /*   Report ID (1) */
    0x15, 0x00,        /*   Logical Minimum (0) */
    0x25, 0x01,        /*   Logical Maximum (1) */
    0x75, 0x01,        /*   Report Size (1) */
    0x95, 0x04,        /*   Report Count (4) */
    0x09, 0xE9,        /*   Usage (Volume Increment)     bit 0 */
    0x09, 0xEA,        /*   Usage (Volume Decrement)     bit 1 */
    0x09, 0xB5,        /*   Usage (Scan Next Track)      bit 2 */
    0x09, 0xB6,        /*   Usage (Scan Previous Track)  bit 3 */
    0x81, 0x02,        /*   Input (Data, Variable, Absolute) */
    0x95, 0x04,        /*   Report Count (4) */
    0x81, 0x03,        /*   Input (Constant) padding */
    0xC0,              /* End Collection */
};

/* bcdHID 1.11, country 0, flags: normally connectable. */
static const uint8_t HID_INFO[] = { 0x11, 0x01, 0x00, 0x02 };

/* Report Reference: report ID 1, input report. */
static const uint8_t REPORT_REF[] = { 0x01, 0x01 };

/* Input report value (always zero: no key pressed). */
static const uint8_t INPUT_REPORT[] = { 0x00 };

/* PnP ID: vendor ID source 0x02 (USB-IF), VID 0x303A (Espressif),
   PID 0x0001, version 0x0100. Little-endian. */
static const uint8_t PNP_ID[] = { 0x02, 0x3A, 0x30, 0x01, 0x00, 0x00, 0x01 };

static const char MANUFACTURER[] = "Svartpilen Dashboard";

static const uint8_t BATTERY_LEVEL[] = { 100 };

static int access_static(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg);

/* arg of each read-only attribute: pointer to this descriptor. */
typedef struct {
    const void *data;
    uint16_t len;
} static_value_t;

static const static_value_t V_REPORT_MAP = { REPORT_MAP, sizeof(REPORT_MAP) };
static const static_value_t V_HID_INFO = { HID_INFO, sizeof(HID_INFO) };
static const static_value_t V_REPORT_REF = { REPORT_REF, sizeof(REPORT_REF) };
static const static_value_t V_INPUT_REPORT = { INPUT_REPORT, sizeof(INPUT_REPORT) };
static const static_value_t V_PNP_ID = { PNP_ID, sizeof(PNP_ID) };
static const static_value_t V_MANUFACTURER = { MANUFACTURER, sizeof(MANUFACTURER) - 1 };
static const static_value_t V_BATTERY = { BATTERY_LEVEL, sizeof(BATTERY_LEVEL) };

static uint16_t s_input_report_handle;

/* Current encrypted connection (BLE_HS_CONN_HANDLE_NONE = none) and whether
   the host enabled notifications on the input report. */
static atomic_uint s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static atomic_bool s_report_subscribed;

static int access_static(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
    case BLE_GATT_ACCESS_OP_READ_DSC: {
        const static_value_t *v = (const static_value_t *)arg;
        return os_mbuf_append(ctxt->om, v->data, v->len) == 0
               ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        /* HID Control Point (suspend / exit suspend): accepted, ignored. */
        return 0;
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

#define ENC_READ (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC)

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        /* Device Information */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0x2A50), .access_cb = access_static,
              .arg = (void *)&V_PNP_ID, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = BLE_UUID16_DECLARE(0x2A29), .access_cb = access_static,
              .arg = (void *)&V_MANUFACTURER, .flags = BLE_GATT_CHR_F_READ },
            { 0 },
        },
    },
    {
        /* Battery (fixed 100 %; the dashboard runs on vehicle power) */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180F),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0x2A19), .access_cb = access_static,
              .arg = (void *)&V_BATTERY, .flags = BLE_GATT_CHR_F_READ },
            { 0 },
        },
    },
    {
        /* Human Interface Device */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x1812),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0x2A4A), .access_cb = access_static,
              .arg = (void *)&V_HID_INFO, .flags = ENC_READ },
            { .uuid = BLE_UUID16_DECLARE(0x2A4B), .access_cb = access_static,
              .arg = (void *)&V_REPORT_MAP, .flags = ENC_READ },
            { .uuid = BLE_UUID16_DECLARE(0x2A4C), .access_cb = access_static,
              .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC },
            {
                /* Input report: notify-capable (CCCD added by NimBLE). */
                .uuid = BLE_UUID16_DECLARE(0x2A4D), .access_cb = access_static,
                .arg = (void *)&V_INPUT_REPORT,
                .flags = ENC_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_input_report_handle,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    { .uuid = BLE_UUID16_DECLARE(0x2908), .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                      .access_cb = access_static, .arg = (void *)&V_REPORT_REF },
                    { 0 },
                },
            },
            { 0 },
        },
    },
    { 0 },
};

int ble_hid_register(void)
{
    int rc = ble_gatts_count_cfg(SERVICES);
    if (rc != 0) {
        return rc;
    }
    return ble_gatts_add_svcs(SERVICES);
}

void ble_hid_on_encrypted(uint16_t conn_handle)
{
    atomic_store(&s_conn_handle, conn_handle);
}

void ble_hid_on_disconnect(void)
{
    atomic_store(&s_conn_handle, BLE_HS_CONN_HANDLE_NONE);
    atomic_store(&s_report_subscribed, false);
}

void ble_hid_on_subscribe(uint16_t attr_handle, bool notify)
{
    if (attr_handle == s_input_report_handle) {
        atomic_store(&s_report_subscribed, notify);
        ESP_LOGI(TAG, "Input report notifications %s", notify ? "on" : "off");
    }
}

static int send_report(uint16_t conn, uint8_t bits)
{
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&bits, sizeof(bits));
    if (om == NULL) {
        return BLE_HS_ENOMEM;
    }
    return ble_gatts_notify_custom(conn, s_input_report_handle, om);
}

bool ble_hid_press_media_key(ble_hid_media_key_t key)
{
    const uint8_t bit = (key == BLE_HID_KEY_PREV_TRACK) ? 0x08 : 0x04;
    const char *name = (key == BLE_HID_KEY_PREV_TRACK) ? "Previous track" : "Next track";

    const uint16_t conn = (uint16_t)atomic_load(&s_conn_handle);
    if (conn == BLE_HS_CONN_HANDLE_NONE || !atomic_load(&s_report_subscribed)) {
        ESP_LOGW(TAG, "%s not sent: iPhone not connected as HID host", name);
        return false;
    }
    /* Press, then release. */
    int rc = send_report(conn, bit);
    if (rc == 0) {
        rc = send_report(conn, 0x00);
    }
    if (rc != 0) {
        ESP_LOGW(TAG, "%s notify failed: rc=%d", name, rc);
        return false;
    }
    ESP_LOGI(TAG, "%s sent", name);
    return true;
}
