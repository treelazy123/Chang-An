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

#include "algo/distance_calibration.h"
#include <math.h>

/**
 * @note Implementation based on reference v2.1.13
 */

void vl53l9_algo_distance_calibration_init_default_params(distance_calibration_params_t *params) {
    params->gain_correction = 0.0f;
    params->nlc_mode = 0;

    params->lut_prec[0] = -2.7f;
    params->lut_prec[1] = 0.1f;
    params->lut_prec[2] = 0.9f;
    params->lut_prec[3] = 3.8f;
    params->lut_prec[4] = 3.8f;
    params->lut_prec[5] = 1.4f;
    params->lut_prec[6] = -4.7f;
    params->lut_prec[7] = 0.0f;

    params->lut_range[0] = -2.7f;
    params->lut_range[1] = 0.1f;
    params->lut_range[2] = 0.9f;
    params->lut_range[3] = 3.8f;
    params->lut_range[4] = 3.8f;
    params->lut_range[5] = 1.4f;
    params->lut_range[6] = -4.7f;
    params->lut_range[7] = 0.0f;

    params->scaler_range = 2.0f;

    params->constant_prec = 0;
    params->constant_range = 0;
}

void vl53l9_algo_distance_calibration(const float *const distance_in, const float *const calibration_in,
                                      const unsigned char *const dss_in,

                                      float *const distance_out,

                                      const distance_calibration_params_t *const params, size_t size,
                                      unsigned int step_number) {

    if (!distance_in || !distance_out) {
        return; // Missing mandatory input and output buffers
    }

    if ((!params->nlc_mode) && (!calibration_in)) {
        return; // Missing required inputs for non-NLC mode
    }

    if ((params->nlc_mode) && (!dss_in)) {
        return; // Missing required inputs for NLC mode
    }

    for (size_t i = 0; i < size; i++) {

        if (calibration_in) {
            distance_out[i] = fmaxf(distance_in[i] + calibration_in[i], 0.0f);
        } else {
            distance_out[i] = distance_in[i];
        }

        if (params->gain_correction) {
            distance_out[i] *= 1 + params->gain_correction;
        }

        if (params->nlc_mode == 0) {
            continue;
        } else if (params->nlc_mode == 1) {
            const float lut_corr_scaler = (step_number == 7) ? 1.0f : params->scaler_range;
            const float *lut_corr = (step_number == 7) ? params->lut_prec : params->lut_range;
            int constant_offset = (step_number == 7) ? params->constant_prec : params->constant_range;
            distance_out[i] = fmaxf(0.0f, distance_out[i] + lut_corr_scaler * lut_corr[dss_in[i]] + constant_offset);
        }
    }
}
