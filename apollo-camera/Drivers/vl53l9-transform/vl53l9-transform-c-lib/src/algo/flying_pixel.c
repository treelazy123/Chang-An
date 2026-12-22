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

#include "algo/flying_pixel.h"

#include <math.h>

static void gen_reflect_kernel(unsigned *kern, int line, int column, unsigned width, unsigned height);

void vl53l9_algo_flying_pixel_init_default_params(flying_pixel_params_t *params) {
    params->dmax = 8091;
    params->depth_th = 375;
    params->min_depth_occurence = 22;
    params->snr_th_kernel = 17;
}

int vl53l9_algo_flying_pixel(const float *depth, const float *confidence,

                             bool *flying_valid,

                             const flying_pixel_params_t *params, unsigned width, unsigned height) {
    // if one of the input is missing, return
    // if all outputs are missing, return
    if (!depth || !confidence || !(flying_valid)) {
        return EXIT_FAILURE;
    }

    unsigned kern[9] = { 0 };
    for (unsigned line = 0; line < height; ++line) {
        for (unsigned column = 0; column < width; ++column) {
            gen_reflect_kernel(kern, line, column, width, height);

            float snr_sum = 0.0f;
            unsigned depth_cpt = 0;
            for (unsigned i = 0; i < 9; ++i) {
                if (depth[kern[i]] >= params->dmax) {
                    continue;
                }
                if (fabs(depth[kern[0]] - depth[kern[i]]) >= params->depth_th) {
                    continue;
                }
                ++depth_cpt;
                snr_sum += confidence[kern[i]];
            }

            flying_valid[line * width + column] =
                (depth_cpt > params->min_depth_occurence) || (snr_sum > params->snr_th_kernel);
        }
    }

    return EXIT_SUCCESS;
}

void gen_reflect_kernel(unsigned *kern, int line, int column, unsigned width, unsigned height) {
    static const unsigned id_order[] = { 6, 7, 8, 5, 0, 1, 4, 3, 2 }; // reversed from : {4, 5, 8, 7, 6, 3, 0, 1, 2}

    unsigned kern_id = 0;
    for (int sub_line = -1; sub_line <= 1; ++sub_line) {
        for (int sub_column = -1; sub_column <= 1; ++sub_column) {
            int tmp_line = sub_line;
            int tmp_column = sub_column;

            if ((column + sub_column) == -1) {
                tmp_column = 1;
            } else if ((column + sub_column) == width) {
                tmp_column = -1;
            }
            if ((line + sub_line) == -1) {
                tmp_line = 1;
            } else if ((line + sub_line) == height) {
                tmp_line = -1;
            }

            kern[id_order[kern_id++]] = (line + tmp_line) * width + (column + tmp_column);
        }
    }
}
