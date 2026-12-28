#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define CAM_MAX_MODES 8

typedef struct {
    void    *data;      /* Pointer to YUV420 raw frame in PSRAM */
    size_t   len;       /* Byte length of captured frame */
    uint32_t buf_index; /* Internal V4L2 buffer index for release */
} cam_raw_frame_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t sensor_fps;
    char     label[32];
} cam_mode_info_t;

esp_err_t camera_capture_init(void);
void      camera_capture_get_resolution(uint32_t *out_width, uint32_t *out_height);
size_t    camera_capture_get_modes(cam_mode_info_t *out_modes, size_t max_modes);
esp_err_t camera_capture_set_resolution(uint32_t width, uint32_t height);
esp_err_t camera_capture_acquire(cam_raw_frame_t *out_frame);
esp_err_t camera_capture_release(const cam_raw_frame_t *frame);
void      camera_capture_deinit(void);
