/*******************************************************************************
 *
 * Copyright (c) 2025 STMicroelectronics - All Rights Reserved
 *
 * License terms: STMicroelectronics Proprietary in accordance with licensing
 * terms at SLA0106
 *
 * STMicroelectronics confidential
 * Reproduction and Communication of this document is strictly prohibited unless
 * specifically authorized in writing by STMicroelectronics.
 *
 *******************************************************************************
 */

#include "algo/depth16.h"

#include <math.h>

static unsigned short clamp(unsigned short val, unsigned short min, unsigned short max) {
    return val > max ? max : val < min ? min : val;
}

void vl53l9_algo_depth16_init_default_params(depth16_params_t *params) {
    params->format = DEPTH16_FORMAT_DEFAULT;
}

int vl53l9_algo_depth16(const float *depth, const unsigned char *filter_status, const float *confidence,
                        const float *conf_thr,

                        unsigned short *depth16,

                        const depth16_params_t *params, unsigned size) {
    // if one of the input is missing, return
    // if all outputs are missing, return
    if (!depth || !filter_status || !confidence || !conf_thr || !(depth16)) {
        return EXIT_FAILURE;
    }

    for (unsigned i = 0; i < size; ++i) {
        const unsigned short depth_u = lroundf(depth[i]);
        const unsigned short clamped_depth = clamp(depth_u, (unsigned short)0u, (unsigned short)((1u << 13u) - 1u));

        const float conf = confidence[i];
        const float thr = conf_thr[i];
        const unsigned char status = filter_status[i];

        unsigned short android_conf = 0;
        switch (params->format) {
        default:
        case DEPTH16_FORMAT_DEFAULT:
            // future formula implementation
            // android_conf = (6.0f / 11.0f) * conf / thr + 16.0f / 11.0f;
            // android_conf = android_conf > 7 ? 0 : android_conf;
            // android_conf = android_conf * !status + (bool)status;
            // android_conf = android_conf * !(depth_u >> 13) + (bool)(depth_u >> 13);

            if (conf < thr) {
                android_conf = 0;
            } else if (conf >= thr && conf < 2 * thr) {
                android_conf = 1;
            } else if (conf >= 2 * thr && conf < 4 * thr) {
                android_conf = 2;
            } else if (conf >= 4 * thr && conf < 6 * thr) {
                android_conf = 3;
            } else if (conf >= 6 * thr && conf < 8 * thr) {
                android_conf = 4;
            } else if (conf >= 8 * thr && conf < 10 * thr) {
                android_conf = 5;
            } else if (conf >= 10 * thr && conf < 12 * thr) {
                android_conf = 6;
            } else if (conf >= 12 * thr) {
                android_conf = 7;
            }
            android_conf *= !status * (depth_u <= 0x1FFF);
            android_conf += 1;
            break;

        case DEPTH16_FORMAT_3DMAX:
            if (conf >= thr && conf < 3 * thr) {
                android_conf = 3;
            } else if (conf >= 3 * thr && conf < 6 * thr) {
                android_conf = 4;
            } else if (conf >= 6 * thr && conf < 8 * thr) {
                android_conf = 5;
            } else if (conf >= 8 * thr && conf < 10 * thr) {
                android_conf = 6;
            } else if (conf >= 10 * thr && conf < 12 * thr) {
                android_conf = 7;
            } else if (conf >= 12 * thr) {
                android_conf = 0;
            }
            if (!(status == 0 || status == 1 || status == 8 || status == 9)) {
                android_conf = 1;
            }
            if (status == 1 || status == 8 || status == 9) {
                android_conf = 2;
            }
            if (depth_u > 0x1FFF) {
                android_conf = status ? 1 : 2;
            }
            break;

        case DEPTH16_FORMAT_CUSTOM:
            if (status == 0) {
                android_conf = 0;
            } else if (status == 1) {
                android_conf = 1;
            } else if (status == 4) {
                android_conf = 2;
            } else if (status == 2) {
                android_conf = 3;
            } else if (status == 16) {
                android_conf = 4;
            } else if (status == 6) {
                android_conf = 5;
            } else if (status == 20) {
                android_conf = 6;
            } else if (!android_conf && status) {
                android_conf = 7;
            }
            if (depth_u > 0x1FFF) {
                android_conf = 1;
            }
            break;
        }

        depth16[i] = (android_conf << 13) | clamped_depth;
    }

    return EXIT_SUCCESS;
}
