#pragma once

#include <stdint.h>
#include "esp_err.h"

/**
 * @brief Start a lightweight UDP DNS server on port 53 that resolves all A queries
 *        to the SoftAP IPv4 address (triggers OS captive portal popups).
 *
 * @param ap_ip_nbo SoftAP IPv4 address in network byte order.
 */
esp_err_t captive_dns_start(uint32_t ap_ip_nbo);
