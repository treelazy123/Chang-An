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

#include <stdbool.h>
#include <stddef.h>

typedef struct confidence_params_t {
    bool cover_glass; // true if cover glass is present
    float signal_factor;
    float ambient_factor;
    float ambient_window;
    float ambient_blanking;
    float threshold_six;
    float threshold_six_c;
    float threshold_seven;
    float threshold_seven_c;
    float threshold_scaler;
    float threshold_scaler_cover_glass;
    float xtalk_coeff;

} confidence_params_t;

void vl53l9_algo_confidence_init_default_params(confidence_params_t *params);

/**
 * @brief
 *
 * @note If noise_reduction_in is set to NULL it is not applied on confidence_out.
 */
void vl53l9_algo_confidence(const float *const ambient_in, const float *const amplitude_in, const bool *const msb_in,
                            const float *const effective_spads_in, const float *const noise_reduction_in,

                            float *const confidence_out, float *const threshold_out, bool *const validity_out,
                            float *const xtalk_est_out,

                            const confidence_params_t *const params, size_t size, unsigned nb_steps,
                            unsigned ambient_attenuation, unsigned nb_shots[4]);
