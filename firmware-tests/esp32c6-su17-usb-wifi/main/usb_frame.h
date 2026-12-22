#pragma once
#include "ts_stream.h"

typedef struct {
    uint8_t bytes[10 + UDP_PAYLOAD];
    size_t used;
    uint32_t discarded;
} usb_parser_t;

void usb_feed(usb_parser_t *parser, const uint8_t *data, size_t size, ts_send_fn emit);
