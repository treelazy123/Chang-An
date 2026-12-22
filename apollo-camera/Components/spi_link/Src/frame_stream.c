/**
 *******************************************************************************
 * @file    frame_stream.c
 * @brief   帧流门面实现：先编码（锁外），再交给链路层（锁内）
 *******************************************************************************
 */

#include "frame_stream.h"

int frame_stream_init(frame_stream_t *stream, spi_link_t *link,
                      const frame_codec_t *codec, void *codec_ctx,
                      uint8_t *wire, size_t wire_cap,
                      size_t max_payload_len)
{
    if (stream == NULL || link == NULL || codec == NULL ||
        codec->encode == NULL || wire == NULL) {
        return FRAME_ERR_ARG;
    }
    if (max_payload_len == 0U || wire_cap < codec->wire_size) {
        return FRAME_ERR_SIZE;
    }

    stream->link = link;
    stream->codec = codec;
    stream->codec_ctx = codec_ctx;
    stream->wire = wire;
    stream->wire_cap = wire_cap;
    stream->max_payload_len = max_payload_len;
    stream->sent = 0U;
    stream->failed = 0U;
    stream->last_sequence = 0U;
    return FRAME_OK;
}

int frame_stream_send(frame_stream_t *stream, const uint8_t *payload,
                      size_t payload_len, const frame_meta_t *meta)
{
    int ret;

    if (stream == NULL || payload == NULL || meta == NULL) {
        return FRAME_ERR_ARG;
    }
    if (payload_len == 0U || payload_len > stream->max_payload_len) {
        return FRAME_ERR_SIZE;
    }

    /* 编码只碰本流私有 wire，不占总线，也不进临界区 */
    ret = stream->codec->encode(stream->codec_ctx, payload, payload_len,
                                meta, stream->wire);
    if (ret != FRAME_OK) {
        return FRAME_ERR_ENCODE;
    }

    ret = spi_link_write(stream->link, stream->wire, stream->codec->wire_size);
    if (ret != 0) {
        ++stream->failed;
        return FRAME_ERR_LINK;
    }

    ++stream->sent;
    stream->last_sequence = meta->sequence;
    return FRAME_OK;
}
