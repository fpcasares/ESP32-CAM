#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

/**
 * @brief Initialize NVS, netif, event loop, and Wi-Fi stack (ESP-Hosted C6 SDIO).
 */
esp_err_t wifi_manager_init(void);

/**
 * @brief Check if an SSID has been saved in NVS.
 */
bool wifi_manager_has_credentials(void);

/**
 * @brief Save Wi-Fi SSID and password into NVS (clears previous error message).
 */
esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password);

/**
 * @brief Erase saved Wi-Fi credentials from NVS.
 */
esp_err_t wifi_manager_clear_credentials(void);

/**
 * @brief Read the saved SSID (if any) and last failure reason from NVS.
 */
void wifi_manager_get_saved_info(char *out_ssid, size_t ssid_len,
                                 char *out_err, size_t err_len);

/**
 * @brief Attempt to connect in STA mode using NVS credentials (max 5 retries).
 *        Returns ESP_OK on success, or ESP_FAIL if all retries are exhausted.
 */
esp_err_t wifi_manager_connect_sta(void);

/**
 * @brief Start AP+STA provisioning mode with SoftAP SSID "OzcoESPCAM" (allows scanning).
 */
esp_err_t wifi_manager_start_apsta(void);

/**
 * @brief Thread-safe, non-blocking-guarded Wi-Fi scan.
 *        Returns ESP_ERR_INVALID_STATE if a scan is already running (HTTP 409).
 */
esp_err_t wifi_manager_scan_ssids(wifi_ap_record_t *out_records,
                                  uint16_t max_records,
                                  uint16_t *out_count);

/**
 * @brief Copy the active IPv4 address string (STA or SoftAP) into out_ip.
 */
void wifi_manager_get_ip_str(char *out_ip, size_t max_len);

/**
 * @brief Return the active SoftAP IPv4 address in network byte order (for Captive DNS).
 */
uint32_t wifi_manager_get_ap_ip_nbo(void);
