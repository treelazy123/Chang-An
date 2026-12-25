#ifndef APOLLO_AVC_HD_H
#define APOLLO_AVC_HD_H
#include <stdint.h>
#include <string.h>

/* Crop two pixels on each edge and area-resample 800x700 to 640x560.
 * Each group of five source pixels contributes to four destination pixels.
 * The output pointer always trails the first unread source pixel. */
static inline void avc_hd_nv12(uint8_t *frame)
{
    for (unsigned y = 0; y < 560; ++y) {
        const unsigned sy = y + y / 4 + 2;
        const unsigned wy = 4 - y % 4;
        const uint8_t *a = frame + sy * 832 + 2;
        const uint8_t *b = a + 832;
        uint8_t *dst = frame + y * 640;
        for (unsigned x = 0; x < 640; x += 4, a += 5, b += 5) {
            unsigned left = a[0] * wy + b[0] * (5 - wy);
            for (unsigned k = 0; k < 4; ++k) {
                unsigned right = a[k+1] * wy + b[k+1] * (5 - wy);
                unsigned sum = left * (4 - k) + right * (k + 1);
                dst[x+k] = 16U + (sum * 219U + 3187U) / 6375U;
                left = right;
            }
        }
    }
    memset(frame + 640 * 560, 128, 640 * 560 / 2);
}
#endif
