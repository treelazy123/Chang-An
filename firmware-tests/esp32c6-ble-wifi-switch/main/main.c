#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "failover.h"

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define TEST_UUID(suffix) \
    BLE_UUID128_INIT(suffix, 0xfa, 0x55, 0xc8, 0x74, 0x3d, 0x02, 0xbd, \
                     0x5b, 0x4f, 0x2e, 0xce, 0x48, 0x71, 0x74, 0x0c)
#define AP_STOPPED BIT0
#define HTTP_SERVED BIT1
#define SWITCH_TIMEOUT_MS 35000

enum phase { WAIT_BLE, BLE_ONLY, SWITCH_REQUESTED, WAIT_WIFI, WIFI_ACTIVE, COEXIST, SWITCH_ARMED };
enum event_type { BLE_CONNECTED, BLE_DISCONNECTED, SWITCH_NOW, RELEASE_BLE };
struct event {
    enum event_type type;
    uint16_t handle;
};

static const char *const TAG = "switch_test";
static const char ble_name[] = "C6-Switch-Test";
static const ble_uuid128_t service_uuid = TEST_UUID(0x00);
static const ble_uuid128_t status_uuid = TEST_UUID(0x01);
static const ble_uuid128_t switch_uuid = TEST_UUID(0x02);
#if CONFIG_SWITCH_TEST_COEXIST
static const ble_uuid128_t stream_uuid = TEST_UUID(0x03);
static uint16_t stream_handle;
#endif
static QueueHandle_t events;
static EventGroupHandle_t signals;
static atomic_int phase;
static uint32_t boot_id;
static uint8_t address_type;
static bool wifi_running;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void mark(const char *event)
{
    ESP_LOGI(TAG, "t_ms=%" PRId64 " %s", now_ms(), event);
}

static int format_status(char *buffer, size_t capacity)
{
    return snprintf(buffer, capacity, "{\"boot\":%" PRIu32 ",\"seq\":%" PRId64 ",\"phase\":%d}",
                    boot_id, now_ms() / 250, atomic_load(&phase));
}

static int access_status(uint16_t handle, uint16_t attribute, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    /* A subsequent Read Blob must see the same payload as the initial read. */
    static char payload[96];
    if (ctxt->offset == 0) {
        format_status(payload, sizeof(payload));
    }
    size_t length = strlen(payload);
    if (ctxt->offset > length) {
        return BLE_ATT_ERR_INVALID_OFFSET;
    }
    return os_mbuf_append(ctxt->om, payload, length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int request_switch(uint16_t handle, uint16_t attribute, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    uint8_t value;
    if (OS_MBUF_PKTLEN(ctxt->om) != 1 || os_mbuf_copydata(ctxt->om, 0, 1, &value) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (value == 'D' && atomic_load(&phase) == COEXIST) {
        struct event event = { .type = RELEASE_BLE, .handle = handle };
        return xQueueSend(events, &event, 0) == pdPASS ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (value == 'X' && atomic_load(&phase) == COEXIST) {
        return ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM) == 0 ? 0 : BLE_ATT_ERR_UNLIKELY;
    }
    if (value == 'W') {
        int ready = BLE_ONLY;
        if (!atomic_compare_exchange_strong(&phase, &ready, SWITCH_ARMED)) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        mark("SWITCH_REQUEST_ACCEPTED");
        return 0;
    }
    if (value != 'G') {
        return BLE_ATT_ERR_UNLIKELY;
    }
    // The client sends G only after it has received the ATT write response for W.
    int ready = SWITCH_ARMED;
    if (!atomic_compare_exchange_strong(&phase, &ready, SWITCH_REQUESTED)) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    struct event event = { .type = SWITCH_NOW, .handle = handle };
    if (xQueueSend(events, &event, 0) != pdPASS) {
        atomic_store(&phase, SWITCH_ARMED);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &status_uuid.u, .access_cb = access_status, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = &switch_uuid.u, .access_cb = request_switch,
              .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
#if CONFIG_SWITCH_TEST_COEXIST
            { .uuid = &stream_uuid.u, .access_cb = access_status,
              .val_handle = &stream_handle, .flags = BLE_GATT_CHR_F_NOTIFY },
#endif
            { 0 },
        },
    },
    { 0 },
};

static void advertise(void);

static int gap_event(struct ble_gap_event *gap, void *arg)
{
    struct event event;
    if (gap->type == BLE_GAP_EVENT_CONNECT) {
        if (gap->connect.status != 0) {
            advertise();
            return 0;
        }
        event = (struct event){ BLE_CONNECTED, gap->connect.conn_handle };
    } else if (gap->type == BLE_GAP_EVENT_DISCONNECT) {
        failover_disconnect(gap->disconnect.conn.conn_handle);
        event = (struct event){ BLE_DISCONNECTED, gap->disconnect.conn.conn_handle };
    } else if (gap->type == BLE_GAP_EVENT_SUBSCRIBE) {
        failover_subscribe(gap->subscribe.conn_handle, gap->subscribe.attr_handle, gap->subscribe.cur_notify);
        return 0;
    } else {
        return 0;
    }
    if (xQueueSend(events, &event, 0) != pdPASS) {
        ESP_LOGE(TAG, "BLE event queue full");
    }
    return 0;
}

static void advertise(void)
{
    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)ble_name,
        .name_len = sizeof(ble_name) - 1,
        .name_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) {
        rc = ble_gap_adv_start(address_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "Advertising error %d", rc);
    } else {
        mark("BLE_ADVERTISING");
    }
}

static void ble_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &address_type);
    if (rc == 0 && (atomic_load(&phase) == WAIT_BLE || atomic_load(&phase) == COEXIST)) {
        advertise();
    }
}

static void ble_host(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        mark("AP_STARTED");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        mark("AP_STOPPED");
        xEventGroupSetBits(signals, AP_STOPPED);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        mark("PC_ASSOCIATED");
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        mark("PC_IP_ASSIGNED");
    }
}

static esp_err_t http_status(httpd_req_t *request)
{
    char payload[96];
    format_status(payload, sizeof(payload));
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t rc = httpd_resp_sendstr(request, payload);
    if (rc == ESP_OK) {
        EventBits_t previous = xEventGroupGetBits(signals);
        xEventGroupSetBits(signals, HTTP_SERVED);
        if (!(previous & HTTP_SERVED)) {
            mark("FIRST_WIFI_RESPONSE");
        }
    }
    return rc;
}

static void start_wifi(void)
{
    if (!wifi_running) {
        xEventGroupClearBits(signals, HTTP_SERVED);
        mark("AP_START_REQUEST");
        ESP_ERROR_CHECK(esp_wifi_start());
        wifi_running = true;
    }
}

static void configure_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(ap ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, wifi_event, NULL));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    wifi_config_t config = {
        .ap = {
            .ssid = "C6-Switch-Test",
            .password = "c6-switch-test",
            .channel = 6,
            .max_connection = 1,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    start_wifi();

    httpd_handle_t server = NULL;
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&server, &http));
    const httpd_uri_t route = { .uri = "/status", .method = HTTP_GET, .handler = http_status };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));
#if CONFIG_SWITCH_TEST_COEXIST
    failover_init(server, boot_id, &stream_handle);
#endif
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    events = xQueueCreate(8, sizeof(struct event));
    signals = xEventGroupCreate();
    ESP_ERROR_CHECK(events && signals ? ESP_OK : ESP_ERR_NO_MEM);
    boot_id = esp_random();
#if CONFIG_SWITCH_TEST_COEXIST
    atomic_store(&phase, COEXIST);
#else
    atomic_store(&phase, WAIT_BLE);
#endif
    configure_wifi();
    ESP_ERROR_CHECK(nimble_port_init());
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(ble_name) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(ble_gatts_count_cfg(services) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(ble_gatts_add_svcs(services) == 0 ? ESP_OK : ESP_FAIL);
    ble_hs_cfg.sync_cb = ble_sync;
    nimble_port_freertos_init(ble_host);

    int64_t deadline = 0;
    for (;;) {
        struct event event;
        if (xQueueReceive(events, &event, pdMS_TO_TICKS(100)) == pdPASS) {
            int current = atomic_load(&phase);
            if (event.type == BLE_CONNECTED) {
                mark("BLE_CONNECTED");
                if (current == WAIT_BLE) {
                    xEventGroupClearBits(signals, AP_STOPPED);
                    ESP_ERROR_CHECK(esp_wifi_stop());
                    wifi_running = false;
                    if (xEventGroupWaitBits(signals, AP_STOPPED, pdTRUE, pdTRUE,
                                            pdMS_TO_TICKS(3000)) & AP_STOPPED) {
                        atomic_store(&phase, BLE_ONLY);
                        mark("BLE_ONLY_READY");
                    } else {
                        ESP_LOGE(TAG, "AP stop not confirmed");
                        start_wifi();
                    }
                }
            } else if ((event.type == SWITCH_NOW && current == SWITCH_REQUESTED) ||
                       (event.type == RELEASE_BLE && current == COEXIST)) {
                if (event.type == RELEASE_BLE) {
                    mark("BLE_RELEASE_REQUEST_ACCEPTED");
                    // The coexistence cleanup command still uses an ATT write response.
                    vTaskDelay(pdMS_TO_TICKS(350));
                } else {
                    mark("SWITCH_COMMIT_RECEIVED");
                }
                int rc = ble_gap_terminate(event.handle, BLE_ERR_REM_USER_CONN_TERM);
                if (rc != 0 && rc != BLE_HS_ENOTCONN) {
                    ESP_LOGE(TAG, "BLE terminate error %d", rc);
                    if (event.type == SWITCH_NOW) {
                        atomic_store(&phase, BLE_ONLY);
                    }
                }
            } else if (event.type == BLE_DISCONNECTED) {
                mark("BLE_DISCONNECTED");
                if (current == SWITCH_REQUESTED) {
                    atomic_store(&phase, WAIT_WIFI);
                    start_wifi();
                    deadline = now_ms() + SWITCH_TIMEOUT_MS;
                } else if (current == COEXIST || current == WAIT_BLE || current == BLE_ONLY ||
                           current == SWITCH_ARMED) {
                    start_wifi();
                    if (current != COEXIST) {
                        atomic_store(&phase, WAIT_BLE);
                    }
                    advertise();
                }
            }
        }
        if (atomic_load(&phase) == WAIT_WIFI) {
            if (xEventGroupGetBits(signals) & HTTP_SERVED) {
                atomic_store(&phase, WIFI_ACTIVE);
            } else if (now_ms() >= deadline) {
                mark("WIFI_TEST_TIMEOUT");
                atomic_store(&phase, WAIT_BLE);
                advertise();
            }
        }
    }
}
