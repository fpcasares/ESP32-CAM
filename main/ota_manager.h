#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool in_progress;
    bool last_ok;
    size_t bytes_written;
    char last_error[96];
    char running_partition[32];
} ota_status_t;

void ota_manager_init(void);
void ota_manager_get_status(ota_status_t *out);
esp_err_t ota_upload_post_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif