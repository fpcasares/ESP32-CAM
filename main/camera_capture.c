#include "camera_capture.h"
#include "app_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "linux/videodev2.h"

static const char *TAG = "CAM_CAP";

static int      s_cam_fd = -1;
static void    *s_bufs[APP_V4L2_BUF_COUNT] = {0};
static size_t   s_buf_lens[APP_V4L2_BUF_COUNT] = {0};
static uint32_t s_width  = APP_VIDEO_WIDTH;
static uint32_t s_height = APP_VIDEO_HEIGHT;

static esp_cam_sensor_format_t s_sensor_fmts[CAM_MAX_MODES];
static size_t                  s_sensor_fmt_count = 0;
static int                     s_active_fmt_idx   = -1;

static void stop_and_release_buffers(void) {
    if (s_cam_fd < 0) return;

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(s_cam_fd, VIDIOC_STREAMOFF, &type);

    for (int i = 0; i < APP_V4L2_BUF_COUNT; i++) {
        if (s_bufs[i] && s_bufs[i] != MAP_FAILED) {
            munmap(s_bufs[i], s_buf_lens[i]);
            s_bufs[i] = NULL;
            s_buf_lens[i] = 0;
        }
    }

    /* Release driver-side V4L2 buffers (required by esp_video >= 2.5 before VIDIOC_S_SENSOR_FMT) */
    struct v4l2_requestbuffers req = {
        .count  = 0,
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    ioctl(s_cam_fd, VIDIOC_REQBUFS, &req);
}

static esp_err_t negotiate_and_start_stream(uint32_t width, uint32_t height) {
    struct v4l2_format set_fmt = {0};
    set_fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    set_fmt.fmt.pix.width       = width;
    set_fmt.fmt.pix.height      = height;
    set_fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;

    if (ioctl(s_cam_fd, VIDIOC_S_FMT, &set_fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT (%lux%lu YU12) failed (errno=%d: %s)",
                 (unsigned long)width, (unsigned long)height, errno, strerror(errno));
        return ESP_FAIL;
    }

    s_width  = set_fmt.fmt.pix.width;
    s_height = set_fmt.fmt.pix.height;
    ESP_LOGI(TAG, "Negotiated capture format: %lux%lu YU12",
             (unsigned long)s_width, (unsigned long)s_height);

    struct v4l2_requestbuffers req = {
        .count  = APP_V4L2_BUF_COUNT,
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_cam_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed (errno=%d: %s)", errno, strerror(errno));
        return ESP_FAIL;
    }

    for (uint32_t i = 0; i < req.count && i < APP_V4L2_BUF_COUNT; i++) {
        struct v4l2_buffer buf = {
            .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
            .index  = i,
        };
        if (ioctl(s_cam_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF %lu failed", (unsigned long)i);
            stop_and_release_buffers();
            return ESP_FAIL;
        }
        s_buf_lens[i] = buf.length;
        s_bufs[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_cam_fd, buf.m.offset);
        if (s_bufs[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap buffer %lu failed", (unsigned long)i);
            stop_and_release_buffers();
            return ESP_FAIL;
        }
        if (ioctl(s_cam_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "Initial VIDIOC_QBUF %lu failed", (unsigned long)i);
            stop_and_release_buffers();
            return ESP_FAIL;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_cam_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed (errno=%d: %s)", errno, strerror(errno));
        stop_and_release_buffers();
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "MIPI-CSI capture started (%d ring buffers, %lux%lu)",
             APP_V4L2_BUF_COUNT, (unsigned long)s_width, (unsigned long)s_height);
    return ESP_OK;
}

static void enumerate_sensor_modes(void) {
    s_sensor_fmt_count = 0;
    struct v4l2_sensor_format_enum sen_enum = {0};
    for (sen_enum.index = 0; sen_enum.index < CAM_MAX_MODES; sen_enum.index++) {
        if (ioctl(s_cam_fd, VIDIOC_ENUM_SENSOR_FMT, &sen_enum) != 0) {
            break;
        }
        if (sen_enum.format.port != ESP_CAM_SENSOR_MIPI_CSI) {
            continue;
        }
        s_sensor_fmts[s_sensor_fmt_count] = sen_enum.format;
        ESP_LOGI(TAG, "Allowed sensor mode[%u]: %ux%u @ %u fps (%s)",
                 (unsigned)s_sensor_fmt_count,
                 (unsigned)sen_enum.format.width,
                 (unsigned)sen_enum.format.height,
                 (unsigned)sen_enum.format.fps,
                 sen_enum.format.name ? sen_enum.format.name : "unnamed");
        s_sensor_fmt_count++;
    }
}

esp_err_t camera_capture_init(void) {
    /* 1. Initialize esp_video MIPI-CSI + SCCB I2C subsystem */
    esp_video_init_csi_config_t csi_cfg = {
        .sccb_config = {
            .init_sccb = true,
            .i2c_config = {
                .port    = 0,
                .scl_pin = APP_CAM_SCCB_SCL_GPIO,
                .sda_pin = APP_CAM_SCCB_SDA_GPIO,
            },
            .freq = APP_CAM_SCCB_FREQ_HZ,
        },
        .reset_pin = GPIO_NUM_NC,
        .pwdn_pin  = GPIO_NUM_NC,
    };

    esp_video_init_config_t video_cfg = {
        .csi = &csi_cfg,
    };

    esp_err_t err = esp_video_init(&video_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 2. Open V4L2 MIPI-CSI device */
    s_cam_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDWR);
    if (s_cam_fd < 0) {
        ESP_LOGE(TAG, "Failed to open %s (errno=%d: %s)",
                 ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno, strerror(errno));
        return ESP_FAIL;
    }

    /* 3. Enumerate all compiled sensor resolutions for runtime switching */
    enumerate_sensor_modes();

    /* 4. Query the sensor's active boot format */
    struct v4l2_format fmt = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
    };
    if (ioctl(s_cam_fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed (errno=%d: %s)", errno, strerror(errno));
        close(s_cam_fd);
        s_cam_fd = -1;
        return ESP_FAIL;
    }

    for (size_t i = 0; i < s_sensor_fmt_count; i++) {
        if (s_sensor_fmts[i].width == fmt.fmt.pix.width &&
            s_sensor_fmts[i].height == fmt.fmt.pix.height) {
            s_active_fmt_idx = (int)i;
            break;
        }
    }

    /* 5. Negotiate YUV420, allocate 3 ring buffers, and start MIPI-CSI streaming */
    if (negotiate_and_start_stream(fmt.fmt.pix.width, fmt.fmt.pix.height) != ESP_OK) {
        close(s_cam_fd);
        s_cam_fd = -1;
        return ESP_FAIL;
    }

    return ESP_OK;
}

void camera_capture_get_resolution(uint32_t *out_width, uint32_t *out_height) {
    if (out_width)  *out_width  = s_width;
    if (out_height) *out_height = s_height;
}

size_t camera_capture_get_modes(cam_mode_info_t *out_modes, size_t max_modes) {
    size_t count = (s_sensor_fmt_count < max_modes) ? s_sensor_fmt_count : max_modes;
    for (size_t i = 0; i < count; i++) {
        out_modes[i].width      = s_sensor_fmts[i].width;
        out_modes[i].height     = s_sensor_fmts[i].height;
        out_modes[i].sensor_fps = s_sensor_fmts[i].fps;
        snprintf(out_modes[i].label, sizeof(out_modes[i].label), "%ux%u",
                 (unsigned)s_sensor_fmts[i].width, (unsigned)s_sensor_fmts[i].height);
    }
    return count;
}

esp_err_t camera_capture_set_resolution(uint32_t width, uint32_t height) {
    if (s_cam_fd < 0) return ESP_ERR_INVALID_STATE;

    int target_idx = -1;
    for (size_t i = 0; i < s_sensor_fmt_count; i++) {
        if (s_sensor_fmts[i].width == width && s_sensor_fmts[i].height == height) {
            target_idx = (int)i;
            break;
        }
    }
    if (target_idx < 0) {
        ESP_LOGW(TAG, "Requested resolution %lux%lu is not in allowed sensor modes",
                 (unsigned long)width, (unsigned long)height);
        return ESP_ERR_NOT_SUPPORTED;
    }

    int prev_idx = s_active_fmt_idx;
    uint32_t prev_w = s_width;
    uint32_t prev_h = s_height;

    ESP_LOGI(TAG, "Switching sensor resolution to %lux%lu...",
             (unsigned long)width, (unsigned long)height);

    stop_and_release_buffers();

    if (ioctl(s_cam_fd, VIDIOC_S_SENSOR_FMT, &s_sensor_fmts[target_idx]) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_SENSOR_FMT (%lux%lu) failed (errno=%d: %s)",
                 (unsigned long)width, (unsigned long)height, errno, strerror(errno));
        goto rollback;
    }

    if (negotiate_and_start_stream(width, height) != ESP_OK) {
        goto rollback;
    }

    s_active_fmt_idx = target_idx;
    return ESP_OK;

rollback:
    ESP_LOGW(TAG, "Rolling back camera to previous resolution %lux%lu",
             (unsigned long)prev_w, (unsigned long)prev_h);
    if (prev_idx >= 0) {
        ioctl(s_cam_fd, VIDIOC_S_SENSOR_FMT, &s_sensor_fmts[prev_idx]);
    }
    negotiate_and_start_stream(prev_w, prev_h);
    return ESP_FAIL;
}

esp_err_t camera_capture_acquire(cam_raw_frame_t *out_frame) {
    if (s_cam_fd < 0 || !out_frame) return ESP_ERR_INVALID_STATE;

    struct v4l2_buffer buf = {
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_cam_fd, VIDIOC_DQBUF, &buf) != 0) {
        static uint32_t err_cnt = 0;
        if ((err_cnt++ % 50) == 0) {
            ESP_LOGW(TAG, "VIDIOC_DQBUF failed (errno=%d: %s)", errno, strerror(errno));
        }
        return ESP_FAIL;
    }

    size_t frame_len = (buf.bytesused > 0) ? buf.bytesused : s_buf_lens[buf.index];
    static bool logged_once = false;
    if (!logged_once) {
        logged_once = true;
        ESP_LOGI(TAG, "First frame acquired: bytesused=%u, mmap_len=%u, using=%u",
                 (unsigned)buf.bytesused, (unsigned)s_buf_lens[buf.index], (unsigned)frame_len);
    }

    out_frame->data      = s_bufs[buf.index];
    out_frame->len       = frame_len;
    out_frame->buf_index = buf.index;
    return ESP_OK;
}

esp_err_t camera_capture_release(const cam_raw_frame_t *frame) {
    if (s_cam_fd < 0 || !frame) return ESP_ERR_INVALID_STATE;

    struct v4l2_buffer buf = {
        .type   = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .memory = V4L2_MEMORY_MMAP,
        .index  = frame->buf_index,
    };
    return (ioctl(s_cam_fd, VIDIOC_QBUF, &buf) == 0) ? ESP_OK : ESP_FAIL;
}

void camera_capture_deinit(void) {
    if (s_cam_fd >= 0) {
        stop_and_release_buffers();
        close(s_cam_fd);
        s_cam_fd = -1;
    }
}
