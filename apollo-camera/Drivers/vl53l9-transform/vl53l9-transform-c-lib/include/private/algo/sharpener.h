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

typedef enum sharpener_mode_e {
    SHARPENER_MODE_SORT,
    SHARPENER_MODE_OPTIM,
    SHARPENER_MODE_DOUBLE_SHARP
} sharpener_mode_e;

/**
 * @brief sharpener module constants and constants computed and/or extracted from OTP
 *
 * @param mode sharpener mode
 * @param invalid_distance distance where a pixel is considered invalid
 * @param min_range_threshold_mm the minimum range threshold, for grouping, to be used in the event of very close
 *  targets
 * @param scale_range_threshd_by_range when set, scale the range threshold according to the target range, so that
 *  targets with the same degree of tilt will be grouped together
 * @param range_threshold_factor proportion of the current range to use as a threshold for grouping
 * @param enable_max_range_threshold when set, the maximum range threshold, for grouping. Distance above this threshold
 *  regarding the first element of group is considering to be a new group
 * @param max_range_threshold_mm_6_step the maximum range threshold between first pixel and the current one, for
 *  grouping on 6 step capture
 * @param max_range_threshold_mm_7_step the maximum range threshold between first pixel and the current one, for
 *  grouping on 7 step capture
 * @param enable_distance distance between current pixel and barycenter of the group is taking into account
 * @param enable_gaussian gaussian
 * @param sigma_factor gaussian sigma factor
 * @param distance_power power
 * @param signal_threshold_factor the threshold relative to the maximum signal for  the group, below which signals are
 *  blurred
 * @param threshold_includes_glare when set, the signal threshold is modified by the predicted glare on the zone
 * @param glare_ratio lens glare ratio input based on the edge-spread-function with 50% of the field of
 *  view (FoV) covered
 * @param leak_shift_range_grouping leaky integrator control for the grouping by range
 * @param max_distance max distance
 * @param min_distance_grouping distance of the first group
 * @param th_score_double_sharp threshold used when 2 sharpeners in a row
 */
typedef struct sharpener_params_t {
    sharpener_mode_e mode;
    float invalid_distance;
    float min_range_threshold_mm;
    bool scale_range_threshd_by_range;
    float range_threshold_factor;
    bool enable_max_range_threshold;
    float max_range_threshold_mm_6_step;
    float max_range_threshold_mm_7_step;
    bool enable_distance;
    bool enable_gaussian;
    float channel_ratio;
    float sigma_factor;
    float distance_power;
    float signal_threshold_factor;
    bool threshold_includes_glare;
    float glare_ratio;
    int leak_shift_range_grouping;
    int nb_lines_overlap;
    float max_distance;
    float min_distance_grouping;
    float th_score_double_sharp;
} sharpener_params_t;

/**
 * @brief init params default values
 *
 * Based on Python algo R_1.4.0
 */
void vl53l9_algo_sharpener_init_default_params(sharpener_params_t *params);

/**
 * @brief compute sharpener filter map
 *
 * Based on Python algo R_1.4.0
 *
 * @param depth input depth
 * @param signal input signal
 *
 * @param sharp_valid output sharpener valid flag buffer
 * @param sharp_score output sharpener score buffer
 *
 * @param params sharpener constant parameters
 * @param width image width
 * @param height image height
 * @param step_number number of dToF capture steps
 */
int vl53l9_algo_sharpener(const float *depth, const float *signal,

                          bool *sharp_valid, float *sharp_score,

                          const sharpener_params_t *params, unsigned width, unsigned height, unsigned step_number);

#ifdef __cplusplus
}
#endif
