#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t http_ws_server_start(void);
bool      http_ws_server_has_client(void);
esp_err_t http_ws_server_send_binary_async(const uint8_t *data, size_t len);
esp_err_t http_ws_server_send_text_async(const char *text);
