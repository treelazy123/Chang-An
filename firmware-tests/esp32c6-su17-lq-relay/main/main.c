// micro_uav sends 10 Hz samples as a STA. uav owns the SoftAP and SU17 USB link.
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "driver/usb_serial_jtag.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "profile.h"
#include "channel.h"
#if CONFIG_APP_ROLE_MICRO_UAV
#include <stdatomic.h>
#include <stdio.h>
#include "esp_system.h"
#endif

#define DATA_PORT 15600
#define ONLINE BIT0
#define NEED_CONNECT BIT1
#define DATA_BYTES 32
#define USB_BYTES 52
static EventGroupHandle_t flags;
static uint32_t boot_id;

#if CONFIG_APP_ROLE_MICRO_UAV
#define ASSOCIATED BIT2
static atomic_uint joins, disconnects, last_reason, tx_ok, tx_drop;
static atomic_int connect_result;
static bool diag_ready;

// This port is text-only on the micro UAV. A missing USB host must never stall Wi-Fi.
static void micro_log(const char *line)
{
    if (diag_ready) usb_serial_jtag_write_bytes(line, strlen(line), 0);
}

static void micro_init_check(esp_err_t result, const char *step)
{
    if (result == ESP_OK) return;
    char line[192];
    snprintf(line, sizeof(line), "MICRO %s init_failed=%s error=%s\r\n",
             CONFIG_APP_NODE_ID, step, esp_err_to_name(result));
    for (int i = 0; diag_ready && i < 5; ++i) {
        micro_log(line);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_ERROR_CHECK(result);
}
#define INIT_CHECK(op) micro_init_check((op), #op)

static void micro_status(void *arg)
{
    esp_netif_t *netif = arg;
    for (;;) {
        EventBits_t bits = xEventGroupGetBits(flags);
        wifi_ap_record_t ap = {0};
        esp_netif_ip_info_t ip = {0};
        bool linked = (bits & ASSOCIATED) && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        bool ready = linked && (bits & ONLINE) && esp_netif_get_ip_info(netif, &ip) == ESP_OK
                     && ip.ip.addr && ip.gw.addr;
        char line[320];
        snprintf(line, sizeof(line),
                 "MICRO %s up_s=%lu ssid=%s sta=%s ch=%u rssi=%d ip=" IPSTR " gw=" IPSTR
                 " attempts=%u connect=%s disconnects=%u last_reason=%u tx_ok=%u tx_drop=%u\r\n",
                 CONFIG_APP_NODE_ID, (unsigned long)(esp_timer_get_time() / 1000000),
                 APP_SSID, ready ? "up" : linked ? "dhcp" : "down",
                 (unsigned)ap.primary, (int)ap.rssi, IP2STR(&ip.ip), IP2STR(&ip.gw),
                 atomic_load(&joins), esp_err_to_name(atomic_load(&connect_result)),
                 atomic_load(&disconnects), atomic_load(&last_reason),
                 atomic_load(&tx_ok), atomic_load(&tx_drop));
        micro_log(line);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#else
#define INIT_CHECK(op) ESP_ERROR_CHECK(op)
#endif

static void put32(uint8_t *p, uint32_t n)
{
    n = htonl(n);
    memcpy(p, &n, 4);
}

static void events(void *arg, esp_event_base_t base, int32_t id, void *data)
{
#if CONFIG_APP_ROLE_MICRO_UAV
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(flags, ONLINE);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        xEventGroupSetBits(flags, ASSOCIATED);
    } else if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START ||
                                      id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *e = data;
            atomic_store(&last_reason, e->reason);
            atomic_fetch_add(&disconnects, 1);
        }
        xEventGroupClearBits(flags, ONLINE | ASSOCIATED);
        xEventGroupSetBits(flags, NEED_CONNECT);
    }
#else
    if (id == WIFI_EVENT_AP_STACONNECTED) xEventGroupSetBits(flags, ONLINE);
    if (id == WIFI_EVENT_AP_STADISCONNECTED) xEventGroupClearBits(flags, ONLINE);
#endif
}

#if CONFIG_APP_ROLE_MICRO_UAV
static void reconnect(void *arg)
{
    for (;;) {
        xEventGroupWaitBits(flags, NEED_CONNECT, pdTRUE, pdFALSE, portMAX_DELAY);
        if (!(xEventGroupGetBits(flags) & (ONLINE | ASSOCIATED))) {
            atomic_fetch_add(&joins, 1);
            esp_err_t err = esp_wifi_connect();
            atomic_store(&connect_result, err);
            if (err != ESP_OK) xEventGroupSetBits(flags, NEED_CONNECT);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// MCR1, node, test value, boot, sequence, sender uptime, local drops, CRC.
static void send_samples(esp_netif_t *netif)
{
    xEventGroupWaitBits(flags, ONLINE, pdFALSE, pdFALSE, portMAX_DELAY);
    uint32_t seq = 0, drops = 0;
    int fd = -1;
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(DATA_PORT)};
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        uint8_t packet[DATA_BYTES] = "MCR1";
        uint64_t ms = (uint64_t)esp_timer_get_time() / 1000;
        put32(packet + 4, ((uint32_t)CONFIG_APP_NODE_NUMBER << 16) | (seq % 1000));
        put32(packet + 8, boot_id);
        put32(packet + 12, seq++);
        put32(packet + 16, ms >> 32);
        put32(packet + 20, (uint32_t)ms);
        put32(packet + 24, drops);
        put32(packet + 28, esp_rom_crc32_le(0, packet, 28));
        esp_netif_ip_info_t ip;
        bool sent = false;
        if ((xEventGroupGetBits(flags) & ONLINE) &&
            esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.gw.addr) {
            to.sin_addr.s_addr = ip.gw.addr;  // DHCP gateway is the UAV SoftAP
            if (fd < 0) fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (fd >= 0)
                sent = sendto(fd, packet, sizeof(packet), MSG_DONTWAIT,
                              (struct sockaddr *)&to, sizeof(to)) == sizeof(packet);
        }
        if (!sent) {
            ++drops;
            atomic_store(&tx_drop, drops);
            if (fd >= 0) close(fd);
            fd = -1;
        } else {
            atomic_fetch_add(&tx_ok, 1);
        }
        if (xTaskGetTickCount() - wake >= pdMS_TO_TICKS(100)) wake = xTaskGetTickCount();
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(100));
    }
}
#else
// RLY1/RHB1, UAV boot, USB sequence including heartbeats, previous enqueue
// failures, 32-byte payload, CRC. Driver accepts a whole record or times out.
static void usb_emit(const char magic[4], const uint8_t *payload)
{
    static uint32_t seq, drops;
    uint8_t out[USB_BYTES];
    memcpy(out, magic, 4);
    put32(out + 4, boot_id);
    put32(out + 8, seq++);
    put32(out + 12, drops);
    memcpy(out + 16, payload, DATA_BYTES);
    put32(out + 48, esp_rom_crc32_le(0, out, 48));
    if (usb_serial_jtag_write_bytes(out, sizeof(out), pdMS_TO_TICKS(5)) != sizeof(out))
        ++drops;
}

static void receive_samples(void)
{
    usb_serial_jtag_driver_config_t usb = {.tx_buffer_size = 1024, .rx_buffer_size = 256};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in bind_addr = {.sin_family = AF_INET, .sin_port = htons(DATA_PORT),
                                    .sin_addr.s_addr = INADDR_ANY};
    struct timeval timeout = {.tv_usec = 50000};
    ESP_ERROR_CHECK(fd >= 0 &&
                    bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0 &&
                    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0
                    ? ESP_OK : ESP_FAIL);
    uint32_t valid = 0, invalid = 0;
    int64_t next = 0;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now >= next) {
            next = now + 1000000;
            uint8_t status[DATA_BYTES] = {0};
            put32(status, !!(xEventGroupGetBits(flags) & ONLINE));
            put32(status + 4, valid);
            put32(status + 8, invalid);
            put32(status + 12, AP_CHANNEL);
            put32(status + 16, (uint32_t)(now / 1000));
            // Reserved bytes in RHB1 carry the UAV node_id, NUL padded.
            _Static_assert(sizeof(CONFIG_APP_NODE_ID) <= 12, "UAV ID too long");
            memcpy(status + 20, CONFIG_APP_NODE_ID, sizeof(CONFIG_APP_NODE_ID));
            usb_emit("RHB1", status);
        }
        // One extra byte ensures oversized datagrams cannot pass as valid.
        uint8_t packet[DATA_BYTES + 1];
        int n = recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
        if (n < 0) continue;
        uint32_t crc = 0;
        if (n == DATA_BYTES) memcpy(&crc, packet + 28, 4);
        if (n != DATA_BYTES || memcmp(packet, "MCR1", 4) ||
            ntohl(crc) != esp_rom_crc32_le(0, packet, 28)) {
            ++invalid;
            continue;
        }
        ++valid;
        usb_emit("RLY1", packet);
    }
}
#endif

void app_main(void)
{
#if CONFIG_APP_ROLE_MICRO_UAV
    usb_serial_jtag_driver_config_t usb = {.tx_buffer_size = 1024, .rx_buffer_size = 256};
    diag_ready = usb_serial_jtag_driver_install(&usb) == ESP_OK;
    char start[96];
    snprintf(start, sizeof(start), "MICRO %s boot reset_reason=%d target=%s\r\n",
             CONFIG_APP_NODE_ID, (int)esp_reset_reason(), APP_SSID);
    micro_log(start);
#endif
    INIT_CHECK(nvs_flash_init());
    INIT_CHECK(esp_netif_init());
    INIT_CHECK(esp_event_loop_create_default());
    flags = xEventGroupCreate();
    INIT_CHECK(flags ? ESP_OK : ESP_ERR_NO_MEM);
    INIT_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, events, NULL));
#if CONFIG_APP_ROLE_MICRO_UAV
    INIT_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, events, NULL));
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    wifi_config_t cfg = {.sta = {.ssid = APP_SSID, .password = AP_PASSWORD,
                                 .threshold.authmode = WIFI_AUTH_WPA2_PSK}};
#else
    esp_netif_t *netif = esp_netif_create_default_wifi_ap();
    wifi_config_t cfg = {.ap = {.ssid = APP_SSID, .password = AP_PASSWORD, .channel = AP_CHANNEL,
                               .max_connection = 1, .authmode = WIFI_AUTH_WPA2_PSK}};
#endif
    INIT_CHECK(netif ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    INIT_CHECK(esp_wifi_init(&init));
    INIT_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
#if CONFIG_APP_ROLE_MICRO_UAV
    INIT_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_interface_t iface = WIFI_IF_STA;
#else
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    wifi_interface_t iface = WIFI_IF_AP;
#endif
    INIT_CHECK(esp_wifi_set_config(iface, &cfg));
    INIT_CHECK(esp_wifi_start());
    INIT_CHECK(esp_wifi_set_bandwidth(iface, WIFI_BW20));
    boot_id = esp_random();
#if CONFIG_APP_ROLE_MICRO_UAV
    INIT_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    INIT_CHECK(xTaskCreate(reconnect, "join", 3072, NULL, 5, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM);
    if (diag_ready && xTaskCreate(micro_status, "micro_diag", 4096, netif, 2, NULL) != pdPASS)
        micro_log("MICRO " CONFIG_APP_NODE_ID " diag_task_failed\r\n");
    send_samples(netif);
#else
    receive_samples();
#endif
}
