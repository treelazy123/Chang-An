#ifndef APOLLO_H264_H
#define APOLLO_H264_H
#include <stdint.h>

/* A single encoder instance lives for the lifetime of the camera task. */
int apollo_h264_init(void);
int apollo_h264_encode(const uint8_t image[704][832], const uint8_t **access_unit);
void apollo_h264_request_idr(void);
#endif
