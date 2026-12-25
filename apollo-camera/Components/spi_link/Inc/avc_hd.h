#ifndef APOLLO_AVC_HD_H
#define APOLLO_AVC_HD_H
#include <stdint.h>

enum { AVC_WIDTH = 804, AVC_HALF = 352, AVC_PITCH = 832 };

/* Keep the camera pitch for VENC. Map full-range gray to video luma
 * without filtering or discarding any active pixel. */
static inline void avc_hd_luma(uint8_t image[][AVC_PITCH])
{
    for (unsigned y = 0; y < AVC_HALF; ++y)
        for (unsigned x = 0; x < AVC_WIDTH; ++x)
            image[y][x] = 16U + (image[y][x] * 219U + 127U) / 255U;
}
#endif
