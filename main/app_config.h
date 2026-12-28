#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

/* Device Identity (AP SSID & mDNS Hostname) */
#define APP_DEVICE_NAME         CONFIG_STREAM_DEVICE_NAME
#define APP_AP_PASSWORD         CONFIG_STREAM_AP_PASSWORD
#define APP_WIFI_MAX_RETRIES    CONFIG_STREAM_WIFI_MAX_RETRIES
#define APP_AP_CHANNEL          6
#define APP_AP_MAX_CONN         4

/* Video & Encoder Settings */
#define APP_VIDEO_WIDTH         CONFIG_STREAM_VIDEO_WIDTH
#define APP_VIDEO_HEIGHT        CONFIG_STREAM_VIDEO_HEIGHT
#define APP_VIDEO_FPS           CONFIG_STREAM_VIDEO_FPS
#define APP_VIDEO_BITRATE       CONFIG_STREAM_VIDEO_BITRATE
#define APP_VIDEO_GOP           CONFIG_STREAM_VIDEO_FPS   /* 1 IDR keyframe / sec */
#define APP_H264_QP_MIN         20
#define APP_H264_QP_MAX         40

/* Buffer & Queue Sizing */
#define APP_V4L2_BUF_COUNT      3                         /* 3x PSRAM ring buffers */
#define APP_MAX_NAL_SIZE        (256 * 1024)              /* 256 KB max encoded frame */
#define APP_FRAME_QUEUE_DEPTH   4                         /* Drop-on-full shock absorber */

/* Camera SCCB I2C Pins (Waveshare ESP32-P4 defaults: SDA=7, SCL=8) */
#define APP_CAM_SCCB_SDA_GPIO   CONFIG_STREAM_CAM_SCCB_SDA_GPIO
#define APP_CAM_SCCB_SCL_GPIO   CONFIG_STREAM_CAM_SCCB_SCL_GPIO
#define APP_CAM_SCCB_FREQ_HZ    100000

/* Task Core Pinning & Priorities */
#define APP_CAPTURE_TASK_CORE   0
#define APP_CAPTURE_TASK_PRIO   6
#define APP_CAPTURE_TASK_STACK  8192

#define APP_NET_TX_TASK_CORE    1
#define APP_NET_TX_TASK_PRIO    5
#define APP_NET_TX_TASK_STACK   4096

/* Shared Encoded Frame Container */
typedef struct {
    uint8_t *data;      /* Allocated in PSRAM; receiver must free() */
    size_t   len;
    bool     is_keyframe;
    uint32_t seq;
} h264_frame_t;
