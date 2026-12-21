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

#include "algo/distance_check.h"

/**
 * @note Based on version R_1.4.14
 */

void vl53l9_algo_distance_check(const float *const distance_in, const float *const dmax_in,
                                const bool *const r2p_valid_in, const bool *const confidence_valid_in,
                                const bool *const reflectance_valid_in, const bool *const sharpener_valid_in,
                                const bool *const fp_valid_in,

                                float *const distance_out, unsigned char *const status_out,

                                size_t size, bool r2p_filter, bool confidence_filter, bool reflectance_filter,
                                bool sharpener_filter, bool fp_filter, bool dmax_select, bool replace_distance,
                                float max_distance, float invalid_distance) {

    for (size_t i = 0; i < size; i++) {

        bool is_r2p_invalid = ((r2p_valid_in != NULL && r2p_filter) ? !r2p_valid_in[i] : false);
        bool is_confidence_invalid =
            ((confidence_valid_in != NULL && confidence_filter) ? !confidence_valid_in[i] : false);
        bool is_reflectance_invalid =
            ((reflectance_valid_in != NULL && reflectance_filter) ? !reflectance_valid_in[i] : false);
        bool is_sharpener_invalid = ((sharpener_valid_in != NULL && sharpener_filter) ? !sharpener_valid_in[i] : false);
        bool is_fp_invalid = ((fp_valid_in != NULL && fp_filter) ? !fp_valid_in[i] : false);

        distance_out[i] = distance_in[i];

        if (is_r2p_invalid) {
            distance_out[i] = max_distance;
        }

        if (is_confidence_invalid) {
            if (dmax_select) {
                distance_out[i] = dmax_in[i];
            } else if (replace_distance) {
                distance_out[i] = invalid_distance;
            }
        }

        if (replace_distance && (is_reflectance_invalid || is_sharpener_invalid || is_fp_invalid)) {
            distance_out[i] = invalid_distance;
        }

        // use inverse logic for constant valid status equal to zero
        status_out[i] = (is_confidence_invalid & 0x1) | ((is_reflectance_invalid & 0x1) << 1) |
                        ((is_sharpener_invalid & 0x1) << 2) | ((is_r2p_invalid & 0x1) << 3) |
                        ((is_fp_invalid & 0x1) << 4);
    }
}
