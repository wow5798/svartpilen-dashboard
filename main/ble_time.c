#include "ble_time.h"
#include "ble_ams.h"
#include "ble_ancs.h"
#include "ble_gopro.h"
#include "ble_hid.h"
#include "ble_shot.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_random.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_time";

#define BLE_DEVICE_NAME      "SVARTPILEN-701"
#define CTS_SERVICE_UUID     0x1805
#define CTS_CURRENT_TIME     0x2A2B
#define CTS_CURRENT_TIME_LEN 10

/* The dashboard is a HID accessory (see ble_hid.c): iOS lists it in
   Settings > Bluetooth and reconnects to it automatically once bonded. */
#define HID_SERVICE_UUID     0x1812
#define APPEARANCE_GENERIC_HID 0x03C0

void ble_store_config_init(void);

static uint8_t s_own_addr_type;
static atomic_bool s_synced;
static uint16_t s_cts_start_handle;
static uint16_t s_cts_end_handle;
static uint16_t s_time_val_handle;   /* 0x2A2B value handle, 0 = none */
static uint8_t s_time_properties;

static bool s_adv_fast;

/* Passkey shown on the screen during pairing, -1 = none. */
static atomic_int s_passkey = -1;

int ble_time_pairing_passkey(void)
{
    return atomic_load(&s_passkey);
}

/* GATT database version: bump when services are added or changed. iOS
   caches a bonded accessory's services; on a new version the dashboard
   sends Service Changed once so the iPhone discovers them again. */
#define GATT_DB_VERSION      2         /* 2: screenshot transfer (ble_shot.c) */
#define GATT_NVS_NAMESPACE   "ble_app"
#define GATT_NVS_KEY         "gatt_v"
static bool s_gatt_changed_pending;

/* Value handle of Service Changed (0x1801 / 0x2A05), 0 = none. */
static uint16_t service_changed_handle(void)
{
    uint16_t handle = 0;
    ble_gatts_find_chr(BLE_UUID16_DECLARE(0x1801), BLE_UUID16_DECLARE(0x2A05), NULL,
                       &handle);
    return handle;
}

static uint8_t stored_gatt_version(void)
{
    uint8_t version = 0;
    nvs_handle_t handle;
    if (nvs_open(GATT_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        nvs_get_u8(handle, GATT_NVS_KEY, &version);
        nvs_close(handle);
    }
    return version;
}

static void store_gatt_version(void)
{
    nvs_handle_t handle;
    if (nvs_open(GATT_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u8(handle, GATT_NVS_KEY, GATT_DB_VERSION);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static void start_advertising(void);
static void start_advertising_mode(bool fast);
static void start_connected_advertising(void);
static int gap_event(struct ble_gap_event *event, void *arg);

bool ble_time_is_synced(void)
{
    return atomic_load(&s_synced);
}

/* Parses Current Time (0x2A2B) and sets the system clock.
   Layout: year (uint16 LE), month, day, hours, minutes, seconds,
   day of week, fractions256, adjust reason. */
static void apply_current_time(const uint8_t *v, uint16_t len)
{
    if (len < CTS_CURRENT_TIME_LEN) {
        ESP_LOGW(TAG, "Current Time too short: %u bytes", (unsigned int)len);
        return;
    }

    const int year = v[0] | (v[1] << 8);
    const int month = v[2];
    const int day = v[3];
    const int hour = v[4];
    const int minute = v[5];
    const int second = v[6];
    const int fractions256 = v[8];

    if (year < 2020 || year > 2099 || month < 1 || month > 12 ||
        day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59) {
        ESP_LOGW(TAG, "Current Time out of range: %04d-%02d-%02d %02d:%02d:%02d",
                 year, month, day, hour, minute, second);
        return;
    }

    struct tm tm = {
        .tm_year = year - 1900,
        .tm_mon = month - 1,
        .tm_mday = day,
        .tm_hour = hour,
        .tm_min = minute,
        .tm_sec = second,
        .tm_isdst = 0,
    };
    /* TZ is UTC0, so mktime() does no offset: the iPhone's local time is
       stored unchanged. */
    const time_t t = mktime(&tm);
    if (t == (time_t)-1) {
        ESP_LOGW(TAG, "mktime failed");
        return;
    }

    const struct timeval tv = {
        .tv_sec = t,
        .tv_usec = (suseconds_t)((fractions256 * 1000000L) / 256),
    };
    settimeofday(&tv, NULL);
    atomic_store(&s_synced, true);

    ESP_LOGI(TAG, "Clock set from iPhone CTS: %04d-%02d-%02d %02d:%02d:%02d"
             " (adjust_reason=0x%02X)",
             year, month, day, hour, minute, second, v[9]);
}

/* Copies a Current Time value out of an mbuf and applies it. */
static void apply_current_time_mbuf(struct os_mbuf *om, const char *source)
{
    uint8_t value[16];
    uint16_t len = 0;
    /* EMSGSIZE only means the value was longer than the buffer; the first
       16 bytes are still copied, which covers the 10-byte layout. */
    const int rc = ble_hs_mbuf_to_flat(om, value, sizeof(value), &len);
    if (rc != 0 && rc != BLE_HS_EMSGSIZE) {
        ESP_LOGW(TAG, "%s 0x2A2B: could not copy value: rc=%d", source, rc);
        return;
    }
    ESP_LOGI(TAG, "%s 0x2A2B:", source);
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, value, len, ESP_LOG_INFO);
    apply_current_time(value, len);
}

static int on_cccd_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    (void)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "Subscribed to 0x2A2B notifications");
    } else {
        ESP_LOGW(TAG, "Subscribe to 0x2A2B failed: status=%d", error->status);
    }
    /* CTS chain done: next, the track title from AMS. */
    ble_ams_start(conn_handle);
    return 0;
}

/* Finds the CCCD (0x2902) of 0x2A2B and enables notifications. A subscribed
   client keeps the link in use, so iOS does not drop it as idle, and iOS
   sends the new time when its clock changes. */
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
    if (error->status == BLE_HS_EDONE) {
        if (!*done) {
            ESP_LOGW(TAG, "0x2A2B has no CCCD; cannot subscribe");
        }
    } else {
        ESP_LOGW(TAG, "Descriptor discovery failed: status=%d", error->status);
    }
    return 0;
}

static int on_time_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                        struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;

    if (error->status != 0 || attr == NULL) {
        ESP_LOGW(TAG, "Read 0x2A2B failed: status=%d", error->status);
        return 0;
    }
    apply_current_time_mbuf(attr->om, "Read");

    /* Then subscribe (one GATT procedure at a time). */
    if ((s_time_properties & BLE_GATT_CHR_PROP_NOTIFY) == 0) {
        ESP_LOGW(TAG, "0x2A2B does not support notify; cannot subscribe");
        return 0;
    }
    static bool done;
    done = false;
    const int rc = ble_gattc_disc_all_dscs(conn_handle, s_time_val_handle,
                                           s_cts_end_handle, on_dsc_discovered, &done);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_all_dscs failed: rc=%d", rc);
    }
    return 0;
}

static int on_chr_discovered(uint16_t conn_handle,
                             const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *arg)
{
    bool *found = (bool *)arg;

    if (error->status == 0 && chr != NULL) {
        *found = true;
        s_time_val_handle = chr->val_handle;
        s_time_properties = chr->properties;
        ESP_LOGI(TAG, "Found 0x2A2B: val_handle=%u properties=0x%02X",
                 chr->val_handle, chr->properties);
        return 0;
    }

    if (error->status == BLE_HS_EDONE) {
        if (!*found) {
            ESP_LOGW(TAG, "CTS has no 0x2A2B characteristic");
            return 0;
        }
        /* Read once now, then subscribe from the read callback. */
        const int rc = ble_gattc_read(conn_handle, s_time_val_handle,
                                      on_time_read, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_gattc_read failed: rc=%d", rc);
        }
    } else {
        ESP_LOGW(TAG, "Characteristic discovery failed: status=%d", error->status);
    }
    return 0;
}

static int on_svc_discovered(uint16_t conn_handle,
                             const struct ble_gatt_error *error,
                             const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;

    if (error->status == 0 && service != NULL) {
        s_cts_start_handle = service->start_handle;
        s_cts_end_handle = service->end_handle;
        ESP_LOGI(TAG, "Found CTS 0x1805: handles %u-%u",
                 s_cts_start_handle, s_cts_end_handle);
        return 0;
    }

    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "Service discovery failed: status=%d", error->status);
        return 0;
    }

    if (s_cts_start_handle == 0) {
        ESP_LOGW(TAG, "iPhone does not expose CTS 0x1805 on this connection");
        ble_ams_start(conn_handle);
        return 0;
    }

    static bool found;
    found = false;
    const int rc = ble_gattc_disc_chrs_by_uuid(conn_handle, s_cts_start_handle,
                                               s_cts_end_handle,
                                               BLE_UUID16_DECLARE(CTS_CURRENT_TIME),
                                               on_chr_discovered, &found);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_chrs_by_uuid failed: rc=%d", rc);
    }
    return 0;
}

static void start_cts_discovery(uint16_t conn_handle)
{
    s_cts_start_handle = 0;
    s_cts_end_handle = 0;
    s_time_val_handle = 0;
    s_time_properties = 0;
    const int rc = ble_gattc_disc_svc_by_uuid(conn_handle,
                                              BLE_UUID16_DECLARE(CTS_SERVICE_UUID),
                                              on_svc_discovered, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_svc_by_uuid failed: rc=%d", rc);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "Connect failed: status=%d", event->connect.status);
            start_advertising();
            return 0;
        }
        ESP_LOGI(TAG, "Connected: conn_handle=%u", event->connect.conn_handle);
        /* Keep being visible (not connectable) so a Web Bluetooth page on
           the connected iPhone can find us (ble_shot.c). */
        start_connected_advertising();
        /* CTS on iOS needs an encrypted link. This pairs on first connect
           and re-encrypts with the stored bond afterwards. */
        {
            const int rc = ble_gap_security_initiate(event->connect.conn_handle);
            if (rc != 0 && rc != BLE_HS_EALREADY) {
                ESP_LOGW(TAG, "Security initiate failed: rc=%d", rc);
            }
        }
        return 0;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            /* The iPhone asks for the code shown on the dashboard. */
            struct ble_sm_io io = {
                .action = BLE_SM_IOACT_DISP,
                .passkey = esp_random() % 1000000,
            };
            atomic_store(&s_passkey, (int)io.passkey);
            ESP_LOGI(TAG, "Pairing: passkey shown on the screen");
            const int rc = ble_sm_inject_io(event->passkey.conn_handle, &io);
            if (rc != 0) {
                ESP_LOGW(TAG, "Passkey inject failed: rc=%d", rc);
            }
        } else {
            ESP_LOGW(TAG, "Unsupported pairing action %d", event->passkey.params.action);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status != 0) {
            atomic_store(&s_passkey, -1);
            const int status = event->enc_change.status;
            const bool have_desc =
                ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0;

            /* On reconnect the iPhone usually encrypts with the stored key
               itself, while our own security request from CONNECT is still
               pending; that request later times out (status 13). The link
               is already encrypted then: nothing to do. */
            if (have_desc && desc.sec_state.encrypted) {
                ESP_LOGI(TAG, "Ignoring security failure %d: link already encrypted",
                         status);
                return 0;
            }

            ESP_LOGW(TAG, "Encryption failed: status=%d", status);
            /* Only a missing key means the iPhone forgot the bond: delete
               ours so the next connection pairs again. Keep it otherwise. */
            if (have_desc && status == BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING)) {
                ESP_LOGW(TAG, "Peer has no key for us; deleting stored bond");
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            ble_gap_terminate(event->enc_change.conn_handle,
                              BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        atomic_store(&s_passkey, -1);
        /* Only a passkey-authenticated bond may use the dashboard: an
           old Just Works bond, or anyone pairing without seeing the code,
           is dropped (the iPhone then has to pair again with the code). */
        if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 &&
            !desc.sec_state.authenticated) {
            ESP_LOGW(TAG, "Link not authenticated (no passkey): dropping the bond");
            ble_store_util_delete_peer(&desc.peer_id_addr);
            ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }
        ESP_LOGI(TAG, "Link encrypted; discovering CTS");
        if (stored_gatt_version() != GATT_DB_VERSION) {
            /* Saved once the iPhone confirms (NOTIFY_TX below). */
            ESP_LOGI(TAG, "GATT database changed: sending Service Changed");
            s_gatt_changed_pending = true;
            ble_svc_gatt_changed(0x0001, 0xFFFF);
        }
        ble_hid_on_encrypted(event->enc_change.conn_handle);
        start_cts_discovery(event->enc_change.conn_handle);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
        /* iOS sends Current Time when its clock changes. */
        if (s_time_val_handle != 0 &&
            event->notify_rx.attr_handle == s_time_val_handle &&
            event->notify_rx.om != NULL) {
            apply_current_time_mbuf(event->notify_rx.om, "Notify");
        }
        ble_ams_on_notify(event->notify_rx.attr_handle, event->notify_rx.om);
        ble_ancs_on_notify(event->notify_rx.conn_handle, event->notify_rx.attr_handle,
                           event->notify_rx.om);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_TX:
        if (s_gatt_changed_pending && event->notify_tx.indication &&
            event->notify_tx.attr_handle == service_changed_handle()) {
            if (event->notify_tx.status == BLE_HS_EDONE) {
                s_gatt_changed_pending = false;
                store_gatt_version();
                ESP_LOGI(TAG, "Service Changed confirmed by the iPhone");
            } else if (event->notify_tx.status != 0) {
                ESP_LOGW(TAG, "Service Changed not confirmed: status=%d",
                         event->notify_tx.status);
            }
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ble_hid_on_subscribe(event->subscribe.attr_handle,
                             event->subscribe.cur_notify);
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        atomic_store(&s_passkey, -1);
        s_time_val_handle = 0;
        ble_hid_on_disconnect();
        ble_ams_on_disconnect();
        ble_ancs_on_disconnect();
        ESP_LOGI(TAG, "Disconnected: reason=0x%03X; system clock keeps running",
                 event->disconnect.reason);
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        /* The 30 s fast phase ended without a connection: continue slow. */
        if (event->adv_complete.reason == BLE_HS_ETIMEOUT && s_adv_fast) {
            start_advertising_mode(false);
        }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        /* The iPhone re-pairs while we still hold an old bond: drop the old
           bond and accept the new pairing. */
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    default:
        return 0;
    }
}

/* Advertising timing from Apple's Accessory Design Guidelines: 20 ms for
   the first 30 s after boot or disconnect, then 152.5 ms. Units: 0.625 ms. */
#define ADV_FAST_ITVL        32      /* 20 ms */
#define ADV_FAST_DURATION_MS 30000
#define ADV_SLOW_ITVL        244     /* 152.5 ms */

static void start_advertising_mode(bool fast)
{
    ble_gap_adv_stop();   /* the connected-mode advertising, if running */

    /* Advertising data: flags, HID service UUID, HID appearance and CTS
       service solicitation. */
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    static const ble_uuid16_t adv_uuids16[] = { BLE_UUID16_INIT(HID_SERVICE_UUID) };
    fields.uuids16 = adv_uuids16;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    static const ble_uuid16_t sol_uuids16[] = { BLE_UUID16_INIT(CTS_SERVICE_UUID) };
    fields.sol_uuids16 = sol_uuids16;
    fields.sol_num_uuids16 = 1;
    fields.appearance = APPEARANCE_GENERIC_HID;
    fields.appearance_is_present = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: rc=%d", rc);
        return;
    }

    /* Device name in the scan response. */
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    const char *name = ble_svc_gap_device_name();
    rsp.name = (const uint8_t *)name;
    rsp.name_len = (uint8_t)strlen(name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_rsp_set_fields failed: rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = fast ? ADV_FAST_ITVL : ADV_SLOW_ITVL;
    params.itvl_max = params.itvl_min;

    rc = ble_gap_adv_start(s_own_addr_type, NULL,
                           fast ? ADV_FAST_DURATION_MS : BLE_HS_FOREVER,
                           &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: rc=%d", rc);
        return;
    }
    s_adv_fast = fast;
    ESP_LOGI(TAG, "Advertising as \"%s\" (%s)", name, fast ? "fast 20 ms" : "152.5 ms");
}

/* While connected: non-connectable advertising with the name, every
   300 ms, so the iPhone's Bluefy browser lists the dashboard (Web
   Bluetooth then uses the existing link). */
#define ADV_CONNECTED_ITVL 480   /* 300 ms */

static void start_connected_advertising(void)
{
    ble_gap_adv_stop();
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    const char *name = ble_svc_gap_device_name();
    fields.name = (const uint8_t *)name;
    fields.name_len = (uint8_t)strlen(name);
    fields.name_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) {
        struct ble_hs_adv_fields rsp;
        memset(&rsp, 0, sizeof(rsp));
        ble_gap_adv_rsp_set_fields(&rsp);
        struct ble_gap_adv_params params;
        memset(&params, 0, sizeof(params));
        params.conn_mode = BLE_GAP_CONN_MODE_NON;
        params.disc_mode = BLE_GAP_DISC_MODE_GEN;
        params.itvl_min = ADV_CONNECTED_ITVL;
        params.itvl_max = ADV_CONNECTED_ITVL;
        rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params,
                               gap_event, NULL);
    }
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Connected-mode advertising failed: rc=%d", rc);
        return;
    }
    s_adv_fast = false;
    ESP_LOGI(TAG, "Advertising while connected (non-connectable, 300 ms)");
}

/* After boot or disconnect: fast first, then slow (see ADV_COMPLETE). */
static void start_advertising(void)
{
    start_advertising_mode(true);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: rc=%d", rc);
        return;
    }
    int bonds = 0;
    if (ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &bonds) == 0) {
        ESP_LOGI(TAG, "Stored bonds: %d%s", bonds,
                 bonds == 0 ? " (pair from iOS Settings > Bluetooth)" : "");
    }
    start_advertising();
    ble_gopro_on_sync(s_own_addr_type);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset: reason=%d", reason);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_time_start(void)
{
    /* Display uses localtime_r(); keep it equal to the stored iPhone time. */
    setenv("TZ", "UTC0", 1);
    tzset();

    /* NVS holds PHY calibration and the BLE bond. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    /* Passkey pairing with bonding: the dashboard displays a 6-digit code
       that is typed on the iPhone (LE Secure Connections, MITM protected).
       ID keys are exchanged so the iPhone's private address is recognised
       on reconnect. */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_svc_gap_device_name_set failed: rc=%d", rc);
    }
    ble_svc_gap_device_appearance_set(APPEARANCE_GENERIC_HID);

    /* HID server: makes iOS reconnect automatically. Never sends input. */
    rc = ble_hid_register();
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hid_register failed: rc=%d", rc);
        return ESP_FAIL;
    }
    /* Screenshot transfer for the Bluefy page (read only). */
    rc = ble_shot_register();
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_shot_register failed: rc=%d", rc);
    }

    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}
