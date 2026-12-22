#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "lwip/sockets.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define TEST_UUID(suffix) \
    BLE_UUID128_INIT(suffix, 0x1d, 0x98, 0x84, 0x4d, 0x72, 0xa5, 0xa2, \
                     0xa2, 0x4b, 0xc7, 0x97, 0x1b, 0x7f, 0x64, 0x91)
#define PROBE_PORT 5051
#define STREAM_PORT 5052
#define UDP_STREAM_PORT 5053
#define UDP_TEST_MAGIC 0x31445543  /* "CUD1" */
#define UDP_WARMUP_BIT 0x80000000U
#define UDP_MAX_SIZE 1400
#define UDP_MAX_PACKETS_PER_SECOND 2000
#define NOTIFY_SIZE 244

enum {
    RADIO_BLE = 1,
    RADIO_WIFI = 2,
    LINK_BLE = 4,
    LINK_WIFI = 8,
};

/* The GATT read and UDP probe use the same little-endian payload. */
struct status {
    uint32_t boot;
    uint32_t flags;
    uint32_t ble_disconnects;
    uint32_t wifi_disconnects;
    uint32_t wifi_channel;
};

_Static_assert(sizeof(struct status) == 20, "Status must fit one default ATT read");

static const char *const TAG = "coexist_test";
static const char device_name[] = "C6-Coexist-Test";
static const ble_uuid128_t service_uuid = TEST_UUID(0);
static const ble_uuid128_t status_uuid = TEST_UUID(1);
static const ble_uuid128_t stream_uuid = TEST_UUID(2);
static uint16_t stream_handle;
static uint8_t address_type;
static uint32_t boot_id;
static unsigned radios;
static atomic_bool ble_connected;
static atomic_bool wifi_connected;
static atomic_uint ble_disconnects;
static atomic_uint wifi_disconnects;
static atomic_uint subscriber = BLE_HS_CONN_HANDLE_NONE;
static TaskHandle_t notify_task;

static struct status get_status(void)
{
    return (struct status) {
        .boot = boot_id,
        .flags = radios | (atomic_load(&ble_connected) ? LINK_BLE : 0)
                        | (atomic_load(&wifi_connected) ? LINK_WIFI : 0),
        .ble_disconnects = atomic_load(&ble_disconnects),
        .wifi_disconnects = atomic_load(&wifi_disconnects),
        .wifi_channel = (radios & RADIO_WIFI) ? CONFIG_COEX_TEST_WIFI_CHANNEL : 0,
    };
}

static int read_status(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    const struct status status = get_status();
    return os_mbuf_append(ctxt->om, &status, sizeof(status)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &status_uuid.u, .access_cb = read_status, .flags = BLE_GATT_CHR_F_READ },
            { .uuid = &stream_uuid.u, .access_cb = read_status, .val_handle = &stream_handle,
              .flags = BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    { 0 },
};

static void send_notifications(void *arg)
{
    uint8_t payload[NOTIFY_SIZE] = { 0 };
    uint32_t sequence = 0;

    for (;;) {
        uint16_t handle = atomic_load(&subscriber);
        if (handle == BLE_HS_CONN_HANDLE_NONE) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint16_t mtu = ble_att_mtu(handle);
        if (mtu >= BLE_ATT_MTU_DFLT) {
            size_t length = mtu - 3;
            if (length > sizeof(payload)) {
                length = sizeof(payload);
            }
            for (unsigned i = 0; i < CONFIG_COEX_TEST_BLE_BURST; ++i) {
                if (atomic_load(&subscriber) != handle) {
                    break;
                }
                memcpy(payload, &sequence, sizeof(sequence));
                struct os_mbuf *buffer = ble_hs_mbuf_from_flat(payload, length);
                /* NimBLE takes ownership of the buffer on every notify call. */
                if (!buffer || ble_gatts_notify_custom(handle, stream_handle, buffer) != 0) {
                    break;
                }
                ++sequence;
            }
        }
        vTaskDelay(1);
    }
}

static void advertise(void);

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            atomic_store(&ble_connected, true);
            ESP_LOGI(TAG, "BLE_CONNECTED handle=%u", event->connect.conn_handle);
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        atomic_store(&subscriber, BLE_HS_CONN_HANDLE_NONE);
        atomic_fetch_add(&ble_disconnects, 1);
        atomic_store(&ble_connected, false);
        ESP_LOGW(TAG, "BLE_DISCONNECTED reason=%d", event->disconnect.reason);
        advertise();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == stream_handle) {
            atomic_store(&subscriber, event->subscribe.cur_notify
                                      ? event->subscribe.conn_handle : BLE_HS_CONN_HANDLE_NONE);
            xTaskNotifyGive(notify_task);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE_MTU value=%u", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void)
{
    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)device_name,
        .name_len = sizeof(device_name) - 1,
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
        ESP_LOGE(TAG, "BLE advertising failed (%d)", rc);
    }
}

static void ble_sync(void)
{
    if (ble_hs_id_infer_auto(0, &address_type) == 0) {
        advertise();
    } else {
        ESP_LOGE(TAG, "BLE address unavailable");
    }
}

static void ble_host(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void start_ble(void)
{
    ESP_ERROR_CHECK(nimble_port_init());
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(device_name) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(ble_gatts_count_cfg(services) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(ble_gatts_add_svcs(services) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(xTaskCreate(send_notifications, "ble_stream", 4096, NULL, 5, &notify_task)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ble_hs_cfg.sync_cb = ble_sync;
    nimble_port_freertos_init(ble_host);
}

static int bind_socket(int type, uint16_t port)
{
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) {
        return -1;
    }
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) == 0) {
        return fd;
    }
    ESP_LOGE(TAG, "Socket bind failed port=%u errno=%d", port, errno);
    close(fd);
    return -1;
}

static void serve_probes(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint8_t reply[8 + sizeof(struct status)];
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_size = sizeof(peer);
        /* Read one extra byte so oversized datagrams are discarded. */
        if (recvfrom(fd, reply, 9, 0, (struct sockaddr *)&peer, &peer_size) != 8) {
            continue;
        }
        const struct status status = get_status();
        memcpy(reply + 8, &status, sizeof(status));
        sendto(fd, reply, sizeof(reply), 0, (struct sockaddr *)&peer, peer_size);
    }
}

static bool send_all(int fd, const void *data, size_t size)
{
    const uint8_t *cursor = data;
    while (size > 0) {
        ssize_t sent = send(fd, cursor, size, 0);
        if (sent <= 0) {
            return false;
        }
        cursor += sent;
        size -= sent;
    }
    return true;
}

static void serve_streams(void *arg)
{
    int listener = (int)(intptr_t)arg;
    static const uint8_t payload[4096] = { 0 };
    const struct timeval timeout = { .tv_sec = 2 };
    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
            ESP_LOGE(TAG, "TCP send timeout setup failed errno=%d", errno);
        } else if (send_all(client, &boot_id, sizeof(boot_id))) {
            while (send_all(client, payload, sizeof(payload))) {
                /* Constrain throughput through TCP flow control. */
            }
        }
        close(client);
    }
}

/* TCP carries the request and authoritative sender counts. UDP carries data. */
struct udp_request {
    uint32_t magic;
    uint32_t token;
    uint32_t receiver_port;
    uint32_t size;
    uint32_t rate_kbps;
    uint32_t warmup_ms;
    uint32_t duration_ms;
};

struct udp_counts {
    uint32_t scheduled;
    uint32_t sent;
    uint32_t send_errors;
    uint32_t pacing_skips;
};

static int udp_data_socket;

static bool read_udp_request(int client, struct udp_request *request)
{
    const struct timeval timeout = { .tv_sec = 2 };
    if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        return false;
    }
    uint8_t *buffer = (uint8_t *)request;
    size_t received = 0;
    while (received < sizeof(*request)) {
        ssize_t count = recv(client, buffer + received, sizeof(*request) - received, 0);
        if (count <= 0) {
            return false;
        }
        received += count;
    }
    return request->magic == UDP_TEST_MAGIC && request->receiver_port > 0 &&
           request->receiver_port <= UINT16_MAX && request->size >= 256 &&
           request->size <= UDP_MAX_SIZE && request->rate_kbps > 0 &&
           request->rate_kbps <= request->size * 8 * UDP_MAX_PACKETS_PER_SECOND / 1000 &&
           request->warmup_ms <= 30000 &&
           request->duration_ms >= 100 && request->duration_ms <= 300000 &&
           (uint64_t)request->duration_ms * request->rate_kbps >= request->size * 8;
}

static void notify_udp_sender(void *arg)
{
    xTaskNotifyGive((TaskHandle_t)arg);
}

static int64_t wait_for_udp_slot(esp_timer_handle_t timer, int64_t due)
{
    int64_t now = esp_timer_get_time();
    while (now < due) {
        ESP_ERROR_CHECK(esp_timer_start_once(timer, due - now));
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        now = esp_timer_get_time();
    }
    return now;
}

static bool send_udp_phase(int client, esp_timer_handle_t timer, const struct sockaddr_in *peer,
                           const struct udp_request *request, uint32_t duration_ms,
                           uint32_t seq_flag, struct udp_counts *counts)
{
    uint8_t data[UDP_MAX_SIZE] = { 0 };
    memcpy(data, &request->token, sizeof(request->token));
    const int64_t interval_numerator = request->size * 8000;
    const int64_t start = esp_timer_get_time();
    counts->scheduled = duration_ms * (uint64_t)request->rate_kbps / (request->size * 8);
    for (uint32_t seq = 0; seq < counts->scheduled; ++seq) {
        const int64_t due = start + seq * interval_numerator / request->rate_kbps;
        int64_t now = wait_for_udp_slot(timer, due);
        if ((seq & 63) == 0) {
            uint8_t unused;
            ssize_t actually_read = recv(client, &unused, 1, MSG_DONTWAIT);
            if (actually_read >= 0 || (errno != EWOULDBLOCK && errno != EAGAIN)) {
                return false;
            }
        }
        /* Do not burst to catch up after a delay. */
        if (now >= start + (seq + 1) * interval_numerator / request->rate_kbps) {
            ++counts->pacing_skips;
            continue;
        }
        uint32_t sequence = seq | seq_flag;
        memcpy(data + sizeof(request->token), &sequence, sizeof(sequence));
        if (sendto(udp_data_socket, data, request->size, MSG_DONTWAIT,
                   (const struct sockaddr *)peer, sizeof(*peer)) == request->size) {
            ++counts->sent;
        } else {
            ++counts->send_errors;
        }
    }
    wait_for_udp_slot(timer, start + duration_ms * 1000);
    return true;
}

static void serve_udp_stream(void *arg)
{
    int listener = (int)(intptr_t)arg;
    const esp_timer_create_args_t timer_args = {
        .callback = notify_udp_sender, .arg = xTaskGetCurrentTaskHandle(), .name = "udp_pace",
    };
    esp_timer_handle_t timer;
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer));
    const uint32_t response[] = { UDP_TEST_MAGIC, boot_id };
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int client = accept(listener, (struct sockaddr *)&peer, &peer_len);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        struct udp_request request;
        if (read_udp_request(client, &request) && send_all(client, response, sizeof(response))) {
            peer.sin_port = htons(request.receiver_port);
            /* The host opens its UDP firewall flow before sending the request. */
            uint8_t prime;
            while (recv(udp_data_socket, &prime, sizeof(prime), MSG_DONTWAIT) > 0) {
            }
            struct udp_counts warmup = { 0 };
            struct udp_counts measured = { 0 };
            if (send_udp_phase(client, timer, &peer, &request, request.warmup_ms, UDP_WARMUP_BIT,
                               &warmup) &&
                send_udp_phase(client, timer, &peer, &request, request.duration_ms, 0, &measured)) {
                send_all(client, &measured, sizeof(measured));
            }
        }
        close(client);
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        atomic_store(&wifi_connected, true);
        ESP_LOGI(TAG, "WIFI_STATION_CONNECTED");
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *event = data;
        atomic_fetch_add(&wifi_disconnects, 1);
        atomic_store(&wifi_connected, false);
        ESP_LOGW(TAG, "WIFI_STATION_DISCONNECTED reason=%u", event->reason);
    }
}

static void start_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_ap() ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    wifi_config_t config = {
        .ap = {
            .ssid = "C6-Coexist-Test",
            .password = "c6-coexist-test",
            .channel = CONFIG_COEX_TEST_WIFI_CHANNEL,
            .max_connection = 1,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20));
    ESP_ERROR_CHECK(esp_wifi_start());

    int probe = bind_socket(SOCK_DGRAM, PROBE_PORT);
    int stream = bind_socket(SOCK_STREAM, STREAM_PORT);
    ESP_ERROR_CHECK(probe >= 0 && stream >= 0 && listen(stream, 1) == 0 ? ESP_OK : ESP_FAIL);
    int udp_control = bind_socket(SOCK_STREAM, UDP_STREAM_PORT);
    udp_data_socket = bind_socket(SOCK_DGRAM, UDP_STREAM_PORT);
    ESP_ERROR_CHECK(udp_control >= 0 && udp_data_socket >= 0 &&
                    listen(udp_control, 1) == 0 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(xTaskCreate(serve_probes, "wifi_probe", 3072, (void *)(intptr_t)probe,
                               5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(serve_streams, "wifi_stream", 4096, (void *)(intptr_t)stream,
                               5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(serve_udp_stream, "udp_stream", 4096, (void *)(intptr_t)udp_control,
                               5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    boot_id = esp_random();
    radios = RADIO_BLE | RADIO_WIFI;
#if CONFIG_COEX_TEST_BLE_ONLY
    radios = RADIO_BLE;
#elif CONFIG_COEX_TEST_WIFI_ONLY
    radios = RADIO_WIFI;
#endif
    if (radios & RADIO_WIFI) {
        start_wifi();
    }
    if (radios & RADIO_BLE) {
        start_ble();
    }
    ESP_LOGI(TAG, "READY boot=%" PRIu32 " radios=%u", boot_id, radios);
}
