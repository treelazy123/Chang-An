/**
 *******************************************************************************
 * @file    dpt_codec.h
 * @brief   Power Deck DPT format 3 编码器
 *
 * 线上布局（小端）：
 *   [0]      magic 0x01
 *   [1]      format 3
 *   [2..5]   sequence
 *   [6..9]   camera_ms
 *   [10..13] payload_len = 14900
 *   [14..]   payload（原始 CSI 帧）
 *   [14914]  CRC32/ISO-HDLC（覆盖头+载荷）
 *   [14918]  2 B 零填充，使总长 14920
 *******************************************************************************
 */

#ifndef DPT_CODEC_H
#define DPT_CODEC_H

#include "frame_codec.h"

#define DPT_FORMAT         3U
#define Y8_FORMAT          4U
#define Y8_TILE_FORMAT     5U
#define DPT_PAYLOAD_SIZE   14900U
#define DPT_HEADER_SIZE    14U
#define DPT_CRC_SIZE       4U
#define DPT_FRAME_SIZE     (DPT_HEADER_SIZE + DPT_PAYLOAD_SIZE + DPT_CRC_SIZE)
/*!< 向上取整到 4 的倍数；只适用于 2 的幂对齐 */
#define DPT_WIRE_SIZE      ((DPT_FRAME_SIZE + 3U) & ~(size_t)3U)

extern const frame_codec_t g_dpt_codec;

/*!< 暴露给主机侧测试与调试；算法与 Python zlib.crc32() 一致 */
uint32_t dpt_crc32(const uint8_t *data, size_t size);

#endif /* DPT_CODEC_H */
