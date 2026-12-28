#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t h264_encoder_init(uint32_t width, uint32_t height);
esp_err_t h264_encoder_init_with_params(uint32_t width, uint32_t height,
                                        uint32_t fps, uint32_t bitrate);
uint32_t  h264_encoder_get_fps(void);
uint32_t  h264_encoder_get_bitrate(void);
esp_err_t h264_encoder_encode(const uint8_t *yuv_data, size_t yuv_len,
                              const uint8_t **out_data, size_t *out_len,
                              bool *is_key);
void      h264_encoder_deinit(void);
