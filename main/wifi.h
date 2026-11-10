/* =============================================================================
 * main/wifi.h - Wi-Fi connection (station mode) with auto-reconnect
 * =============================================================================
 *
 * This module wraps all interaction with the ESP-IDF Wi-Fi driver.
 * The rest of the firmware NEVER calls esp_wifi_* - only the functions
 * below.
 *
 * Responsibilities:
 *   - Initialize the driver, netif, and event handlers
 *   - Connect with the credentials from NVS (Kconfig fallback)
 *   - Reconnect automatically after a drop (exponential backoff)
 *   - Expose the connection state via event group (for tasks to block on)
 *   - Report the IP obtained via DHCP
 *
 * Usage model:
 *
 *   // In app_main, once:
 *   wifi_init();
 *   wifi_wait_connected(30000);   // wait up to 30 s
 *
 *   // In tasks that depend on the network:
 *   EventBits_t bits = xEventGroupWaitBits(wifi_get_event_group(),
 *                                          WIFI_CONNECTED_BIT,
 *                                          pdFALSE, pdTRUE, portMAX_DELAY);
 *
 * Execution context:
 *   - wifi_init()              : called from app_main, before the tasks
 *   - wifi_wait_connected()    : called from app_main or any task
 *   - wifi_is_connected()      : safe from any task (atomic read)
 *   - wifi_get_ip()            : safe from any task (copies to buffer)
 *   - wifi_get_event_group()   : safe, returns a stable handle after init
 *   - wifi_disconnect()        : intended for testing; in normal use the
 *                                module manages the connection itself
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef WIFI_H
#define WIFI_H

/* Native dependencies */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Event group bits
 * --------------------------------------------------------------------------
 *
 * Anyone calling wifi_get_event_group() may wait on these bits.
 * We use distinct bits to tell "associated to AP" (CONNECTED) apart from
 * "DHCP finished" (GOT_IP). Some routers take 1-2 s between the two
 * events. For practical use (sending MQTT, serving HTTP), GOT_IP is the
 * one that matters.
 * -------------------------------------------------------------------------- */

/* Wi-Fi associated to the AP (layer 2 of the OSI model). No IP yet. */
#define WIFI_CONNECTED_BIT      BIT0

/* DHCP provided IP, mask, and gateway (layer 3). The network is usable. */
#define WIFI_GOT_IP_BIT         BIT1

/* Disconnected. Useful for code that wants to react to the drop. */
#define WIFI_DISCONNECTED_BIT   BIT2

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the Wi-Fi driver, netif, and event handlers, and
 *        starts the connection.
 *
 * Does not block waiting for a connection - returns after the driver
 * accepts the configuration. To wait for the connection, use
 * wifi_wait_connected().
 *
 * Idempotent: calling it twice returns ESP_OK the second time.
 *
 * The effective credentials come from app_config_load() (NVS first,
 * Kconfig fallback). If the effective SSID is empty or still the
 * placeholder "SUA_REDE_AQUI", the function fails. The Kconfig value is
 * only consulted when NVS has no valid credentials - provisioning via
 * portal does not require touching Kconfig.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_STATE if there are no valid credentials, or if
 *         app_config_load() failed (e.g., NVS not initialized - call
 *         nvs_flash_init() first; main.c already does).
 *         ESP_ERR_NO_MEM on allocation failure (event group).
 *         ESP_FAIL if esp_netif_create_default_wifi_sta() returned NULL.
 *         Other errors are propagated from the esp_wifi driver.
 */
esp_err_t wifi_init(void);

/**
 * @brief Stops Wi-Fi and releases resources.
 *
 * Normally not called. Useful in tests, or in low-power modes where the
 * radio must be fully turned off.
 */
esp_err_t wifi_teardown(void);

/* -----------------------------------------------------------------------------
 * State and wait
 * -------------------------------------------------------------------------- */

/**
 * @brief Waits until Wi-Fi is connected AND has an IP, or until the timeout.
 *
 * Blocks the calling task on the WIFI_GOT_IP_BIT event group. If Wi-Fi
 * drops while waiting, it keeps waiting until the timeout.
 *
 * On timeout, the connection CONTINUES to be attempted in the background
 * by the module - the task may go on and retry later, or poll
 * wifi_is_connected() periodically.
 *
 * @param timeout_ms  Maximum wait time, in ms.
 *                    Use 0 to check without waiting.
 *                    Use portMAX_DELAY to wait forever.
 *
 * @return ESP_OK if connected (with IP) before the timeout.
 *         ESP_ERR_TIMEOUT if the timeout expired without a connection.
 *         ESP_ERR_INVALID_STATE if wifi_init() has not been called yet.
 */
esp_err_t wifi_wait_connected(uint32_t timeout_ms);

/**
 * @brief Returns true if Wi-Fi is associated to the AP and has an IP.
 *
 * Non-blocking. Safe from any task.
 */
bool wifi_is_connected(void);

/**
 * @brief Copies the current IP (dotted-quad string) into the buffer.
 *
 * If Wi-Fi has not yet obtained an IP, returns ESP_ERR_INVALID_STATE and
 * fills the buffer with "0.0.0.0". The buffer must be at least 16 bytes
 * (size of "255.255.255.255" + NUL).
 *
 * @param buf      Destination buffer (non-NULL).
 * @param buf_len  Buffer size in bytes (>= 16).
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if buf is NULL or buf_len is too small.
 *         ESP_ERR_INVALID_STATE if there is no IP yet.
 */
esp_err_t wifi_get_ip(char *buf, size_t buf_len);

/* -----------------------------------------------------------------------------
 * Event group (for synchronizing with other tasks)
 * -------------------------------------------------------------------------- */

/**
 * @brief Returns the Wi-Fi event group.
 *
 * Valid after wifi_init() has been called. Returns NULL before that.
 *
 * Typical use in tasks that depend on the network:
 *
 *   EventGroupHandle_t eg = wifi_get_event_group();
 *   if(eg != NULL)
 *   {
 *       xEventGroupWaitBits(eg, WIFI_GOT_IP_BIT,
 *                           pdFALSE, pdTRUE, portMAX_DELAY);
 *   }
 *
 * Do not destroy the handle. The module owns it.
 */
EventGroupHandle_t wifi_get_event_group(void);

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

/**
 * @brief Reconnection counters since boot. Useful for logs and diagnosis.
 *
 * @param attempts_out  Receives the number of reconnect attempts SCHEDULED
 *                      (i.e., failures that produced a backoff timer; the
 *                      very first connection attempt is not counted).
 * @param failures_out  Receives the number of disconnects observed
 *                      (including intentional ones and the ones that led
 *                      to a factory-reset fallback).
 *
 * Both parameters may be NULL if they are not needed.
 */
void wifi_get_stats(uint32_t *attempts_out, uint32_t *failures_out);

/**
 * @brief Manually disconnects (for reconnect tests).
 *
 * In normal use you do not need to call this function - the module
 * already manages the connection. It is useful for forcing a drop and
 * verifying that auto-reconnect works.
 *
 * The next automatic reconnection happens as if it were a real drop.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t wifi_disconnect(void);

/**
 * @brief Returns the RSSI of the associated AP (dBm, typically -30 to -90).
 *
 * If not connected, returns ESP_ERR_INVALID_STATE and does not write to
 * out_rssi.
 *
 * @param out_rssi  Pointer to receive the value (may be NULL).
 */
esp_err_t wifi_get_rssi(int8_t *out_rssi);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_H */