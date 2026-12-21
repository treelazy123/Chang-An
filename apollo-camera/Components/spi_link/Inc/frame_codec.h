/**
 *******************************************************************************
 * @file    frame_codec.h
 * @brief   帧格式策略接口（L2.5 层，纯数据契约，不依赖 HAL/RTOS）
 *
 * 生产者只提供"载荷 + 元数据"，具体线上字节由某个 codec 负责。新增一种
 * 接收端格式时只加一个 codec，链路层与用例层不动。
 *******************************************************************************
 */

#ifndef FRAME_CODEC_H
#define FRAME_CODEC_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t sequence;      /*!< 生产者帧序号，原样进头 */
    uint32_t timestamp_ms;  /*!< 采集时刻（ms） */
    uint16_t format;        /*!< 由具体 codec 解释 */
    uint16_t flags;         /*!< 预留给格式特定的标记，当前恒 0 */
} frame_meta_t;

typedef struct frame_codec {
    size_t wire_size;       /*!< 固定线上长度，便于静态分配 wire buffer */

    /**
      * @brief 把载荷编码成完整线上帧（含头、校验、对齐填充）。
      * @retval 0 成功，<0 失败
      * @note  必须是纯函数：不碰 HAL、不碰全局状态。
      */
    int (*encode)(void *ctx, const uint8_t *payload, size_t payload_len,
                  const frame_meta_t *meta, uint8_t *wire);
} frame_codec_t;

/* 公共错误码：各层沿用同一套负值，调用方不必翻译 */
enum {
    FRAME_OK = 0,
    FRAME_ERR_ARG = -1,     /*!< 空指针/未初始化 */
    FRAME_ERR_SIZE = -2,    /*!< 载荷长度或缓冲容量不符 */
    FRAME_ERR_ENCODE = -3,  /*!< codec 编码失败 */
    FRAME_ERR_LINK = -4     /*!< 总线事务失败 */
};

#endif /* FRAME_CODEC_H */
