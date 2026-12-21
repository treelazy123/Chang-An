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

#include "algo/dmax.h"

#include <math.h>

static inline float minf(float a, float b) {
    return a < b ? a : b;
}

void vl53l9_algo_dmax_init_default_params(dmax_params_t *params) {
    params->cover_glass = false;
    params->ambient_scaling = 0;
    params->ambient_clip = 2;
    params->max_spads = 10.427f;
    params->signal_factor = 1.4f;
    params->six_step_scaler = 2.7f;
    params->max_distance = 9601;
    params->dmax_reflectance = 5;
    params->dmax_correction = 0.8f;
}

int vl53l9_algo_dmax(const float *ambient, const float *amp_norm, const float *r2p_coefs, const float *effective_spads,
                     const float *conf_xtalk_est, const float *reflectance, const bool *conf_valid,

                     float *dmax,

                     const dmax_params_t *params, unsigned size, unsigned step_number, float conf_threshold_main,
                     bool auto_expo) {
    // if cover_glass is enabled and conf_xtalk_est is missing, return
    if (params->cover_glass && !conf_xtalk_est) {
        return EXIT_FAILURE;
    }
    // if auto_expo is enabled and reflectance or conf_valid is missing, return
    if (auto_expo && (!reflectance || !conf_valid)) {
        return EXIT_FAILURE;
    }
    // if one of the other input is missing, return
    // if all outputs are missing, return
    if (!ambient || !amp_norm || !r2p_coefs || !effective_spads || !(dmax)) {
        return EXIT_FAILURE;
    }

    const float sig_factor =
        params->dmax_reflectance * params->signal_factor * (step_number == 6 ? params->six_step_scaler : 1.0f);
    const float cth_sq = conf_threshold_main * conf_threshold_main;
    for (unsigned i = 0; i < size; ++i) {
        float ambient_tmp = params->ambient_scaling && !ambient[i]
                                ? params->ambient_clip
                                : ambient[i] * params->max_spads / effective_spads[i];
        if (auto_expo) {
            if (conf_valid[i]) {
                ambient_tmp *= params->dmax_reflectance / reflectance[i];
            }
        }
        const float signal_1000mm = sig_factor * amp_norm[i] / (r2p_coefs[i] * r2p_coefs[i]);

        const float dmax_den =
            params->cover_glass ? cth_sq + sqrtf(cth_sq * cth_sq + 4.0f * (ambient_tmp + conf_xtalk_est[i]) * cth_sq *
                                                                       conf_xtalk_est[i] * conf_xtalk_est[i])
                                : cth_sq + sqrtf(cth_sq * cth_sq + 4.0f * ambient_tmp * cth_sq);

        dmax[i] = minf(params->dmax_correction * 1000.0f * sqrtf(2 * signal_1000mm / dmax_den), params->max_distance);
    }

    return EXIT_SUCCESS;
}
