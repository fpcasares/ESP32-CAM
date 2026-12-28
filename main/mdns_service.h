#pragma once

#include <stdbool.h>
#include "esp_err.h"

/**
 * @brief Initialize mDNS with hostname "OzcoESPCAM" (resolves as http://OzcoESPCAM.local/).
 *
 * @param enable_stream  true in STA mode (advertises _http._tcp:80 mode=stream),
 *                       false in AP provisioning mode (advertises _http._tcp:80 mode=setup).
 */
esp_err_t mdns_service_start(bool enable_stream);
