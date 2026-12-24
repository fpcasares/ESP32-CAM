#include "ota_manager.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rtsp_server.h"

static const char *TAG = "ota_manager";

static ota_status_t s_status = {0};
static esp_timer_handle_t s_reboot_timer = NULL;

static void copy_label(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    const char *s = (src && src[0] != '\0') ? src : "unknown";
    size_t n = strnlen(s, dst_size - 1);
    memcpy(dst, s, n);
    dst[n] = '\0';
}

static void set_err(const char *msg)
{
    s_status.last_ok = false;
    copy_label(s_status.last_error, sizeof(s_status.last_error), msg);
    ESP_LOGE(TAG, "%s", s_status.last_error);
}

static void reboot_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

void ota_manager_init(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    copy_label(s_status.running_partition, sizeof(s_status.running_partition),
               running ? running->label : "unknown");

    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

void ota_manager_get_status(ota_status_t *out)
{
    if (!out) {
        return;
    }
    *out = s_status;
}

esp_err_t ota_upload_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty firmware payload");
        return ESP_FAIL;
    }

    rtsp_server_stop();

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        set_err("No OTA update partition available");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        set_err(esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    const size_t chunk_sz = 4096;
    char *buf = malloc(chunk_sz);
    if (!buf) {
        esp_ota_abort(ota_handle);
        set_err("Out of memory during OTA");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    s_status.in_progress = true;
    s_status.last_ok = false;
    s_status.bytes_written = 0;
    s_status.last_error[0] = '\0';

    int remaining = req->content_len;
    bool header_checked = false;

    while (remaining > 0) {
        int to_read = remaining > (int)chunk_sz ? (int)chunk_sz : remaining;
        int r = httpd_req_recv(req, buf, (size_t)to_read);
        if (r < 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            esp_ota_abort(ota_handle);
            s_status.in_progress = false;
            set_err("HTTP receive error during OTA");
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }

        if (!header_checked) {
            if (r < (int)sizeof(esp_image_header_t) + (int)sizeof(esp_image_segment_header_t) +
                    (int)sizeof(esp_app_desc_t)) {
                free(buf);
                esp_ota_abort(ota_handle);
                s_status.in_progress = false;
                set_err("Firmware header too small");
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware image");
                return ESP_FAIL;
            }
            esp_app_desc_t *desc = (esp_app_desc_t *)(buf + sizeof(esp_image_header_t) +
                                                       sizeof(esp_image_segment_header_t));
            ESP_LOGI(TAG, "OTA image version: %s, project: %s", desc->version, desc->project_name);
            header_checked = true;
        }

        err = esp_ota_write(ota_handle, buf, (size_t)r);
        if (err != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            s_status.in_progress = false;
            set_err(esp_err_to_name(err));
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }

        s_status.bytes_written += (size_t)r;
        remaining -= r;
    }

    free(buf);
    s_status.in_progress = false;

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        set_err(esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA validation failed");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        set_err(esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    s_status.last_ok = true;
    ESP_LOGI(TAG, "OTA complete (%u bytes) -> %s. Rebooting...",
             (unsigned)s_status.bytes_written, target->label);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req,
                    "<!DOCTYPE html><html><body><h3>OTA Update Complete</h3>"
                    "<p>Rebooting into new firmware...</p></body></html>",
                    HTTPD_RESP_USE_STRLEN);

    if (!s_reboot_timer) {
        esp_timer_create_args_t targs = { .callback = reboot_cb, .name = "ota_reboot" };
        esp_timer_create(&targs, &s_reboot_timer);
    }
    esp_timer_stop(s_reboot_timer);
    esp_timer_start_once(s_reboot_timer, 1500000);
    return ESP_OK;
}