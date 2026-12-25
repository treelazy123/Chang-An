#ifndef APOLLO_H264_H
#define APOLLO_H264_H
#include "avc_hd.h"

/* A single encoder instance lives for the lifetime of the camera task. */
int apollo_h264_init(void);
int apollo_h264_encode(uint8_t image[][AVC_PITCH], const uint8_t **access_unit);
#endif
