#include "rtsp_server.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

/* Set to 1 once your Waveshare MIPI-CSI + ISP + esp_h264 HW headers are verified */
#ifndef ESP_P4_HW_H264_PIPELINE_READY
#define ESP_P4_HW_H264_PIPELINE_READY 0
#endif

#if ESP_P4_HW_H264_PIPELINE_READY
#include "driver/i2c_master.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_cam_sensor.h"
#include "esp_h264_enc_single.h"
#include "esp_isp_processor.h"
#include "esp_ldo_regulator.h"
#include "ov5647.h"

#define CAM_I2C_PORT              I2C_NUM_0
#define CAM_I2C_SDA_IO            GPIO_NUM_7
#define CAM_I2C_SCL_IO            GPIO_NUM_8
#define CAM_LDO_MIPI_CHAN         3
#define CAM_LDO_MIPI_VOLTAGE_MV   2500
#define CAM_CSI_LANES             2
#define CAM_CSI_LANE_BITRATE_MBPS 250

typedef struct {
    i2c_master_bus_handle_t i2c_bus;
    esp_cam_sensor_device_t *sensor;
    esp_isp_processor_handle_t isp_proc;
    esp_cam_ctlr_handle_t csi_ctlr;
    esp_h264_enc_handle_t h264_enc;
    uint8_t *csi_frame_buf;
    size_t csi_frame_bytes;
} cam_h264_pipe_t;

static cam_h264_pipe_t s_cam_pipe = {0};
#endif

static const char *TAG = "rtsp_server";

#define RTP_MAX_PAYLOAD 1380
#define RTP_PT_H264     96
#define RTP_SSRC        0x50342640U

static TaskHandle_t s_rtsp_task = NULL;
static TaskHandle_t s_rtp_task = NULL;

static volatile bool s_running = false;
static volatile bool s_streaming = false;
static volatile bool s_client_playing = false;

static int s_listen_sock = -1;
static int s_rtp_sock = -1;
static struct sockaddr_in s_rtp_dest = {0};
static bool s_rtp_dest_valid = false;

static rtsp_server_config_t s_cfg = {
    .rtsp_port = 8554,
    .width = 1280,
    .height = 720,
    .fps = 20,
    .bitrate_bps = 2000000,
    .bind_ip = "0.0.0.0",
};
static char s_ip_buf[16] = "0.0.0.0";

static uint16_t s_rtp_seq = 1;
static uint32_t s_rtp_ts = 0;

static void copy_ip(const char *src)
{
    if (!src || src[0] == '\0') {
        snprintf(s_ip_buf, sizeof(s_ip_buf), "0.0.0.0");
        return;
    }
    size_t n = strlen(src);
    if (n >= sizeof(s_ip_buf)) {
        n = sizeof(s_ip_buf) - 1;
    }
    memcpy(s_ip_buf, src, n);
    s_ip_buf[n] = '\0';
}

/* ---------- RTP / UDP H.264 (RFC 6184) ---------- */

static void rtp_send_packet(const uint8_t *payload, size_t len, uint32_t ts, bool marker)
{
    if (s_rtp_sock < 0 || !s_rtp_dest_valid || len == 0 || len > RTP_MAX_PAYLOAD) {
        return;
    }

    uint8_t pkt[12 + RTP_MAX_PAYLOAD];
    pkt[0] = 0x80;
    pkt[1] = (uint8_t)((marker ? 0x80 : 0x00) | RTP_PT_H264);
    pkt[2] = (uint8_t)(s_rtp_seq >> 8);
    pkt[3] = (uint8_t)(s_rtp_seq & 0xFF);
    s_rtp_seq++;

    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)(ts >> 16);
    pkt[6] = (uint8_t)(ts >> 8);
    pkt[7] = (uint8_t)(ts & 0xFF);

    pkt[8]  = (uint8_t)(RTP_SSRC >> 24);
    pkt[9]  = (uint8_t)(RTP_SSRC >> 16);
    pkt[10] = (uint8_t)(RTP_SSRC >> 8);
    pkt[11] = (uint8_t)(RTP_SSRC & 0xFF);

    memcpy(pkt + 12, payload, len);
    sendto(s_rtp_sock, pkt, 12 + len, 0,
           (struct sockaddr *)&s_rtp_dest, sizeof(s_rtp_dest));
}

static void rtp_send_nalu(const uint8_t *nalu, size_t len, uint32_t ts, bool is_last_nalu_in_au)
{
    if (len == 0) {
        return;
    }

    if (len <= RTP_MAX_PAYLOAD) {
        rtp_send_packet(nalu, len, ts, is_last_nalu_in_au);
        return;
    }

    uint8_t nal_hdr = nalu[0];
    uint8_t fu_indicator = (uint8_t)((nal_hdr & 0xE0) | 28);
    uint8_t nal_type = (uint8_t)(nal_hdr & 0x1F);

    size_t offset = 1;
    bool first = true;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > (RTP_MAX_PAYLOAD - 2)) {
            chunk = RTP_MAX_PAYLOAD - 2;
        }
        bool last = (offset + chunk >= len);

        uint8_t fu_buf[RTP_MAX_PAYLOAD];
        fu_buf[0] = fu_indicator;
        fu_buf[1] = (uint8_t)((first ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | nal_type);
        memcpy(fu_buf + 2, nalu + offset, chunk);

        rtp_send_packet(fu_buf, 2 + chunk, ts, last && is_last_nalu_in_au);
        offset += chunk;
        first = false;
    }
}

static const uint8_t *find_start_code(const uint8_t *p, const uint8_t *end, size_t *sc_len)
{
    for (; p + 3 < end; p++) {
        if (p[0] == 0x00 && p[1] == 0x00) {
            if (p[2] == 0x01) {
                *sc_len = 3;
                return p;
            }
            if (p[2] == 0x00 && p[3] == 0x01) {
                *sc_len = 4;
                return p;
            }
        }
    }
    return NULL;
}

static void __attribute__((unused)) rtp_send_annex_b_frame(const uint8_t *data, size_t len, uint32_t ts)
{
    const uint8_t *cur = data;
    const uint8_t *end = data + len;
    size_t sc_len = 0;

    cur = find_start_code(cur, end, &sc_len);
    if (!cur) {
        return;
    }

    while (cur < end) {
        const uint8_t *nal_start = cur + sc_len;
        size_t next_sc_len = 0;
        const uint8_t *next_sc = find_start_code(nal_start, end, &next_sc_len);
        const uint8_t *nal_end = next_sc ? next_sc : end;

        if (nal_end > nal_start) {
            bool is_last = (next_sc == NULL);
            rtp_send_nalu(nal_start, (size_t)(nal_end - nal_start), ts, is_last);
        }
        cur = next_sc ? next_sc : end;
        sc_len = next_sc_len;
    }
}

#if ESP_P4_HW_H264_PIPELINE_READY
static bool IRAM_ATTR csi_on_trans_done(esp_cam_ctlr_handle_t handle,
                                         esp_cam_ctlr_trans_t *trans,
                                         void *user_data)
{
    (void)handle;
    (void)trans;
    TaskHandle_t waiter = (TaskHandle_t)user_data;
    BaseType_t hp_task_woken = pdFALSE;
    if (waiter) {
        vTaskNotifyGiveFromISR(waiter, &hp_task_woken);
    }
    return hp_task_woken == pdTRUE;
}

static esp_err_t cam_h264_pipeline_init(uint16_t width, uint16_t height,
                                       uint8_t fps, uint32_t bitrate_bps)
{
    esp_ldo_channel_handle_t ldo_mipi = NULL;
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = CAM_LDO_MIPI_CHAN,
        .voltage_mv = CAM_LDO_MIPI_VOLTAGE_MV,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &ldo_mipi), TAG, "LDO acquire failed");

    i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = CAM_I2C_PORT,
        .sda_io_num = CAM_I2C_SDA_IO,
        .scl_io_num = CAM_I2C_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_cam_pipe.i2c_bus), TAG, "I2C bus failed");

    esp_sccb_io_config_t sccb_cfg = {
        .device_address = OV5647_SCCB_ADDR,
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .scl_speed_hz = 100000,
    };
    esp_sccb_i2c_handle_t sccb_io = NULL;
    ESP_RETURN_ON_ERROR(sccb_new_i2c_io(s_cam_pipe.i2c_bus, &sccb_cfg, &sccb_io), TAG, "SCCB IO failed");

    esp_cam_sensor_config_t sensor_cfg = {
        .sccb_handle = sccb_io,
        .restrict_to_sensor = &ov5647_id,
        .external_clk_hz = 24000000,
        .rst_pin = -1,
        .pwdn_pin = -1,
    };
    s_cam_pipe.sensor = ov5647_detect(&sensor_cfg);
    if (!s_cam_pipe.sensor) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_isp_processor_cfg_t isp_cfg = {
        .clk_src = ISP_CLK_SRC_DEFAULT,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_format = ISP_COLOR_RAW8,
        .output_format = ISP_COLOR_YUV420_8,
        .crop = { .x_origin = 0, .y_origin = 0, .width = width, .height = height },
        .h_res = width,
        .v_res = height,
    };
    ESP_RETURN_ON_ERROR(esp_isp_new_processor(&isp_cfg, &s_cam_pipe.isp_proc), TAG, "ISP init failed");
    ESP_RETURN_ON_ERROR(esp_isp_enable(s_cam_pipe.isp_proc), TAG, "ISP enable failed");

    esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .clk_src = MIPI_CSI_CLK_SRC_DEFAULT,
        .h_res = width,
        .v_res = height,
        .lane_bit_rate_mbps = CAM_CSI_LANE_BITRATE_MBPS,
        .input_data_color_type = CAM_CTLR_COLOR_RAW8,
        .output_data_color_type = CAM_CTLR_COLOR_YUV420,
        .data_lane_num = CAM_CSI_LANES,
        .queue_items = 3,
    };
    ESP_RETURN_ON_ERROR(esp_cam_new_csi_ctlr(&csi_cfg, &s_cam_pipe.csi_ctlr), TAG, "CSI init failed");

    esp_cam_ctlr_evt_cbs_t csi_cbs = {
        .on_get_new_trans = NULL,
        .on_trans_finished = csi_on_trans_done,
    };
    ESP_RETURN_ON_ERROR(
        esp_cam_ctlr_register_event_callbacks(s_cam_pipe.csi_ctlr, &csi_cbs, xTaskGetCurrentTaskHandle()),
        TAG, "CSI CB failed");

    s_cam_pipe.csi_frame_bytes = (size_t)width * (size_t)height * 3U / 2U;
    s_cam_pipe.csi_frame_buf = heap_caps_aligned_calloc(64, 1, s_cam_pipe.csi_frame_bytes,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!s_cam_pipe.csi_frame_buf) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(esp_cam_ctlr_enable(s_cam_pipe.csi_ctlr), TAG, "CSI enable failed");
    ESP_RETURN_ON_ERROR(esp_cam_ctlr_start(s_cam_pipe.csi_ctlr), TAG, "CSI start failed");

    esp_h264_enc_cfg_hw_t h264_cfg = {
        .gop = fps,
        .fps = fps,
        .res = { .width = width, .height = height },
        .rc = { .bitrate = bitrate_bps, .qp_min = 24, .qp_max = 38 },
        .pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY,
    };
    if (esp_h264_enc_hw_new(&h264_cfg, &s_cam_pipe.h264_enc) != ESP_H264_ERR_OK ||
        !s_cam_pipe.h264_enc) {
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(esp_h264_enc_open(s_cam_pipe.h264_enc), TAG, "H264 open failed");
    return ESP_OK;
}

static void cam_h264_pipeline_deinit(void)
{
    if (s_cam_pipe.h264_enc) {
        esp_h264_enc_close(s_cam_pipe.h264_enc);
        esp_h264_enc_del(s_cam_pipe.h264_enc);
        s_cam_pipe.h264_enc = NULL;
    }
    if (s_cam_pipe.csi_ctlr) {
        esp_cam_ctlr_stop(s_cam_pipe.csi_ctlr);
        esp_cam_ctlr_disable(s_cam_pipe.csi_ctlr);
        esp_cam_ctlr_del(s_cam_pipe.csi_ctlr);
        s_cam_pipe.csi_ctlr = NULL;
    }
    if (s_cam_pipe.isp_proc) {
        esp_isp_disable(s_cam_pipe.isp_proc);
        esp_isp_del_processor(s_cam_pipe.isp_proc);
        s_cam_pipe.isp_proc = NULL;
    }
    free(s_cam_pipe.csi_frame_buf);
    s_cam_pipe.csi_frame_buf = NULL;
    s_cam_pipe.csi_frame_bytes = 0;
    if (s_cam_pipe.i2c_bus) {
        i2c_del_master_bus(s_cam_pipe.i2c_bus);
        s_cam_pipe.i2c_bus = NULL;
    }
}
#endif

static void video_stream_task(void *arg)
{
    (void)arg;
    const uint32_t fps = (s_cfg.fps > 0) ? s_cfg.fps : 20U;
    const uint32_t ts_step = 90000U / fps;
    uint32_t frame_idx = 0;

    s_streaming = true;
    ESP_LOGI(TAG, "Video task started (%ux%u @ %u fps, %u bps)",
             s_cfg.width, s_cfg.height, fps, (unsigned)s_cfg.bitrate_bps);

#if ESP_P4_HW_H264_PIPELINE_READY
    if (cam_h264_pipeline_init(s_cfg.width, s_cfg.height, (uint8_t)fps, s_cfg.bitrate_bps) != ESP_OK) {
        ESP_LOGE(TAG, "Camera/H264 pipeline init failed");
        cam_h264_pipeline_deinit();
        s_streaming = false;
        s_rtp_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    const size_t raw_frame_bytes = (size_t)s_cfg.width * (size_t)s_cfg.height * 3U / 2U;

    while (s_running) {
        esp_cam_ctlr_trans_t trans = {
            .buffer = s_cam_pipe.csi_frame_buf,
            .buflen = s_cam_pipe.csi_frame_bytes,
        };

        esp_err_t rx_err = esp_cam_ctlr_receive(s_cam_pipe.csi_ctlr, &trans, pdMS_TO_TICKS(500));
        if (rx_err != ESP_OK) {
            if (rx_err != ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "CSI receive error: %s", esp_err_to_name(rx_err));
            }
            continue;
        }

        esp_h264_enc_in_frame_t in_frame = {0};
        in_frame.raw_data.buffer = (uint8_t *)(trans.received_data ? trans.received_data : s_cam_pipe.csi_frame_buf);
        in_frame.raw_data.len = (trans.buflen > 0) ? (int)trans.buflen : (int)raw_frame_bytes;
        in_frame.pts = (frame_idx * 1000U) / fps;

        esp_h264_enc_out_frame_t out_frame = {0};
        esp_h264_err_t enc_err = esp_h264_enc_process(s_cam_pipe.h264_enc, &in_frame, &out_frame);
        if (enc_err == ESP_H264_ERR_OK &&
            s_client_playing && s_rtp_dest_valid &&
            out_frame.raw_data.buffer && out_frame.raw_data.len > 0) {
            rtp_send_annex_b_frame(out_frame.raw_data.buffer,
                                   (size_t)out_frame.raw_data.len,
                                   s_rtp_ts);
        }

        frame_idx++;
        s_rtp_ts += ts_step;
    }

    cam_h264_pipeline_deinit();
#else
    const uint32_t frame_delay_ms = 1000U / fps;
    ESP_LOGW(TAG, "HW H.264 stub active; RTSP control plane ready on rtsp://%s:%u/stream",
             s_ip_buf, s_cfg.rtsp_port);
    while (s_running) {
        vTaskDelay(pdMS_TO_TICKS(frame_delay_ms));
        frame_idx++;
        s_rtp_ts += ts_step;
    }
#endif

    s_streaming = false;
    s_rtp_task = NULL;
    vTaskDelete(NULL);
}

/* ---------- RTSP Control Plane (TCP) ---------- */

static int parse_cseq(const char *req)
{
    const char *p = strcasestr(req, "CSeq:");
    return p ? atoi(p + 5) : 1;
}

static uint16_t parse_client_rtp_port(const char *req)
{
    const char *t = strcasestr(req, "Transport:");
    if (!t) {
        return 0;
    }
    const char *cp = strstr(t, "client_port=");
    return cp ? (uint16_t)atoi(cp + 12) : 0;
}

static void handle_rtsp_client(int client_sock, const struct sockaddr_in *client_addr)
{
    char req[2048];
    char resp[1536];
    const int session_id = 12345678;
    bool session_active = true;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (s_running && session_active) {
        int n = recv(client_sock, req, sizeof(req) - 1, 0);
        if (n <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            break;
        }
        req[n] = '\0';

        int cseq = parse_cseq(req);

        if (strncmp(req, "OPTIONS ", 8) == 0) {
            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                               "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n", cseq);
            send(client_sock, resp, (size_t)len, 0);
        } else if (strncmp(req, "DESCRIBE ", 9) == 0) {
            char sdp[512];
            int sdp_len = snprintf(sdp, sizeof(sdp),
                                   "v=0\r\no=- 0 0 IN IP4 %s\r\ns=ESP32-P4 HW H264 Stream\r\n"
                                   "c=IN IP4 0.0.0.0\r\nt=0 0\r\nm=video 0 RTP/AVP %d\r\n"
                                   "a=rtpmap:%d H264/90000\r\na=fmtp:%d packetization-mode=1\r\n"
                                   "a=control:trackID=0\r\n",
                                   s_ip_buf, RTP_PT_H264, RTP_PT_H264, RTP_PT_H264);
            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Type: application/sdp\r\n"
                               "Content-Length: %d\r\n\r\n%s", cseq, sdp_len, sdp);
            send(client_sock, resp, (size_t)len, 0);
        } else if (strncmp(req, "SETUP ", 6) == 0) {
            uint16_t rtp_port = parse_client_rtp_port(req);
            if (rtp_port == 0) {
                rtp_port = 50000;
            }
            if (s_rtp_sock < 0) {
                s_rtp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            }
            memset(&s_rtp_dest, 0, sizeof(s_rtp_dest));
            s_rtp_dest.sin_family = AF_INET;
            s_rtp_dest.sin_port = htons(rtp_port);
            s_rtp_dest.sin_addr = client_addr->sin_addr;
            s_rtp_dest_valid = (s_rtp_sock >= 0);

            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                               "Transport: RTP/AVP/UDP;unicast;client_port=%u-%u;server_port=50002-50003\r\n"
                               "Session: %d\r\n\r\n",
                               cseq, (unsigned)rtp_port, (unsigned)(rtp_port + 1), session_id);
            send(client_sock, resp, (size_t)len, 0);
        } else if (strncmp(req, "PLAY ", 5) == 0) {
            s_client_playing = true;
            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %d\r\n\r\n", cseq, session_id);
            send(client_sock, resp, (size_t)len, 0);
        } else if (strncmp(req, "TEARDOWN ", 9) == 0) {
            s_client_playing = false;
            session_active = false;
            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %d\r\n\r\n", cseq, session_id);
            send(client_sock, resp, (size_t)len, 0);
        } else {
            int len = snprintf(resp, sizeof(resp),
                               "RTSP/1.0 405 Method Not Allowed\r\nCSeq: %d\r\n\r\n", cseq);
            send(client_sock, resp, (size_t)len, 0);
        }
    }

    s_client_playing = false;
    close(client_sock);
}

static void rtsp_listener_task(void *arg)
{
    (void)arg;
    s_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen_sock < 0) {
        s_running = false;
        s_rtsp_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(s_listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(s_cfg.rtsp_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(s_listen_sock, 2) < 0) {
        close(s_listen_sock);
        s_listen_sock = -1;
        s_running = false;
        s_rtsp_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(s_listen_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "RTSP listening on rtsp://%s:%u/stream", s_ip_buf, s_cfg.rtsp_port);

    while (s_running) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client = accept(s_listen_sock, (struct sockaddr *)&client_addr, &addr_len);
        if (client < 0) {
            continue;
        }
        handle_rtsp_client(client, &client_addr);
    }

    if (s_listen_sock >= 0) {
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    if (s_rtp_sock >= 0) {
        close(s_rtp_sock);
        s_rtp_sock = -1;
    }
    s_rtp_dest_valid = false;
    s_rtsp_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t rtsp_server_start(const rtsp_server_config_t *cfg)
{
    if (s_running) {
        return ESP_OK;
    }
    if (cfg) {
        s_cfg = *cfg;
        if (s_cfg.rtsp_port == 0) s_cfg.rtsp_port = 8554;
        if (s_cfg.width == 0) s_cfg.width = 1280;
        if (s_cfg.height == 0) s_cfg.height = 720;
        if (s_cfg.fps == 0) s_cfg.fps = 20;
        if (s_cfg.bitrate_bps == 0) s_cfg.bitrate_bps = 2000000;
        copy_ip(s_cfg.bind_ip);
    } else {
        copy_ip("0.0.0.0");
    }

    s_running = true;
    s_client_playing = false;

    if (xTaskCreate(rtsp_listener_task, "rtsp_ctrl", 6144, NULL, 5, &s_rtsp_task) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(video_stream_task, "h264_rtp", 8192, NULL, 6, &s_rtp_task) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void rtsp_server_stop(void)
{
    s_running = false;
    s_client_playing = false;
    if (s_listen_sock >= 0) {
        shutdown(s_listen_sock, SHUT_RDWR);
    }
    while (s_rtsp_task != NULL || s_rtp_task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

bool rtsp_server_is_running(void) { return s_running; }
bool rtsp_server_is_streaming(void) { return s_streaming; }
uint16_t rtsp_server_get_port(void) { return s_cfg.rtsp_port; }
uint16_t rtsp_server_get_width(void) { return s_cfg.width; }
uint16_t rtsp_server_get_height(void) { return s_cfg.height; }
uint8_t rtsp_server_get_fps(void) { return s_cfg.fps; }

size_t rtsp_server_copy_latest_jpeg(uint8_t **out_buf)
{
    if (!out_buf) {
        return 0;
    }
    *out_buf = NULL;
    return 0;
}