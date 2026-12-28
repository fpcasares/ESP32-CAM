#include "captive_portal.h"
#include "app_config.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "CAPTIVE_PORTAL";

extern const unsigned char setup_html_start[] asm("_binary_setup_html_start");
extern const unsigned char setup_html_end[]   asm("_binary_setup_html_end");

static httpd_handle_t s_portal_server = NULL;

static void delayed_reboot_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(800));
    ESP_LOGI(TAG, "Rebooting to connect to newly configured Wi-Fi...");
    esp_restart();
}

/* Redirect any captive probe or foreign host to the AP setup URL (http://192.168.4.1/) */
static esp_err_t send_captive_redirect(httpd_req_t *req) {
    char ip[16];
    wifi_manager_get_ip_str(ip, sizeof(ip));
    char location[64];
    snprintf(location, sizeof(location), "http://%s/", ip);

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    if (req->method == HTTP_HEAD) {
        return httpd_resp_send(req, NULL, 0);
    }
    return httpd_resp_send(req, "Redirecting to OzcoESPCAM setup...", HTTPD_RESP_USE_STRLEN);
}

/* GET / -> Serve embedded Wi-Fi provisioning UI (redirect foreign probe hosts to AP IP first) */
static esp_err_t setup_page_handler(httpd_req_t *req) {
    char host[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && host[0] != '\0') {
        char ip[16];
        wifi_manager_get_ip_str(ip, sizeof(ip));
        if (strcasecmp(host, ip) != 0 &&
            strcasecmp(host, APP_DEVICE_NAME ".local") != 0) {
            return send_captive_redirect(req);
        }
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const size_t html_len = (size_t)(setup_html_end - setup_html_start);
    return httpd_resp_send(req, (const char *)setup_html_start, html_len);
}

/* GET /favicon.ico -> 204 No Content */
static esp_err_t favicon_get_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* GET /api/status -> Current AP info, saved SSID, and last error if any */
static esp_err_t api_status_handler(httpd_req_t *req) {
    char saved_ssid[33] = {0};
    char last_err[96]   = {0};
    wifi_manager_get_saved_info(saved_ssid, sizeof(saved_ssid), last_err, sizeof(last_err));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", APP_DEVICE_NAME);
    cJSON_AddStringToObject(root, "mdns", APP_DEVICE_NAME ".local");
    cJSON_AddNumberToObject(root, "max_retries", APP_WIFI_MAX_RETRIES);
    cJSON_AddStringToObject(root, "saved_ssid", saved_ssid);
    cJSON_AddStringToObject(root, "last_error", last_err);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json ? json : "{}");
    free(json);
    return ret;
}

/* GET /api/scan -> Scan nearby 2.4 GHz SSIDs (returns 409 if busy) */
static esp_err_t api_scan_handler(httpd_req_t *req) {
    wifi_ap_record_t records[20];
    uint16_t count = 0;

    esp_err_t err = wifi_manager_scan_ssids(records, 20, &count);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Wi-Fi scan already in progress\"}");
    }
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Wi-Fi scan failed\"}");
    }

    cJSON *arr = cJSON_CreateArray();
    for (uint16_t i = 0; i < count; i++) {
        char ssid_str[33] = {0};
        memcpy(ssid_str, records[i].ssid, 32);
        if (ssid_str[0] == '\0') continue;

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", ssid_str);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddNumberToObject(item, "channel", records[i].primary);
        cJSON_AddBoolToObject(item, "open", records[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(arr, item);
    }

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json ? json : "[]");
    free(json);
    return ret;
}

/* POST /api/connect -> Save SSID + password to NVS and reboot to attempt STA (max 5 retries) */
static esp_err_t api_connect_handler(httpd_req_t *req) {
    char body[256] = {0};
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid request body\"}");
    }

    int received = httpd_req_recv(req, body, req->content_len);
    if (received <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to read body\"}");
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid JSON\"}");
    }

    const cJSON *j_ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *j_pass = cJSON_GetObjectItemCaseSensitive(root, "password");

    if (!cJSON_IsString(j_ssid) || !j_ssid->valuestring || j_ssid->valuestring[0] == '\0') {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"SSID is required\"}");
    }

    const char *pass_str = (cJSON_IsString(j_pass) && j_pass->valuestring) ? j_pass->valuestring : "";
    esp_err_t err = wifi_manager_save_credentials(j_ssid->valuestring, pass_str);

    cJSON *resp = cJSON_CreateObject();
    if (err == ESP_OK) {
        cJSON_AddStringToObject(resp, "status", "connecting");
        cJSON_AddStringToObject(resp, "ssid", j_ssid->valuestring);
        cJSON_AddNumberToObject(resp, "max_retries", APP_WIFI_MAX_RETRIES);
        cJSON_AddStringToObject(resp, "stream_url", "http://" APP_DEVICE_NAME ".local/");
    } else {
        cJSON_AddStringToObject(resp, "error", "Failed to save credentials to NVS");
    }
    cJSON_Delete(root);

    char *json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    httpd_resp_set_type(req, "application/json");
    esp_err_t send_ret = httpd_resp_sendstr(req, json ? json : "{}");
    free(json);

    if (err == ESP_OK) {
        xTaskCreate(delayed_reboot_task, "reboot_task", 2048, NULL, 5, NULL);
    }
    return send_ret;
}

static esp_err_t captive_redirect_err_handler(httpd_req_t *req, httpd_err_code_t err) {
    return send_captive_redirect(req);
}

static esp_err_t captive_catchall_handler(httpd_req_t *req) {
    return send_captive_redirect(req);
}

esp_err_t captive_portal_start(void) {
    httpd_config_t cfg   = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = 80;
    cfg.max_open_sockets = 6;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn     = httpd_uri_match_wildcard;

    esp_err_t ret = httpd_start(&s_portal_server, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Register exact endpoints first; wildcard catch-alls last */
    const httpd_uri_t uris[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = setup_page_handler },
        { .uri = "/favicon.ico", .method = HTTP_GET,  .handler = favicon_get_handler },
        { .uri = "/api/status",  .method = HTTP_GET,  .handler = api_status_handler },
        { .uri = "/api/scan",    .method = HTTP_GET,  .handler = api_scan_handler },
        { .uri = "/api/connect", .method = HTTP_POST, .handler = api_connect_handler },
        { .uri = "/*",           .method = HTTP_GET,  .handler = captive_catchall_handler },
        { .uri = "/*",           .method = HTTP_HEAD, .handler = captive_catchall_handler },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_portal_server, &uris[i]);
    }

    httpd_register_err_handler(s_portal_server, HTTPD_404_NOT_FOUND, captive_redirect_err_handler);

    ESP_LOGI(TAG, "Captive portal active on port 80 (http://%s.local/)", APP_DEVICE_NAME);
    return ESP_OK;
}
