/**
 *******************************************************************************
 * @file    frame_stream.h
 * @brief   帧流门面（L3）：编码 + 链路事务 + 每流统计
 *
 * 每个生产者一个实例、一份私有 wire buffer。编码在锁外完成，只有总线事务
 * 进 spi_link 的临界区；因此 CRC/拷贝不会拉长别人等锁的时间。
 *******************************************************************************
 */

#ifndef FRAME_STREAM_H
#define FRAME_STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "frame_codec.h"
#include "spi_link.h"

typedef struct {
    spi_link_t          *link;
    const frame_codec_t *codec;
    void                *codec_ctx;
    uint8_t             *wire;
    size_t               wire_cap;
    size_t               max_payload_len;
    uint32_t             sent;
    uint32_t             failed;
    uint32_t             last_sequence;
} frame_stream_t;

/**
  * @brief 绑定链路、codec 与私有 wire buffer。
  * @retval 0 成功；FRAME_ERR_ARG/FRAME_ERR_SIZE 参数不符
  */
int frame_stream_init(frame_stream_t *stream, spi_link_t *link,
                      const frame_codec_t *codec, void *codec_ctx,
                      uint8_t *wire, size_t wire_cap,
                      size_t max_payload_len);

/**
  * @brief 编码并发送一帧。
  * @retval FRAME_OK 成功；否则为 frame_codec.h 中的负错误码
  */
int frame_stream_send(frame_stream_t *stream, const uint8_t *payload,
                      size_t payload_len, const frame_meta_t *meta);

#endif /* FRAME_STREAM_H */
