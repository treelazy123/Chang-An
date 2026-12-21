#include "algo/tnr.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define MAX_IMAGE_SIZE (2268)

#ifndef M_PI
#define M_PI (3.141592f)
#endif

#define LIGHT_SPEED (299792458.0f)

typedef struct internal_params_t {
    float duty_cycle;
    float frequency;
    float scaling_long;
    float scaling_short;
    float amp_factor;
    float depth_factor;
} internal_params_t;

typedef struct global_params_t {
    const tnr_params_t* eparams;
    const internal_params_t* iparams;
} global_params_t;

typedef struct sigmas_t {
    float depth;
    float amp;
} sigmas_t;

static bool reset = true;
static const global_params_t* gparams = NULL;

static float depth_candidates[2][MAX_IMAGE_SIZE] = {0};
static float amplitude_candidates[2][MAX_IMAGE_SIZE] = {0};
static float ambient_candidates[2][MAX_IMAGE_SIZE] = {0};
static bool short_long_candidates[2][MAX_IMAGE_SIZE] = {0};
static float spads_candidates[2][MAX_IMAGE_SIZE] = {0};
static char score_candidates[2][MAX_IMAGE_SIZE] = {0};
static char tnr_counters[2][MAX_IMAGE_SIZE] = {0};

static bool previous_candidates[MAX_IMAGE_SIZE] = {0};

static inline float clampf(float val, float min, float max) { return val < min ? min : val > max ? max : val; }
static inline int clampi(int val, int min, int max) { return val < min ? min : val > max ? max : val; }

static inline int maxi(int a, int b) { return a > b ? a : b; }
static inline int mini(int a, int b) { return a < b ? a : b; }

static void init_candidates(const float* depth_in, const float* amplitude_in, const float* ambient_in,
    const bool* short_long_in, const float* effective_spads_in, unsigned size);

static sigmas_t compute_sigma(float amplitude, float ambient, bool short_long, unsigned pixel_index, unsigned size);

static float compute_noise_reduction(char tnr_counter);

static void soft_reset(float depth, float amplitude, float ambient, bool short_long, float effective_spads, unsigned i);

static void merge_candidate(unsigned i);

static void spatial_filter(const bool* motion_map, const bool* motion_factor_map, unsigned width, unsigned height,
    bool* filtered_motion_map);

static void hard_reset(float depth, float amplitude, float ambient, bool short_long, float effective_spads, unsigned i);

static bool choose_candidate(unsigned i);

void vl53l9_algo_tnr_init_default_params(tnr_params_t* params) {
    params->invalid_distance = 12000;
    params->ref_amplitude_ch1_short = 0;
    params->ref_amplitude_ch2_short = 0;
    params->ref_amplitude_ch1_long = 0;
    params->ref_amplitude_ch2_long = 0;
    params->flicker.flicker_max_frame = 8;
    params->flicker.th_stat = 0.6f;
    params->flicker.min_diff_score = 6;
    params->flicker.min_diff_counter = 6;
    params->flicker.flag_mode = 2;
    params->tnr.std_factor_dist = 3.0f;
    params->tnr.std_factor_amp = 3.0f;
    params->tnr.max_counter = 16;
    params->tnr.clip_counter = 60;
    params->tnr.amplitude_filter = true;
    params->tnr.disable_conf_short = true;
    params->tnr.disable_flag_condition = true;
    params->motion.std_factor_dist = 3.0f;
    params->motion.std_factor_amp = 10.0f;
    params->motion.spacial_filter = true;
    params->motion.kernel_size = 3;
    params->motion.th_motion = 2;
    params->motion.max_std = 25;
    params->system.pulse_width = 1.3f;
    params->system.window_last_step = 4;
    params->system.window_ambient = 64;
    params->system.window_blanking = 0;
}

int vl53l9_algo_tnr(const float* depth_in, const float* amplitude_in, const float* ambient_in,
        const bool* short_long_in, const float* effective_spads_in,

        float* depth_out, float* amplitude_out, float* ambient_out, bool* short_long_out, float* effective_spads_out,
        float* noise_reduction,

        const tnr_params_t* params, unsigned width, unsigned height, unsigned current_expo_0, unsigned current_expo_1,
        unsigned current_expo_2, unsigned current_expo_3, unsigned ambient_attenuation, unsigned step_number) {
    // if one of the input is missing, return
    // if all outputs are missing, return
    if (!depth_in || !amplitude_in || !ambient_in || !short_long_in || !effective_spads_in || !(depth_out
            || amplitude_out || ambient_out || short_long_out || effective_spads_out || noise_reduction)) {
        return EXIT_FAILURE;
    }

    const float window_last_step = step_number == 6 ? 8.0f : 4.0f;
    const float pulse_width = step_number == 6 ? 2.6f : 1.3f;

    const internal_params_t internal_params = {
        .duty_cycle = pulse_width / window_last_step,
        .frequency = 1.0e9f / window_last_step,
        .scaling_long = (1u << ambient_attenuation) * current_expo_1 * window_last_step
            / (current_expo_3 * (params->system.window_ambient + params->system.window_blanking)),
        .scaling_short = (1u << ambient_attenuation) * current_expo_2 * window_last_step
            / (current_expo_3 * (params->system.window_ambient + params->system.window_blanking)),
        .amp_factor = internal_params.duty_cycle * M_PI * M_PI
            / (2.0f * sqrtf(2.0f) * sinf(M_PI * internal_params.duty_cycle)),
        .depth_factor = (1e3f * LIGHT_SPEED / (4.0f * M_PI * internal_params.frequency))
            * (1e3f * LIGHT_SPEED / (4.0f * M_PI * internal_params.frequency))
    };
    const global_params_t proxy_params = {
        .eparams = params,
        .iparams = &internal_params
    };
    gparams = &proxy_params;
    const unsigned size = width * height;

    if (reset) {
        init_candidates(depth_in, amplitude_in, ambient_in, short_long_in, effective_spads_in, size);

        if (depth_out) memcpy(depth_out, depth_in, size * sizeof(*depth_in));
        if (amplitude_out) memcpy(amplitude_out, amplitude_in, size * sizeof(*amplitude_in));
        if (short_long_out) memcpy(short_long_out, short_long_in, size * sizeof(*short_long_in));
        if (ambient_out) memcpy(ambient_out, ambient_in, size * sizeof(*ambient_in));
        if (effective_spads_out) memcpy(effective_spads_out, effective_spads_in, size * sizeof(*effective_spads_in));
        if (noise_reduction) for (unsigned i = 0; i < size; ++i) noise_reduction[i] = compute_noise_reduction(1);

        memset(previous_candidates, 0, sizeof(previous_candidates));

        reset = false;

        return EXIT_SUCCESS;
    }

    bool motion_map[MAX_IMAGE_SIZE];
    bool motion_factor_map[MAX_IMAGE_SIZE];
    for (unsigned i = 0; i < size; ++i) {
        const float previous_amp_norm = amplitude_candidates[previous_candidates[i]][i]
            / spads_candidates[previous_candidates[i]][i];
        const float previous_depth = depth_candidates[previous_candidates[i]][i];

        const bool empty_candidates[] = {
            depth_candidates[0][i] == gparams->eparams->invalid_distance,
            depth_candidates[1][i] == gparams->eparams->invalid_distance
        };

        // compute sigmas for each candidate
        const sigmas_t sigmas[] = {
            compute_sigma(amplitude_candidates[0][i], ambient_candidates[0][i], short_long_candidates[0][i], i, size),
            compute_sigma(amplitude_candidates[1][i], ambient_candidates[1][i], short_long_candidates[1][i], i, size)
        };

        const float depth_diffs[] = {
            fabsf(depth_candidates[0][i] - depth_in[i]),
            fabsf(depth_candidates[1][i] - depth_in[i])
        };

        const float short_long_diffs[] = {
            gparams->eparams->tnr.disable_flag_condition && current_expo_1 == current_expo_2 ?
                0.0f : short_long_candidates[0][i] - short_long_in[i],
            gparams->eparams->tnr.disable_flag_condition && current_expo_1 == current_expo_2 ?
                0.0f : short_long_candidates[1][i] - short_long_in[i]
        };

        const float spads_diffs[] = {
            spads_candidates[0][i] - effective_spads_in[i],
            spads_candidates[1][i] - effective_spads_in[i]
        };

        const float amp_diffs[] = {
            fabsf(amplitude_candidates[0][i] - amplitude_in[i]),
            fabsf(amplitude_candidates[1][i] - amplitude_in[i])
        };

        const float noise_reduction_factors[] = {
            compute_noise_reduction(tnr_counters[0][i]) + 1.0f,
            compute_noise_reduction(tnr_counters[1][i]) + 1.0f
        };

        const bool conds_depth[] = {
            depth_diffs[0] <= gparams->eparams->tnr.std_factor_dist
                * sqrtf(sigmas[0].depth * noise_reduction_factors[0]),
            depth_diffs[1] <= gparams->eparams->tnr.std_factor_dist
                * sqrtf(sigmas[1].depth * noise_reduction_factors[1])
        };

        const bool conds_short_long[] = {
            !short_long_diffs[0],
            !short_long_diffs[1]
        };

        const bool conds_spads[] = {
            !spads_diffs[0],
            !spads_diffs[1]
        };

        const bool conds_amplitude[] = {
            amp_diffs[0] < gparams->eparams->tnr.std_factor_amp * sqrtf(sigmas[0].amp * noise_reduction_factors[0]),
            amp_diffs[1] < gparams->eparams->tnr.std_factor_amp * sqrtf(sigmas[1].amp * noise_reduction_factors[1])
        };

        const bool choosing_conds[] = {
            conds_depth[0] && conds_short_long[0] && conds_spads[0] && conds_amplitude[0],
            conds_depth[1] && conds_short_long[1] && conds_spads[1] && conds_amplitude[1]
        };

        bool chosen_candidate[] = {false, false};
        if (!empty_candidates[0]) chosen_candidate[0] = choosing_conds[0];
        if (!empty_candidates[1]) chosen_candidate[1] = choosing_conds[1];
        if (empty_candidates[0] && !chosen_candidate[0]) chosen_candidate[0] = true;
        if (empty_candidates[1] && !chosen_candidate[0]) chosen_candidate[1] = true;

        // tnr
        if (chosen_candidate[0] && !empty_candidates[0]) ++tnr_counters[0][i];
        if (chosen_candidate[1] && !empty_candidates[1]) ++tnr_counters[1][i];
        if (chosen_candidate[0] && empty_candidates[0]) tnr_counters[0][i] = 1;
        if (chosen_candidate[1] && empty_candidates[1]) tnr_counters[1][i] = 1;
        if (tnr_counters[0][i] > (int)gparams->eparams->tnr.clip_counter)
            tnr_counters[0][i] = gparams->eparams->tnr.clip_counter;
        if (tnr_counters[1][i] > (int)gparams->eparams->tnr.clip_counter)
            tnr_counters[1][i] = gparams->eparams->tnr.clip_counter;

        const float alpha[] = {
            1.0f / clampf((float)tnr_counters[0][i], 1.0f, (float)gparams->eparams->tnr.max_counter),
            1.0f / clampf((float)tnr_counters[1][i], 1.0f, (float)gparams->eparams->tnr.max_counter)
        };

        if (chosen_candidate[0] && !empty_candidates[0])
            depth_candidates[0][i] = depth_in[i] * alpha[0] + depth_candidates[0][i] * (1.0f - alpha[0]);
        if (chosen_candidate[1] && !empty_candidates[1])
            depth_candidates[1][i] = depth_in[i] * alpha[1] + depth_candidates[1][i] * (1.0f - alpha[1]);
        if (chosen_candidate[0] && empty_candidates[0])
            depth_candidates[0][i] = depth_in[i];
        if (chosen_candidate[1] && empty_candidates[1])
            depth_candidates[1][i] = depth_in[i];
        if (gparams->eparams->tnr.amplitude_filter) {
            if (chosen_candidate[0] && !empty_candidates[0]) amplitude_candidates[0][i] =
                amplitude_in[i] * alpha[0] + amplitude_candidates[0][i] * (1.0f - alpha[0]);
            if (chosen_candidate[1] && !empty_candidates[1]) amplitude_candidates[1][i] =
                amplitude_in[i] * alpha[1] + amplitude_candidates[1][i] * (1.0f - alpha[1]);
            if (chosen_candidate[0] && empty_candidates[0]) amplitude_candidates[0][i] = amplitude_in[i];
            if (chosen_candidate[1] && empty_candidates[1]) amplitude_candidates[1][i] = amplitude_in[i];
        }
        else {
            if (chosen_candidate[0]) amplitude_candidates[0][i] = amplitude_in[i];
            if (chosen_candidate[1]) amplitude_candidates[1][i] = amplitude_in[i];
        }
        if (chosen_candidate[0]) {
            ambient_candidates[0][i] = ambient_in[i];
            short_long_candidates[0][i] = short_long_in[i];
            spads_candidates[0][i] = effective_spads_in[i];
        }
        if (chosen_candidate[1]) {
            ambient_candidates[1][i] = ambient_in[i];
            short_long_candidates[1][i] = short_long_in[i];
            spads_candidates[1][i] = effective_spads_in[i];
        }

        // update flicker score
        const bool no_chosen_candidate = !(chosen_candidate[0] || chosen_candidate[1]);
        if (chosen_candidate[0]) ++score_candidates[0][i];
        if (chosen_candidate[1]) ++score_candidates[1][i];
        if (!chosen_candidate[0] && !no_chosen_candidate) --score_candidates[0][i];
        if (!chosen_candidate[1] && !no_chosen_candidate) --score_candidates[1][i];
        score_candidates[0][i] = clampi(score_candidates[0][i], 0, gparams->eparams->flicker.flicker_max_frame);
        score_candidates[1][i] = clampi(score_candidates[1][i], 0, gparams->eparams->flicker.flicker_max_frame);

        // reset if no chosen cancdidate
        if (no_chosen_candidate) soft_reset(depth_in[i], amplitude_in[i], ambient_in[i], short_long_in[i],
            effective_spads_in[i], i);

        // merge if two chosen candidate
        if (chosen_candidate[0] && chosen_candidate[1]) merge_candidate(i);

        // reset if motion
        sigmas_t sigmas_current = compute_sigma(amplitude_in[i], ambient_in[i], short_long_in[i], i, size);
        sigmas_current.depth = sqrtf(sigmas_current.depth);
        sigmas_current.amp = sqrtf(sigmas_current.amp);
        const float diff_range = fabsf(previous_depth - depth_in[i]);
        const float diff_amp = fabsf(previous_amp_norm - amplitude_in[i] / effective_spads_in[i]);
        sigmas_current.amp /= effective_spads_in[i];
        motion_map[i] = ((diff_range > (gparams->eparams->motion.std_factor_dist * sigmas_current.depth * sqrtf(2.0f)))
            || (diff_amp > (gparams->eparams->motion.std_factor_amp * sigmas_current.amp * sqrtf(2.0f))))
            && (sigmas_current.depth < gparams->eparams->motion.max_std);
        motion_factor_map[i] = sigmas_current.depth < gparams->eparams->motion.max_std;
    }

    bool filtered_motion_map[MAX_IMAGE_SIZE];
    if (gparams->eparams->motion.spacial_filter) {
        spatial_filter(motion_map, motion_factor_map, width, height, filtered_motion_map);
    }

    const bool* motion_map_tmp = gparams->eparams->motion.spacial_filter ? filtered_motion_map : motion_map;
    for (unsigned i = 0; i < size; ++i) {
        if (motion_map_tmp[i]) hard_reset(depth_in[i], amplitude_in[i], ambient_in[i], short_long_in[i],
            effective_spads_in[i], i);
        const bool is_candidate_0 = choose_candidate(i);

        if (depth_out) depth_out[i] = is_candidate_0 ? depth_candidates[0][i] : depth_candidates[1][i];
        if (amplitude_out) amplitude_out[i] = is_candidate_0 ? amplitude_candidates[0][i] : amplitude_candidates[1][i];
        if (ambient_out) ambient_out[i] = is_candidate_0 ? ambient_candidates[0][i] : ambient_candidates[1][i];
        if (short_long_out) short_long_out[i] = is_candidate_0 ?
            short_long_candidates[0][i] : short_long_candidates[1][i];
        if (effective_spads_out) effective_spads_out[i] = is_candidate_0 ?
            spads_candidates[0][i] : spads_candidates[1][i];

        if (noise_reduction) {
            noise_reduction[i] = sqrtf(compute_noise_reduction(is_candidate_0 ?
                tnr_counters[0][i] : tnr_counters[1][i]));
            if (gparams->eparams->tnr.disable_conf_short && !short_long_out[i]) noise_reduction[i] = 1.0f;
        }

        // store current data for next image processing
        previous_candidates[i] = !is_candidate_0;
    }

    return EXIT_SUCCESS;
}

void vl53l9_algo_tnr_reset() {
    reset = true;
}

void init_candidates(const float* depth_in, const float* amplitude_in, const float* ambient_in,
        const bool* short_long_in, const float* effective_spads_in, unsigned size) {
    for (unsigned i = 0; i < size; ++i) {
        depth_candidates[0][i] = depth_in[i];
        amplitude_candidates[0][i] = amplitude_in[i];
        ambient_candidates[0][i] = ambient_in[i];
        short_long_candidates[0][i] = short_long_in[i];
        spads_candidates[0][i] = effective_spads_in[i];
        score_candidates[0][i] = 1;
        tnr_counters[0][i] = 1;

        depth_candidates[1][i] = gparams->eparams->invalid_distance;
        amplitude_candidates[1][i] = 0;
        ambient_candidates[1][i] = 0;
        short_long_candidates[1][i] = false;
        spads_candidates[1][i] = 0;
        score_candidates[1][i] = 0;
        tnr_counters[1][i] = 0;
    }
}

sigmas_t compute_sigma(float amplitude, float ambient, bool short_long, unsigned pixel_index, unsigned size) {
    const bool is_short = !short_long;
    const bool is_ch1 = !(2u * pixel_index / size);

    const float amp_norm = amplitude * gparams->iparams->amp_factor;
    const float amb_norm = ambient * (is_short ? gparams->iparams->scaling_short : gparams->iparams->scaling_long);
    const float photon_count = amp_norm + amb_norm;
    const unsigned amp_ref = is_short ?
        is_ch1 ? gparams->eparams->ref_amplitude_ch1_short : gparams->eparams->ref_amplitude_ch2_short
        : is_ch1 ? gparams->eparams->ref_amplitude_ch1_long : gparams->eparams->ref_amplitude_ch2_long;
    const float photon_count_ref = amp_ref * gparams->iparams->amp_factor;

    const bool is_div0 = !(amplitude + ambient);

    const float two_amp_sq = 2.0f * amplitude * amplitude;
    const float two_amp_ref_sq = 2.0f * amp_ref * amp_ref;
    const float d_fac = gparams->iparams->depth_factor;
    const sigmas_t res = {
        .depth = is_div0 ? 0.0f : d_fac * (photon_count / two_amp_sq + photon_count_ref / two_amp_ref_sq),
        .amp = is_div0 ? 0.0f : 0.5f * photon_count * (1 + photon_count / two_amp_sq)
    };

    return res;
}

float compute_noise_reduction(char tnr_counter) {
    const char max_counter = gparams->eparams->tnr.max_counter;

    if (tnr_counter <= max_counter && tnr_counter > 0) {
        return 1.0f / tnr_counter;
    }
    else if (tnr_counter > max_counter) {
        return (1.0f + powf(1.0f - 1.0f/max_counter, 1.0f + 2.0f * (tnr_counter - max_counter)))
            / (2.0f * max_counter - 1.0f);
    }
    else {
        return 1.0f;
    }
}

void soft_reset(float depth, float amplitude, float ambient, bool short_long, float effective_spads, unsigned i) {
    // replace lower counter
    bool lowest_counter = tnr_counters[0][i] < tnr_counters[1][i];

    // if counters are close and candidates have different SPADs, replace lowest SPAD
    const bool low_diff =
        (abs(tnr_counters[0][i] - tnr_counters[1][i]) <= (int)gparams->eparams->flicker.min_diff_counter)
        && (spads_candidates[0][i] != spads_candidates[1][i]);
    if (low_diff) lowest_counter = spads_candidates[0][i] < spads_candidates[1][i];

    // if counters are low and candidates have same SPADs, replace with long or short depending on which has the
    // highest exposure
    const bool low_diff_same_spad =
        (abs(tnr_counters[0][i] - tnr_counters[1][i]) <= (int)gparams->eparams->flicker.min_diff_counter)
        && (spads_candidates[0][i] == spads_candidates[1][i]);
    const unsigned fmode = gparams->eparams->flicker.flag_mode;
    if (fmode == 1) lowest_counter = short_long_candidates[0][i] < short_long_candidates[1][i]; // keep long
    if (fmode == 0) lowest_counter = short_long_candidates[0][i] > short_long_candidates[1][i]; // keep short

    // if short long are the same, fall back on lowest counter condition
    const bool low_diff_same_spad_same_flag = fmode == 2 ? low_diff_same_spad : low_diff_same_spad
        && short_long_candidates[0][i] == short_long_candidates[1][i];
    if (low_diff_same_spad_same_flag) lowest_counter = tnr_counters[0][i] < tnr_counters[1][i];

    if (!lowest_counter) score_candidates[0][i] =
        clampi(--score_candidates[0][i], 0, gparams->eparams->flicker.flicker_max_frame);
    if (lowest_counter) score_candidates[1][i] =
        clampi(--score_candidates[1][i], 0, gparams->eparams->flicker.flicker_max_frame);

    if (lowest_counter) {
        depth_candidates[0][i] = depth;
        amplitude_candidates[0][i] = amplitude;
        ambient_candidates[0][i] = ambient;
        short_long_candidates[0][i] = short_long;
        spads_candidates[0][i] = effective_spads;
        score_candidates[0][i] = 1;
        tnr_counters[0][i] = 1;
    }
    if (!lowest_counter) {
        depth_candidates[1][i] = depth;
        amplitude_candidates[1][i] = amplitude;
        ambient_candidates[1][i] = ambient;
        short_long_candidates[1][i] = short_long;
        spads_candidates[1][i] = effective_spads;
        score_candidates[1][i] = 1;
        tnr_counters[1][i] = 1;
    }
}

void merge_candidate(unsigned i) {
    depth_candidates[0][i] = (depth_candidates[0][i] * tnr_counters[0][i] + depth_candidates[1][i] * tnr_counters[1][i])
        / (tnr_counters[0][i] + tnr_counters[1][i]);
    amplitude_candidates[0][i] = (amplitude_candidates[0][i] * tnr_counters[0][i]
        + amplitude_candidates[1][i] * tnr_counters[1][i]) / (tnr_counters[0][i] + tnr_counters[1][i]);
    score_candidates[0][i] = clampi(score_candidates[0][i] + score_candidates[1][i], 0,
        gparams->eparams->flicker.flicker_max_frame);
    tnr_counters[0][i] = clampi(tnr_counters[0][i] + tnr_counters[1][i] - 2, 1, gparams->eparams->tnr.clip_counter);

    depth_candidates[1][i] = gparams->eparams->invalid_distance;
    amplitude_candidates[1][i] = 0.0f;
    ambient_candidates[1][i] = 0.0f;
    short_long_candidates[1][i] = false;
    spads_candidates[1][i] = 0.0f;
    score_candidates[1][i] = 0;
    tnr_counters[1][i] = 1;
}

void spatial_filter(const bool* motion_map, const bool* motion_factor_map, unsigned width, unsigned height,
        bool* filtered_motion_map) {
    const unsigned kernel_half_size = (unsigned)(gparams->eparams->motion.kernel_size / 2.0f);
    for (int line = 0; line < (int)height; ++line) {
        for (int col = 0; col < (int)width; ++col) {
            const unsigned id = line * width + col;
            const unsigned k_line_start = maxi(0, line - kernel_half_size);
            const unsigned k_line_end = mini(height, line + kernel_half_size + 1);
            const unsigned k_col_start = maxi(0, col - kernel_half_size);
            const unsigned k_col_end = mini(width, col + kernel_half_size + 1);
            unsigned ksum = 0;
            for (unsigned kline = k_line_start; kline < k_line_end; ++kline) {
                for (unsigned kcol = k_col_start; kcol < k_col_end; ++kcol) {
                    ksum += motion_map[kline * width + kcol];
                }
            }

            filtered_motion_map[id] = (ksum > gparams->eparams->motion.th_motion) && motion_factor_map[id];
        }
    }
}

void hard_reset(float depth, float amplitude, float ambient, bool short_long, float effective_spads, unsigned i) {
    depth_candidates[0][i] = depth;
    amplitude_candidates[0][i] = amplitude;
    ambient_candidates[0][i] = ambient;
    short_long_candidates[0][i] = short_long;
    spads_candidates[0][i] = effective_spads;
    score_candidates[0][i] = 1;
    tnr_counters[0][i] = 1;

    depth_candidates[1][i] = gparams->eparams->invalid_distance;
    amplitude_candidates[1][i] = 0.0f;
    ambient_candidates[1][i] = 0.0f;
    short_long_candidates[1][i] = false;
    spads_candidates[1][i] = 0.0f;
    score_candidates[1][i] = 0;
    tnr_counters[1][i] = 0;
}

bool choose_candidate(unsigned i) {
    const bool empty_candidate_1 = depth_candidates[1][i] == gparams->eparams->invalid_distance;

    // if 2nd candidate is empty choose first one
    bool is_candidate_0 = empty_candidate_1;

    const float sum_score = (float)(score_candidates[0][i] + score_candidates[1][i]);
    const float stat[] = {
        sum_score ? score_candidates[0][i] / sum_score : 0.5f,
        sum_score ? score_candidates[1][i] / sum_score : 0.5f
    };

    // check if stats give a clear majority candidate
    const bool low_stat = stat[0] + stat[1] <= gparams->eparams->flicker.th_stat;
    const bool low_diff = abs(score_candidates[0][i] - score_candidates[1][i])
        <= (int)gparams->eparams->flicker.min_diff_score;
    const bool low_flicker = low_diff || low_stat;
    const bool low_tnr = abs(tnr_counters[0][i] - tnr_counters[1][i])
        <= (int)gparams->eparams->flicker.min_diff_counter;

    // if scores give a clear majority candidate, take highest score
    if (!empty_candidate_1 && !low_flicker) {
        is_candidate_0 = stat[0] > stat[1];
    }

    // if scores are low but counters are high, take highest counter
    if (!empty_candidate_1 && low_flicker && !low_tnr) {
        is_candidate_0 = tnr_counters[0][i] > tnr_counters[1][i];
    }

    // if scores and counters are low, take highest SPAD if SPADs are different
    const bool same_spads = spads_candidates[0][i] == spads_candidates[1][i];
    if (!empty_candidate_1 && low_flicker && low_tnr && !same_spads) {
        is_candidate_0 = spads_candidates[0][i] > spads_candidates[1][i];
    }

    // if scores and counters are low, same SPADs and different short/long flag, take short or long depending on
    // highest exposure
    bool same_short_long;
    if (gparams->eparams->flicker.flag_mode < 2) {
        same_short_long = short_long_candidates[0][i] == short_long_candidates[1][i];
        const bool** slc = (const bool**)short_long_candidates;
        if (!empty_candidate_1 && low_flicker && low_tnr && same_spads && !same_short_long) {
            is_candidate_0 = gparams->eparams->flicker.flag_mode ? slc[0][i] > slc[1][i] : slc[0][i] < slc[1][i];
        }
    }
    else {
        same_short_long = true;
    }

    // if everything is similar revert to taking the highest stat (or the first candidate if same stat)
    if (!empty_candidate_1 && low_flicker && low_tnr && same_spads && same_short_long) {
        is_candidate_0 = stat[0] >= stat[1];
    }

    return is_candidate_0;
}
