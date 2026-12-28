#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t stream_pipeline_start(void);
void      stream_pipeline_set_paused(bool paused);
esp_err_t stream_pipeline_change_resolution(uint32_t width, uint32_t height);
esp_err_t stream_pipeline_set_encoder_params(uint32_t fps, uint32_t bitrate);
uint32_t  stream_pipeline_get_fps(void);
bool      stream_pipeline_is_bitrate_auto(void);
