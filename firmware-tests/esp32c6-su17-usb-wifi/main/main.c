#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "driver/usb_serial_jtag.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "ts_stream.h"
#include "usb_frame.h"
#include "feedback.h"

#define ONLINE BIT0
#define RECONNECT BIT1
#define QUEUE_DEPTH 40

static const char *TAG = "su17";
static EventGroupHandle_t network;
static QueueHandle_t packets;
static struct sockaddr_in receiver;
static atomic_uint usb_bytes, udp_bytes, dropped, sync_bytes, disconnect_reason;
static atomic_uint total_drops, total_skipped;

static void wifi_event(void *ctx, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        disconnect_reason = event->reason;
        xEventGroupClearBits(network, ONLINE);
        xEventGroupSetBits(network, RECONNECT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "STA " IPSTR, IP2STR(&event->ip_info.ip));
        disconnect_reason = 0;
        xEventGroupClearBits(network, RECONNECT);
        xEventGroupSetBits(network, ONLINE);
    }
}

static void start_wifi(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_sta() ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                               wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, CONFIG_SU17_SSID, strlen(CONFIG_SU17_SSID));
    memcpy(config.sta.password, CONFIG_SU17_PASSWORD, strlen(CONFIG_SU17_PASSWORD));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    xEventGroupSetBits(network, RECONNECT);
}

static void queue_datagram(const ts_datagram_t *packet)
{
    // Keep draining USB during outages. A full queue must not block USB RX.
    if (!(xEventGroupGetBits(network) & ONLINE) ||
        xQueueSend(packets, packet, 0) != pdTRUE) {
        ++dropped;
    }
}

static void usb_task(void *arg)
{
    static uint8_t input[4096];
    static ts_stream_t stream;
    static usb_parser_t framed;
    enum { UNDECIDED, LEGACY_TS, FRAMED } mode = UNDECIDED;
    TickType_t last_rx = xTaskGetTickCount();
    for (;;) {
        int count = usb_serial_jtag_read_bytes(input, sizeof(input), pdMS_TO_TICKS(10));
        TickType_t now = xTaskGetTickCount();
        if (count > 0) {
            usb_bytes += count;
            if (mode == UNDECIDED) {
                mode = input[0] == 0x47 ? LEGACY_TS : FRAMED;
            }
            if (mode == LEGACY_TS) {
                ts_feed(&stream, input, count, queue_datagram);
            } else {
                usb_feed(&framed, input, count, queue_datagram);
            }
            last_rx = now;
        } else {
            if (mode == LEGACY_TS) {
                ts_flush(&stream, queue_datagram);
            }
            if (now - last_rx >= pdMS_TO_TICKS(500)) {
                ts_reset(&stream);
                framed.discarded += framed.used;
                framed.used = 0;
                mode = UNDECIDED;
            }
        }
        if (stream.discarded || framed.discarded) {
            sync_bytes += stream.discarded + framed.discarded;
            stream.discarded = 0;
            framed.discarded = 0;
        }
    }
}

static void udp_task(void *arg)
{
    int fd = -1;
    ts_datagram_t packet;
    for (;;) {
        xQueueReceive(packets, &packet, portMAX_DELAY);
        if (!(xEventGroupGetBits(network) & ONLINE)) {
            ++dropped;
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (fd < 0) {
                ++dropped;
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }
        int sent = sendto(fd, packet.data, packet.size, MSG_DONTWAIT,
                          (struct sockaddr *)&receiver, sizeof(receiver));
        if (sent == packet.size) {
            udp_bytes += sent;
            continue;
        }
        ++dropped;
        if (errno == ENOMEM || errno == ENOBUFS || errno == EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            close(fd);
            fd = -1;
        }
    }
}

// Connected UDP socket restricts feedback to the configured receiver.
static void control_task(void *arg)
{
    struct sockaddr_in peer = receiver;
    peer.sin_port = htons(CONFIG_SU17_PORT + 1);
    const unsigned boot = esp_random();
    const struct timeval timeout = {.tv_usec = 200000};
    for (;;) {
        xEventGroupWaitBits(network, ONLINE, pdFALSE, pdTRUE, portMAX_DELAY);
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
            connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0) {
            if (fd >= 0) {
                close(fd);
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        TickType_t last_report = xTaskGetTickCount() - pdMS_TO_TICKS(1000);
        TickType_t last_ping = last_report;
        TickType_t last_nack = last_report, last_mode = last_report;
        while (xEventGroupGetBits(network) & ONLINE) {
            TickType_t now = xTaskGetTickCount();
            if (now - last_report >= pdMS_TO_TICKS(1000)) {
                wifi_ap_record_t ap;
                int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
                char stats[96];
                int n = snprintf(stats, sizeof(stats), "S17C %08x %d %u %u %u",
                                 boot, rssi, atomic_load(&total_drops), atomic_load(&total_skipped),
                                 (unsigned)uxQueueMessagesWaiting(packets));
                send(fd, stats, n, MSG_DONTWAIT);
                last_report = now;
            }
            char ping[32];
            int n = recv(fd, ping, sizeof(ping) - 1, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    continue;
                }
                break;
            }
            ping[n] = 0;
            now = xTaskGetTickCount();
            if (!valid_feedback(ping, n)) continue;
            if (ping[3] == 'Q') {
                if (now - last_ping < pdMS_TO_TICKS(100)) continue;
                last_ping = now;
                ping[3] = 'R';
                send(fd, ping, n, MSG_DONTWAIT);
                ping[3] = 'Q';
            } else if (ping[3] == 'N') {
                if (now - last_nack < pdMS_TO_TICKS(5)) continue;
                last_nack = now;
            } else {
                if (now - last_mode < pdMS_TO_TICKS(150)) continue;
                last_mode = now;
            }
            ping[n] = '\n';
            usb_serial_jtag_write_bytes(ping, n + 1, 0);
        }
        close(fd);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

static bool configured(void)
{
    _Static_assert(sizeof(CONFIG_SU17_SSID) - 1 <= 32, "SSID exceeds 32 bytes");
    _Static_assert(sizeof(CONFIG_SU17_PASSWORD) - 1 <= 64, "Password exceeds 64 bytes");
    receiver.sin_family = AF_INET;
    receiver.sin_port = htons(CONFIG_SU17_PORT);
    if (!CONFIG_SU17_SSID[0] ||
        inet_pton(AF_INET, CONFIG_SU17_RECEIVER, &receiver.sin_addr) != 1) {
        return false;
    }
    uint32_t ip = ntohl(receiver.sin_addr.s_addr);
    return (ip >> 24) > 0 && (ip >> 24) != 127 && (ip >> 24) < 224;
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t usb = {
        .rx_buffer_size = 16384,
        .tx_buffer_size = 1024,
    };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    if (!configured()) {
        const char error[] = "C6 CONFIG: set SSID and receiver IPv4 in menuconfig\n";
        ESP_LOGE(TAG, "%s", error);
        for (;;) {
            usb_serial_jtag_write_bytes(error, sizeof(error) - 1, 0);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }

    network = xEventGroupCreate();
    packets = xQueueCreate(QUEUE_DEPTH, sizeof(ts_datagram_t));
    ESP_ERROR_CHECK(network && packets ? ESP_OK : ESP_ERR_NO_MEM);
    start_wifi();
    ESP_ERROR_CHECK(xTaskCreate(control_task, "feedback", 4096, NULL, 8, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(udp_task, "udp_tx", 4096, NULL, 9, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(usb_task, "usb_rx", 4096, NULL, 11, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    // Return counters over the reverse USB direction, separate from video input.
    for (;;) {
        EventBits_t prior = xEventGroupClearBits(network, RECONNECT);
        if ((prior & RECONNECT) && !(prior & ONLINE)) {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Wi-Fi connect: %s", esp_err_to_name(err));
                xEventGroupSetBits(network, RECONNECT);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
        char line[176];
        unsigned drops = atomic_exchange(&dropped, 0);
        unsigned skipped = atomic_exchange(&sync_bytes, 0);
        total_drops += drops;
        total_skipped += skipped;
        snprintf(line, sizeof(line),
                 "C6 wifi=%s reason=%u usb_B=%u udp_B=%u drop_pkts=%u sync_skip_B=%u\n",
                 xEventGroupGetBits(network) & ONLINE ? "up" : "down",
                 atomic_load(&disconnect_reason), atomic_exchange(&usb_bytes, 0),
                 atomic_exchange(&udp_bytes, 0), drops, skipped);
        usb_serial_jtag_write_bytes(line, strlen(line), 0);
    }
}
