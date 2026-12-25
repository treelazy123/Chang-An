#ifndef APOLLO_Y8_PREVIEW_H
#define APOLLO_Y8_PREVIEW_H

#include <string.h>
#include "dpt_codec.h"

/* 130x114 uses the old side margins. The last four bytes distinguish
 * packed frames from legacy 140x105 frames with a zero-filled tail. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static inline void y8_preview(uint8_t dst[DPT_PAYLOAD_SIZE],
                              const uint8_t src[704][832])
{
    _Static_assert(130U * 114U + 4U <= DPT_PAYLOAD_SIZE, "preview payload");
    memset(dst + 130U * 114U, 0, DPT_PAYLOAD_SIZE - 130U * 114U);
    memcpy(dst + DPT_PAYLOAD_SIZE - 4U, "Y8P2", 4U);
    for (unsigned y = 0; y < 114; ++y) {
        const unsigned top = y * 704U / 114U;
        const unsigned bottom = (y + 1U) * 704U / 114U;
        for (unsigned x = 0; x < 130; ++x) {
            const unsigned left = x * 804U / 130U;
            const unsigned right = (x + 1U) * 804U / 130U;
            const unsigned area = (bottom - top) * (right - left);
            unsigned sum = 0;
            for (unsigned row = top; row < bottom; ++row) {
                for (unsigned col = left; col < right; ++col) sum += src[row][col];
            }
            dst[y * 130U + x] = (uint8_t)((sum + area / 2U) / area);
        }
    }
}

#endif
