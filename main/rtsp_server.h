#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t rtsp_port;      /* Default: 8554 */
    uint16_t width;          /* e.g. 640, 1280, 1920 */
    uint16_t height;         /* e.g. 480, 720, 1080 */
    uint8_t  fps;            /* e.g. 15, 20, 30 */
    uint32_t bitrate_bps;    /* e.g. 2000000 */
    const char *bind_ip;     /* Current STA or AP IP string */
} rtsp_server_config_t;

esp_err_t rtsp_server_start(const rtsp_server_config_t *cfg);
void rtsp_server_stop(void);
bool rtsp_server_is_running(void);
bool rtsp_server_is_streaming(void);
uint16_t rtsp_server_get_port(void);
uint16_t rtsp_server_get_width(void);
uint16_t rtsp_server_get_height(void);
uint8_t rtsp_server_get_fps(void);

/* Optional hook for web preview: returns malloc'd JPEG bytes if available, else NULL */
size_t rtsp_server_copy_latest_jpeg(uint8_t **out_buf);

#ifdef __cplusplus
}
#endif