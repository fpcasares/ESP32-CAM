#include "esp_log.h"
#include "app_config.h"
#include "camera_capture.h"
#include "captive_dns.h"
#include "captive_portal.h"
#include "frame_queue.h"
#include "h264_encoder.h"
#include "http_ws_server.h"
#include "mdns_service.h"
#include "ota_manager.h"
#include "stream_pipeline.h"
#include "wifi_manager.h"

static const char *TAG = "APP_MAIN";

static void start_provisioning_mode(void) {
    ESP_LOGW(TAG, "Entering AP Provisioning Mode (%s)", APP_DEVICE_NAME);
    ESP_ERROR_CHECK(wifi_manager_start_apsta());
    ESP_ERROR_CHECK(mdns_service_start(false));
    ESP_ERROR_CHECK(captive_dns_start(wifi_manager_get_ap_ip_nbo()));
    ESP_ERROR_CHECK(captive_portal_start());
}

void app_main(void) {
    ESP_LOGI(TAG, "=== %s: ESP32-P4 H.264 MSE Streamer ===", APP_DEVICE_NAME);

    /* 1. Initialize NVS, netif, and ESP-Hosted Wi-Fi stack */
    ESP_ERROR_CHECK(wifi_manager_init());

    /* 2. If NVS has saved Wi-Fi credentials, try STA connection (max 5 retries) */
    if (!wifi_manager_has_credentials() || wifi_manager_connect_sta() != ESP_OK) {
        start_provisioning_mode();
        return;
    }

    /* 3. Connected! Expose plain HTTP/WS + OTA webservice via mDNS on http://OzcoESPCAM.local/ */
    ESP_ERROR_CHECK(mdns_service_start(true));
    ESP_ERROR_CHECK(frame_queue_init());
    ESP_ERROR_CHECK(http_ws_server_start());

    /* 4. Wi-Fi + HTTP + OTA server are up -> mark new OTA firmware valid (cancel rollback) */
    ota_manager_confirm_running_app();

    /* 5. Initialize camera, auto-match H.264 encoder to sensor resolution, and launch pipeline */
    if (camera_capture_init() == ESP_OK) {
        uint32_t w = 0, h = 0;
        camera_capture_get_resolution(&w, &h);
        if (h264_encoder_init(w, h) == ESP_OK) {
            ESP_ERROR_CHECK(stream_pipeline_start());
            ESP_LOGI(TAG, "System live at http://%s.local/ (%lux%lu)",
                     APP_DEVICE_NAME, (unsigned long)w, (unsigned long)h);
        } else {
            ESP_LOGE(TAG, "H.264 encoder init failed — HTTP & OTA remain online at http://%s.local/",
                     APP_DEVICE_NAME);
        }
    } else {
        ESP_LOGE(TAG, "Camera init failed — HTTP & OTA remain online at http://%s.local/",
                 APP_DEVICE_NAME);
    }
}
