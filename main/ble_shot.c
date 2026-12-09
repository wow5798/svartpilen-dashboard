#include "ble_shot.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "sd_card.h"

static const char *TAG = "ble_shot";

/* 5a1e000x-7b3c-4c8e-9d2f-6a1b2c3d4e5f (little-endian byte order). */
#define SHOT_UUID(x) BLE_UUID128_INIT(0x5f, 0x4e, 0x3d, 0x2c, 0x1b, 0x6a, 0x2f, 0x9d, \
                                      0x8e, 0x4c, 0x3c, 0x7b, (x), 0x00, 0x1e, 0x5a)
static const ble_uuid128_t SVC_UUID = SHOT_UUID(0x01);
static const ble_uuid128_t LIST_UUID = SHOT_UUID(0x02);
static const ble_uuid128_t CTRL_UUID = SHOT_UUID(0x03);
static const ble_uuid128_t DATA_UUID = SHOT_UUID(0x04);

#define OFFSET_START 0xFFFFFFFFu
#define OFFSET_ERROR 0xFFFFFFFEu
#define OFFSET_DELETED 0xFFFFFFFDu

#define TASK_STACK    4096
#define TASK_PRIORITY 2

typedef struct {
    uint16_t conn_handle;
    bool del;            /* DEL instead of GET */
    char name[16];
} request_t;

static uint16_t s_data_handle;
static QueueHandle_t s_requests;

static int access_list(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    char list[500];
    sd_card_shot_list(list, sizeof(list));
    if (!sd_card_mounted()) {
        snprintf(list, sizeof(list), "NO SD CARD\n");
    }
    /* Long reads come back with an offset; the host slices the value. */
    return os_mbuf_append(ctxt->om, list, strlen(list)) == 0 ? 0
                                                             : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int access_ctrl(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    char text[32] = "";
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, text, sizeof(text) - 1, &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    text[len] = '\0';
    request_t req = {.conn_handle = conn_handle};
    if (sscanf(text, "GET %15s", req.name) == 1) {
        req.del = false;
    } else if (sscanf(text, "DEL %15s", req.name) == 1) {
        req.del = true;
    } else {
        return BLE_ATT_ERR_UNLIKELY;
    }
    /* Only one transfer at a time; a second request waits. */
    xQueueSend(s_requests, &req, 0);
    return 0;
}

static int access_data(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return BLE_ATT_ERR_READ_NOT_PERMITTED;   /* notify only */
}

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &LIST_UUID.u,
                .access_cb = access_list,
                /* Only the paired iPhone (passkey-authenticated link). */
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_READ_AUTHEN,
            },
            {
                .uuid = &CTRL_UUID.u,
                .access_cb = access_ctrl,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &DATA_UUID.u,
                .access_cb = access_data,
                .val_handle = &s_data_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {0},
};

/* One notification; waits while the host is out of buffers. */
static bool notify(uint16_t conn, uint32_t offset, const uint8_t *data, size_t len)
{
    for (int tries = 0; tries < 500; tries++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(&offset, sizeof(offset));
        if (om != NULL && (len == 0 || os_mbuf_append(om, data, len) == 0)) {
            const int rc = ble_gatts_notify_custom(conn, s_data_handle, om);
            if (rc == 0) {
                return true;
            }
            if (rc != BLE_HS_ENOMEM) {
                ESP_LOGW(TAG, "notify failed: rc=%d", rc);
                return false;
            }
        } else if (om != NULL) {
            os_mbuf_free_chain(om);
        }
        vTaskDelay(pdMS_TO_TICKS(10));   /* buffers drain as packets go out */
    }
    return false;
}

static void transfer_task(void *arg)
{
    (void)arg;
    request_t req;
    for (;;) {
        xQueueReceive(s_requests, &req, portMAX_DELAY);
        if (req.del) {
            const esp_err_t err = sd_card_delete_shot(req.name);
            notify(req.conn_handle, err == ESP_OK ? OFFSET_DELETED : OFFSET_ERROR, NULL, 0);
            continue;
        }
        uint8_t *data = NULL;
        size_t len = 0;
        const esp_err_t err = sd_card_read_shot(req.name, &data, &len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s: %s", req.name, esp_err_to_name(err));
            notify(req.conn_handle, OFFSET_ERROR, NULL, 0);
            continue;
        }
        /* ATT payload = MTU - 3, minus the 4-byte offset. */
        const uint16_t mtu = ble_att_mtu(req.conn_handle);
        const size_t chunk = mtu > 3 + 4 + 20 ? (size_t)mtu - 3 - 4 : 20;
        const uint32_t size = (uint32_t)len;
        const int64_t start_us = esp_timer_get_time();
        bool ok = notify(req.conn_handle, OFFSET_START, (const uint8_t *)&size, sizeof(size));
        for (size_t off = 0; ok && off < len; off += chunk) {
            const size_t n = len - off < chunk ? len - off : chunk;
            ok = notify(req.conn_handle, (uint32_t)off, data + off, n);
        }
        heap_caps_free(data);
        const int64_t ms = (esp_timer_get_time() - start_us) / 1000;
        ESP_LOGI(TAG, "%s: %u bytes %s in %lld ms (MTU %u)", req.name, (unsigned int)len,
                 ok ? "sent" : "aborted", (long long)ms, mtu);
    }
}

int ble_shot_register(void)
{
    s_requests = xQueueCreate(2, sizeof(request_t));
    if (s_requests == NULL ||
        xTaskCreate(transfer_task, "ble_shot", TASK_STACK, NULL, TASK_PRIORITY, NULL) != pdPASS) {
        return BLE_HS_ENOMEM;
    }
    int rc = ble_gatts_count_cfg(SERVICES);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(SERVICES);
    }
    return rc;
}
