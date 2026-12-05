#include <string.h>

#include "ble_status.h"
#include "app_protocol.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "node_role.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define STATUS_UUID(suffix) \
    BLE_UUID128_INIT(suffix, 0x36, 0xc5, 0x4d, 0x04, 0x8d, 0x19, 0xbd, \
                     0x6a, 0x46, 0x34, 0x81, 0xe0, 0xd9, 0x5f, 0xa9)

static const char *const TAG = "ble_status";
/* Legacy advertising allows 26 bytes for the name alongside flags. */
static char device_name[27];
static const ble_uuid128_t service_uuid = STATUS_UUID(0x10);
static const ble_uuid128_t status_uuid = STATUS_UUID(0x11);
static uint8_t own_addr_type;
static portMUX_TYPE snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static char snapshot[384];
/* NimBLE serializes reads on the one allowed connection. Keep this value
 * stable across all read-blob requests until a new read starts at offset 0. */
static char read_snapshot[sizeof(snapshot)];
static bool started;

void ble_status_refresh(void)
{
    if (!started) {
        return;
    }

    const struct {
        const char *source;
        const char *field;
    } fields[] = {
        { "role", "role" },
        { "level", "level" },
        { "ap_enabled", "apEnabled" },
        { "parent_connected", "parentConnected" },
        { "associated_children", "associatedChildren" },
    };
    cJSON *status = app_status_payload();
    cJSON *envelope = cJSON_CreateObject();
    cJSON *params = NULL;
    char json[sizeof(snapshot) + 5]; /* cJSON_PrintPreallocated requires 5 extra bytes. */

    if (status && envelope && cJSON_AddNumberToObject(envelope, "v", 1) &&
        cJSON_AddStringToObject(envelope, "service", "Mesh_Node") &&
        cJSON_AddStringToObject(envelope, "method", "Ntf_LocalStatus") &&
        cJSON_AddStringToObject(envelope, "nodeId", node_role_id())) {
        params = cJSON_AddObjectToObject(envelope, "params");
    }
    if (params) {
        bool complete = true;
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
            const cJSON *source = cJSON_GetObjectItemCaseSensitive(status, fields[i].source);
            if (!source) {
                continue;
            }
            cJSON *item = cJSON_Duplicate(source, false);
            if (!item || !cJSON_AddItemToObject(params, fields[i].field, item)) {
                cJSON_Delete(item);
                complete = false;
                break;
            }
        }
        if (complete && cJSON_PrintPreallocated(envelope, json, sizeof(json), false)) {
            size_t len = strlen(json);
            if (len < sizeof(snapshot)) {
                taskENTER_CRITICAL(&snapshot_lock);
                memcpy(snapshot, json, len + 1);
                taskEXIT_CRITICAL(&snapshot_lock);
            }
        }
    }
    cJSON_Delete(envelope);
    cJSON_Delete(status);
}

static int read_status(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    if (ctxt->offset == 0) {
        taskENTER_CRITICAL(&snapshot_lock);
        memcpy(read_snapshot, snapshot, sizeof(read_snapshot));
        taskEXIT_CRITICAL(&snapshot_lock);
    }
    size_t len = strlen(read_snapshot);
    if (len == 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (ctxt->offset > len) {
        return BLE_ATT_ERR_INVALID_OFFSET;
    }
    /* NimBLE applies the requested offset to the value returned here. */
    return os_mbuf_append(ctxt->om, read_snapshot, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def status_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &status_uuid.u, .access_cb = read_status, .flags = BLE_GATT_CHR_F_READ },
            { 0 },
        },
    },
    { 0 },
};

static void start_advertising(void);

static int gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_DISCONNECT ||
        (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status != 0)) {
        read_snapshot[0] = '\0';
        start_advertising();
    }
    return 0;
}

static void start_advertising(void)
{
    const struct ble_hs_adv_fields adv = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)device_name,
        .name_len = strlen(device_name),
        .name_is_complete = 1,
    };
    const struct ble_hs_adv_fields scan_response = {
        .uuids128 = &service_uuid,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = 800,  /* 500 ms in 0.625 ms units. */
        .itvl_max = 1280, /* 800 ms. */
    };
    int rc = ble_gap_adv_set_fields(&adv);
    if (rc == 0) {
        rc = ble_gap_adv_rsp_set_fields(&scan_response);
    }
    if (rc == 0) {
        rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "Advertising failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "Advertising as %s", device_name);
    }
}

static void on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        start_advertising();
    } else {
        ESP_LOGE(TAG, "Could not select BLE address: %d", rc);
    }
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_status_start(void)
{
    /* The mesh startup already initialized NVS. */
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NimBLE startup failed: %s", esp_err_to_name(err));
        return;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    node_role_radio_name(node_role_id(), device_name, sizeof(device_name));
    int rc = ble_svc_gap_device_name_set(device_name);
    if (rc == 0) {
        rc = ble_gatts_count_cfg(status_services);
    }
    if (rc == 0) {
        rc = ble_gatts_add_svcs(status_services);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT setup failed: %d", rc);
        nimble_port_deinit();
        return;
    }
    started = true;
    ble_status_refresh();
    ble_hs_cfg.sync_cb = on_sync;
    nimble_port_freertos_init(host_task);
}
