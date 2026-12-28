#include "h264_encoder.h"
#include "app_config.h"

#include "esp_h264_enc_single.h"
#include "esp_h264_enc_single_hw.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "H264_ENC";

static esp_h264_enc_handle_t s_enc = NULL;
static uint8_t *s_out_buf = NULL;
static uint32_t s_active_fps     = APP_VIDEO_FPS;
static uint32_t s_active_bitrate = APP_VIDEO_BITRATE;

static uint32_t pick_bitrate_for_res(uint32_t width, uint32_t height) {
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    uint32_t target = APP_VIDEO_BITRATE;
    if (pixels <= 650000ULL) {
        target = 1800000; /* 800x640, 800x800: smooth over 2.4 GHz Wi-Fi */
    } else if (pixels <= 1300000ULL) {
        target = 2400000; /* 800x1280, 1280x960 */
    } else {
        target = APP_VIDEO_BITRATE; /* 1920x1080 */
    }
    return (target < APP_VIDEO_BITRATE) ? target : APP_VIDEO_BITRATE;
}

static bool detect_annexb_keyframe(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i + 4 < len; i++) {
        if (buf[i] == 0x00 && buf[i + 1] == 0x00) {
            size_t offset = 0;
            if (buf[i + 2] == 0x01) {
                offset = 3;
            } else if (buf[i + 2] == 0x00 && buf[i + 3] == 0x01) {
                offset = 4;
            }
            if (offset > 0 && (i + offset) < len) {
                uint8_t nal_type = buf[i + offset] & 0x1F;
                if (nal_type == 5 || nal_type == 7) {
                    return true;
                }
                i += offset;
            }
        }
    }
    return false;
}

esp_err_t h264_encoder_init_with_params(uint32_t width, uint32_t height,
                                        uint32_t fps, uint32_t bitrate) {
    if (width == 0 || height == 0) {
        ESP_LOGE(TAG, "Invalid encoder resolution: %lux%lu",
                 (unsigned long)width, (unsigned long)height);
        return ESP_ERR_INVALID_ARG;
    }

    if (fps < 5)  fps = APP_VIDEO_FPS;
    if (fps > 30) fps = 30;

    uint32_t target_bitrate = (bitrate == 0) ? pick_bitrate_for_res(width, height) : bitrate;
    if (target_bitrate < 500000)  target_bitrate = 500000;
    if (target_bitrate > 6000000) target_bitrate = 6000000;

    uint8_t gop = (fps <= 15) ? (uint8_t)fps : 15;

    h264_encoder_deinit();
    s_active_fps     = fps;
    s_active_bitrate = target_bitrate;

    esp_h264_enc_cfg_hw_t cfg = {
        .pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY,
        .gop      = gop,
        .fps      = (uint8_t)fps,
        .res      = {
            .width  = (uint16_t)width,
            .height = (uint16_t)height,
        },
        .rc = {
            .bitrate = target_bitrate,
            .qp_min  = APP_H264_QP_MIN,
            .qp_max  = APP_H264_QP_MAX,
        },
    };

    esp_h264_err_t ret = esp_h264_enc_hw_new(&cfg, &s_enc);
    if (ret != ESP_H264_ERR_OK || !s_enc) {
        ESP_LOGE(TAG, "esp_h264_enc_hw_new failed (%d)", ret);
        return ESP_FAIL;
    }

    ret = esp_h264_enc_open(s_enc);
    if (ret != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_enc_open failed (%d)", ret);
        esp_h264_enc_del(s_enc);
        s_enc = NULL;
        return ESP_FAIL;
    }

    s_out_buf = heap_caps_aligned_alloc(64, APP_MAX_NAL_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_out_buf) {
        ESP_LOGE(TAG, "Failed to allocate %d-byte PSRAM encode buffer", APP_MAX_NAL_SIZE);
        h264_encoder_deinit();
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "HW H.264 encoder ready: %lux%lu @ %lu fps, %lu bps (GOP=%u)",
             (unsigned long)width, (unsigned long)height,
             (unsigned long)s_active_fps, (unsigned long)s_active_bitrate, (unsigned)gop);
    return ESP_OK;
}

esp_err_t h264_encoder_init(uint32_t width, uint32_t height) {
    return h264_encoder_init_with_params(width, height, s_active_fps, 0);
}

uint32_t h264_encoder_get_fps(void) {
    return s_active_fps;
}

uint32_t h264_encoder_get_bitrate(void) {
    return s_active_bitrate;
}

esp_err_t h264_encoder_encode(const uint8_t *yuv_data, size_t yuv_len,
                              const uint8_t **out_data, size_t *out_len,
                              bool *is_key) {
    if (!s_enc || !s_out_buf || !yuv_data) return ESP_ERR_INVALID_STATE;

    esp_h264_enc_in_frame_t in_frame = {
        .raw_data = {
            .buffer = (uint8_t *)yuv_data,
            .len    = yuv_len,
        },
    };
    esp_h264_enc_out_frame_t out_frame = {
        .raw_data = {
            .buffer = s_out_buf,
            .len    = APP_MAX_NAL_SIZE,
        },
    };

    esp_h264_err_t ret = esp_h264_enc_process(s_enc, &in_frame, &out_frame);
    if (ret != ESP_H264_ERR_OK || out_frame.length == 0) {
        static uint32_t enc_err_cnt = 0;
        if ((enc_err_cnt++ % 25) == 0) {
            ESP_LOGW(TAG, "esp_h264_enc_process failed: ret=%d, in_len=%u, out_len=%u",
                     ret, (unsigned)yuv_len, (unsigned)out_frame.length);
        }
        return ESP_FAIL;
    }

    *out_data = s_out_buf;
    *out_len  = out_frame.length;
    *is_key   = (out_frame.frame_type == ESP_H264_FRAME_TYPE_IDR) ||
                detect_annexb_keyframe(s_out_buf, out_frame.length);
    return ESP_OK;
}

void h264_encoder_deinit(void) {
    if (s_enc) {
        esp_h264_enc_close(s_enc);
        esp_h264_enc_del(s_enc);
        s_enc = NULL;
    }
    if (s_out_buf) {
        heap_caps_free(s_out_buf);
        s_out_buf = NULL;
    }
}
