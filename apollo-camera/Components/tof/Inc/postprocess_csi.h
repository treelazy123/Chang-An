#ifndef POSTPROCESS_CSI_H
#define POSTPROCESS_CSI_H

#include <stdint.h>
#include "vl53l9_utils.h"

int postprocess_init(uint8_t *p_calib_data);
int postprocess_process_frame(vl53l9_frame_t *p_frame);
float *postprocess_get_depth(void);
uint16_t postprocess_get_resolution(void);

#endif /* POSTPROCESS_CSI_H */
