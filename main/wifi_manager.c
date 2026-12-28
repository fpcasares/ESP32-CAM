#include "wifi_manager.h"
#include "app_config.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "WIFI_MGR";

#define NVS_NAMESPACE       "wifi_cfg"
#define NVS_KEY_SSID        "ssid"
#define NVS_KEY_PASS        "pass"
#define NVS_KEY_LAST_ERR    "last_err"

#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1

static EventGroupHandle_t s_wifi_events = NULL;
static SemaphoreHandle_t  s_scan_mutex  = NULL;
static esp_netif_t       *s_sta_netif   = NULL;
static esp_netif_t       *s_ap_netif    = NULL;

static int      s_retry_count = 0;
static bool     s_connecting  = false;
static char     s_ip_str[16]  = "0.0.0.0";
static uint32_t s_ap_ip_nbo   = 0;

static void save_last_error(const char *msg) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        if (msg && msg[0] != '\0') {
            nvs_set_str(h, NVS_KEY_LAST_ERR, msg);
        } else {
            nvs_erase_key(h, NVS_KEY_LAST_ERR);
        }
        nvs_commit(h);
        nvs_close(h);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_connecting) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_connecting) return;

        if (s_retry_count < APP_WIFI_MAX_RETRIES) {
            s_retry_count++;
            ESP_LOGW(TAG, "STA disconnected, retry %d/%d...", s_retry_count, APP_WIFI_MAX_RETRIES);
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "STA failed after %d attempts.", APP_WIFI_MAX_RETRIES);
            s_connecting = false;
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "STA Connected! IP: %s", s_ip_str);
        s_retry_count = 0;
        s_connecting  = false;
        save_last_error("");
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

esp_err_t wifi_manager_init(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif   = esp_netif_create_default_wifi_sta();
    s_ap_netif    = esp_netif_create_default_wifi_ap();
    s_wifi_events = xEventGroupCreate();
    s_scan_mutex  = xSemaphoreCreateMutex();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    return ESP_OK;
}

bool wifi_manager_has_credentials(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, NVS_KEY_SSID, NULL, &len);
    nvs_close(h);
    return (err == ESP_OK && len > 1);
}

esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password) {
    if (!ssid || ssid[0] == '\0') return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_LAST_ERR);
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "Saved Wi-Fi credentials to NVS (SSID='%s')", ssid);
    return err;
}

esp_err_t wifi_manager_clear_credentials(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "Cleared stored Wi-Fi credentials from NVS");
    return err;
}

void wifi_manager_get_saved_info(char *out_ssid, size_t ssid_len,
                                 char *out_err, size_t err_len) {
    if (out_ssid && ssid_len > 0) out_ssid[0] = '\0';
    if (out_err  && err_len  > 0) out_err[0]  = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    if (out_ssid && ssid_len > 0) {
        size_t len = ssid_len;
        if (nvs_get_str(h, NVS_KEY_SSID, out_ssid, &len) != ESP_OK) {
            out_ssid[0] = '\0';
        }
    }
    if (out_err && err_len > 0) {
        size_t len = err_len;
        if (nvs_get_str(h, NVS_KEY_LAST_ERR, out_err, &len) != ESP_OK) {
            out_err[0] = '\0';
        }
    }
    nvs_close(h);
}

esp_err_t wifi_manager_connect_sta(void) {
    char ssid[33] = {0};
    char pass[65] = {0};

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return ESP_FAIL;
    }
    size_t ssid_len = sizeof(ssid);
    size_t pass_len = sizeof(pass);
    esp_err_t err_s = nvs_get_str(h, NVS_KEY_SSID, ssid, &ssid_len);
    esp_err_t err_p = nvs_get_str(h, NVS_KEY_PASS, pass, &pass_len);
    nvs_close(h);

    if (err_s != ESP_OK || ssid[0] == '\0') {
        return ESP_FAIL;
    }
    if (err_p != ESP_OK) {
        pass[0] = '\0';
    }

    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    s_retry_count = 0;
    s_connecting  = true;

    wifi_config_t sta_cfg = {0};
    strncpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char *)sta_cfg.sta.password, pass, sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = (pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); /* Low-latency streaming */

    ESP_LOGI(TAG, "Connecting to saved SSID '%s' (max %d retries)...", ssid, APP_WIFI_MAX_RETRIES);

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(30000)
    );

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }

    s_connecting = false;
    char err_msg[96];
    snprintf(err_msg, sizeof(err_msg),
             "Could not connect to '%s' after %d attempts.", ssid, APP_WIFI_MAX_RETRIES);
    save_last_error(err_msg);
    esp_wifi_stop();
    return ESP_FAIL;
}

esp_err_t wifi_manager_start_apsta(void) {
    s_connecting = false;
    esp_wifi_stop();

    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, APP_DEVICE_NAME, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len       = strlen(APP_DEVICE_NAME);
    ap_cfg.ap.channel        = APP_AP_CHANNEL;
    ap_cfg.ap.max_connection = APP_AP_MAX_CONN;

    if (strlen(APP_AP_PASSWORD) >= 8) {
        strncpy((char *)ap_cfg.ap.password, APP_AP_PASSWORD, sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    }

    /* APSTA allows serving the captive portal while scanning nearby 2.4 GHz SSIDs */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(s_ap_netif, &ip_info) == ESP_OK) {
        s_ap_ip_nbo = ip_info.ip.addr;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ip_info.ip));
    } else {
        s_ap_ip_nbo = 0x0104A8C0; /* 192.168.4.1 in little-endian NBO */
        strncpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str) - 1);
    }

    ESP_LOGI(TAG, "Provisioning AP '%s' started at http://%s/ (or http://%s.local/)",
             APP_DEVICE_NAME, s_ip_str, APP_DEVICE_NAME);
    return ESP_OK;
}

esp_err_t wifi_manager_scan_ssids(wifi_ap_record_t *out_records,
                                  uint16_t max_records,
                                  uint16_t *out_count) {
    if (!out_records || !out_count || max_records == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Non-blocking mutex: return 409 Conflict if another scan is already active */
    if (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_scan_config_t scan_cfg = {
        .ssid        = NULL,
        .bssid       = NULL,
        .channel     = 0,
        .show_hidden = false,
        .scan_type   = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err == ESP_OK) {
        uint16_t count = max_records;
        err = esp_wifi_scan_get_ap_records(&count, out_records);
        if (err == ESP_OK) {
            *out_count = count;
        }
        esp_wifi_clear_ap_list();
    }

    xSemaphoreGive(s_scan_mutex);
    return err;
}

void wifi_manager_get_ip_str(char *out_ip, size_t max_len) {
    if (out_ip && max_len > 0) {
        strncpy(out_ip, s_ip_str, max_len - 1);
        out_ip[max_len - 1] = '\0';
    }
}

uint32_t wifi_manager_get_ap_ip_nbo(void) {
    return s_ap_ip_nbo;
}
