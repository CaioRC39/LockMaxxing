/* =============================================================================
 * main/app_config.h - Configuration persistence in NVS
 * =============================================================================
 *
 * Stores Wi-Fi credentials and the broker URI in NVS so they can be changed
 * at runtime (via the provisioning portal) without recompiling.
 *
 * Layout:
 *   - wifi_ssid, wifi_password: configured by the USER via the portal
 *   - mqtt_uri: configured at the FACTORY (CONFIG_LOCKMAXXING_FACTORY_BROKER_URI)
 *   - hmac_secret: configured at the FACTORY, overridable via NVS
 *   - provisioned: flag indicating whether the board already has valid
 *     credentials (set from NVS, or from the Kconfig fallback)
 *
 * Flow:
 *   First boot: NVS empty → provisioned=false → main.c enters portal mode
 *   After portal: NVS written → provisioned=true → main.c connects normally
 * ========================================================================== */

#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <stdbool.h>
#include "esp_err.h"

#define APP_CONFIG_SSID_MAX     33
#define APP_CONFIG_PASS_MAX     65
#define APP_CONFIG_URI_MAX      129
#define APP_CONFIG_HMAC_MAX     65

typedef struct {
    char wifi_ssid[APP_CONFIG_SSID_MAX];
    char wifi_password[APP_CONFIG_PASS_MAX];
    char mqtt_uri[APP_CONFIG_URI_MAX];
    char hmac_secret[APP_CONFIG_HMAC_MAX];
    bool provisioned;
} app_config_t;

/**
 * @brief Loads the configuration from NVS.
 *
 * If NVS is empty (first boot) or does not contain valid credentials:
 *   - fills wifi_ssid / wifi_password with empty strings, then
 *     applies the Kconfig fallback below if applicable
 *   - fills mqtt_uri with CONFIG_LOCKMAXXING_FACTORY_BROKER_URI
 *   - fills hmac_secret with CONFIG_LOCKMAXXING_FACTORY_HMAC_SECRET
 *   - provisioned = false
 *   - does NOT save back to NVS (saving happens only when the portal is
 *     submitted)
 *
 * If NVS has data:
 *   - loads every key
 *   - provisioned = true only if the stored flag is set AND the stored
 *     SSID is non-empty
 *
 * Kconfig fallback (developer convenience): when NVS did not produce a
 * provisioned configuration AND the Kconfig SSID is set to something other
 * than an empty string or the literal "myssid", the Kconfig credentials
 * are used and `provisioned` is set to true. This mirrors the behavior of
 * the current implementation.
 *
 * @param out  Destination struct (must not be NULL).
 * @return ESP_OK on success.
 */
esp_err_t app_config_load(app_config_t *out);

/**
 * @brief Saves the configuration to NVS.
 *
 * Called by the provisioning portal after the user submits the form.
 * Writes every field, including the broker URI (which comes from the factory).
 */
esp_err_t app_config_save(const app_config_t *cfg);

/**
 * @brief Erases all configuration from NVS.
 *
 * The next boot enters provisioning mode. Used for factory reset.
 */
esp_err_t app_config_erase(void);

/**
 * @brief Returns true if the board has already been provisioned
 *        (Wi-Fi configured with non-empty credentials).
 */
bool app_config_is_provisioned(void);

/**
 * @brief Returns the factory broker URI (from Kconfig).
 *
 * Useful for logging and for displaying in diagnostics.
 */
const char *app_config_factory_broker(void);

#endif /* APP_CONFIG_H */