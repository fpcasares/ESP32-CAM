#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t rtsp_port;      /* Default: 8554 */
    uint16_t width;          /* Default: 1280 */
    uint16_t height;         /* Default: 720 */
    uint8_t  fps;            /* Default: 20 */
    uint32_t bitrate_bps;    /* Default: 2000000 */
    const char *bind_ip;     /* Current STA or AP IP string */
} rtsp_server_config_t;

esp_err_t rtsp_server_start(const rtsp_server_config_t *cfg);
void rtsp_server_stop(void);
bool rtsp_server_is_running(void);
bool rtsp_server_is_streaming(void);
uint16_t rtsp_server_get_port(void);

#ifdef __cplusplus
}
#endif