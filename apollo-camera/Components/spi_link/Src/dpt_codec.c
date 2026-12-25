/**
 *******************************************************************************
 * @file    dpt_codec.c
 * @brief   DPT format 3 的字节级实现（纯函数，可在 PC 上单测）
 *******************************************************************************
 */

#include <string.h>

#include "dpt_codec.h"

_Static_assert(DPT_FORMAT == 3U, "DPT format 版本变化必须同步接收端");
_Static_assert(DPT_PAYLOAD_SIZE == 14900U, "当前接收端写死 14900 B 载荷");
_Static_assert(DPT_WIRE_SIZE == 14920U, "线上总长必须是 14920 B");
_Static_assert(DPT_WIRE_SIZE <= UINT16_MAX, "HAL SPI 长度域是 uint16_t");

static void put_u32_le(uint8_t *dest, uint32_t value)
{
    dest[0] = (uint8_t)(value);
    dest[1] = (uint8_t)(value >> 8U);
    dest[2] = (uint8_t)(value >> 16U);
    dest[3] = (uint8_t)(value >> 24U);
}

uint32_t dpt_crc32(const uint8_t *data, size_t size)
{
    static const uint32_t nibble[16] = {
        0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU,
        0x76dc4190U, 0x6b6b51f4U, 0x4db26158U, 0x5005713cU,
        0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
        0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU
    };
    uint32_t crc = 0xFFFFFFFFU;

    for (size_t i = 0U; i < size; ++i) {
        crc ^= data[i];
        crc = (crc >> 4U) ^ nibble[crc & 15U];
        crc = (crc >> 4U) ^ nibble[crc & 15U];
    }
    return crc ^ 0xFFFFFFFFU;
}

static int dpt_encode(void *ctx, const uint8_t *payload, size_t payload_len,
                      const frame_meta_t *meta, uint8_t *wire)
{
    uint32_t crc;

    (void)ctx;
    if (payload == NULL || meta == NULL || wire == NULL) {
        return FRAME_ERR_ARG;
    }
    if (payload_len != DPT_PAYLOAD_SIZE) {
        return FRAME_ERR_SIZE;
    }

    wire[0] = 0x01U;
    wire[1] = (meta->format == Y8_TILE_FORMAT || meta->format == Y8_FORMAT)
                  ? (uint8_t)meta->format : DPT_FORMAT;
    put_u32_le(&wire[2], meta->sequence);
    put_u32_le(&wire[6], meta->timestamp_ms);
    put_u32_le(&wire[10], (uint32_t)DPT_PAYLOAD_SIZE);

    memcpy(&wire[DPT_HEADER_SIZE], payload, payload_len);

    crc = dpt_crc32(wire, DPT_HEADER_SIZE + DPT_PAYLOAD_SIZE);
    put_u32_le(&wire[DPT_HEADER_SIZE + DPT_PAYLOAD_SIZE], crc);

    memset(&wire[DPT_FRAME_SIZE], 0, DPT_WIRE_SIZE - DPT_FRAME_SIZE);
    return FRAME_OK;
}

const frame_codec_t g_dpt_codec = {
    .wire_size = DPT_WIRE_SIZE,
    .encode = dpt_encode,
};
