/* =============================================================================
 * main/wifi_provisioning.h - Provisioning portal via SoftAP
 * =============================================================================
 *
 * When called, this module:
 *   1. Brings up a SoftAP "LockMaxxing-Setup" (password optional)
 *   2. Brings up a DNS captive portal (answers any query with the ESP32 IP)
 *   3. Brings up an HTTP server with the configuration form
 *   4. Blocks the calling task until configured or until timeout
 *   5. Saves to NVS and reboots the board
 *
 * Do NOT call this function in normal use - only on first boot (NVS empty)
 * or after a factory reset.
 *
 * Broker is NOT configured here - it comes from
 * CONFIG_LOCKMAXXING_FACTORY_BROKER_URI.
 * ========================================================================== */

#ifndef WIFI_PROVISIONING_H
#define WIFI_PROVISIONING_H

/* ESP-IDF dependencies */
#include "esp_err.h"

/**
 * @brief Starts provisioning mode and blocks until the user configures.
 *
 * At the end (either via configuration or timeout), the board reboots via
 * esp_restart().
 *
 * If the user submits the form: saves to NVS and reboots -> the next boot
 * enters normal mode (wifi_init + mqtt_init).
 *
 * If the timeout expires without configuration: reboots without saving ->
 * the next boot re-enters provisioning mode.
 *
 * This function does NOT return in normal use (reboot is imminent). It
 * returns an error only if some resource (httpd, SoftAP, DNS) could not
 * be created.
 *
 * @return Error code if the portal could not be started.
 */
esp_err_t wifi_provisioning_run(void);

#endif /* WIFI_PROVISIONING_H */