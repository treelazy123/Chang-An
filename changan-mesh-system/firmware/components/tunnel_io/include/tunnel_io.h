#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

/* Byte stream between the root radio and the host. MUX1 framing lives above it. */
esp_err_t tunnel_io_install(void);
int tunnel_io_read(void *buffer, size_t size, TickType_t ticks);
int tunnel_io_write(const void *buffer, size_t size, TickType_t ticks);

/* True only when the host link is enumerated and negotiated at USB High-Speed. */
bool tunnel_io_high_speed(void);
