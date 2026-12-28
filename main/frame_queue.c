#include "frame_queue.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

static QueueHandle_t s_queue = NULL;
static uint32_t s_seq = 0;
static frame_queue_stats_t s_stats = {0};

esp_err_t frame_queue_init(void) {
    s_queue = xQueueCreate(APP_FRAME_QUEUE_DEPTH, sizeof(h264_frame_t));
    return s_queue ? ESP_OK : ESP_ERR_NO_MEM;
}

bool frame_queue_push_drop_if_full(const uint8_t *data, size_t len, bool is_keyframe) {
    if (!s_queue || !data || len == 0) return false;

    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!copy) {
        s_stats.frames_dropped++;
        return false;
    }

    memcpy(copy, data, len);

    h264_frame_t item = {
        .data        = copy,
        .len         = len,
        .is_keyframe = is_keyframe,
        .seq         = ++s_seq,
    };

    if (xQueueSend(s_queue, &item, 0) != pdTRUE) {
        heap_caps_free(copy);
        s_stats.frames_dropped++;
        return false;
    }

    s_stats.frames_enqueued++;
    return true;
}

bool frame_queue_pop(h264_frame_t *out_frame, uint32_t timeout_ms) {
    if (!s_queue || !out_frame) return false;
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xQueueReceive(s_queue, out_frame, ticks) == pdTRUE;
}

void frame_queue_free(h264_frame_t *frame) {
    if (frame && frame->data) {
        heap_caps_free(frame->data);
        frame->data = NULL;
        frame->len  = 0;
    }
}

void frame_queue_mark_sent(void) {
    s_stats.frames_sent++;
}

void frame_queue_get_stats(frame_queue_stats_t *out_stats) {
    if (out_stats) {
        *out_stats = s_stats;
    }
}

void frame_queue_flush(void) {
    if (!s_queue) return;
    h264_frame_t tmp;
    while (xQueueReceive(s_queue, &tmp, 0) == pdTRUE) {
        frame_queue_free(&tmp);
    }
}
