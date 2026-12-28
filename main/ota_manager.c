#include "ota_manager.h"
#include "stream_pipeline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "OTA_MGR";

#define OTA_RECV_BUF_SIZE   4096

static volatile bool s_ota_in_progress = false;

static void ota_reboot_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(800));
    ESP_LOGI(TAG, "Rebooting into new OTA firmware...");
    esp_restart();
}

void ota_manager_confirm_running_app(void) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return;

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                ESP_LOGI(TAG, "OTA image in '%s' verified and confirmed (rollback cancelled)",
                         running->label);
            } else {
                ESP_LOGE(TAG, "Failed to confirm OTA image in '%s'", running->label);
            }
        }
    }
}

void ota_manager_get_running_slot(char *out_label, size_t max_len) {
    if (!out_label || max_len == 0) return;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running && running->label[0] != '\0') {
        strncpy(out_label, running->label, max_len - 1);
        out_label[max_len - 1] = '\0';
    } else {
        strncpy(out_label, "unknown", max_len - 1);
        out_label[max_len - 1] = '\0';
    }
}

esp_err_t ota_manager_http_post_handler(httpd_req_t *req) {
    if (s_ota_in_progress) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"OTA update already in progress\"}");
    }

    if (req->content_len <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Empty firmware payload\"}");
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        ESP_LOGE(TAG, "No OTA update partition found (check partitions.csv)");
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"No OTA partition available\"}");
    }

    if ((size_t)req->content_len > update_part->size) {
        ESP_LOGE(TAG, "Firmware too large (%d > %lu bytes)",
                 req->content_len, (unsigned long)update_part->size);
        httpd_resp_set_status(req, "413 Payload Too Large");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Firmware exceeds OTA partition size\"}");
    }

    uint8_t *buf = malloc(OTA_RECV_BUF_SIZE);
    if (!buf) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
    }

    s_ota_in_progress = true;

    /* Pause camera/H.264 pipeline during flash writes to avoid cache/DMA contention */
    stream_pipeline_set_paused(true);
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_LOGI(TAG, "Starting Wi-Fi OTA into '%s' (offset=0x%lx, size=%d bytes)...",
             update_part->label, (unsigned long)update_part->address, req->content_len);

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        free(buf);
        stream_pipeline_set_paused(false);
        s_ota_in_progress = false;
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"esp_ota_begin failed\"}");
    }

    int remaining = req->content_len;
    int total_written = 0;
    int last_pct = -1;

    while (remaining > 0) {
        int to_read = (remaining > OTA_RECV_BUF_SIZE) ? OTA_RECV_BUF_SIZE : remaining;
        int received = httpd_req_recv(req, (char *)buf, to_read);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            ESP_LOGE(TAG, "OTA receive failed (ret=%d, written=%d/%d)",
                     received, total_written, req->content_len);
            esp_ota_abort(ota_handle);
            free(buf);
            stream_pipeline_set_paused(false);
            s_ota_in_progress = false;
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"error\":\"Connection dropped during upload\"}");
        }

        err = esp_ota_write(ota_handle, buf, (size_t)received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            free(buf);
            stream_pipeline_set_paused(false);
            s_ota_in_progress = false;
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"error\":\"Flash write failed\"}");
        }

        remaining     -= received;
        total_written += received;

        int pct = (int)(((int64_t)total_written * 100) / req->content_len);
        if (pct / 10 != last_pct / 10) {
            last_pct = pct;
            ESP_LOGI(TAG, "OTA progress: %d%% (%d / %d bytes)",
                     pct, total_written, req->content_len);
        }
    }

    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end validation failed: %s", esp_err_to_name(err));
        stream_pipeline_set_paused(false);
        s_ota_in_progress = false;
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Firmware image validation failed\"}");
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        stream_pipeline_set_paused(false);
        s_ota_in_progress = false;
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to switch boot partition\"}");
    }

    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"status\":\"ok\",\"slot\":\"%s\",\"bytes\":%d,\"rebooting\":true}",
             update_part->label, total_written);

    httpd_resp_set_type(req, "application/json");
    esp_err_t send_ret = httpd_resp_sendstr(req, resp);

    xTaskCreate(ota_reboot_task, "ota_reboot", 2048, NULL, 5, NULL);
    return send_ret;
}
