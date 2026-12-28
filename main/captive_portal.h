#pragma once

#include "esp_err.h"

/**
 * @brief Start the HTTP captive portal server (port 80) in AP provisioning mode.
 *        Serves web/setup.html, GET /api/scan, GET /api/status, and POST /api/connect.
 */
esp_err_t captive_portal_start(void);
