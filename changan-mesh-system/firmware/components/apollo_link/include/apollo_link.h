#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

/* Apollo image wire layout (little-endian), as encoded by the Apollo STM32N6
 * spi_link component and received here as an SPI slave:
 *   [0]      magic 0x01
 *   [1]      format 3 (VL53L9), 4 (Y8 preview) or 5 (Y8 tile)
 *   [2..5]   sequence (LE)
 *   [6..9]   camera_ms (LE)
 *   [10..13] payload_len = 14900
 *   [14..]   payload (raw L9 CSI, Y8 preview or Y8 tile)
 *   [14914]  CRC32/ISO-HDLC over header + payload
 *   [14918]  2 B zero padding -> 14920 on the SPI wire
 */
#define APOLLO_DPT_MAGIC          0x01U
#define APOLLO_Y8_TILE_FORMAT     5U  /* VD55G1, 18 rows per transfer */
#define APOLLO_Y8_FORMAT          4U  /* Y8, legacy 140x105 or packed 130x114 with Y8P2 trailer */
#define APOLLO_DPT_FORMAT         3U
#define APOLLO_DPT_HEADER_BYTES   14U
#define APOLLO_DPT_PAYLOAD_BYTES  14900U
#define APOLLO_DPT_CRC_BYTES      4U
#define APOLLO_DPT_FRAME_BYTES    (APOLLO_DPT_HEADER_BYTES + APOLLO_DPT_PAYLOAD_BYTES + APOLLO_DPT_CRC_BYTES) /* 14918 */
#define APOLLO_DPT_SPI_BYTES      ((APOLLO_DPT_FRAME_BYTES + 3U) & ~3U) /* 14920 */

/* Apollo (STM32N6) is SPI master: SCK=GPIO6, MOSI=GPIO7, active-low CS=GPIO4;
 * MISO is unconnected. Match the wiring the master firmware uses. */
#define APOLLO_GPIO_SCK           6
#define APOLLO_GPIO_MOSI          7
#define APOLLO_GPIO_CS            4

/* DMA frame buffers kept in flight; two are enough for the 2-3 fps Apollo
 * stream (each frame is re-armed within a few ms of completion). */
#define APOLLO_FRAME_COUNT        2
#define APOLLO_RX_BUFFER_BYTES    (APOLLO_DPT_SPI_BYTES + 4U)

/* Sink called on every validated depth frame. `frame` points at APOLLO_DPT_FRAME_BYTES
 * (header + payload + CRC) and stays valid only for the duration of the call. */
typedef void (*apollo_link_sink_fn)(void *ctx, const uint8_t *frame, size_t len, uint32_t sequence);

/* True for status/diagnostic DPT frames (status/DIAG magic or startup probes).
 * Callers that upload only depth images use this to skip them. */
bool apollo_link_frame_is_diag(const uint8_t *frame);

/* Start the SPI slave receiver. Spawns a dedicated task, so call from a task
 * context once. On failure the caller's image path should stay disabled. */
esp_err_t apollo_link_start(apollo_link_sink_fn sink, void *ctx);
