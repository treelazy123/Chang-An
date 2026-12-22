/*
 * VL53L9 CSI post-processing application module.
 *
 * Adapted from stm32n6570-dk-0.6.0/app/postprocess_csi/postprocess_csi.c:
 *  - sensor init, CSI pipe setup and the frame event loop live in tof.c
 *  - this module only owns the transform pipeline: init once, then feed
 *    each parsed CSI frame and get a 54x42 float depth map back
 *  - malloc'ed pipeline buffers land in the AXISRAM1 heap (see linker script)
 */

#include "vl53l9_conf.h"
#if FEATURE_VL53L9

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vl53l9.h"
#include "vl53l9_device.h"
#include "vl53l9_transform.h"
#include "vl53l9_utils.h"

#include "postprocess_csi.h"

static transform_t *s_p_transform = NULL;

static memory_t s_in_raw_mem;
static memory_t s_out_depth_mem;

static memories_t s_in_raw_mems;
static memories_t s_out_depth_mems;

static stream_buffer_t s_stream_buffer_items[2];
static stream_buffers_t s_stream_buffers;

static uint16_t s_resolution = 0;

/* copy one parsed CSI frame into the compact raw input buffer,
 * dropping the CSI line padding */
static int dump_csi_frame(vl53l9_frame_t *p_frame, uint16_t resolution,
                          uint8_t *p_buffer, size_t *buffer_size) {
    void *ptr_cursor = p_buffer;
    uint16_t frame_size =
        resolution * (sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint16_t) + 0.5) + sizeof(vl53l9_metadata_t);
    if (frame_size > *buffer_size) {
        return -1; /* output buffer too small */
    }

    memcpy(ptr_cursor, p_frame->p_distance, sizeof(uint16_t) * resolution);
    ptr_cursor += resolution * sizeof(uint16_t);
    memcpy(ptr_cursor, p_frame->p_amplitude, sizeof(uint16_t) * resolution);
    ptr_cursor += resolution * sizeof(uint16_t);
    memcpy(ptr_cursor, p_frame->p_ambient, sizeof(uint16_t) * resolution);
    ptr_cursor += resolution * sizeof(uint16_t);
    memcpy(ptr_cursor, p_frame->p_dss_lut, 0.5 * resolution);
    ptr_cursor += (uint32_t)(0.5 * resolution);
    memcpy(ptr_cursor, p_frame->p_metadata, sizeof(vl53l9_metadata_t));
    ptr_cursor += sizeof(vl53l9_metadata_t);

    if ((ptr_cursor - (void *)p_buffer) != frame_size) {
        return -1;
    }
    *buffer_size = frame_size;

    return 0;
}

static memory_t allocate_memory(uint16_t size) {
    memory_t memory;
    memory.size = size;
    memory.data = malloc(size);
    return memory;
}

/*
 * Build the pipeline: raw 100x149 in -> depth 54x42 out (ZF32, mm).
 * Must be called after vl53l9_init() and before vl53l9_start().
 */
int postprocess_init(uint8_t *p_calib_data) {

    int ret;
    vl53l9_profile_t *p_profile = &g_ranging_profiles[VL53L9_USECASE_AR_RANGE];

    uint16_t raw_buffer_size, frame_buffer_size; /* bytes */
    uint8_t width = 0, height = 0;               /* pixels */
    vl53l9_get_raw_buffer_size(p_profile->binning, &raw_buffer_size);
    vl53l9_utils_get_resolution(p_profile->binning, &width, &height);
    frame_buffer_size = width * height * sizeof(float);
    s_resolution = width * height;

    /* create and initialize the transform instance */
    s_p_transform = vl53l9_transform_create();
    if (s_p_transform == NULL) {
        return -1;
    }

    ret = transform_initialize(s_p_transform);
    if (ret) {
        return ret;
    }

    /* build raw stream capabilities:
     * input size covers the CSI frame with status line (100x149 for binning 2) */
    uint32_t in_width, in_height, out_width, out_height;
    if (p_profile->binning == 2) {
        in_width = 100;
        in_height = 149;
        out_width = 54;
        out_height = 42;
    } else if (p_profile->binning == 4) {
        in_width = 100;
        in_height = 39;
        out_width = 24;
        out_height = 20;
    } else {
        /* unsupported binning */
        return -1;
    }

    property_t raw_format = { "format", { .val.v_string = "3DMD", .tid = VTID_STRING } };
    property_t raw_width = { "width", { .val.v_uint32 = in_width, .tid = VTID_UINT32 } };
    property_t raw_height = { "height", { .val.v_uint32 = in_height, .tid = VTID_UINT32 } };

    properties_t *raw_props = properties_new(3); /* format, width, height */
    properties_add(raw_props, &raw_format);
    properties_add(raw_props, &raw_width);
    properties_add(raw_props, &raw_height);
    capabilities_t *raw_caps = capabilities_new_simple(&raw_props);

    /* build depth stream capabilities */
    property_t depth_format = { "format", { .val.v_string = "ZF32", .tid = VTID_STRING } };
    property_t depth_width = { "width", { .val.v_uint32 = out_width, .tid = VTID_UINT32 } };
    property_t depth_height = { "height", { .val.v_uint32 = out_height, .tid = VTID_UINT32 } };

    properties_t *depth_props = properties_new(3); /* format, width, height */
    properties_add(depth_props, &depth_format);
    properties_add(depth_props, &depth_width);
    properties_add(depth_props, &depth_height);
    capabilities_t *depth_caps = capabilities_new_simple(&depth_props);

    /* input stream must be configured before output ones */
    ret = transform_set_stream_capabilities(s_p_transform, "raw", raw_caps);
    if (ret) {
        return ret;
    }

    ret = transform_set_stream_capabilities(s_p_transform, "depth", depth_caps);
    if (ret) {
        return ret;
    }

    properties_free(raw_props, NULL);
    properties_free(depth_props, NULL);
    capabilities_free(raw_caps, NULL);
    capabilities_free(depth_caps, NULL);

    /* mandatory control: OTP calibration data, must be set before prepare() */
    ret = transform_set_control(s_p_transform, "calib-buffer",
                                (value_t){ .val.v_ptr = p_calib_data, .tid = VTID_POINTER });
    if (ret) {
        return ret;
    }

    /* check pipeline configuration and compute internal parameters */
    ret = transform_prepare(s_p_transform);
    if (ret) {
        return ret;
    }

    /* allocate input / output buffers */
    s_in_raw_mem = allocate_memory(raw_buffer_size);
    s_out_depth_mem = allocate_memory(frame_buffer_size);
    if ((s_in_raw_mem.data == NULL) || (s_out_depth_mem.data == NULL)) {
        return -1;
    }

    s_in_raw_mems = (memories_t){ .items = &s_in_raw_mem, .size = 1, .capacity = 1, .item_size = sizeof(memory_t) };
    s_out_depth_mems = (memories_t){ .items = &s_out_depth_mem, .size = 1, .capacity = 1, .item_size = sizeof(memory_t) };

    s_stream_buffer_items[0] = (stream_buffer_t){ .name = "raw", .buffer = { .memories = &s_in_raw_mems, .nb = 1 } };
    s_stream_buffer_items[1] = (stream_buffer_t){ .name = "depth", .buffer = { .memories = &s_out_depth_mems, .nb = 1 } };

    s_stream_buffers = (stream_buffers_t){ .items = s_stream_buffer_items,
                                           .size = 2,
                                           .capacity = 2,
                                           .item_size = sizeof(stream_buffer_t) };

    return 0;
}

/*
 * Feed one parsed CSI frame through the pipeline.
 * Call after vl53l9_utils_parse_frame() on each frame event.
 */
int postprocess_process_frame(vl53l9_frame_t *p_frame) {

    int ret;

    /* copy frame and skip CSI padding */
    ret = dump_csi_frame(p_frame, s_resolution, (uint8_t *)s_in_raw_mem.data, &s_in_raw_mem.size);
    if (ret) {
        return ret;
    }

    /* process the previous frame while the sensor is acquiring the next one */
    ret = transform_process_stream(s_p_transform, &s_stream_buffers);
    if (ret) {
        return ret;
    }

    return 0;
}

/* depth map output: s_resolution float values, millimeters */
float *postprocess_get_depth(void) {
    return (float *)s_out_depth_mem.data;
}

uint16_t postprocess_get_resolution(void) {
    return s_resolution;
}

#endif /* FEATURE_VL53L9 */
