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

#include "algo/confidence.h"
#include <math.h>

/**
 * @note Implementation based on reference v1.10.4
 */

static float _compute_confidence_with_cover_glass(float amplitude, float ambient, float xtalk_est);
static float _compute_confidence_without_cover_glass(float amplitude, float ambient);
static float _compute_integration_time(unsigned nb_steps, unsigned nb_shots[4]);

void vl53l9_algo_confidence_init_default_params(confidence_params_t *params) {
    params->cover_glass = false;
    params->signal_factor = 1.4f;
    params->ambient_factor = 1.0f;
    params->ambient_window = 64.0f;
    params->ambient_blanking = 0.0f;
    params->threshold_six = 3.8f;
    params->threshold_six_c = 3.5185f;
    params->threshold_seven = 3.8707f;
    params->threshold_seven_c = 3.5185f;
    params->threshold_scaler = 1.0f;
    params->threshold_scaler_cover_glass = 1.0f;
    params->xtalk_coeff = 2.0f;
}

void vl53l9_algo_confidence(const float *const ambient_in, const float *const amplitude_in, const bool *const msb_in,
                            const float *const effective_spads_in, const float *const noise_reduction_in,

                            float *const confidence_out, float *const threshold_out, bool *const validity_out,
                            float *const xtalk_est_out,

                            const confidence_params_t *const params, size_t size, unsigned nb_steps,
                            unsigned ambient_attenuation, unsigned nb_shots[4]) {

    // compute internal parameters
    float scaling_factor_short, scaling_factor_main;
    float threshold_short, threshold_main;
    float integration_time = _compute_integration_time(nb_steps, nb_shots);

    float scaling_factor = params->ambient_factor * (float)(1 << ambient_attenuation) /
                           ((float)nb_shots[3] * (params->ambient_window + params->ambient_blanking));

    // compute scaling factor and thresholds depending on number of steps
    if (nb_steps == 7) {
        scaling_factor_main = (float)nb_shots[1] * 4.0f * scaling_factor;
        scaling_factor_short = (float)nb_shots[2] * 4.0f * scaling_factor;
        threshold_main = params->threshold_seven * params->threshold_scaler;
        threshold_short = params->threshold_seven_c * params->threshold_scaler;
    } else {
        scaling_factor_main = (float)nb_shots[1] * 8.0f * scaling_factor;
        scaling_factor_short = (float)nb_shots[2] * 8.0f * scaling_factor;
        threshold_main = params->threshold_six * params->threshold_scaler;
        threshold_short = params->threshold_six_c * params->threshold_scaler;
    }

    // calculate confidence
    if (params->cover_glass) {
        for (size_t i = 0; i < size; i++) {
            float scaling_factor = (msb_in[i] == 0) ? scaling_factor_short : scaling_factor_main;
            xtalk_est_out[i] =
                params->xtalk_coeff * integration_time * params->threshold_scaler_cover_glass * effective_spads_in[i];
            confidence_out[i] = _compute_confidence_with_cover_glass(amplitude_in[i] * params->signal_factor,
                                                                     ambient_in[i] * scaling_factor, xtalk_est_out[i]);
        }
    } else {
        for (size_t i = 0; i < size; i++) {
            float scaling_factor = (msb_in[i] == 0) ? scaling_factor_short : scaling_factor_main;
            xtalk_est_out[i] = 0.0f;
            confidence_out[i] = _compute_confidence_without_cover_glass(amplitude_in[i] * params->signal_factor,
                                                                        ambient_in[i] * scaling_factor);
        }
    }

    if (noise_reduction_in != NULL) {
        for (size_t i = 0; i < size; i++) {
            confidence_out[i] /= noise_reduction_in[i];
        }
    }

    // calculate threshold
    for (size_t i = 0; i < size; i++) {
        threshold_out[i] = (msb_in[i] == (unsigned short)0) ? threshold_short : threshold_main;
    }

    // calculate validity
    for (size_t i = 0; i < size; i++) {
        validity_out[i] = (msb_in[i] == (unsigned short)0) ? (confidence_out[i] > threshold_short)
                                                           : (confidence_out[i] > threshold_main);
    }
}

static float _compute_confidence_with_cover_glass(float amplitude, float ambient, float xtalk_est) {
    const float num = (amplitude * amplitude - xtalk_est * xtalk_est);
    const float den = (amplitude + ambient + xtalk_est);

    if ((num > 0.0f) && (den > 0.0f)) {
        return sqrtf(num / den);
    } else {
        return 0.0f;
    }
}

static float _compute_confidence_without_cover_glass(float amplitude, float ambient) {
    if (amplitude + ambient != (unsigned short)0) {
        return amplitude / sqrtf(amplitude + ambient);
    } else {
        return 0.0f;
    }
}

static float _compute_integration_time(unsigned nb_steps, unsigned nb_shots[4]) {

    const unsigned seven_step_periods[7] = { 360, 180, 90, 84, 82, 82, 80 };
    const unsigned six_step_periods[7] = { 360, 180, 90, 84, 80, 84, 80 };

    float expos[7] = { 1.0f * (float)nb_shots[0], 2.0f * (float)nb_shots[0], 4.0f * (float)nb_shots[0], 0, 0, 0, 0 };

    if (nb_steps == 7) {
        expos[3] = 8 * (float)nb_shots[0];
        expos[4] = (float)nb_shots[1];
        expos[5] = (float)nb_shots[2];
        expos[6] = (float)nb_shots[3];
    } else {
        expos[3] = (float)nb_shots[1];
        expos[4] = 0;
        expos[5] = (float)nb_shots[2];
        expos[6] = (float)nb_shots[3];
    }

    // hadamard product of matrix and accumulation
    float integration_time = 0.0f;
    float weighted_expos[7] = { 0 };

    for (int i = 0; i < 7; i++) {
        weighted_expos[i] = expos[i] * (nb_steps == 7 ? seven_step_periods[i] : six_step_periods[i]);
        integration_time += weighted_expos[i];
    }

    return integration_time * 2.0e-6f; // apply 2x factor and convert to us
}
