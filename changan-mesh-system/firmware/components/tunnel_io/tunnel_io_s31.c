/* ESP32-S31 root: CherryUSB CDC-ACM on the USB-OTG High-Speed port. */
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32S31

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "usbd_core.h"
#include "usbd_cdc_acm.h"
#include "tunnel_io.h"

#define CDC_IN_EP 0x81
#define CDC_OUT_EP 0x01
#define CDC_INT_EP 0x83

#define USBD_VID 0x303A
#define USBD_PID 0x4003
#define USBD_MAX_POWER 100
#define USBD_LANGID_STRING 1033

#define CDC_FS_MAX_MPS 64
#define CDC_HS_MAX_MPS 512
#define TRANSFER_MAX 16384
#define RX_POOL 32768

static const char *TAG = "tunnel_usb";

static DMA_ATTR uint8_t s_ep_out[TRANSFER_MAX] __attribute__((aligned(64)));
static DMA_ATTR uint8_t s_tx_buf[TRANSFER_MAX] __attribute__((aligned(64)));

static StreamBufferHandle_t s_rx;
static SemaphoreHandle_t s_tx_done;
static volatile bool s_configured;
static volatile bool s_high_speed;

#define USB_CONFIG_SIZE (9 + CDC_ACM_DESCRIPTOR_LEN)

static const uint8_t device_descriptor[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USBD_VID, USBD_PID, 0x0100, 0x01)
};

static const uint8_t config_descriptor_fs[] = {
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE, 2, 0x01, USB_CONFIG_BUS_POWERED, USBD_MAX_POWER),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, CDC_FS_MAX_MPS, 0x02),
};

static const uint8_t config_descriptor_hs[] = {
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE, 2, 0x01, USB_CONFIG_BUS_POWERED, USBD_MAX_POWER),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, CDC_HS_MAX_MPS, 0x02),
};

static const uint8_t device_quality_descriptor[] = {
    0x0a,
    USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER,
    0x00,
    0x02,
    0x00,
    0x00,
    0x00,
    0x40,
    0x00,
    0x00,
};

static char s_serial[13];

static const char *string_descriptors[] = {
    (const char[]) {0x09, 0x04},
    "Espressif",
    "Chang-An UGV Root",
    s_serial,
};

static const uint8_t *device_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_descriptor;
}

static const uint8_t *config_descriptor_callback(uint8_t speed)
{
    if (speed == USB_SPEED_HIGH) {
        s_high_speed = true;
        return config_descriptor_hs;
    }
    s_high_speed = false;
    return config_descriptor_fs;
}

static const uint8_t *device_quality_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_quality_descriptor;
}

static const char *string_descriptor_callback(uint8_t speed, uint8_t index)
{
    (void)speed;
    return index <= 3 ? string_descriptors[index] : NULL;
}

static const struct usb_descriptor cdc_descriptor = {
    .device_descriptor_callback = device_descriptor_callback,
    .config_descriptor_callback = config_descriptor_callback,
    .device_quality_descriptor_callback = device_quality_descriptor_callback,
    .string_descriptor_callback = string_descriptor_callback,
};

static void usbd_event_handler(uint8_t busid, uint8_t event)
{
    BaseType_t woken = pdFALSE;
    if (event == USBD_EVENT_CONFIGURED) {
        xStreamBufferReset(s_rx);
        s_configured = true;
        xSemaphoreGiveFromISR(s_tx_done, &woken);
        usbd_ep_start_read(busid, CDC_OUT_EP, s_ep_out, sizeof(s_ep_out));
    } else if (event == USBD_EVENT_DISCONNECTED || event == USBD_EVENT_RESET) {
        s_configured = false;
        xSemaphoreGiveFromISR(s_tx_done, &woken);
    }
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void cdc_bulk_out(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    BaseType_t woken = pdFALSE;
    if (nbytes) {
        /* Keep the session alive even if the tunnel task falls behind. */
        (void)xStreamBufferSendFromISR(s_rx, s_ep_out, nbytes, &woken);
    }
    usbd_ep_start_read(busid, ep, s_ep_out, sizeof(s_ep_out));
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void cdc_bulk_in(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)busid;
    (void)ep;
    (void)nbytes;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_tx_done, &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static struct usbd_endpoint cdc_out_ep = {.ep_addr = CDC_OUT_EP, .ep_cb = cdc_bulk_out};
static struct usbd_endpoint cdc_in_ep = {.ep_addr = CDC_IN_EP, .ep_cb = cdc_bulk_in};
static struct usbd_interface intf0;
static struct usbd_interface intf1;

esp_err_t tunnel_io_install(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    s_rx = xStreamBufferCreate(RX_POOL, 1);
    s_tx_done = xSemaphoreCreateBinary();
    if (!s_rx || !s_tx_done) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_tx_done);

    usbd_desc_register(0, &cdc_descriptor);
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &intf0));
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &intf1));
    usbd_add_endpoint(0, &cdc_out_ep);
    usbd_add_endpoint(0, &cdc_in_ep);
    if (usbd_initialize(0, ESP_USB_HS0_BASE, usbd_event_handler) != 0) {
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "USB High-Speed CDC-ACM root link ready serial=%s", s_serial);
    return ESP_OK;
}

int tunnel_io_read(void *buffer, size_t size, TickType_t ticks)
{
    if (!s_rx) {
        return -1;
    }
    return (int)xStreamBufferReceive(s_rx, buffer, size, ticks);
}

int tunnel_io_write(const void *buffer, size_t size, TickType_t ticks)
{
    /* The semaphore is released by the previous transfer's IN callback, so one
     * frame is always in flight and s_tx_buf is never overwritten early. */
    if (size == 0 || size > sizeof(s_tx_buf) || !s_tx_done) {
        return -1;
    }
    if (xSemaphoreTake(s_tx_done, ticks) != pdTRUE) {
        return 0;
    }
    if (!s_configured) {
        xSemaphoreGive(s_tx_done);
        return -1;
    }
    memcpy(s_tx_buf, buffer, size);
    if (usbd_ep_start_write(0, CDC_IN_EP, s_tx_buf, (uint32_t)size) < 0) {
        xSemaphoreGive(s_tx_done);
        return -1;
    }
    return (int)size;
}

bool tunnel_io_high_speed(void)
{
    return s_configured && s_high_speed;
}

#endif
