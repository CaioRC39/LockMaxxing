/* =============================================================================
 * main/ota_internal.h - Internal contract of the OTA subsystem
 * =============================================================================
 *
 * This header is included ONLY by ota_common.c, ota_client.c, and
 * ota_server.c. No other firmware module should include this file - the
 * public API is in ota.h.
 *
 * Contents:
 *   - The global mutex that serializes state changes between the two halves
 *   - The declaration of the global OTA state (defined in ota_common.c)
 *   - Progress and SHA-256 helpers shared by both halves
 * ========================================================================== */

#ifndef OTA_INTERNAL_H
#define OTA_INTERNAL_H

/* Native dependencies */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"

/* Project dependencies */
#include "ota.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Shared state
 * -------------------------------------------------------------------------- */

/*
 * Mutex that protects the global OTA state and prevents two concurrent OTA
 * operations (for example, an HTTPS client running while a POST /update
 * arrives at the local server).
 *
 * Created once in ota_init(). Never destroyed (the firmware lives until
 * reboot).
 */
extern SemaphoreHandle_t g_ota_mutex;

/*
 * Updates the global OTA state.
 *
 * The function assumes g_ota_mutex exists. It takes the mutex, writes the
 * state, and releases it. If the mutex does not exist, it is an
 * initialization bug - the code logs an error but does not hang.
 */
void ota_set_state(ota_state_t state);

/*
 * Fills a progress struct from the two byte counters.
 * If total == 0, percent remains 0 (meaning "unknown").
 */
void ota_fill_progress(ota_progress_t *p, size_t received, size_t total);

/* -----------------------------------------------------------------------------
 * SHA-256 - used by both modes (client and server)
 * -------------------------------------------------------------------------- */

/*
 * Computes SHA-256 of a single buffer and writes 64 lowercase hex chars
 * followed by '\0' (so out_hex needs 65 bytes).
 */
esp_err_t ota_sha256_hex(const uint8_t *data, size_t len,
                         char out_hex[OTA_SHA256_HEX_LEN + 1]);

/*
 * Streaming version, for hashing data that arrives in chunks
 * (HTTPS download or HTTP POST body).
 *
 * Typical use:
 *
 *   psa_hash_operation_t ctx = PSA_HASH_OPERATION_INIT;
 *   ota_sha256_stream_init(&ctx);
 *   while (has_data) {
 *       ota_sha256_stream_update(&ctx, buf, n);
 *   }
 *   char hex[OTA_SHA256_HEX_LEN + 1];
 *   ota_sha256_stream_finish(&ctx, hex);
 *
 * The context is a PSA Crypto operation. The concrete type is used (rather
 * than hiding it behind a void*) so memory usage is transparent. On
 * success or failure, the operation ends in an aborted state.
 */
esp_err_t ota_sha256_stream_init(psa_hash_operation_t *ctx);
esp_err_t ota_sha256_stream_update(psa_hash_operation_t *ctx,
                                   const uint8_t *data,
                                   size_t len);
esp_err_t ota_sha256_stream_finish(psa_hash_operation_t *ctx,
                                   char hex_out[65]);

/*
 * Compares two SHA-256 hex strings (case-insensitive).
 * Returns true if both are non-NULL, have 64 chars, and are equal.
 */
bool ota_sha256_hex_equals(const char *a, const char *b);

#ifdef __cplusplus
}
#endif

#endif /* OTA_INTERNAL_H */