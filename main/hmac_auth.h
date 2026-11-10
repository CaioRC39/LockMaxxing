/* =============================================================================
 * main/hmac_auth.h - HMAC-SHA256 image signing
 * =============================================================================
 *
 * Signs (id || size || chunks || image_bytes) with a hexadecimal secret
 * loaded from NVS. Used by the server to authenticate that the image came
 * from an authorized client.
 *
 * With no secret configured: HMAC is disabled. hmac_auth_init() returns
 * ESP_OK, hmac_auth_is_enabled() returns false, and hmac_sign_image()
 * returns ESP_ERR_INVALID_STATE (the firmware then sends images without
 * a signature).
 * ========================================================================== */

#ifndef HMAC_AUTH_H
#define HMAC_AUTH_H

/* Native dependencies */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"

/**
 * @brief Initializes PSA Crypto and loads the secret from NVS.
 *
 * Should be called once, from app_main(), after app_config_load().
 *
 * @return ESP_OK on success (HMAC either active or disabled because the
 *         secret is empty).
 *         ESP_ERR_INVALID_STATE if PSA Crypto failed to initialize.
 *         ESP_ERR_INVALID_SIZE if the configured secret is not exactly
 *         64 hex chars.
 *         ESP_ERR_INVALID_ARG if the configured secret contains non-hex
 *         characters.
 *         Any error propagated from app_config_load() on NVS read failure.
 */
esp_err_t hmac_auth_init(void);

/**
 * @brief Returns true if HMAC is configured (non-empty secret).
 */
bool hmac_auth_is_enabled(void);

/**
 * @brief Signs an image and produces the signature in hex.
 *
 * Signed input:
 *   id (4B big-endian) || size (4B BE) || chunks (2B BE) || image_bytes
 *
 * @param image_id     Image ID.
 * @param total_size   Total JPEG size in bytes.
 * @param total_chunks Number of chunks.
 * @param image_data   Image buffer.
 * @param image_len    Image length in bytes.
 * @param out_hex      Output buffer with 64 hex chars + '\0' (65 bytes).
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_STATE if HMAC is not configured.
 *         ESP_ERR_INVALID_ARG if image_data or out_hex is NULL.
 *         ESP_FAIL if the PSA computation failed.
 */
esp_err_t hmac_sign_image(uint32_t image_id,
                          uint32_t total_size,
                          uint16_t total_chunks,
                          const uint8_t *image_data,
                          size_t image_len,
                          char out_hex[65]);

#endif