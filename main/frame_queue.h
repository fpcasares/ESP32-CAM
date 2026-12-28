#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_config.h"

typedef struct {
    uint32_t frames_enqueued;
    uint32_t frames_sent;
    uint32_t frames_dropped;
} frame_queue_stats_t;

esp_err_t frame_queue_init(void);
bool      frame_queue_push_drop_if_full(const uint8_t *data, size_t len, bool is_keyframe);
bool      frame_queue_pop(h264_frame_t *out_frame, uint32_t timeout_ms);
void      frame_queue_free(h264_frame_t *frame);
void      frame_queue_flush(void);
void      frame_queue_mark_sent(void);
void      frame_queue_get_stats(frame_queue_stats_t *out_stats);
