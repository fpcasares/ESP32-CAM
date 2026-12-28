#include "stream_pipeline.h"
#include "app_config.h"
#include "camera_capture.h"
#include "frame_queue.h"
#include "h264_encoder.h"
#include "http_ws_server.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "PIPELINE";

static volatile bool      s_paused          = false;
static volatile bool      s_capture_parked  = false;
static volatile bool      s_force_idr_sync  = false;
static volatile uint32_t  s_target_fps      = APP_VIDEO_FPS;
static volatile uint32_t  s_manual_bitrate  = 0; /* 0 = Auto per resolution */
static SemaphoreHandle_t  s_reconfig_mutex  = NULL;

void stream_pipeline_set_paused(bool paused) {
    s_paused = paused;
}

uint32_t stream_pipeline_get_fps(void) {
    return s_target_fps;
}

bool stream_pipeline_is_bitrate_auto(void) {
    return (s_manual_bitrate == 0);
}

static void capture_encode_task(void *arg) {
    ESP_LOGI(TAG, "Capture+Encode task running on Core %d (paced to %lu fps)",
             xPortGetCoreID(), (unsigned long)s_target_fps);

    int64_t next_encode_us = 0;

    while (1) {
        if (s_paused) {
            s_capture_parked = true;
            next_encode_us = 0;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        s_capture_parked = false;

        cam_raw_frame_t raw = {0};
        if (camera_capture_acquire(&raw) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        if (!s_paused && http_ws_server_has_client()) {
            uint32_t fps = s_target_fps;
            if (fps < 5)  fps = 5;
            if (fps > 30) fps = 30;
            int64_t frame_interval_us = 1000000LL / (int64_t)fps;
            int64_t now_us = esp_timer_get_time();

            /* Pace encoding to steady s_target_fps */
            if (next_encode_us == 0 || now_us >= next_encode_us) {
                if (next_encode_us == 0 || (now_us - next_encode_us) > (frame_interval_us * 2)) {
                    next_encode_us = now_us + frame_interval_us;
                } else {
                    next_encode_us += frame_interval_us;
                }

                const uint8_t *nal_data = NULL;
                size_t nal_len = 0;
                bool is_key = false;

                if (h264_encoder_encode((const uint8_t *)raw.data, raw.len, &nal_data, &nal_len, &is_key) == ESP_OK) {
                    frame_queue_push_drop_if_full(nal_data, nal_len, is_key);
                }
            }
        } else {
            next_encode_us = 0;
        }

        camera_capture_release(&raw);
    }
}

static void net_tx_task(void *arg) {
    ESP_LOGI(TAG, "Network TX task running on Core %d", xPortGetCoreID());

    h264_frame_t frame = {0};
    bool wait_for_idr = true;
    uint32_t last_seq = 0;

    while (1) {
        if (!frame_queue_pop(&frame, 200)) {
            if (s_force_idr_sync) {
                wait_for_idr = true;
                last_seq = 0;
                s_force_idr_sync = false;
            }
            continue;
        }

        if (s_force_idr_sync) {
            wait_for_idr = true;
            last_seq = 0;
            s_force_idr_sync = false;
        }

        if (s_paused || !http_ws_server_has_client()) {
            wait_for_idr = true;
            last_seq = 0;
            frame_queue_free(&frame);
            continue;
        }

        if (last_seq != 0 && frame.seq != last_seq + 1) {
            wait_for_idr = true;
        }

        if (wait_for_idr && !frame.is_keyframe) {
            frame_queue_free(&frame);
            continue;
        }

        wait_for_idr = false;
        last_seq = frame.seq;

        if (http_ws_server_send_binary_async(frame.data, frame.len) == ESP_OK) {
            frame_queue_mark_sent();
        } else {
            wait_for_idr = true;
        }

        frame_queue_free(&frame);
    }
}

static void park_capture_task(void) {
    s_paused = true;
    int wait_ms = 0;
    while (!s_capture_parked && wait_ms < 1000) {
        vTaskDelay(pdMS_TO_TICKS(10));
        wait_ms += 10;
    }
    frame_queue_flush();
    s_force_idr_sync = true;
}

esp_err_t stream_pipeline_change_resolution(uint32_t width, uint32_t height) {
    if (!s_reconfig_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_reconfig_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    park_capture_task();

    esp_err_t err = camera_capture_set_resolution(width, height);

    uint32_t actual_w = 0, actual_h = 0;
    camera_capture_get_resolution(&actual_w, &actual_h);
    esp_err_t enc_err = h264_encoder_init_with_params(actual_w, actual_h, s_target_fps, s_manual_bitrate);
    if (enc_err != ESP_OK && err == ESP_OK) {
        err = enc_err;
    }

    http_ws_server_send_text_async("reconfig");
    s_paused = false;

    xSemaphoreGive(s_reconfig_mutex);
    return err;
}

esp_err_t stream_pipeline_set_encoder_params(uint32_t fps, uint32_t bitrate) {
    if (!s_reconfig_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_reconfig_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (fps < 5 || fps > 30) {
        fps = s_target_fps;
    }
    if (bitrate != 0) {
        if (bitrate < 500000)  bitrate = 500000;
        if (bitrate > 6000000) bitrate = 6000000;
    }

    park_capture_task();

    s_target_fps     = fps;
    s_manual_bitrate = bitrate;

    uint32_t actual_w = 0, actual_h = 0;
    camera_capture_get_resolution(&actual_w, &actual_h);
    esp_err_t err = h264_encoder_init_with_params(actual_w, actual_h, s_target_fps, s_manual_bitrate);

    http_ws_server_send_text_async("reconfig");
    s_paused = false;

    xSemaphoreGive(s_reconfig_mutex);
    return err;
}

esp_err_t stream_pipeline_start(void) {
    if (!s_reconfig_mutex) {
        s_reconfig_mutex = xSemaphoreCreateMutex();
    }

    BaseType_t ok0 = xTaskCreatePinnedToCore(
        capture_encode_task, "h264_cap_enc",
        APP_CAPTURE_TASK_STACK, NULL, APP_CAPTURE_TASK_PRIO, NULL, APP_CAPTURE_TASK_CORE
    );
    BaseType_t ok1 = xTaskCreatePinnedToCore(
        net_tx_task, "h264_net_tx",
        APP_NET_TX_TASK_STACK, NULL, APP_NET_TX_TASK_PRIO, NULL, APP_NET_TX_TASK_CORE
    );

    if (ok0 != pdPASS || ok1 != pdPASS) {
        ESP_LOGE(TAG, "Failed to create dual-core pipeline tasks");
        return ESP_FAIL;
    }
    return ESP_OK;
}
