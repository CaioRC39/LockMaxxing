/* =============================================================================
 * main/ota.h - Over-The-Air update subsystem
 * =============================================================================
 *
 * This module exposes two ways to update the firmware:
 *
 *   1. HTTPS CLIENT (pull):
 *        The firmware downloads an image from a remote HTTPS server.
 *        Uses "esp_https_ota" and verifies the server certificate.
 *
 *   2. LOCAL HTTPS SERVER (push):
 *        The board runs an HTTPS server. A client (curl, Python) does
 *        POST /update with the binary. Useful on the bench.
 *
 * Both modes use the same core for writing to the OTA partition
 * (esp_ota_begin / esp_ota_write / esp_ota_end / esp_ota_set_boot_partition).
 *
 * ROLLBACK:
 *   If the new firmware does not call ota_mark_app_valid() after the
 *   self-test, the bootloader treats the image as "pending" and, after the
 *   configured number of attempts, rolls back to the previous partition.
 *
 * INTEGRITY (without Secure Boot):
 *   There is no cryptographic verification in hardware. The application
 *   optionally compares the SHA-256 supplied by the client against the
 *   SHA-256 computed over the written bytes. This detects transport
 *   corruption, but does NOT provide authenticity. For real authenticity,
 *   enable Secure Boot V2 (requires eFuse burning - out of scope here).
 * ========================================================================== */

#ifndef OTA_H
#define OTA_H

/* Native dependencies */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_ota_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Public constants
 * -------------------------------------------------------------------------- */

/* Maximum size of a result message (including '\0'). */
#define OTA_RESULT_MSG_MAX      128

/* Size of a SHA-256 in hexadecimal (without '\0'). */
#define OTA_SHA256_HEX_LEN      64

/* Default HTTPS port for the local OTA server. */
#define OTA_DEFAULT_LOCAL_PORT  8443

/* -----------------------------------------------------------------------------
 * OTA subsystem states
 * -------------------------------------------------------------------------- */

typedef enum {
    OTA_STATE_IDLE = 0,      /* Nothing in progress.                         */
    OTA_STATE_DOWNLOADING,   /* Receiving bytes (via client or server).      */
    OTA_STATE_VERIFYING,     /* Verifying SHA-256 / integrity.               */
    OTA_STATE_APPLYING,      /* esp_ota_set_boot_partition in progress.      */
    OTA_STATE_SUCCESS,       /* OTA finished - reboot imminent.              */
    OTA_STATE_ERROR,         /* Failure - see the message in the callback.   */
} ota_state_t;

/* -----------------------------------------------------------------------------
 * Progress reported to the caller
 * -------------------------------------------------------------------------- */

typedef struct {
    size_t  bytes_received;
    size_t  bytes_total;     /* 0 when unknown (e.g., chunked). */
    uint8_t percent;         /* 0..100; 0 when total is unknown. */
} ota_progress_t;

/* -----------------------------------------------------------------------------
 * Callbacks
 * -------------------------------------------------------------------------- */

/* Called periodically during the download (do not block in this callback). */
typedef void (*ota_progress_cb_t)(const ota_progress_t *progress);

/* Called ONCE at the end of the process.
 *   result  : ESP_OK on success, error code on failure.
 *   message : descriptive string (always valid, always NUL-terminated).
 */
typedef void (*ota_result_cb_t)(esp_err_t result, const char *message);

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the OTA subsystem.
 *
 * Must be called once, at the start of app_main().
 * Only reads the bootloader state (does not write anything).
 *
 * @return ESP_OK on success.
 */
esp_err_t ota_init(void);

/* -----------------------------------------------------------------------------
 * Boot confirmation (for rollback)
 * -------------------------------------------------------------------------- */

/**
 * @brief Returns true if the current firmware booted from an OTA partition
 *        and has NOT yet been confirmed as valid.
 *
 * In that state, the bootloader is waiting for a call to
 * ota_mark_app_valid(). If the firmware crashes before that, it rolls back
 * on the next boot.
 */
bool ota_is_pending_verify(void);

/**
 * @brief Confirms the current firmware as valid (cancels the rollback).
 *
 * Should be called AFTER the application self-test passes:
 * camera initialized, Wi-Fi connected, MQTT connected, etc.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if there was no pending
 *         confirmation.
 */
esp_err_t ota_mark_app_valid(void);

/**
 * @brief Marks the current firmware as invalid and reboots immediately.
 *
 * Useful when the self-test fails and you want to force a rollback now,
 * instead of waiting for the bootloader to give up on its own.
 *
 * This function does NOT return on success (calls esp_restart()).
 *
 * @return Error code if the reboot does not happen.
 */
esp_err_t ota_mark_app_invalid_and_reboot(void);

/* -----------------------------------------------------------------------------
 * Remote OTA (HTTPS client) - "pull" model
 * -------------------------------------------------------------------------- */

/**
 * @brief Starts an OTA update via HTTPS on an internal task.
 *
 * Returns immediately. Progress and result are delivered by the supplied
 * callbacks.
 *
 * @param url                 Firmware URL (e.g., "https://host/fw.bin").
 * @param expected_sha256_hex Expected SHA-256 hex (64 chars) of the
 *                            downloaded file. If NULL, the extra check is
 *                            skipped (esp_ota_end() still validates the
 *                            image structure).
 * @param progress_cb         Progress callback (may be NULL).
 * @param result_cb           Result callback (may be NULL, but strongly
 *                            recommended).
 *
 * @return ESP_OK if the task was created.
 *         ESP_ERR_INVALID_STATE if an OTA is already in progress.
 *         ESP_ERR_INVALID_ARG if the URL or SHA is invalid.
 */
esp_err_t ota_https_update_start(const char *url,
                                 const char *expected_sha256_hex,
                                 ota_progress_cb_t progress_cb,
                                 ota_result_cb_t result_cb);

/* -----------------------------------------------------------------------------
 * Local OTA (HTTPS server) - "push" model
 * -------------------------------------------------------------------------- */

/**
 * @brief Starts the local HTTPS server that receives firmware via
 *        POST /update.
 *
 * The server certificate is embedded in the firmware (self-signed,
 * generated at build time). Clients must use -k (curl) or equivalent, or
 * trust the certificate manually.
 *
 * Server flow:
 *   1. Client does POST /update with the binary in the body.
 *   2. Server writes bytes to the inactive OTA partition.
 *   3. On completion, calls esp_ota_end() + esp_ota_set_boot_partition().
 *   4. Responds HTTP 200 and reboots in ~2 s.
 *
 * @param port TCP port (use OTA_DEFAULT_LOCAL_PORT for 8443).
 *
 * @return ESP_OK if the server came up.
 *         ESP_ERR_INVALID_STATE if already running.
 */
esp_err_t ota_local_server_start(uint16_t port);

/**
 * @brief Stops the local HTTPS server (if running).
 *
 * Cannot be called while an upload is in progress - waits for the current
 * connection to finish or timeout.
 */
esp_err_t ota_local_server_stop(void);

/**
 * @brief Returns true if the local HTTPS server is active.
 */
bool ota_local_server_is_running(void);

/* -----------------------------------------------------------------------------
 * State and diagnostic queries
 * -------------------------------------------------------------------------- */

/**
 * @brief Returns the current OTA subsystem state.
 */
ota_state_t ota_get_state(void);

/**
 * @brief Retrieves info about the partition currently running.
 *
 * @param part_out  Receives the pointer to the partition struct (do not free).
 *
 * @return ESP_OK on success.
 */
esp_err_t ota_get_running_partition_info(const esp_partition_t **part_out);

/**
 * @brief Retrieves info about the partition that will be targeted by the
 *        next OTA.
 *
 * @param part_out  Receives the pointer to the partition struct (do not free).
 *
 * @return ESP_OK on success.
 */
esp_err_t ota_get_next_update_partition_info(const esp_partition_t **part_out);

/* Simple "OTA in progress" flag. true = capture/send paused.
 * Written by the OTA module (server and client), read by any task.
 * Volatile because it is accessed from multiple cores without
 * synchronization (bool is atomic on Xtensa - 1-byte reads/writes are
 * indivisible). */
extern volatile bool g_ota_busy;

#ifdef __cplusplus
}
#endif

#endif /* OTA_H */