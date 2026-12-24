#include "usb_link.h"
#include "../../main/feedback.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_rom_crc.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

typedef struct {
    TickType_t timestamp;
    uint16_t size;
    uint8_t bytes[PREFIX + MAX_DATAGRAM];
} frame_t;

typedef struct {
    struct sockaddr_in address;
    TickType_t timestamp;
} peer_t;

static QueueHandle_t frames, peers;
static int control_fd;
static atomic_bool joined;
static atomic_uint drops;
static const char *TAG = "s31_ap";

static void station_event(void *arg, esp_event_base_t base, int32_t id, void *event)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        joined = true;
        ESP_LOGI(TAG, "C6 associated");
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        joined = false;
        xQueueReset(peers);
        ESP_LOGW(TAG, "STA disconnected, reason=%u",
                 ((wifi_event_ap_stadisconnected_t *)event)->reason);
    }
}

static void start_ap(void)
{
    _Static_assert(sizeof(CONFIG_SU17_SSID) <= 33, "SSID too long");
    _Static_assert(sizeof(CONFIG_SU17_PASSWORD) <= 64, "Passphrase too long");
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(ap ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, station_event, NULL));
    wifi_config_t cfg = {.ap = {
        .ssid = CONFIG_SU17_SSID, .ssid_len = sizeof(CONFIG_SU17_SSID) - 1,
        .password = CONFIG_SU17_PASSWORD, .authmode = WIFI_AUTH_WPA2_PSK,
        .channel = CONFIG_S31_CHANNEL, .max_connection = 1,
    }};
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_netif_ip_info_t ip;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(ap, &ip));
    ESP_LOGI(TAG, "SoftAP " IPSTR ", channel %d UDP %d/%d", IP2STR(&ip.ip),
             CONFIG_S31_CHANNEL, CONFIG_SU17_PORT, CONFIG_SU17_PORT + 1);
}

static int listen_udp(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY
    };
    ESP_ERROR_CHECK(fd >= 0 && bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0
                    ? ESP_OK : ESP_FAIL);
    return fd;
}

// S17U | size BE16 | CRC32 BE32 | kind | source IPv4 | source port BE16 | UDP payload.
// The CRC covers everything after the outer ten-byte header.
static void finish_frame(frame_t *f, char kind, const struct sockaddr_in *src, int n)
{
    uint8_t *p = f->bytes;
    memcpy(p, "S17U", 4);
    uint16_t len = htons(n + 7);
    memcpy(p + 4, &len, 2);
    p[10] = kind;
    memcpy(p + 11, &src->sin_addr.s_addr, 4);
    memcpy(p + 15, &src->sin_port, 2);
    uint32_t crc = htonl(esp_rom_crc32_le(0, p + 10, n + 7));
    memcpy(p + 6, &crc, 4);
    f->size = PREFIX + n;
    f->timestamp = xTaskGetTickCount();
}

static void udp_rx(void *arg)
{
    const int video_fd = *(int *)arg;
    static frame_t frame;
    uint8_t *payload = frame.bytes + PREFIX;
    for (;;) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(video_fd, &readfds);
        FD_SET(control_fd, &readfds);
        int max_fd = video_fd > control_fd ? video_fd : control_fd;
        if (select(max_fd + 1, &readfds, NULL, NULL, NULL) < 1) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        bool ctrl = FD_ISSET(control_fd, &readfds);
        peer_t sender = {0};
        socklen_t addrlen = sizeof(sender.address);
        int n = recvfrom(ctrl ? control_fd : video_fd, payload, MAX_DATAGRAM, 0,
                         (struct sockaddr *)&sender.address, &addrlen);
        if (n <= 0) continue;
        if (ctrl) {
            if (n >= 5 && !memcmp(payload, "S17C ", 5)) {
                sender.timestamp = xTaskGetTickCount();
                xQueueOverwrite(peers, &sender);
            } else if (n != 13 || memcmp(payload, "S17R ", 5)) {
                continue;
            }
        }
        if (!link_ready()) {
            ++drops;
            continue;
        }
        finish_frame(&frame, ctrl ? 'C' : 'V', &sender.address, n);
        // Reserve two queue slots for telemetry and latency probes under load.
        bool priority = ctrl || (n == 13 && !memcmp(payload, "S17A ", 5));
        if (priority) {
            if (xQueueSendToFront(frames, &frame, 0) != pdTRUE) ++drops;
        } else if (uxQueueSpacesAvailable(frames) <= 2 ||
                   xQueueSend(frames, &frame, 0) != pdTRUE) ++drops;
    }
}

static void usb_tx(void *arg)
{
    static frame_t f;
    static uint8_t batch[USB_BATCH_SIZE];
    const struct sockaddr_in local = {0};
    TickType_t last = xTaskGetTickCount() - pdMS_TO_TICKS(1000);
    for (;;) {
        if (link_ready() && xTaskGetTickCount() - last >= pdMS_TO_TICKS(1000)) {
            last = xTaskGetTickCount();
            int n = snprintf((char *)f.bytes + PREFIX, MAX_DATAGRAM, "S31B %d %u %s",
                             (int)atomic_load(&joined), atomic_load(&drops), link_speed());
            finish_frame(&f, 'B', &local, n);
            if (!link_send(f.bytes, f.size)) ++drops;
        }
        if (xQueueReceive(frames, &f, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        // Only combine frames already waiting. Never wait to fill a USB block.
        size_t used = 0;
        unsigned count = 0;
        do {
            if (xTaskGetTickCount() - f.timestamp > pdMS_TO_TICKS(100)) {
                ++drops;
                continue;
            }
            memcpy(batch + used, f.bytes, f.size);
            used += f.size;
            ++count;
        } while (sizeof(batch) - used >= sizeof(f.bytes) &&
                 xQueueReceive(frames, &f, 0) == pdTRUE);
        if (used && !link_send(batch, used)) drops += count;
    }
}

static void usb_rx(void *arg)
{
    uint8_t data[513];  // One bulk packet plus an optional line reset.
    char line[FEEDBACK_MAX + 1];
    size_t used = 0;
    for (;;) {
        int n = link_read(data, sizeof(data));
        if (n < 0) {
            used = 0;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        for (int i = 0; i < n; ++i) {
            if (data[i] != '\n') {
                if (used < sizeof(line)) line[used++] = data[i];
                continue;
            }
            if (valid_feedback(line, used)) {
                peer_t peer;
                if (joined &&
                    xQueuePeek(peers, &peer, 0) == pdTRUE &&
                    xTaskGetTickCount() - peer.timestamp < pdMS_TO_TICKS(3000)) {
                    // The C6 control socket only accepts packets from the AP's control port.
                    sendto(control_fd, line, used, MSG_DONTWAIT,
                           (struct sockaddr *)&peer.address, sizeof(peer.address));
                }
            }
            used = 0;
        }
    }
}

void app_main(void)
{
    static int video_fd;
    if (!CONFIG_SU17_SSID[0] || strlen(CONFIG_SU17_PASSWORD) < 8) {
        ESP_LOGE(TAG, "Missing AP profile; use s31/pair.py");
        return;
    }
    frames = xQueueCreate(48, sizeof(frame_t));
    peers = xQueueCreate(1, sizeof(peer_t));
    ESP_ERROR_CHECK(frames && peers ? ESP_OK : ESP_ERR_NO_MEM);
    start_ap();
    video_fd = listen_udp(CONFIG_SU17_PORT);
    control_fd = listen_udp(CONFIG_SU17_PORT + 1);
    link_start();
    ESP_ERROR_CHECK(xTaskCreate(usb_tx, "to_pc", 4096, NULL, 10, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(usb_rx, "from_pc", 4096, NULL, 9, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(udp_rx, "from_c6", 4096, &video_fd, 11, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
