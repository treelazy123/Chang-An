#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

/**
 * @brief tnr module constants and constants computed and/or extracted from OTP
 *
 * @param float invalid_distance when data is not good enough it takes this value
 * @param unsigned ref_amplitude_ch1_short reference amplitude for channel 1 short
 * @param unsigned ref_amplitude_ch2_short reference amplitude for channel 2 short
 * @param unsigned ref_amplitude_ch1_long reference amplitude for channel 1 long
 * @param unsigned ref_amplitude_ch2_long reference amplitude for channel 2 long
 * @param unsigned flicker_max_frame max value taken by scores
 * @param float th_stat % th above which score is significant
 * @param unsigned min_diff_score minimum diff between counters
 * @param unsigned min_diff_counter minimum sum of scores
 * @param unsigned flag_mode indicates which flag to favor: short, long, none
 * @param float std_factor_dist std factor on distance for tnr
 * @param float std_factor_amp std factor on amplitude for tnr
 * @param unsigned max_counter max value for tnr counter
 * @param unsigned clip_counter max value for noise reduction estimation
 * @param bool amplitude_filter filter amplitude flag
 * @param bool disable_conf_short if true, do not update confidence of short data
 * @param bool disable_flag_condition if true, average together data from short and long steps when they have the same
 * exposure
 * @param float std_factor_dist std factor on distance for motion
 * @param float std_factor_amp std factor on amplitude for motion
 * @param bool spacial_filter flag to filter the motion map
 * @param unsigned kernel_size kernel size for the spatial filter
 * @param unsigned th_motion number of pixels necessary for motion detection for spatial filter
 * @param float max_std max std above which motion detection is disabled
 * @param float pulse_width pulse width at last step in ns
 * @param float window_last_step window size of last step in ns, should be equal for long and short
 * @param float window_ambient window size of ambient step in ns
 * @param float window_blanking blank timing for ambient window in ns
 */
typedef struct tnr_params_t {
    float invalid_distance;
    unsigned ref_amplitude_ch1_short;
    unsigned ref_amplitude_ch2_short;
    unsigned ref_amplitude_ch1_long;
    unsigned ref_amplitude_ch2_long;
    struct flicker_params_t {
        unsigned flicker_max_frame;
        float th_stat;
        unsigned min_diff_score;
        unsigned min_diff_counter;
        unsigned flag_mode;
    } flicker;
    struct internal_tnr_params_t {
        float std_factor_dist;
        float std_factor_amp;
        unsigned max_counter;
        unsigned clip_counter;
        bool amplitude_filter;
        bool disable_conf_short;
        bool disable_flag_condition;
    } tnr;
    struct motion_params_t {
        float std_factor_dist;
        float std_factor_amp;
        bool spacial_filter;
        unsigned kernel_size;
        unsigned th_motion;
        float max_std;
    } motion;
    struct system_params_t {
        float pulse_width;
        float window_last_step;
        float window_ambient;
        float window_blanking;
    } system;
} tnr_params_t;

/**
 * @brief init params default values
 *
 * Based on Python algo R_1.7.0
 */
void vl53l9_algo_tnr_init_default_params(tnr_params_t* params);

/**
 * @brief compute tnr
 *
 * Based on Python algo R_1.7.0
 *
 * @param depth_in input depth
 * @param amplitude_in input amplitude
 * @param ambient_in input ambient
 * @param short_long_in input short long flag
 * @param effective_spads_in input effective spads
 *
 * @param depth_out output depth
 * @param amplitude_out output amplitude
 * @param ambient_out output ambient
 * @param short_long_out output short long flag
 * @param effective_spads_out output effective_spads
 * @param noise_reduction output noise_reduction
 *
 * @param params tnr parameters
 * @param width image width
 * @param height image height
 * @param current_expo_0 current exposure shots 0
 * @param current_expo_1 current exposure shots 1
 * @param current_expo_2 current exposure shots 2
 * @param current_expo_3 current exposure shots 3
 * @param ambient_attenuation ambient attenuation coef
 * @param step_number number of dtof stages
 *
 * @return int EXIT_SUCCESS on success, EXIT_FAILURE on failure
 */
int vl53l9_algo_tnr(const float* depth_in, const float* amplitude_in, const float* ambient_in,
    const bool* short_long_in, const float* effective_spads_in,

    float* depth_out, float* amplitude_out, float* ambient_out, bool* short_long_out, float* effective_spads_out,
    float* noise_reduction,

    const tnr_params_t* params, unsigned width, unsigned height, unsigned current_expo_0, unsigned current_expo_1,
    unsigned current_expo_2, unsigned current_expo_3, unsigned ambient_attenuation, unsigned step_number);

/**
 * @brief reset tnr
 *
 * Based on Python algo R_1.7.0
 *
 */
void vl53l9_algo_tnr_reset();

#ifdef __cplusplus
}
#endif
