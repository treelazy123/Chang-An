#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usbd_core.h"
#include "usbd_cdc_acm.h"

#define CDC_IN_EP 0x81
#define CDC_OUT_EP 0x01
#define CDC_INT_EP 0x83
#define CONFIG_SIZE (9 + CDC_ACM_DESCRIPTOR_LEN)
#define BLOCK_SIZE 16384u
#define MAX_BYTES (128u * 1024u * 1024u)
#define DISCONNECTED UINT32_MAX

static const char *TAG = "usb_throughput";
static DMA_ATTR uint8_t transfer_buffer[BLOCK_SIZE] __attribute__((aligned(64)));
static uint8_t pattern[BLOCK_SIZE];
static TaskHandle_t worker;
static volatile bool configured;

static const uint8_t device_descriptor[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, 0x303A, 0x4003, 0x0100, 0x01),
};
static const uint8_t fs_descriptor[] = {
    USB_CONFIG_DESCRIPTOR_INIT(CONFIG_SIZE, 2, 0x01, USB_CONFIG_BUS_POWERED, 100),
    CDC_ACM_DESCRIPTOR_INIT(0, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, 64, 2),
};
static const uint8_t hs_descriptor[] = {
    USB_CONFIG_DESCRIPTOR_INIT(CONFIG_SIZE, 2, 0x01, USB_CONFIG_BUS_POWERED, 100),
    CDC_ACM_DESCRIPTOR_INIT(0, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, 512, 2),
};
static const uint8_t qualifier[] = {
    10, USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER, 0, 2, 0xEF, 0x02, 0x01, 64, 1, 0,
};
static const char *const strings[] = {
    (const char[]){0x09, 0x04}, "Espressif", "Chang-An S31 USB Throughput", "S31-USB-TEST",
};

static const uint8_t *describe_device(uint8_t speed)
{
    (void)speed;
    return device_descriptor;
}

static const uint8_t *describe_configuration(uint8_t speed)
{
    return speed == USB_SPEED_HIGH ? hs_descriptor : fs_descriptor;
}

static const uint8_t *describe_qualifier(uint8_t speed)
{
    (void)speed;
    return qualifier;
}

static const char *describe_string(uint8_t speed, uint8_t index)
{
    (void)speed;
    return index < sizeof(strings) / sizeof(strings[0]) ? strings[index] : NULL;
}

static const struct usb_descriptor descriptor = {
    .device_descriptor_callback = describe_device,
    .config_descriptor_callback = describe_configuration,
    .device_quality_descriptor_callback = describe_qualifier,
    .string_descriptor_callback = describe_string,
};

static void notify_transfer(uint32_t bytes)
{
    BaseType_t higher_priority_woken = pdFALSE;
    xTaskNotifyFromISR(worker, bytes, eSetValueWithOverwrite, &higher_priority_woken);
    if (higher_priority_woken) {
        portYIELD_FROM_ISR();
    }
}

static void transfer_complete(uint8_t bus, uint8_t endpoint, uint32_t bytes)
{
    (void)bus;
    (void)endpoint;
    if (configured) {
        notify_transfer(bytes);
    }
}

static void usb_event(uint8_t bus, uint8_t event)
{
    (void)bus;
    if (event == USBD_EVENT_CONFIGURED) {
        configured = true;
    } else if (event == USBD_EVENT_RESET || event == USBD_EVENT_DISCONNECTED) {
        configured = false;
        notify_transfer(DISCONNECTED);
    }
}

static bool transfer(bool to_jetson, uint32_t size, TickType_t timeout)
{
    xTaskNotifyStateClear(NULL);
    if (!configured) {
        return false;
    }
    int result = to_jetson ? usbd_ep_start_write(0, CDC_IN_EP, transfer_buffer, size)
                           : usbd_ep_start_read(0, CDC_OUT_EP, transfer_buffer, size);
    if (result < 0) {
        return false;
    }
    uint32_t received;
    if (xTaskNotifyWait(0, 0, &received, timeout) != pdTRUE) {
        // A disconnected client may leave the endpoint armed. Reset before reusing DMA memory.
        ESP_LOGW(TAG, "Transfer timed out; restarting the test device");
        esp_restart();
    }
    return configured && received == size;
}

static void run_test(void)
{
    const TickType_t timeout = pdMS_TO_TICKS(5000);
    if (!transfer(false, 8, portMAX_DELAY)) {
        return;
    }
    const bool download = memcmp(transfer_buffer, "DN01", 4) == 0;
    const bool upload = memcmp(transfer_buffer, "UP01", 4) == 0;
    uint32_t total;
    memcpy(&total, transfer_buffer + 4, sizeof(total));
    if ((!download && !upload) || total == 0 || total > MAX_BYTES || total % BLOCK_SIZE != 0) {
        memcpy(transfer_buffer, "FAIL", 4);
        (void)transfer(true, 4, timeout);
        return;
    }

    memcpy(transfer_buffer, "OKAY", 4);
    if (!transfer(true, 4, timeout)) {
        return;
    }
    if (download) {
        memcpy(transfer_buffer, pattern, BLOCK_SIZE);
    }
    uint32_t verified = 0;
    int64_t start = esp_timer_get_time();
    for (uint32_t offset = 0; offset < total; offset += BLOCK_SIZE) {
        if (!transfer(download, BLOCK_SIZE, timeout)) {
            return;
        }
        if (download || memcmp(transfer_buffer, pattern, BLOCK_SIZE) == 0) {
            verified += BLOCK_SIZE;
        }
    }
    const uint32_t elapsed_us = (uint32_t)(esp_timer_get_time() - start);
    memcpy(transfer_buffer, "DONE", 4);
    memcpy(transfer_buffer + 4, &verified, sizeof(verified));
    memcpy(transfer_buffer + 8, &elapsed_us, sizeof(elapsed_us));
    if (transfer(true, 12, timeout)) {
        ESP_LOGI(TAG, "%s: %" PRIu32 "/%" PRIu32 " bytes in %" PRIu32 " us",
                 download ? "S31 to Jetson" : "Jetson to S31", verified, total, elapsed_us);
    }
}

void app_main(void)
{
    static struct usbd_interface control_interface, data_interface;
    static struct usbd_endpoint out_ep = {.ep_addr = CDC_OUT_EP, .ep_cb = transfer_complete};
    static struct usbd_endpoint in_ep = {.ep_addr = CDC_IN_EP, .ep_cb = transfer_complete};
    uint32_t value = 1;
    for (size_t i = 0; i < sizeof(pattern); ++i) {
        value = value * 1664525u + 1013904223u;
        pattern[i] = (uint8_t)(value >> 24);
    }

    worker = xTaskGetCurrentTaskHandle();
    usbd_desc_register(0, &descriptor);
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &control_interface));
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &data_interface));
    usbd_add_endpoint(0, &out_ep);
    usbd_add_endpoint(0, &in_ep);
    ESP_ERROR_CHECK(usbd_initialize(0, ESP_USB_HS0_BASE, usb_event) == 0 ? ESP_OK : ESP_FAIL);
    ESP_LOGI(TAG, "CDC-ACM throughput test ready");
    for (;;) {
        if (configured) {
            run_test();
        }
        vTaskDelay(1);
    }
}
