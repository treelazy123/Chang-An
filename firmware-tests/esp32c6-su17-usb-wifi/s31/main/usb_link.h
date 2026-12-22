#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_DATAGRAM 1332
#define PREFIX 17
#define USB_BATCH_SIZE 16384u

void link_start(void);
bool link_ready(void);
const char *link_speed(void);
bool link_send(const uint8_t *data, size_t size);
int link_read(uint8_t *data, size_t capacity);
