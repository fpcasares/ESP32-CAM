#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

/**
 * @brief Confirm the currently running OTA image is valid (cancels bootloader auto-rollback).
 *        Call once Wi-Fi and HTTPS server are verified online.
 */
void ota_manager_confirm_running_app(void);

/**
 * @brief Copy the active running partition label (e.g. "ota_0", "ota_1") into out_label.
 */
void ota_manager_get_running_slot(char *out_label, size_t max_len);

/**
 * @brief HTTP POST handler for /api/ota.
 *        Pauses the video pipeline, streams a raw .bin firmware image into the next
 *        inactive OTA slot using sequential writes, validates it, and reboots.
 */
esp_err_t ota_manager_http_post_handler(httpd_req_t *req);
