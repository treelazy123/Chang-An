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

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdlib.h>

/**
 * @brief flying pixel constants and constants computed and/or extracted from OTP
 *
 * @param dmax maximum measurable distance to set flying pixel at dMax + 1
 * @param depth_th threshold to be applied on differencies in mm
 * @param min_depth_occurence min depth occurence to be consider as valid
 * @param snr_th_kernel all the pixel snr with the same modulo are integrated the result must be considered higher
 * than this threshold to be considered as valid
 */
typedef struct flying_pixel_params_t {
    float dmax;
    float depth_th;
    unsigned min_depth_occurence;
    float snr_th_kernel;
} flying_pixel_params_t;

/**
 * @brief init params default values
 *
 * Based on Python algo R_1.3.4
 */
void vl53l9_algo_flying_pixel_init_default_params(flying_pixel_params_t* params);

/**
 * @brief compute flying pixel filter map
 *
 * Based on Python algo R_1.3.4
 *
 * @param depth input depth buffer
 * @param confidence input confidence buffer
 *
 * @param flying_valid output valid flag buffer
 *
 * @param params flying pixel constant parameters
 * @param width image width
 * @param height image height
 */
int vl53l9_algo_flying_pixel(const float* depth, const float* confidence,

    bool* flying_valid,

    const flying_pixel_params_t* params, unsigned width, unsigned height);

#ifdef __cplusplus
}
#endif
