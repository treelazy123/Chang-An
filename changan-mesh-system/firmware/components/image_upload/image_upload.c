#include "image_upload.h"
#include "image_assets.gen.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <stdlib.h>
#include <string.h>

#define IMAGE_QUEUE_LEN 5

static QueueHandle_t queue;
static size_t asset_cursor;

void image_upload_init(void) {
    if (queue == NULL) {
        queue = xQueueCreate(IMAGE_QUEUE_LEN, sizeof(image_frame_t *));
    }
}

/* own_data=false references flash-resident assets, so large self-test images do
 * not have to fit in the free heap alongside the queue. */
static image_frame_t *frame_new(const char *id, uint8_t *data, size_t len, bool own_data) {
    image_frame_t *frame = calloc(1, sizeof(*frame));
    if (!frame) { return NULL; }
    frame->data = data;
    frame->len = len;
    frame->owned = own_data;
    strncpy(frame->id, id, sizeof(frame->id) - 1);
    frame->id[sizeof(frame->id) - 1] = '\0';
    return frame;
}

static image_frame_t *frame_alloc(const char *id, const uint8_t *data, size_t len) {
    uint8_t *copy = malloc(len);
    if (!copy) { return NULL; }
    memcpy(copy, data, len);
    image_frame_t *frame = frame_new(id, copy, len, true);
    if (!frame) { free(copy); }
    return frame;
}

static bool frame_push(image_frame_t *frame) {
    /* Drop the oldest frame when full so the newest one always wins. */
    while (xQueueSend(queue, &frame, 0) != pdTRUE) {
        image_frame_t *old = NULL;
        if (xQueueReceive(queue, &old, 0) != pdTRUE) {
            image_upload_release(frame);
            return false;
        }
        image_upload_release(old);
    }
    return true;
}

bool image_upload_enqueue(const char *id, const uint8_t *data, size_t len) {
    if (queue == NULL || id == NULL || data == NULL || len == 0 || len > IMAGE_FRAME_MAX) {
        return false;
    }
    image_frame_t *frame = frame_alloc(id, data, len);
    if (!frame) { return false; }
    return frame_push(frame);
}

void image_upload_prime(void) {
    if (queue == NULL) { return; }
#if IMAGE_ASSET_COUNT > 0
    image_asset_t assets[IMAGE_ASSET_COUNT];
    size_t count = image_assets_load(assets);
    if (count == 0) { return; }
    /* Seed one queue batch per call, rotating so every asset is exercised even
     * when the asset count exceeds the queue length. */
    size_t batch = count < IMAGE_QUEUE_LEN ? count : IMAGE_QUEUE_LEN;
    for (size_t i = 0; i < batch; i++) {
        image_asset_t *asset = &assets[(asset_cursor + i) % count];
        if (asset->len > IMAGE_FRAME_MAX) { continue; }
        image_frame_t *frame = frame_new(asset->name, (uint8_t *)asset->data, asset->len, false);
        if (frame) { frame_push(frame); }
    }
    asset_cursor = (asset_cursor + batch) % count;
#endif
}

image_frame_t *image_upload_pop(void) {
    if (queue == NULL) { return NULL; }
    image_frame_t *frame = NULL;
    if (xQueueReceive(queue, &frame, 0) != pdTRUE) { return NULL; }
    return frame;
}

void image_upload_release(image_frame_t *frame) {
    if (frame == NULL) { return; }
    if (frame->owned) { free(frame->data); }
    free(frame);
}

size_t image_upload_queued(void) {
    return queue == NULL ? 0 : (size_t)uxQueueMessagesWaiting(queue);
}
