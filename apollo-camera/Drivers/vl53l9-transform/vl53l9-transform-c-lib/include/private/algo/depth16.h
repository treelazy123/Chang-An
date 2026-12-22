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

typedef enum depth16_format_e {
    DEPTH16_FORMAT_DEFAULT,
    DEPTH16_FORMAT_3DMAX,
    DEPTH16_FORMAT_CUSTOM
} depth16_format_e;

typedef struct depth16_params_t {
    depth16_format_e format;
} depth16_params_t;

void vl53l9_algo_depth16_init_default_params(depth16_params_t *params);

int vl53l9_algo_depth16(const float *depth, const unsigned char *filter_status, const float *confidence,
                        const float *conf_thr,

                        unsigned short *depth16,

                        const depth16_params_t *params, unsigned size);

#ifdef __cplusplus
}
#endif
