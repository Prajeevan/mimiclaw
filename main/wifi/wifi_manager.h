#pragma once

#include "esp_err.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1

/**
 * Initialize WiFi subsystem (STA mode).
 */
esp_err_t wifi_manager_init(void);

/**
 * Start WiFi connection. Non-blocking, fires events.
 */
esp_err_t wifi_manager_start(void);

/**
 * Block until WiFi is connected or failed.
 * @param timeout_ms  Max time to wait (portMAX_DELAY for forever)
 * @return ESP_OK if connected, ESP_ERR_TIMEOUT otherwise
 */
esp_err_t wifi_manager_wait_connected(uint32_t timeout_ms);

/**
 * Check if WiFi is currently connected.
 */
bool wifi_manager_is_connected(void);

/**
 * Get the current IP address string (or "0.0.0.0" if not connected).
 */
const char *wifi_manager_get_ip(void);

/**
 * Save WiFi credentials to NVS, replacing any existing network list.
 */
esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password);

/**
 * Append a WiFi network to the NVS list (up to MIMI_WIFI_MAX_NETWORKS entries).
 */
esp_err_t wifi_manager_add_network(const char *ssid, const char *password);

/**
 * Remove the NVS network entry at the given zero-based index.
 */
esp_err_t wifi_manager_remove_network(int index);

/**
 * Return the number of networks currently stored in NVS (0 if none).
 */
int wifi_manager_get_network_count(void);

/**
 * Retrieve the SSID (and optionally password) of a stored network by index.
 * Pass NULL for pass/pass_len if you only need the SSID.
 */
esp_err_t wifi_manager_get_network(int index,
                                   char *ssid, size_t ssid_len,
                                   char *pass, size_t pass_len);

/**
 * Get the event group for WiFi state (WIFI_CONNECTED_BIT / WIFI_FAIL_BIT).
 */
EventGroupHandle_t wifi_manager_get_event_group(void);

/**
 * Scan and print nearby APs.
 */
void wifi_manager_scan_and_print(void);
