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
 * @brief dmax module constants and constants computed and/or extracted from OTP
 *
 * @param bool cover_glass module has cover glass or not
 * @param unsigned ambient_scaling quantisation factor of the ambient map
 * @param float ambient_clip quantisation zero clip replacement value
 * @param float max_spads maximum effective spad count (OTP)
 * @param float signal_factor conversion from amplitude to photon count
 * @param float six_step_scaler scaling parameter to translate reference signal from 7 to 6 steps
 * @param float max_distance fallback invalid distance value
 * @param float dmax_reflectance minimum detectable reflectance in percent
 * @param float dmax_correctiondmax correction coefficient
 */
typedef struct dmax_params_t {
    bool cover_glass;
    unsigned ambient_scaling;
    float ambient_clip;
    float max_spads;
    float signal_factor;
    float six_step_scaler;
    float max_distance;
    float dmax_reflectance;
    float dmax_correction;
} dmax_params_t;

/**
 * @brief init params default values
 *
 * Based on Python algo R_1.1.9
 */
void vl53l9_algo_dmax_init_default_params(dmax_params_t* params);

/**
 * @brief compute dmax map
 *
 * Based on Python algo R_1.1.9
 *
 * @param ambient input ambient
 * @param amp_norm input reference amplitude
 * @param r2p_coefs input r2p coefs
 * @param effective_spads input effective spads
 * @param conf_xtalk_est input confidence xtalk estimation
 * @param reflectance input reflectance
 * @param conf_valid input confidence valid flags
 *
 * @param dmax output dmax map
 *
 * @param params dmax params
 * @param size image size
 * @param step_number number of dtof stages
 * @param conf_threshold_main confidence threshold for main sequence
 * @param auto_expo flag for auto exposure being active or not
 *
 * @return int 0 if success, not 0 otherwise
 */
int vl53l9_algo_dmax(const float* ambient, const float* amp_norm, const float* r2p_coefs, const float* effective_spads,
    const float* conf_xtalk_est, const float* reflectance, const bool* conf_valid,

    float* dmax,

    const dmax_params_t* params, unsigned size, unsigned step_number, float conf_threshold_main, bool auto_expo);

#ifdef __cplusplus
}
#endif
