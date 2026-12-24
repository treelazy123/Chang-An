#pragma once

#include <stdint.h>
#include "esp_http_server.h"

void failover_init(httpd_handle_t server, uint32_t boot, uint16_t *value_handle);
void failover_subscribe(uint16_t connection, uint16_t attribute, uint8_t notify);
void failover_disconnect(uint16_t connection);
