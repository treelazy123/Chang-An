#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/spi_slave.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "driver/gpio.h"
#include "apollo_link.h"
#include "apollo_power.h"

static const char *TAG = "apollo_link";

static spi_slave_transaction_t s_trans[APOLLO_FRAME_COUNT];
static uint8_t *s_frame[APOLLO_FRAME_COUNT];
static apollo_link_sink_fn s_sink;
static void *s_sink_ctx;
static bool s_started;

/* Stream each real depth frame as large base64 chunks through the USB
 * Serial/JTAG driver (interrupt-driven TX ring buffer). 768 raw bytes ->
 * 1024 base64 chars keeps a full frame at ~20 lines and well under one frame
 * period at the 400 kHz I2C rate (~508 ms). Diagnostic/status frames only carry
 * useful data in the first 640 payload bytes, so they are dumped compactly. */
#define APOLLO_DUMP_PERIOD_MS 5000U
#define APOLLO_DUMP_RAW_CHUNK 768U   /* multiple of 3 -> 1024 base64 chars */
#define APOLLO_DIAG_PAYLOAD_BYTES 640U
#define APOLLO_DIAG_BYTES (APOLLO_DPT_HEADER_BYTES + APOLLO_DIAG_PAYLOAD_BYTES)
static char s_dump_b64[APOLLO_DUMP_RAW_CHUNK / 3U * 4U + 1U];
static char s_dump_line[64U + sizeof(s_dump_b64)];
/* Ownership passes free -> RX -> pending -> USB -> free. */
static QueueHandle_t s_free, s_pending;
static TaskHandle_t s_monitor_task;
static volatile uint32_t s_usb_drops;
static uint32_t s_usb_errors;
#define TILE_CHUNK 512U
static volatile uint32_t s_frames_ok;
static volatile uint32_t s_bad_len;
static volatile uint32_t s_bad_crc;
static volatile uint32_t s_last_seq;
static volatile uint32_t s_last_frame_ms;
static volatile uint32_t s_last_real_frame_ms;
static volatile bool s_have_real_frame;
static uint32_t s_last_dump_ms;
static uint32_t s_pin_samples;
static uint32_t s_pin_cs_low;
static uint32_t s_pin_sck_high;
static uint32_t s_pin_mosi_high;

static uint32_t now_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

_Static_assert((APOLLO_DPT_SPI_BYTES % 4U) == 0U, "SPI DMA wire length must be word aligned");
_Static_assert(APOLLO_DPT_FRAME_BYTES == 14918U, "DPT format 3 frame must be 14918 bytes");

static uint32_t u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t frame_sequence(const uint8_t *frame) { return u32_le(frame + 2); }

bool apollo_link_frame_is_diag(const uint8_t *frame) {
    if (frame[1] != APOLLO_DPT_FORMAT) return false;
    uint32_t magic = u32_le(frame + APOLLO_DPT_HEADER_BYTES);
    if (magic == 0x53544154U || magic == 0x44494147U) return true;
    /* Startup stage probes (0x5A/0x5D/0xEE) carry no payload magic; still
     * diagnostic frames whose useful data fits in the compact prefix. */
    uint32_t tag = frame_sequence(frame) >> 24;
    return tag == 0x5AU || tag == 0x5DU || tag == 0xEEU;
}

static uint32_t crc32(const uint8_t *p, size_t n) {
    static const uint32_t nibble[16] = {
        0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU,
        0x76dc4190U, 0x6b6b51f4U, 0x4db26158U, 0x5005713cU,
        0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
        0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU
    };
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ nibble[crc & 15U];
        crc = (crc >> 4) ^ nibble[crc & 15U];
    }
    return crc ^ 0xFFFFFFFFU;
}

static bool frame_valid(const uint8_t *p) {
    if (p[0] != APOLLO_DPT_MAGIC || (p[1] != APOLLO_DPT_FORMAT && p[1] != APOLLO_Y8_FORMAT &&
        p[1] != APOLLO_Y8_TILE_FORMAT) ||
        u32_le(p + 10) != APOLLO_DPT_PAYLOAD_BYTES) {
        return false;
    }
    for (unsigned i = APOLLO_DPT_FRAME_BYTES; i < APOLLO_DPT_SPI_BYTES; ++i) {
        if (p[i] != 0U) return false;   /* transport padding must be zero */
    }
    return crc32(p, APOLLO_DPT_FRAME_BYTES - APOLLO_DPT_CRC_BYTES) ==
           u32_le(p + APOLLO_DPT_FRAME_BYTES - APOLLO_DPT_CRC_BYTES);
}

static bool queue_frame(uint8_t id) {
    spi_slave_transaction_t *trans = &s_trans[id];
    memset(trans, 0, sizeof(*trans));
    /* One guard word beyond the wire length rejects overlong CS transactions. */
    trans->length = APOLLO_RX_BUFFER_BYTES * 8U;
    trans->rx_buffer = s_frame[id];
    trans->user = (void *)(uintptr_t)id;
    return spi_slave_queue_trans(SPI2_HOST, trans, 0) == ESP_OK;
}

static size_t base64_encode(const uint8_t *src, size_t n, char *out) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1U < n) v |= (uint32_t)src[i + 1U] << 8;
        if (i + 2U < n) v |= src[i + 2U];
        out[o++] = alphabet[(v >> 18) & 63U];
        out[o++] = alphabet[(v >> 12) & 63U];
        out[o++] = (i + 1U < n) ? alphabet[(v >> 6) & 63U] : '=';
        out[o++] = (i + 2U < n) ? alphabet[v & 63U] : '=';
    }
    out[o] = '\0';
    return o;
}

static bool usb_write_all(const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = usb_serial_jtag_write_bytes(data + off, len - off, pdMS_TO_TICKS(100));
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

static bool dump_write_line(const char *kind, const char *payload) {
    int n;
    if (payload && payload[0]) {
        n = snprintf(s_dump_line, sizeof(s_dump_line), "I (1) %s: %s %s\r\n",
                     TAG, kind, payload);
    } else {
        n = snprintf(s_dump_line, sizeof(s_dump_line), "I (1) %s: %s\r\n", TAG, kind);
    }
    if (n <= 0 || (size_t)n >= sizeof(s_dump_line)) return false;
    return usb_write_all(s_dump_line, (size_t)n);
}

static bool uses_binary_usb(const uint8_t *frame) {
    if (frame[1] == APOLLO_Y8_TILE_FORMAT || frame[1] == APOLLO_Y8_FORMAT) return true;
    /* Compact diagnostics only populate the prefix of a reused slot. */
    if (apollo_link_frame_is_diag(frame)) return false;
    const uint8_t *payload = frame + APOLLO_DPT_HEADER_BYTES;
    return !memcmp(payload + 14742, "DIAG", 4) && payload[14798] == 'V' &&
           (payload[14799] == 'C' || payload[14799] == '2');
}

/* A single driver write per record. Escape LF and ESC so normal log
 * lines can be interspersed. The original DPT CRC covers all records. */

static bool write_binary(const uint8_t *frame) {
    unsigned char *line = (unsigned char *)s_dump_line;
    _Static_assert(sizeof(s_dump_line) >= 2 * TILE_CHUNK + 6, "tile record");
    for (size_t off = 0; off < APOLLO_DPT_FRAME_BYTES; off += TILE_CHUNK) {
        memcpy(line, "\n\0Y5", 4);
        line[4] = 0x40 + off / TILE_CHUNK;
        size_t n = 5;
        for (size_t i = off; i < off + TILE_CHUNK && i < APOLLO_DPT_FRAME_BYTES; ++i) {
            uint8_t c = frame[i];
            if (c == '\n' || c == 0x1b) {
                line[n++] = 0x1b;
                c ^= 0x20;
            }
            line[n++] = c;
        }
        line[n++] = '\n';
        if (!usb_write_all(s_dump_line, n)) return false;
    }
    return true;
}

static bool write_dump(const uint8_t *frame) {
    if (uses_binary_usb(frame)) return write_binary(frame);
    bool compact = apollo_link_frame_is_diag(frame);
    unsigned total = compact ? APOLLO_DIAG_BYTES : APOLLO_DPT_FRAME_BYTES;
    ESP_LOGI(TAG, "%s seq=%lu bytes=%u",
             compact ? "DPT_DIAG_B64_BEGIN" : "DPT_B64_BEGIN",
             (unsigned long)frame_sequence(frame), total);
    for (size_t off = 0; off < total; off += APOLLO_DUMP_RAW_CHUNK) {
        size_t n = total - off;
        if (n > APOLLO_DUMP_RAW_CHUNK) n = APOLLO_DUMP_RAW_CHUNK;
        base64_encode(frame + off, n, s_dump_b64);
        if (!dump_write_line(compact ? "DPT_DIAG_B64" : "DPT_B64", s_dump_b64))
            return false;
    }
    ESP_LOGI(TAG, "%s", compact ? "DPT_DIAG_B64_END" : "DPT_B64_END");
    return true;
}

static void monitor_task(void *arg) {
    (void)arg;
    uint32_t prev_frames = 0;
    uint32_t prev_ms = now_ms();
    uint32_t last_power_warn_ms = 0;
    bool power_checked = false;
    bool power_ready = false;
    unsigned slots = 0;
    uint32_t max_binary_ms = 0;
    uint8_t *frame;
    for (;;) {
        TickType_t wait = usb_serial_jtag_is_connected()
            ? pdMS_TO_TICKS(10) : pdMS_TO_TICKS(1000);
        if (!uxQueueMessagesWaiting(s_pending)) ulTaskNotifyTake(pdTRUE, wait);
        uint32_t now = now_ms();
        bool connected = usb_serial_jtag_is_connected();
        if (connected) {
            s_pin_samples++;
            if (gpio_get_level(APOLLO_GPIO_CS) == 0) s_pin_cs_low++;
            if (gpio_get_level(APOLLO_GPIO_SCK) != 0) s_pin_sck_high++;
            if (gpio_get_level(APOLLO_GPIO_MOSI) != 0) s_pin_mosi_high++;
        }
        if (xQueueReceive(s_pending, &frame, 0) == pdTRUE) {
            /* Reserve a second slot for binary streams, leaving headroom for Mesh. */
            if (connected && slots == 1 && uses_binary_usb(frame) &&
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >
                    APOLLO_DPT_FRAME_BYTES + 32768U) {
                uint8_t *extra = heap_caps_malloc(APOLLO_DPT_FRAME_BYTES,
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (extra) {
                    xQueueSend(s_free, &extra, 0);
                    slots++;
                }
            }
            if (connected) {
                uint32_t start = now_ms();
                if (!write_dump(frame)) s_usb_errors++;
                uint32_t elapsed = now_ms() - start;
                if (uses_binary_usb(frame) && elapsed > max_binary_ms)
                    max_binary_ms = elapsed;
            }
            xQueueSend(s_free, &frame, 0);
        }
        if (!connected) {
            prev_frames = s_frames_ok;
            prev_ms = now;
            continue;
        }
        if (!slots) {
            frame = heap_caps_malloc(APOLLO_DPT_FRAME_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (frame) {
                xQueueSend(s_free, &frame, 0);
                slots++;
            }
        }
        if (!power_checked) {
            power_ready = apollo_power_init();
            power_checked = true;
            last_power_warn_ms = now;
        }
        if ((uint32_t)(now - prev_ms) >= 1000U) {
            uint32_t frames = s_frames_ok;
            uint32_t elapsed_ms = now - prev_ms;
            uint32_t delta = frames - prev_frames;
            int fps_x10 = elapsed_ms > 0
                ? (int)(((uint64_t)delta * 10000ULL + elapsed_ms / 2) / elapsed_ms)
                : 0;
            long long age_ms = frames
                ? (long long)(now - s_last_frame_ms)
                : -1LL;
            ESP_LOGI(TAG, "STAT frames=%lu fps=%d.%d bad_len=%lu bad_crc=%lu last_seq=%lu age_ms=%lld usb_drop=%lu usb_err=%lu slots=%u usb_peak_ms=%lu",
                     (unsigned long)frames, fps_x10 / 10, fps_x10 % 10,
                     (unsigned long)s_bad_len, (unsigned long)s_bad_crc,
                     (unsigned long)s_last_seq, age_ms,
                     (unsigned long)s_usb_drops, (unsigned long)s_usb_errors, slots, (unsigned long)max_binary_ms);
            max_binary_ms = 0;
            ESP_LOGI(TAG, "PIN samples=%lu cs_low=%lu sck_high=%lu mosi_high=%lu cs=%d sck=%d mosi=%d",
                     (unsigned long)s_pin_samples, (unsigned long)s_pin_cs_low,
                     (unsigned long)s_pin_sck_high, (unsigned long)s_pin_mosi_high,
                     gpio_get_level(APOLLO_GPIO_CS), gpio_get_level(APOLLO_GPIO_SCK),
                     gpio_get_level(APOLLO_GPIO_MOSI));
            if (power_ready) {
                float vbus = 0.0f, shunt = 0.0f, current_ma = 0.0f, power_mw = 0.0f;
                if (apollo_power_read(&vbus, &shunt, &current_ma, &power_mw)) {
                    ESP_LOGI("apollo_power", "POWER Vbus=%.3fV shunt=%.2fmV I=%.1fmA P=%.1fmW",
                             vbus, shunt, current_ma, power_mw);
                } else {
                    ESP_LOGW("apollo_power", "POWER read failed");
                }
            } else if ((uint32_t)(now - last_power_warn_ms) >= 10000U) {
                ESP_LOGW("apollo_power", "INA226 unavailable (SDA=GPIO19 SCL=GPIO18)");
                last_power_warn_ms = now;
            }
            prev_frames = frames;
            prev_ms = now;
        }
    }
}

static void rx_task(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < APOLLO_FRAME_COUNT; ++i) {
        if (!queue_frame((uint8_t)i)) {
            ESP_LOGE(TAG, "initial SPI queue failed");
            vTaskDelete(NULL);
            return;
        }
    }
    s_last_dump_ms = now_ms() - 1000U;
    for (;;) {
        spi_slave_transaction_t *done = NULL;
        if (spi_slave_get_trans_result(SPI2_HOST, &done, portMAX_DELAY) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        uint8_t id = (uint8_t)(uintptr_t)done->user;
        if (done->trans_len != APOLLO_DPT_SPI_BYTES * 8U) {
            s_bad_len++;
        } else if (!frame_valid(s_frame[id])) {
            s_bad_crc++;
        } else {
            uint32_t seq = frame_sequence(s_frame[id]);
            uint32_t now = now_ms();
            s_frames_ok++;
            s_last_seq = seq;
            s_last_frame_ms = now;
            /* The MQTT sink currently names and decodes depth frames only. */
            if (s_sink && s_frame[id][1] == APOLLO_DPT_FORMAT) {
                s_sink(s_sink_ctx, s_frame[id], APOLLO_DPT_FRAME_BYTES, seq);
            }
            bool compact = apollo_link_frame_is_diag(s_frame[id]);
            if (!compact) {
                s_last_real_frame_ms = now;
                s_have_real_frame = true;
            }
            /* Real depth frames are dumped as soon as the previous dump ends
             * (every frame at 400 kHz I2C). Status frames still avoid consuming
             * the dump slot while real frames flow, and fall back to the 5 s
             * cadence only when no real frame has arrived recently. */
            bool real_recent = s_have_real_frame &&
                (uint32_t)(now - s_last_real_frame_ms) < 2000U;
            bool dump_ready = !compact ||
                (!real_recent &&
                 (uint32_t)(now - s_last_dump_ms) >= APOLLO_DUMP_PERIOD_MS);
            if (dump_ready && usb_serial_jtag_is_connected()) {
                uint8_t *buf;
                if (xQueueReceive(s_free, &buf, 0) == pdTRUE) {
                    memcpy(buf, s_frame[id], compact ? APOLLO_DIAG_BYTES : APOLLO_DPT_FRAME_BYTES);
                    xQueueSend(s_pending, &buf, 0);
                    s_last_dump_ms = now;
                    xTaskNotifyGive(s_monitor_task);
                } else if (!compact) {
                    s_usb_drops++;
                }
            }
        }
        queue_frame(id);   /* re-arm the buffer for the next frame */
    }
}

esp_err_t apollo_link_start(apollo_link_sink_fn sink, void *ctx) {
    if (s_started) return ESP_ERR_INVALID_STATE;
    s_sink = sink;
    s_sink_ctx = ctx;

    /* The default VFS console writes one character at a time through the tiny
     * USB-Serial/JTAG TX FIFO (~10 KB/s). Install the interrupt-driven driver
     * with a TX ring buffer large enough for batched base64 dump lines without
     * reserving an extra 8 KiB of scarce internal heap on the C6 leaf. */
    usb_serial_jtag_driver_config_t usb_cfg = {
        .rx_buffer_size = 512,
        .tx_buffer_size = 8192,
    };
    esp_err_t usb_err = usb_serial_jtag_driver_install(&usb_cfg);
    if (usb_err != ESP_OK && usb_err != ESP_ERR_INVALID_STATE) {
        return usb_err;
    }
    usb_serial_jtag_vfs_use_driver();

    const spi_bus_config_t bus = {
        .mosi_io_num = APOLLO_GPIO_MOSI,
        .miso_io_num = -1,   /* RX only; no MISO wire */
        .sclk_io_num = APOLLO_GPIO_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = APOLLO_RX_BUFFER_BYTES,
        .flags = SPICOMMON_BUSFLAG_GPIO_PINS,
    };
    const spi_slave_interface_config_t slave = {
        .spics_io_num = APOLLO_GPIO_CS,
        .queue_size = APOLLO_FRAME_COUNT,
        .mode = 0,
    };
    esp_err_t err = spi_slave_initialize(SPI2_HOST, &bus, &slave, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    /* All three C6 signal pins are inputs; CS must idle high at startup. */
    err = gpio_set_pull_mode(APOLLO_GPIO_CS, GPIO_PULLUP_ONLY);
    if (err == ESP_OK) err = gpio_set_pull_mode(APOLLO_GPIO_SCK, GPIO_PULLDOWN_ONLY);
    if (err == ESP_OK) err = gpio_set_pull_mode(APOLLO_GPIO_MOSI, GPIO_PULLDOWN_ONLY);
    if (err != ESP_OK) { spi_slave_free(SPI2_HOST); return err; }

    for (unsigned i = 0; i < APOLLO_FRAME_COUNT; ++i) {
        s_frame[i] = heap_caps_malloc(APOLLO_RX_BUFFER_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_frame[i]) { spi_slave_free(SPI2_HOST); return ESP_ERR_NO_MEM; }
    }

    s_free = xQueueCreate(2, sizeof(uint8_t *));
    s_pending = xQueueCreate(2, sizeof(uint8_t *));
    if (!s_free || !s_pending ||
        xTaskCreate(monitor_task, "apollo_mon", 4096, NULL, 2, &s_monitor_task) != pdPASS ||
        xTaskCreate(rx_task, "apollo_rx", 4096, NULL, 6, NULL) != pdPASS) {
        if (s_monitor_task) {
            vTaskDelete(s_monitor_task);
            s_monitor_task = NULL;
        }
        if (s_free) vQueueDelete(s_free);
        if (s_pending) vQueueDelete(s_pending);
        spi_slave_free(SPI2_HOST);
        for (unsigned i = 0; i < APOLLO_FRAME_COUNT; ++i) heap_caps_free(s_frame[i]);
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    if (usb_serial_jtag_is_connected()) {
        ESP_LOGI(TAG, "SPI slave ready (SCK=%d MOSI=%d CS=%d frame=%uB)",
                 APOLLO_GPIO_SCK, APOLLO_GPIO_MOSI, APOLLO_GPIO_CS,
                 (unsigned)APOLLO_DPT_SPI_BYTES);
    }
    return ESP_OK;
}
