#include "http_ws_server.h"
#include "app_config.h"
#include "camera_capture.h"
#include "frame_queue.h"
#include "h264_encoder.h"
#include "ota_manager.h"
#include "stream_pipeline.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "HTTP_WS";

extern const unsigned char index_html_start[] asm("_binary_index_html_start");
extern const unsigned char index_html_end[]   asm("_binary_index_html_end");

static httpd_handle_t s_http_server  = NULL;
static volatile int   s_ws_client_fd = -1;

static void reset_wifi_reboot_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(600));
    wifi_manager_clear_credentials();
    esp_restart();
}

/* GET / -> Serve embedded MSE H.264 HTML viewer */
static esp_err_t index_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const size_t html_len = (size_t)(index_html_end - index_html_start);
    return httpd_resp_send(req, (const char *)index_html_start, html_len);
}

/* GET /favicon.ico -> 204 No Content */
static esp_err_t favicon_get_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* GET /stats -> Lightweight JSON telemetry + active OTA slot + live resolution/fps/bitrate */
static esp_err_t stats_get_handler(httpd_req_t *req) {
    frame_queue_stats_t st;
    frame_queue_get_stats(&st);

    char slot[16] = {0};
    ota_manager_get_running_slot(slot, sizeof(slot));

    uint32_t cam_w = 0, cam_h = 0;
    camera_capture_get_resolution(&cam_w, &cam_h);

    char json[288];
    int n = snprintf(
        json, sizeof(json),
        "{\"device\":\"%s\",\"slot\":\"%s\",\"width\":%lu,\"height\":%lu,\"fps\":%lu,\"bitrate\":%lu,"
        "\"bitrate_auto\":%s,\"enqueued\":%lu,\"sent\":%lu,\"dropped\":%lu,\"client\":%s}",
        APP_DEVICE_NAME, slot, (unsigned long)cam_w, (unsigned long)cam_h,
        (unsigned long)stream_pipeline_get_fps(),
        (unsigned long)h264_encoder_get_bitrate(),
        stream_pipeline_is_bitrate_auto() ? "true" : "false",
        (unsigned long)st.frames_enqueued, (unsigned long)st.frames_sent,
        (unsigned long)st.frames_dropped, (s_ws_client_fd >= 0) ? "true" : "false"
    );
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, n);
}

/* GET /api/resolutions -> Return allowed OV5647 sensor resolutions + active resolution */
static esp_err_t resolutions_get_handler(httpd_req_t *req) {
    cam_mode_info_t modes[CAM_MAX_MODES];
    size_t count = camera_capture_get_modes(modes, CAM_MAX_MODES);

    uint32_t cur_w = 0, cur_h = 0;
    camera_capture_get_resolution(&cur_w, &cur_h);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "width", cur_w);
    cJSON_AddNumberToObject(root, "height", cur_h);

    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < count; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddNumberToObject(m, "width", modes[i].width);
        cJSON_AddNumberToObject(m, "height", modes[i].height);
        cJSON_AddNumberToObject(m, "sensor_fps", modes[i].sensor_fps);
        cJSON_AddStringToObject(m, "label", modes[i].label);
        cJSON_AddItemToArray(arr, m);
    }
    cJSON_AddItemToObject(root, "modes", arr);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json ? json : "{}");
    free(json);
    return ret;
}

/* POST /api/resolution -> Switch sensor + H.264 encoder to an allowed resolution */
static esp_err_t resolution_post_handler(httpd_req_t *req) {
    char body[128] = {0};
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid request body\"}");
    }

    int received = httpd_req_recv(req, body, req->content_len);
    if (received <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to read body\"}");
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid JSON\"}");
    }

    const cJSON *jw = cJSON_GetObjectItemCaseSensitive(root, "width");
    const cJSON *jh = cJSON_GetObjectItemCaseSensitive(root, "height");
    if (!cJSON_IsNumber(jw) || !cJSON_IsNumber(jh)) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"width and height are required\"}");
    }

    uint32_t req_w = (uint32_t)jw->valueint;
    uint32_t req_h = (uint32_t)jh->valueint;
    cJSON_Delete(root);

    esp_err_t err = stream_pipeline_change_resolution(req_w, req_h);

    uint32_t actual_w = 0, actual_h = 0;
    camera_capture_get_resolution(&actual_w, &actual_h);

    char resp[192];
    if (err == ESP_OK) {
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"ok\",\"width\":%lu,\"height\":%lu,\"fps\":%lu,\"bitrate\":%lu}",
                 (unsigned long)actual_w, (unsigned long)actual_h,
                 (unsigned long)stream_pipeline_get_fps(),
                 (unsigned long)h264_encoder_get_bitrate());
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        snprintf(resp, sizeof(resp),
                 "{\"error\":\"Resolution switch failed (reverted)\",\"width\":%lu,\"height\":%lu}",
                 (unsigned long)actual_w, (unsigned long)actual_h);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

/* POST /api/stream -> Live update target FPS (10..30) and bitrate (0=Auto or bps) */
static esp_err_t stream_params_post_handler(httpd_req_t *req) {
    char body[128] = {0};
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid request body\"}");
    }

    int received = httpd_req_recv(req, body, req->content_len);
    if (received <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to read body\"}");
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid JSON\"}");
    }

    const cJSON *jfps = cJSON_GetObjectItemCaseSensitive(root, "fps");
    const cJSON *jbr  = cJSON_GetObjectItemCaseSensitive(root, "bitrate");

    uint32_t fps = cJSON_IsNumber(jfps) ? (uint32_t)jfps->valueint : stream_pipeline_get_fps();
    uint32_t br  = cJSON_IsNumber(jbr)  ? (uint32_t)jbr->valueint
                                        : (stream_pipeline_is_bitrate_auto() ? 0 : h264_encoder_get_bitrate());
    cJSON_Delete(root);

    esp_err_t err = stream_pipeline_set_encoder_params(fps, br);

    char resp[192];
    if (err == ESP_OK) {
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"ok\",\"fps\":%lu,\"bitrate\":%lu,\"bitrate_auto\":%s}",
                 (unsigned long)stream_pipeline_get_fps(),
                 (unsigned long)h264_encoder_get_bitrate(),
                 stream_pipeline_is_bitrate_auto() ? "true" : "false");
    } else {
        httpd_resp_set_status(req, "500 Internal Server Error");
        snprintf(resp, sizeof(resp), "{\"error\":\"Failed to update encoder parameters\"}");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

/* POST /api/wifi/reset -> Clear NVS Wi-Fi credentials and reboot into OzcoESPCAM AP */
static esp_err_t wifi_reset_post_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, "{\"status\":\"resetting_to_ap\"}");
    xTaskCreate(reset_wifi_reboot_task, "wifi_reset", 2048, NULL, 5, NULL);
    return ret;
}

/* GET /ws -> Register WebSocket client & answer lightweight "ping" heartbeats */
static esp_err_t ws_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {
        s_ws_client_fd = httpd_req_to_sockfd(req);
        ESP_LOGI(TAG, "WS client connected (fd=%d)", s_ws_client_fd);
        return ESP_OK;
    }

    httpd_ws_frame_t pkt = { 0 };
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);
    if (ret != ESP_OK) {
        return ret;
    }

    uint8_t stack_buf[32];
    uint8_t *payload = NULL;
    if (pkt.len > 0) {
        if (pkt.len < sizeof(stack_buf)) {
            payload = stack_buf;
        } else if (pkt.len <= 256) {
            payload = malloc(pkt.len + 1);
            if (!payload) return ESP_ERR_NO_MEM;
        } else {
            return ESP_ERR_INVALID_SIZE;
        }
        pkt.payload = payload;
        ret = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (ret != ESP_OK) {
            if (payload != stack_buf) free(payload);
            return ret;
        }
        payload[pkt.len] = '\0';
    }

    if (pkt.type == HTTPD_WS_TYPE_TEXT && pkt.len == 4 && payload && memcmp(payload, "ping", 4) == 0) {
        s_ws_client_fd = httpd_req_to_sockfd(req);
        static const char pong_str[] = "pong";
        httpd_ws_frame_t pong_pkt = {
            .final   = true,
            .type    = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)pong_str,
            .len     = sizeof(pong_str) - 1,
        };
        ret = httpd_ws_send_frame(req, &pong_pkt);
    } else if (pkt.type == HTTPD_WS_TYPE_PING) {
        httpd_ws_frame_t pong_pkt = {
            .final   = true,
            .type    = HTTPD_WS_TYPE_PONG,
            .payload = payload,
            .len     = pkt.len,
        };
        ret = httpd_ws_send_frame(req, &pong_pkt);
    } else if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(TAG, "WS client closed (fd=%d)", httpd_req_to_sockfd(req));
        if (httpd_req_to_sockfd(req) == s_ws_client_fd) {
            s_ws_client_fd = -1;
        }
    }

    if (payload && payload != stack_buf) {
        free(payload);
    }
    return ret;
}

/* Cleanly clear client fd when a plain TCP socket disconnects */
static void on_socket_close(httpd_handle_t hd, int sockfd) {
    if (sockfd == s_ws_client_fd) {
        ESP_LOGI(TAG, "WS socket disconnected (fd=%d)", sockfd);
        s_ws_client_fd = -1;
    }
    close(sockfd);
}

esp_err_t http_ws_server_start(void) {
    httpd_config_t cfg    = HTTPD_DEFAULT_CONFIG();
    cfg.server_port       = 80;
    cfg.max_open_sockets  = 6;
    cfg.max_uri_handlers  = 14;
    cfg.lru_purge_enable  = true;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;
    cfg.close_fn          = on_socket_close;

    esp_err_t ret = httpd_start(&s_http_server, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",                .method = HTTP_GET,  .handler = index_get_handler },
        { .uri = "/favicon.ico",     .method = HTTP_GET,  .handler = favicon_get_handler },
        { .uri = "/stats",           .method = HTTP_GET,  .handler = stats_get_handler },
        { .uri = "/api/resolutions", .method = HTTP_GET,  .handler = resolutions_get_handler },
        { .uri = "/api/resolution",  .method = HTTP_POST, .handler = resolution_post_handler },
        { .uri = "/api/stream",      .method = HTTP_POST, .handler = stream_params_post_handler },
        { .uri = "/api/wifi/reset",  .method = HTTP_POST, .handler = wifi_reset_post_handler },
        { .uri = "/api/ota",         .method = HTTP_POST, .handler = ota_manager_http_post_handler },
        { .uri = "/ws",              .method = HTTP_GET,  .handler = ws_handler, .is_websocket = true },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_http_server, &uris[i]);
    }

    char ip[16];
    wifi_manager_get_ip_str(ip, sizeof(ip));
    ESP_LOGI(TAG, "HTTP MSE + OTA server listening at http://%s.local/ (http://%s/)",
             APP_DEVICE_NAME, ip);
    return ESP_OK;
}

bool http_ws_server_has_client(void) {
    return (s_http_server != NULL && s_ws_client_fd >= 0);
}

esp_err_t http_ws_server_send_binary_async(const uint8_t *data, size_t len) {
    int fd = s_ws_client_fd;
    if (!s_http_server || fd < 0 || !data || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    httpd_ws_frame_t ws_pkt = {
        .final   = true,
        .type    = HTTPD_WS_TYPE_BINARY,
        .payload = (uint8_t *)data,
        .len     = len,
    };

    esp_err_t err = httpd_ws_send_frame_async(s_http_server, fd, &ws_pkt);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Async WS send failed (%s), resetting client fd=%d", esp_err_to_name(err), fd);
        if (s_ws_client_fd == fd) {
            s_ws_client_fd = -1;
        }
    }
    return err;
}

esp_err_t http_ws_server_send_text_async(const char *text) {
    int fd = s_ws_client_fd;
    if (!s_http_server || fd < 0 || !text) {
        return ESP_ERR_INVALID_STATE;
    }

    httpd_ws_frame_t ws_pkt = {
        .final   = true,
        .type    = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)text,
        .len     = strlen(text),
    };
    return httpd_ws_send_frame_async(s_http_server, fd, &ws_pkt);
}
