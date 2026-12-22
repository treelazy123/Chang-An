#include "ts_stream.h"
#include <string.h>

// USB read boundaries are arbitrary. Verify three consecutive sync bytes
// before trusting a new alignment, including after a partial USB write.
static void align_stream(ts_stream_t *stream)
{
    ts_datagram_t *out = &stream->output;
    size_t skip = 0;
    while (skip < out->size) {
        if (out->data[skip] == 0x47) {
            if (out->size - skip <= 2 * TS_SIZE) {
                break;
            }
            if (out->data[skip + TS_SIZE] == 0x47 && out->data[skip + 2 * TS_SIZE] == 0x47) {
                stream->locked = true;
                break;
            }
        }
        ++skip;
    }
    if (skip) {
        out->size -= skip;
        stream->discarded += skip;
        memmove(out->data, out->data + skip, out->size);
    }
}

void ts_flush(ts_stream_t *stream, ts_send_fn send)
{
    ts_datagram_t *out = &stream->output;
    if (!stream->locked || out->size < TS_SIZE) {
        return;
    }
    size_t tail = out->size % TS_SIZE;
    out->size -= tail;
    send(out);
    memmove(out->data, out->data + out->size, tail);
    out->size = tail;
}

void ts_reset(ts_stream_t *stream)
{
    stream->discarded += stream->output.size;
    stream->output.size = 0;
    stream->locked = false;
}

void ts_feed(ts_stream_t *stream, const uint8_t *input, size_t size, ts_send_fn send)
{
    ts_datagram_t *out = &stream->output;
    while (size) {
        if (stream->locked && out->size % TS_SIZE == 0 && *input != 0x47) {
            // The previous packet may be truncated. Drop this partial datagram.
            ts_reset(stream);
        }
        size_t take = TS_SIZE - out->size % TS_SIZE;
        if (take > size) {
            take = size;
        }
        memcpy(out->data + out->size, input, take);
        out->size += take;
        input += take;
        size -= take;
        if (!stream->locked) {
            align_stream(stream);
        }
        if (out->size == TS_BATCH) {
            ts_flush(stream, send);
        }
    }
}
