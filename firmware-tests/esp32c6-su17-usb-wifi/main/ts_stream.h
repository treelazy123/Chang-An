#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { TS_SIZE = 188, TS_BATCH = 7 * TS_SIZE, UDP_PAYLOAD = TS_BATCH + 16 };

typedef struct {
    uint16_t size;
    uint8_t data[UDP_PAYLOAD];
} ts_datagram_t;

typedef struct {
    ts_datagram_t output;
    bool locked;
    uint32_t discarded;
} ts_stream_t;

typedef void (*ts_send_fn)(const ts_datagram_t *packet);

void ts_feed(ts_stream_t *stream, const uint8_t *input, size_t size, ts_send_fn send);
void ts_flush(ts_stream_t *stream, ts_send_fn send);
void ts_reset(ts_stream_t *stream);
