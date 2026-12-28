#include "mdns_service.h"
#include "app_config.h"

#include "esp_log.h"
#include "mdns.h"

static const char *TAG = "MDNS_SVC";

esp_err_t mdns_service_start(bool enable_stream) {
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(mdns_hostname_set(APP_DEVICE_NAME));
    ESP_ERROR_CHECK(mdns_instance_name_set(APP_DEVICE_NAME));

    if (enable_stream) {
        mdns_txt_item_t txt[] = {
            { "path",  "/" },
            { "codec", "h264" },
            { "mode",  "stream" },
        };
        ESP_ERROR_CHECK(mdns_service_add(APP_DEVICE_NAME, "_http", "_tcp", 80, txt, 3));
        ESP_LOGI(TAG, "mDNS active (STA): http://%s.local/", APP_DEVICE_NAME);
    } else {
        mdns_txt_item_t txt[] = {
            { "path", "/" },
            { "mode", "setup" },
        };
        ESP_ERROR_CHECK(mdns_service_add(APP_DEVICE_NAME, "_http", "_tcp", 80, txt, 2));
        ESP_LOGI(TAG, "mDNS active (AP Setup): http://%s.local/", APP_DEVICE_NAME);
    }

    return ESP_OK;
}
