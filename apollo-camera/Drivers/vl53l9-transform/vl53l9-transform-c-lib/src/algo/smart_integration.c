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

#include "algo/smart_integration.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct smart_integration_params_t eparams_t;

typedef struct iparams_t {
    unsigned size;
    unsigned frame_period;
    unsigned step_number;
} iparams_t;

typedef struct frames_t {
    const float *signal_rate;
    const float *ambient_rate;
    const float *dmax;
    const float *effective_spads;
    const unsigned *current_expos;
} frames_t;

typedef struct modified_params_t {
    float max_int_time;
    float min_int_time;
    float target_step_scaler;
} modified_params_t;

static const eparams_t *eparams;
static const iparams_t *iparams;
static const frames_t *frames;
static modified_params_t *modified_eparams;

static const unsigned seven_step_periods[] = { 360, 180, 90, 84, 82, 82, 80 };
static const unsigned six_step_periods[] = { 360, 180, 90, 84, 80, 84, 80 };
static const float seven_step_pw[] = { 16.0f, 8.0f, 4.0f, 2.6f, 1.3f, 1.3f, 0.0f };
static const float six_step_pw[] = { 16.0f, 8.0f, 5.2f, 2.6f, 0.0f, 2.6f, 0.0f };

typedef struct expo_time_and_main_shot_t {
    float intt;
    unsigned expo;
} expo_time_and_main_shot_t;

typedef struct expo_time_and_shots_t {
    unsigned shots[7];
    float expo_time;
} expo_time_and_shots_t;

static inline float minf(float a, float b) {
    return a < b ? a : b;
}
static inline float maxf(float a, float b) {
    return a > b ? a : b;
}

// python and C modulos don't behave the same way...
static inline int custom_mod(int a, int b) {
    const int r = a % b;
    return (r < 0) ? (r + ((b > 0) ? b : -b)) : r;
}

static void set_intt_limits();
static expo_time_and_main_shot_t compute_integration_time(const unsigned *expo_full);
static float compute_exposure_time(const unsigned *expo_full);
static expo_time_and_shots_t optimise_power_range();
static expo_time_and_shots_t optimise_power_limit();
static expo_time_and_shots_t generate_expo_table(unsigned expo);

void vl53l9_algo_smart_integration_init_default_params(smart_integration_params_t *params) {
    params->mode = SIM_MODE_RANGE;
    params->target_range = 2400;
    params->target_power = 1000;
    params->low_power_mode = 0;
    params->set_integration_limits = true;
    params->max_int_time = 30;
    params->min_int_time = 1;
    params->target_step_scaler = 12;
    params->min_step_factor = 1;
}

int vl53l9_algo_smart_integration(const float *signal_rate, const float *ambient_rate, const float *dmax,
                                  const float *effective_spads, const unsigned *current_expos,

                                  unsigned *new_expo_shots, float *new_expo_time,

                                  const smart_integration_params_t *params, unsigned size, unsigned frame_period,
                                  unsigned step_number) {
    // if one of the input is missing, return
    // if all outputs are missing, return
    if (!signal_rate || !ambient_rate || !dmax || !effective_spads || !(new_expo_shots || new_expo_time)) {
        return EXIT_FAILURE;
    }

    eparams = params;

    const iparams_t iparams_tmp = {
        .size = size,
        .frame_period = frame_period,
        .step_number = step_number,
    };
    iparams = &iparams_tmp;

    const frames_t frames_tmp = { .signal_rate = signal_rate,
                                  .ambient_rate = ambient_rate,
                                  .dmax = dmax,
                                  .effective_spads = effective_spads,
                                  .current_expos = current_expos };
    frames = &frames_tmp;

    modified_params_t modified_eparams_tmp;
    modified_eparams = &modified_eparams_tmp;
    if (eparams->set_integration_limits) {
        set_intt_limits();
    } else {
        modified_eparams->max_int_time = eparams->max_int_time;
        modified_eparams->min_int_time = eparams->min_int_time;
    }

    modified_eparams->target_step_scaler = (float)frames->current_expos[1] / frames->current_expos[2];

    expo_time_and_shots_t new_expo;
    switch (eparams->mode) {
    default:
    case SIM_MODE_POWER:
        new_expo = optimise_power_limit();
        if (new_expo_shots) {
            memcpy(new_expo_shots, new_expo.shots, sizeof(new_expo.shots));
        }
        if (new_expo_time) {
            *new_expo_time = new_expo.expo_time;
        }
        break;

    case SIM_MODE_RANGE:
        new_expo = optimise_power_range();
        if (new_expo_shots) {
            memcpy(new_expo_shots, new_expo.shots, sizeof(new_expo.shots));
        }
        if (new_expo_time) {
            *new_expo_time = new_expo.expo_time;
        }
        break;
    }

    return EXIT_SUCCESS;
}

void set_intt_limits() {
    unsigned deadtime = 4500 + 2000;
    const float max_limit = 30.0f;
    const float min_limit = 1.0f;

    if (eparams->low_power_mode == 2) {
        deadtime += 6600;
    } else if (eparams->low_power_mode == 1) {
        deadtime += 4000;
    }

    const float max_intt = roundf((iparams->frame_period - deadtime) / 100.0f) / 10.0f;

    modified_eparams->max_int_time = minf(max_intt, max_limit);
    modified_eparams->min_int_time = min_limit;
}

expo_time_and_main_shot_t compute_integration_time(const unsigned *expo_full) {
    const unsigned *periods = iparams->step_number == 7 ? seven_step_periods : six_step_periods;

    expo_time_and_main_shot_t res = { .intt = 0.0f, .expo = expo_full[iparams->step_number - 3] };

    for (unsigned i = 0; i < 7; ++i) {
        res.intt += periods[i] * expo_full[i];
    }
    res.intt *= 2e-6f;

    return res;
}

static float compute_exposure_time(const unsigned *expo_full) {
    const float *pw = iparams->step_number == 7 ? seven_step_pw : six_step_pw;

    float res = 0.0f;
    for (unsigned i = 0; i < 7; ++i) {
        res += pw[i] * expo_full[i];
    }

    return res * 2e-6f;
}

expo_time_and_shots_t optimise_power_range() {
    expo_time_and_shots_t current_expo_full = generate_expo_table(frames->current_expos[1]);
    expo_time_and_main_shot_t current_expo = compute_integration_time(current_expo_full.shots);

    float min_dmax = FLT_MAX;
    for (unsigned i = 0; i < iparams->size; ++i) {
        min_dmax = minf(frames->dmax[i], min_dmax);
    }

    float expo_scaler = eparams->target_range * eparams->target_range / (min_dmax * min_dmax);
    unsigned new_est_expo[7];
    for (unsigned i = 0; i < 7; ++i) {
        new_est_expo[i] = current_expo_full.shots[i] * expo_scaler;
    }

    const expo_time_and_main_shot_t tmp_expo_intt = compute_integration_time(new_est_expo);
    const int delta_expo = tmp_expo_intt.expo - frames->current_expos[1];

    int change_expo = 0;
    if (abs(delta_expo) >= eparams->min_step_factor * modified_eparams->target_step_scaler) {
        change_expo = delta_expo - custom_mod(delta_expo, (int)modified_eparams->target_step_scaler);
    }

    return generate_expo_table(current_expo.expo + change_expo);
}

expo_time_and_shots_t optimise_power_limit() {
    // Constants
    float rx_input_power_prorata = 3.067e-12f;
    float tx_input_power_prorata = 17.875f;
    unsigned idle_power = 30;

    float supply, supply_var;
    unsigned interframe;
    if (eparams->low_power_mode == 1) {
        interframe = 83;
        supply = 44.37f;
        supply_var = 4.468f;
    }
    if (eparams->low_power_mode == 2) {
        interframe = 89;
        supply = 33.54f;
        supply_var = 4.907f;
    } else {
        interframe = 194;
        supply = 92.0f;
        supply_var = 3.187f;
    }

    // compute current full expo table
    const float framerate = 1.0e6f / iparams->frame_period;
    const expo_time_and_shots_t current_expo_full = generate_expo_table(frames->current_expos[1]);

    // compute time constants for current expo table
    const expo_time_and_main_shot_t current_expo = compute_integration_time(current_expo_full.shots);
    const float current_expo_intt = compute_exposure_time(current_expo_full.shots);

    // compute means
    float mean_signal_rate = 0.0f, mean_ambient_rate = 0.0f;
    for (unsigned i = 0; i < iparams->size; ++i) {
        mean_signal_rate += frames->signal_rate[i];
        mean_ambient_rate += frames->ambient_rate[i];
    }
    mean_signal_rate /= iparams->size;
    mean_ambient_rate /= iparams->size;
    const float signal_duty_cycle = framerate * current_expo_intt * 1e-3f;
    mean_signal_rate *= signal_duty_cycle;
    const float total_duty_cycle = framerate * current_expo.intt * 1e-3f;
    mean_ambient_rate *= total_duty_cycle;

    // rx power estimate
    const float total_mean_rate = mean_signal_rate + mean_ambient_rate;
    float enabled_spads = 0.0f;
    for (unsigned i = 0; i < iparams->size; ++i) {
        enabled_spads += frames->effective_spads[i];
    }
    const float rx_power_estimate = enabled_spads * total_mean_rate * rx_input_power_prorata;

    // tx power estimate
    const float tx_power_estimate = signal_duty_cycle * tx_input_power_prorata;

    // variable power estimate forward compute
    const float current_power_estimate_mw = (rx_power_estimate + tx_power_estimate) * 1000 + idle_power +
                                            interframe * (1 - total_duty_cycle) + supply +
                                            (supply_var * current_expo.intt);

    // target power backward compute
    const float expo_scaler = eparams->target_power / current_power_estimate_mw;
    unsigned new_est_expo[7];
    for (unsigned i = 0; i < 7; ++i) {
        new_est_expo[i] = current_expo_full.shots[i] * expo_scaler;
    }
    const expo_time_and_main_shot_t tmp_expo_intt = compute_integration_time(new_est_expo);
    const int delta_expo = tmp_expo_intt.expo - frames->current_expos[1];

    int change_expo = 0;
    if (abs(delta_expo) >= eparams->min_step_factor * modified_eparams->target_step_scaler) {
        change_expo = delta_expo - custom_mod(delta_expo, (int)modified_eparams->target_step_scaler);
    }
    return generate_expo_table(current_expo.expo + change_expo);
}

expo_time_and_shots_t generate_expo_table(unsigned target_main_expo) {
    const float current_expo_1 = frames->current_expos[1];
    const float main_ratio = frames->current_expos[0] / current_expo_1;
    const float stepc_ratio = frames->current_expos[2] / current_expo_1;
    const float stepa_ratio = frames->current_expos[3] / current_expo_1;

    float expo_ratios[7] = { main_ratio, 2 * main_ratio, 4 * main_ratio, 1, 0, stepc_ratio, stepa_ratio };
    if (iparams->step_number == 7) {
        expo_ratios[3] = 8 * main_ratio;
        expo_ratios[4] = 1;
    }

    unsigned target_expo_table[7];
    for (unsigned i = 0; i < 7; ++i) {
        target_expo_table[i] = expo_ratios[i] * target_main_expo;
    }

    expo_time_and_main_shot_t target_ts = compute_integration_time(target_expo_table);

    expo_time_and_shots_t res;
    if (target_ts.intt > modified_eparams->min_int_time && target_ts.intt < modified_eparams->max_int_time) {
        res.expo_time = target_ts.intt;
        memcpy(res.shots, target_expo_table, sizeof(target_expo_table));
    } else {
        res.expo_time = target_ts.intt >= modified_eparams->max_int_time ? modified_eparams->max_int_time
                                                                         : modified_eparams->min_int_time;
        const unsigned *periods = iparams->step_number == 7 ? seven_step_periods : six_step_periods;

        float sum = 0.0f;
        for (unsigned i = 0; i < 7; ++i) {
            sum += expo_ratios[i] * periods[i];
        }
        const float limit_main_expo = 5e5f * res.expo_time / sum;

        for (unsigned i = 0; i < 7; ++i) {
            res.shots[i] = expo_ratios[i] * limit_main_expo;
        }
    }

    return res;
}
