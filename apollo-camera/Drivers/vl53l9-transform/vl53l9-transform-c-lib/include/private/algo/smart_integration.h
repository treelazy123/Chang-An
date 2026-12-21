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

/**
 * @brief smart integration mode enum
 */
typedef enum smart_integration_mode_e {
    SIM_MODE_RANGE,
    SIM_MODE_POWER
} smart_integration_mode_e;

/**
 * @brief smart integration module constants and constants computed and/or extracted from OTP
 *
 * @param mode choose between power target or power reduction for target range
 * @param target_range goal target range for exposure optimisation
 * @param target_power goal target power consumption in mw
 * @param low_power_mode device power mode setting
 * @param set_integration_limits minimum integration time set by driver (ms)
 * @param max_int_time upper limit of integration (exposure) time
 * @param min_int_time lower limit of integration (exposure) time
 * @param target_step_scaler multiplier target for final ranging step
 * @param min_step_factor hysteresis adjustment to prevent too many changes
 */
typedef struct smart_integration_params_t {
    smart_integration_mode_e mode;
    unsigned target_range;
    unsigned target_power;
    unsigned low_power_mode;
    bool set_integration_limits;
    float max_int_time;
    float min_int_time;
    float target_step_scaler;
    unsigned min_step_factor;
} smart_integration_params_t;

/**
 * @brief init params default values
 *
 * Based on Python algo R_1.2.5
 */
void vl53l9_algo_smart_integration_init_default_params(smart_integration_params_t *params);

/**
 * @brief compute new exposure time
 *
 * Based on Python algo R_1.2.5
 *
 * @param signal_rate input signal rate
 * @param ambient_rate input ambient rate
 * @param dmax input dmax map
 * @param effective_spads input effective spads map
 * @param current_expos current 4 exposures from status line
 *
 * @param new_expo_shots new 7 exposure shots
 * @param new_expo_time new exposure time
 *
 * @param params smart integration params
 * @param size image size
 * @param frame_period frame period from status line
 * @param step_number amount of capture stepas from status line
 */
int vl53l9_algo_smart_integration(const float *signal_rate, const float *ambient_rate, const float *dmax,
                                  const float *effective_spads, const unsigned *current_expos,

                                  unsigned *new_expo_shots, float *new_expo_time,

                                  const smart_integration_params_t *params, unsigned size, unsigned frame_period,
                                  unsigned step_number);

#ifdef __cplusplus
}
#endif
