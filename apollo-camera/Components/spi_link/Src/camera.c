/* VD55G1 snapshots over the existing fixed-length Apollo SPI link. */
#include "board_sensor.h"
#if FEATURE_VD55G1
#include "board_csi.h"
#include "cmsis_os2.h"
#include "dcmipp.h"
#include "dpt_codec.h"
#include "frame_stream.h"
#include "i2c.h"
#include "vd55g1_stm32.h"
#include <string.h>

#ifndef APOLLO_VIDEO
#define APOLLO_VIDEO 0
#endif
#if APOLLO_VIDEO
#if APOLLO_H264
#include "apollo_h264.h"
__asm__(".ident \"ApolloAVC=804x704\"");
__asm__(".ident \"ApolloVideo=H264\"");
#else
#include "y8_preview.h"
__asm__(".ident \"ApolloVideo=Y8\"");
#endif
#define PREVIEW_PERIOD_MS 50U
#endif

#define WIDTH 804U
#define HEIGHT 704U
#define STRIDE 832U
#define TILE_ROWS 18U
#define TILE_COUNT ((HEIGHT + TILE_ROWS - 1U) / TILE_ROWS)
/* No MISO on Power Deck. Leave time for C6 USB output between tiles. */
#ifndef CAMERA_TILE_PERIOD_MS
#define CAMERA_TILE_PERIOD_MS 30U
#endif
_Static_assert(4U + WIDTH * TILE_ROWS <= DPT_PAYLOAD_SIZE, "tile too large");
_Static_assert(STRIDE == ((WIDTH + 31U) & ~31U), "Pipe1 pitch mismatch");

#if APOLLO_H264
_Static_assert(AVC_WIDTH == WIDTH && 2 * AVC_HALF == HEIGHT && AVC_PITCH == STRIDE,
               "VENC strips must cover the complete snapshot");
#endif
static uint8_t image[HEIGHT][STRIDE] __attribute__((aligned(32)));
static uint8_t payload[DPT_PAYLOAD_SIZE];
static uint8_t wire[DPT_WIRE_SIZE] __attribute__((aligned(32)));
static board_spi_t bus;
static spi_link_t link;
static frame_stream_t stream;
static frame_meta_t meta = { .format = Y8_TILE_FORMAT };

static int camera_board_init(void)
{
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();
    HAL_GPIO_ConfigPinAttributes(GPIOA, GPIO_PIN_1 | GPIO_PIN_8, GPIO_PIN_SEC | GPIO_PIN_NPRIV);
    HAL_GPIO_ConfigPinAttributes(GPIOC, GPIO_PIN_1, GPIO_PIN_SEC | GPIO_PIN_NPRIV);
    HAL_GPIO_ConfigPinAttributes(GPIOE, GPIO_PIN_5, GPIO_PIN_SEC | GPIO_PIN_NPRIV);
    GPIO_InitTypeDef reset = { .Pin = GPIO_PIN_1, .Mode = GPIO_MODE_OUTPUT_PP,
                               .Pull = GPIO_NOPULL, .Speed = GPIO_SPEED_FREQ_LOW };
    HAL_GPIO_WritePin(GPIOA, GPIO_PIN_1, GPIO_PIN_RESET);
    HAL_GPIO_Init(GPIOA, &reset);
    (void)board_csi_select(BOARD_SENSOR_CAM0);

    /* Keep the existing FSBL usable. MCO1 routes the 48 MHz HSE to PA8. */
    RCC_OscInitTypeDef osc = {0};
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState = RCC_HSE_ON;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) return -1;
    HAL_RCC_MCOConfig(RCC_MCO1, RCC_MCO1SOURCE_HSE, RCC_MCODIV_4);
    MX_I2C1_Init();
    return 0;
}

static void report_error(uint8_t stage, int32_t code)
{
    memset(payload, 0, sizeof(payload));
    payload[0] = 0xff;
    payload[1] = stage;
    memcpy(payload + 4, &code, sizeof(code));
    uint32_t errors = hdcmipp.ErrorCode;
    memcpy(payload + 8, &errors, sizeof(errors));
    uint32_t csi = CSI->SR0;
    memcpy(payload + 12, &csi, sizeof(csi));
    meta.timestamp_ms = HAL_GetTick();
    (void)frame_stream_send(&stream, payload, sizeof(payload), &meta);
    osDelay(osKernelGetTickFreq());
}

#if APOLLO_VIDEO
#if APOLLO_H264
/* Keep format 4 for existing C6 bridges. A trailer identifies each piece of
 * the Annex B access unit, including SPS/PPS on every IDR. */
static int send_avc(const uint8_t *data, unsigned length, unsigned half, uint32_t *last_send, int have_sent)
{
    const unsigned chunk = DPT_PAYLOAD_SIZE - 8U;
    const unsigned count = (length + chunk - 1U) / chunk;
    frame_meta_t preview = meta;
    preview.format = Y8_FORMAT;
    for (unsigned i = 0; i < count; ++i) {
        unsigned n = length < chunk ? length : chunk;
        memcpy(payload, data, n);
        memset(payload + n, 0, chunk - n);
        payload[chunk] = (uint8_t)n;
        payload[chunk + 1] = (uint8_t)(n >> 8);
        payload[chunk + 2] = i;
        payload[chunk + 3] = count;
        memcpy(payload + chunk + 4, half ? "AV4B" : "AV4T", 4);
        if (i || have_sent) {
            const uint32_t period = (CAMERA_TILE_PERIOD_MS * osKernelGetTickFreq() + 999U) / 1000U;
            uint32_t elapsed = osKernelGetTickCount() - *last_send;
            if (elapsed < period) osDelay(period - elapsed);
        }
        *last_send = osKernelGetTickCount();
        int rc = frame_stream_send(&stream, payload, sizeof(payload), &preview);
        if (rc) return rc;
        data += n;
        length -= n;
    }
    return 0;
}
#else
static int send_image(void)
{
    /* One independently decodable image per existing format-4 packet.
     * Keep meta.format at 5 for stage error reports. */
    frame_meta_t preview = meta;
    preview.format = Y8_FORMAT;
    /* Payload is independent of the DMA buffer while SPI is active. */
    return frame_stream_send(&stream, payload, sizeof(payload), &preview);
}
#endif
#else
static int send_image(void)
{
    for (unsigned i = 0; i < TILE_COUNT; ++i) {
#ifndef CAMERA_TILE_INTERVAL_MS
        uint32_t start = osKernelGetTickCount();
#endif
        const unsigned first = i * TILE_ROWS;
        const unsigned left = HEIGHT - first;
        const unsigned rows = left < TILE_ROWS ? left : TILE_ROWS;
        memset(payload, 0, sizeof(payload));
        payload[0] = i;
        payload[1] = TILE_COUNT;
        payload[2] = rows;
        for (unsigned j = 0; j < rows; ++j) {
            memcpy(payload + 4U + j * WIDTH, image[first + j], WIDTH);
        }
        int rc = frame_stream_send(&stream, payload, sizeof(payload), &meta);
        if (rc) return rc;
#ifdef CAMERA_TILE_INTERVAL_MS
        /* Preserve the legacy post-transfer delay override. */
        osDelay((CAMERA_TILE_INTERVAL_MS * osKernelGetTickFreq() + 999U) / 1000U);
#else
        /* Count encoding and blocking SPI time toward the period. Never
         * burst to catch up if a transfer exceeds its budget. */
        uint32_t period = (CAMERA_TILE_PERIOD_MS * osKernelGetTickFreq() + 999U) / 1000U;
        uint32_t elapsed = osKernelGetTickCount() - start;
        osDelay(elapsed < period ? period - elapsed : 1U);
#endif
    }
    return 0;
}

#endif

void camera_task(void *argument)
{
    (void)argument;
    if (spi_link_init(&link, &bus) || spi_link_start(&link) ||
        frame_stream_init(&stream, &link, &g_dpt_codec, NULL, wire, sizeof(wire), sizeof(payload))) {
        Error_Handler();
    }
    while (camera_board_init()) report_error(1, -1);
#if APOLLO_H264
    int venc_rc = apollo_h264_init();
    while (venc_rc) report_error(9, venc_rc);
#endif
    for (;;) {
        if (HAL_GPIO_ReadPin(board_csi_mux_port(cam0), board_csi_mux_pin(cam0)) !=
            board_csi_mux_level(cam0)) {
            report_error(7, -1);
            continue;
        }
        int rc = DCMIPP_ReinitCSI();
        if (rc != HAL_OK) {
            report_error(8, rc);
            HAL_DCMIPP_DeInit(&hdcmipp);
            MX_DCMIPP_Init();
            continue;
        }
        rc = vd55g1_stm32_init(0, VD55G1_STM32_RES_FULL_804_704, 30, VD55G1_STM32_FLIP_NONE);
        if (rc) {
            report_error(2, rc);
            continue;
        }
        vd55g1_stm32_set_resume_enabled(1);
        vd55g1_stm32_set_stop_poll_ms(2);
        int started = 0;
#if APOLLO_VIDEO
        uint32_t last_send = 0;
        int have_sent = 0;
#endif
        for (;;) {
#if APOLLO_VIDEO
            if (!started)
#endif
            {
                SCB_CleanInvalidateDCache_by_Addr((uint32_t *)image, sizeof(image));
                rc = vd55g1_stm32_pipe_start(&image[0][0], STRIDE, WIDTH, HEIGHT);
                if (rc) { report_error(3, rc); break; }
            }
            if (!started) {
                rc = vd55g1_stm32_start();
                if (rc) { report_error(4, rc); break; }
                started = 1;
            }
            const uint32_t begin = HAL_GetTick();
            while (!vd55g1_stm32_take_frame()) {
                if (HAL_GetTick() - begin >= 500U) { rc = -1; break; }
                osDelay(1);
            }
            const uint32_t packet_errors = DCMIPP_CSI_FLAG_SYNCERR | DCMIPP_CSI_FLAG_WDERR |
                DCMIPP_CSI_FLAG_SPKTERR | DCMIPP_CSI_FLAG_IDERR |
                DCMIPP_CSI_FLAG_ECCERR | DCMIPP_CSI_FLAG_CRCERR;
            if (rc || (hdcmipp.ErrorCode & ~HAL_DCMIPP_CSI_ERROR_CECC) ||
                (CSI->SR0 & packet_errors)) {
                report_error(5, rc);
                break;
            }
            meta.timestamp_ms = HAL_GetTick();
            ++meta.sequence;
            SCB_InvalidateDCache_by_Addr((uint32_t *)image, sizeof(image));
#if APOLLO_VIDEO
#if APOLLO_H264
            const uint8_t *access_unit;
            /* The two IDRs share one output buffer. Send the top before
             * encoding the bottom, and rearm DMA only after both reads. */
            int bytes = apollo_h264_encode(image, &access_unit);
            if (bytes <= 0) { report_error(10, bytes); break; }
            rc = send_avc(access_unit, (unsigned)bytes, 0, &last_send, have_sent);
            if (rc) { report_error(6, rc); break; }
            bytes = apollo_h264_encode(image + AVC_HALF, &access_unit);
            if (bytes <= 0) { report_error(10, bytes); break; }
#else
            y8_preview(payload, image);
            const uint32_t period = (PREVIEW_PERIOD_MS * osKernelGetTickFreq() + 999U) / 1000U;
            const uint32_t elapsed = osKernelGetTickCount() - last_send;
            if (have_sent && elapsed < period) osDelay(period - elapsed);
            last_send = osKernelGetTickCount();
#endif
            /* Snapshot memory is now free for DMA during the final send. */
            int arm_rc = vd55g1_stm32_pipe_start(&image[0][0], STRIDE, WIDTH, HEIGHT);
            have_sent = 1;
#endif
#if APOLLO_H264
            rc = send_avc(access_unit, (unsigned)bytes, 1, &last_send, 1);
#else
            rc = send_image();
#endif
            if (rc) report_error(6, rc);
#if APOLLO_VIDEO
            if (arm_rc) { report_error(3, arm_rc); break; }
#endif
        }
        (void)vd55g1_stm32_pipe_stop();
        (void)vd55g1_stm32_stop();
        (void)vd55g1_stm32_deinit();
        HAL_DCMIPP_DeInit(&hdcmipp);
        MX_DCMIPP_Init();
    }
}
#endif
