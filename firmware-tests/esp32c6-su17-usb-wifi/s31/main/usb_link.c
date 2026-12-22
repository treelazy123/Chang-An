// USB-OTG CDC-ACM descriptors follow firmware-tests/esp32s31-usb-throughput.
#include "usb_link.h"
#include <stdatomic.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "usbd_core.h"
#include "usbd_cdc_acm.h"

#define CDC_IN_EP 0x81
#define CDC_OUT_EP 0x01
#define CDC_INT_EP 0x83
#define CONFIG_SIZE (9 + CDC_ACM_DESCRIPTOR_LEN)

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
    (const char[]){0x09, 0x04}, "Espressif", "SU17 S31 Video", "SU17S31AP",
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

typedef struct {
    uint8_t bytes[512];
    uint32_t size, generation;
} feedback_t;

// Only the endpoint callbacks release DMA ownership. An idle host must not
// cause the video task to overwrite a transfer or restart the Wi-Fi AP.
static DMA_ATTR uint8_t tx[USB_BATCH_SIZE] __attribute__((aligned(64)));
static DMA_ATTR feedback_t rx __attribute__((aligned(64)));
static SemaphoreHandle_t tx_idle;
static QueueHandle_t feedback;
static atomic_uint mps, generation;
static atomic_bool opened;

bool link_ready(void)
{
    return mps != 0 && opened;
}

const char *link_speed(void)
{
    return mps == 512 ? "HS" : "FS";
}

void usbd_cdc_acm_set_dtr(uint8_t bus, uint8_t intf, bool dtr)
{
    if (atomic_exchange(&opened, dtr) != dtr) ++generation;
}

static void out_complete(uint8_t bus, uint8_t ep, uint32_t n)
{
    BaseType_t wake = pdFALSE;
    if (n && n <= sizeof(rx.bytes) && link_ready()) {
        rx.size = n;
        rx.generation = generation;
        if (xQueueSendFromISR(feedback, &rx, &wake) != pdTRUE) ++generation;
    }
    if (mps) usbd_ep_start_read(bus, ep, rx.bytes, sizeof(rx.bytes));
    if (wake) portYIELD_FROM_ISR();
}

static void in_complete(uint8_t bus, uint8_t ep, uint32_t n)
{
    const unsigned packet = mps;
    // Terminate exact bulk packet multiples so the host can deliver them now.
    if (packet && n && n % packet == 0 && usbd_ep_start_write(bus, ep, NULL, 0) == 0) return;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(tx_idle, &wake);
    if (wake) portYIELD_FROM_ISR();
}

static void usb_event(uint8_t bus, uint8_t event)
{
    if (event == USBD_EVENT_RESET || event == USBD_EVENT_DISCONNECTED) {
        mps = 0;
        opened = false;
        ++generation;
    } else if (event == USBD_EVENT_CONFIGURED) {
        mps = usbd_get_ep_mps(bus, CDC_IN_EP);
        ++generation;
        usbd_ep_start_read(bus, CDC_OUT_EP, rx.bytes, sizeof(rx.bytes));
        BaseType_t wake = pdFALSE;
        xSemaphoreGiveFromISR(tx_idle, &wake);
        if (wake) portYIELD_FROM_ISR();
    }
}

void link_start(void)
{
    static struct usbd_interface control_interface, data_interface;
    static struct usbd_endpoint out_ep = {.ep_addr = CDC_OUT_EP, .ep_cb = out_complete};
    static struct usbd_endpoint in_ep = {.ep_addr = CDC_IN_EP, .ep_cb = in_complete};
    tx_idle = xSemaphoreCreateBinary();
    feedback = xQueueCreate(8, sizeof(feedback_t));
    ESP_ERROR_CHECK(tx_idle && feedback ? ESP_OK : ESP_ERR_NO_MEM);
    usbd_desc_register(0, &descriptor);
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &control_interface));
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &data_interface));
    usbd_add_endpoint(0, &out_ep);
    usbd_add_endpoint(0, &in_ep);
    ESP_ERROR_CHECK(usbd_initialize(0, ESP_USB_HS0_BASE, usb_event) == 0 ? ESP_OK : ESP_FAIL);
}

bool link_send(const uint8_t *data, size_t size)
{
    const unsigned before = generation;
    if (!link_ready() || !size || size > sizeof(tx) ||
        xSemaphoreTake(tx_idle, pdMS_TO_TICKS(20)) != pdTRUE) return false;
    memcpy(tx, data, size);
    if (!link_ready() || generation != before ||
        usbd_ep_start_write(0, CDC_IN_EP, tx, size) < 0) {
        xSemaphoreGive(tx_idle);
        return false;
    }
    return true;
}

int link_read(uint8_t *data, size_t capacity)
{
    static unsigned previous;
    feedback_t item;
    if (xQueueReceive(feedback, &item, pdMS_TO_TICKS(50)) != pdTRUE) return 0;
    if (item.generation != generation || !link_ready()) return -1;
    // Discard a partial line left over from the previous connection.
    size_t start = previous != item.generation ? 1 : 0;
    previous = item.generation;
    if (item.size + start > capacity) return -1;
    if (start) data[0] = '\n';
    memcpy(data + start, item.bytes, item.size);
    return item.size + start;
}
