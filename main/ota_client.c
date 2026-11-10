/* =============================================================================
 * main/ota_client.c - HTTPS client for OTA ("pull" model)
 * =============================================================================
 *
 * This file implements firmware download over HTTPS using
 * esp_http_client + esp_ota_write directly.
 *
 * Dependencies in main/CMakeLists.txt (REQUIRES):
 *     esp_http_client, esp_crt_bundle, mbedtls, esp_timer, freertos
 *
 * Flow:
 *   1. Configures esp_http_client with CRT bundle (validates TLS chain)
 *   2. Opens GET, reads headers, checks for HTTP 200
 *   3. For each 4 KB chunk:
 *        - writes via esp_ota_write() to the inactive OTA partition
 *        - updates SHA-256 in streaming mode
 *        - calls progress_cb (throttled to every 500 ms)
 *   4. Confirms the download finished (is_complete_data_received)
 *   5. Compares computed SHA-256 against the expected one (if provided)
 *   6. Finishes (esp_ota_end) and marks the new partition as bootable
 * ========================================================================== */

/* Native dependencies */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* Project dependencies */
#include "certs.h"
#include "led_status.h"
#include "ota_internal.h"

/* -----------------------------------------------------------------------------
 * Constants
 * -------------------------------------------------------------------------- */

/*
 * Download task stack. 8 KB is generous: ~2 KB for HTTP client internal
 * context (allocated on the heap, not the stack, but there are pointers),
 * ~1 KB for mbedtls state (on the stack), and the rest for local variables.
 */
#define OTA_CLIENT_TASK_STACK           (8 * 1024)

/*
 * Same priority as the Wi-Fi/MQTT task (5), so the download does not
 * starve while the broker is active. Higher than camera (4) and actuators
 * (2), because OTA is a rare, short-lived operation.
 */
#define OTA_CLIENT_TASK_PRIO            5

/*
 * HTTP read buffer. 4 KB = typical flash page size; writing at that size
 * produces the minimum number of erase/write operations.
 */
#define OTA_CLIENT_BUF_SIZE             4096

/* Total HTTP connection timeout (including TLS handshake and headers). */
#define OTA_CLIENT_HTTP_TIMEOUT_MS      (30 * 1000)

/*
 * Minimum interval between progress callbacks. 500 ms avoids flooding the
 * consumer (e.g., an app showing a progress bar) with hundreds of events
 * per second.
 */
#define OTA_CLIENT_PROGRESS_INTERVAL_MS 500

/* Maximum number of attempts (first + 1 retry). */
#define OTA_CLIENT_MAX_ATTEMPTS         2

/* Delay between attempts, allowing the Wi-Fi AP to recover if it drops. */
#define OTA_CLIENT_RETRY_DELAY_MS       2000

/* Centralized log tag for module logs. */
static const char *TAG = "OTA_CLIENT";

#define OTA_CLIENT_URL_MAX      512

#define OTA_CLIENT_SHA256_MAX   (OTA_SHA256_HEX_LEN + 1)

/* -----------------------------------------------------------------------------
 * Internal task context
 * -------------------------------------------------------------------------- */

/* Passed as the argument to the task. The task OWNS all pointers. */
typedef struct {
    char              url[OTA_CLIENT_URL_MAX];
    char              sha256[OTA_CLIENT_SHA256_MAX];  /* "" = no verification */
    ota_progress_cb_t progress_cb;
    ota_result_cb_t   result_cb;
} ota_client_ctx_t;

/* Static context. Protected by s_ctx_lock, because _start can be called
 * from any task (main, a control task, etc.). */
static ota_client_ctx_t s_ctx;
static bool             s_ctx_in_use = false;
static portMUX_TYPE     s_ctx_lock   = portMUX_INITIALIZER_UNLOCKED;

/* Download buffer. Static because only one OTA runs at a time (the state
 * is serialized by ota_set_state and the static context itself). */
static uint8_t s_download_buf[OTA_CLIENT_BUF_SIZE];


/* =============================================================================
 * ota_client_perform_download() - a single complete attempt
 * ========================================================================== */

static esp_err_t ota_client_perform_download(const ota_client_ctx_t *ctx,
                                              char *out_message,
                                              size_t msg_size)
{
    /* Preconditions checked by the caller; here just sanity. */
    if(ctx == NULL || ctx->url[0] == '\0' || out_message == NULL || msg_size == 0)
        return ESP_ERR_INVALID_ARG;

    esp_err_t err              = ESP_OK;
    esp_http_client_handle_t http = NULL;
    esp_ota_handle_t         ota  = 0;
    uint8_t                 *buf  = s_download_buf;
    psa_hash_operation_t     sha_ctx = psa_hash_operation_init();
    bool                     sha_initialized = false;

    size_t   total_written    = 0;
    int64_t  content_length   = -1;
    int64_t  last_progress_us = 0;

    char sha_final_hex[OTA_SHA256_HEX_LEN + 1];
    memset(sha_final_hex, 0, sizeof(sha_final_hex));

    /* Write a final message and branch to cleanup. Local macro to avoid
     * repetition on every error path. */
#define OTA_FAIL(err_code, fmt, ...)                                           \
    do {                                                                       \
        err = (err_code);                                                      \
        snprintf(out_message, msg_size, fmt, ##__VA_ARGS__);                   \
        ESP_LOGE(TAG, "%s", out_message);                                      \
        goto cleanup;                                                          \
    } while (0)

    /* -------------------------------------------------------------------------
     * 1) HTTP client configuration
     * ---------------------------------------------------------------------- */

    esp_http_client_config_t cfg = {
        .url               = ctx->url,
        .method            = HTTP_METHOD_GET,
#if CONFIG_LOCKMAXXING_OTA_PULL_USE_LOCAL_CERT
        /* Dev/test mode: verify against the server's own cert (certs.h)
         * instead of a public CA. This is not "skip" - it is "pin" to the
         * local cert. Works with self-signed and prevents MITM (an attacker
         * would need the private key from certs.h). */
        .crt_bundle_attach            = NULL,
        .cert_pem                     = SERVER_CERT_PEM,
        .common_name                 = "esp32-camera.local",
        .skip_cert_common_name_check  = false,
#else
        /* Production: verify against a public root CA (Let's Encrypt, etc.). */
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
        .timeout_ms        = OTA_CLIENT_HTTP_TIMEOUT_MS,
        .buffer_size       = OTA_CLIENT_BUF_SIZE,
        .buffer_size_tx    = 512,
        .keep_alive_enable = true,
        .disable_auto_redirect   = false,
        .max_redirection_count   = 5,
        .user_agent        = "esp32-camera-mqtt/1.0",
    };

    http = esp_http_client_init(&cfg);

    if(http == NULL)
        OTA_FAIL(ESP_FAIL, "esp_http_client_init() failed");

    /* -------------------------------------------------------------------------
     * 2) Open connection (TLS handshake + send request)
     * ---------------------------------------------------------------------- */

    err = esp_http_client_open(http, 0 /* request content length: 0 */);

    if(err != ESP_OK)
        OTA_FAIL(err, "Failed to open HTTPS connection: %s", esp_err_to_name(err));

    /* -------------------------------------------------------------------------
     * 3) Read response headers and validate status
     * ---------------------------------------------------------------------- */

    /*
     * fetch_headers returns the Content-Length, or -1 if chunked/unknown.
     * The status is obtained separately via get_status_code.
     */
    content_length = esp_http_client_fetch_headers(http);

    if(content_length < 0)
    {
        ESP_LOGW(TAG, "Content-Length unknown (chunked?) - "
                      "progress reported in bytes, without percentage");
    }
    else
    {
        ESP_LOGI(TAG, "Content-Length: %" PRId64 " bytes", content_length);
    }

    int status = esp_http_client_get_status_code(http);

    if(status != 200)
    {
        OTA_FAIL(ESP_ERR_INVALID_RESPONSE,
                 "HTTP status %d (expected 200)", status);
    }

    /* -------------------------------------------------------------------------
     * 4) Identify target partition and validate size early
     * ---------------------------------------------------------------------- */

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);

    if(update_part == NULL)
        OTA_FAIL(ESP_ERR_NOT_FOUND, "No OTA partition available");

    ESP_LOGI(TAG, "Writing to '%s' (offset=0x%08lx, size=%lu)",
             update_part->label,
             (unsigned long)update_part->address,
             (unsigned long)update_part->size);

    if(content_length > 0 && (size_t)content_length > update_part->size)
    {
        OTA_FAIL(ESP_ERR_INVALID_SIZE,
                 "Image (%" PRId64 " B) larger than partition (%lu B)",
                 content_length, (unsigned long)update_part->size);
    }

    /* -------------------------------------------------------------------------
     * 5) Start writing to the partition
     * ---------------------------------------------------------------------- */

    /*
     * If we know the size, pass it as a hint so the IDF pre-erases only
     * the required sectors. Otherwise OTA_SIZE_UNKNOWN erases on demand.
     */
    size_t hint_size = (content_length > 0) ? (size_t)content_length : OTA_SIZE_UNKNOWN;

    err = esp_ota_begin(update_part, hint_size, &ota);

    if(err != ESP_OK)
        OTA_FAIL(err, "esp_ota_begin() failed: %s", esp_err_to_name(err));

    /* -------------------------------------------------------------------------
     * 6) Initialize SHA-256
     * ---------------------------------------------------------------------- */

    err = ota_sha256_stream_init(&sha_ctx);

    if(err != ESP_OK)
    {
        /* ota_sha256_stream_init already aborts the PSA context on failure;
         * no need to clean up here. sha_initialized remains false. */
        OTA_FAIL(err, "Failed to initialize SHA-256");
    }

    sha_initialized = true;

    /* -------------------------------------------------------------------------
     * 7) Read/write/hash loop
     * ---------------------------------------------------------------------- */

    last_progress_us = esp_timer_get_time();
    ESP_LOGI(TAG, "Starting download from %s", ctx->url);

    while(true)
    {
        int n = esp_http_client_read(http, (char *)buf, OTA_CLIENT_BUF_SIZE);

        if(n < 0)
            OTA_FAIL(ESP_FAIL, "esp_http_client_read() failed (n=%d)", n);

        if(n == 0)
        {
            /* 0 means "end of data" IF transmission is complete. */
            if(esp_http_client_is_complete_data_received(http))
                break;

            OTA_FAIL(ESP_ERR_INVALID_SIZE,
                     "Connection closed before the end (received %zu B)",
                     total_written);
        }

        err = esp_ota_write(ota, buf, (size_t)n);

        if(err != ESP_OK)
            OTA_FAIL(err, "esp_ota_write() failed: %s", esp_err_to_name(err));

        err = ota_sha256_stream_update(&sha_ctx, buf, (size_t)n);

        if(err != ESP_OK)
            OTA_FAIL(err, "SHA-256 update failed");

        total_written += (size_t)n;

        /* Early overflow check against partition (chunked). */
        if(total_written > update_part->size)
        {
            OTA_FAIL(ESP_ERR_INVALID_SIZE,
                     "Download (%zu B) exceeded partition (%lu B)",
                     total_written, (unsigned long)update_part->size);
        }

        /* Progress callback with throttle (avoids spam). */
        int64_t now_us = esp_timer_get_time();

        if((now_us - last_progress_us) >= (OTA_CLIENT_PROGRESS_INTERVAL_MS * 1000LL))
        {
            if(ctx->progress_cb != NULL)
            {
                ota_progress_t p;
                ota_fill_progress(&p, total_written,
                                  content_length > 0 ? (size_t)content_length : 0);
                ctx->progress_cb(&p);
            }

            last_progress_us = now_us;
        }
    }

    ESP_LOGI(TAG, "Download complete: %zu bytes", total_written);

    /* -------------------------------------------------------------------------
     * 8) Final 100% progress
     * ---------------------------------------------------------------------- */

    if(ctx->progress_cb != NULL)
    {
        ota_progress_t p;
        ota_fill_progress(&p, total_written, total_written);
        ctx->progress_cb(&p);
    }

    /* -------------------------------------------------------------------------
     * 9) Finalize SHA-256 (PSA frees the operation internally)
     * ---------------------------------------------------------------------- */

    err = ota_sha256_stream_finish(&sha_ctx, sha_final_hex);
    sha_initialized = false;   /* finish() aborts the operation, success or failure */

    if(err != ESP_OK)
        OTA_FAIL(err, "Failed to finalize SHA-256");

    ESP_LOGI(TAG, "Computed SHA-256: %s", sha_final_hex);

    /* -------------------------------------------------------------------------
     * 10) Integrity verification
     * ---------------------------------------------------------------------- */

    if(ctx->sha256[0] != '\0')
    {
        if(!ota_sha256_hex_equals(sha_final_hex, ctx->sha256))
        {
            OTA_FAIL(ESP_ERR_INVALID_CRC,
                     "SHA-256 mismatch: expected %s",
                     ctx->sha256);
        }

        ESP_LOGI(TAG, "SHA-256 matches the expected one");
    }
    else
    {
        ESP_LOGW(TAG, "SHA-256 NOT verified (no expected value provided)");
        ESP_LOGW(TAG, "Storing as reference: %s", sha_final_hex);
    }

    /* -------------------------------------------------------------------------
     * 11) Validate image structure and finish writing
     * ---------------------------------------------------------------------- */

    err = esp_ota_end(ota);
    ota = 0;   /* end() releases the handle even on failure; do not abort after */

    if(err != ESP_OK)
    {
        OTA_FAIL(err,
                 "esp_ota_end() rejected the image: %s "
                 "(verify the file is an ESP-IDF .bin)",
                 esp_err_to_name(err));
    }

    /* -------------------------------------------------------------------------
     * 12) Mark the new partition as the next boot target
     * ---------------------------------------------------------------------- */

    err = esp_ota_set_boot_partition(update_part);

    if(err != ESP_OK)
        OTA_FAIL(err, "esp_ota_set_boot_partition() failed: %s",
                 esp_err_to_name(err));

    snprintf(out_message, msg_size,
             "OTA applied: %zu B into '%s'",
             total_written, update_part->label);
    ESP_LOGI(TAG, "%s - reboot to boot the new firmware", out_message);

cleanup:
    /* Release the SHA-256 context if it was initialized but not finished. */
    if(sha_initialized)
        (void)psa_hash_abort(&sha_ctx);

    if(ota != 0)
    {
        /* We arrived here without going through esp_ota_end - abort and
         * discard. */
        esp_ota_abort(ota);
    }

    if(http != NULL)
    {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
    }

    return err;

#undef OTA_FAIL
}


/* =============================================================================
 * ota_client_task() and ota_https_update_start()
 * ========================================================================== */

static void ota_client_task(void *arg)
{
    ota_client_ctx_t *ctx = (ota_client_ctx_t *)arg;
    /* ctx points to the module-static s_ctx; the start function only
     * releases it by clearing s_ctx_in_use below. */

    char message[OTA_RESULT_MSG_MAX];
    memset(message, 0, sizeof(message));

    esp_err_t final_err = ESP_FAIL;
    int attempt = 0;

    ota_set_state(OTA_STATE_DOWNLOADING);

    while(attempt < OTA_CLIENT_MAX_ATTEMPTS)
    {
        attempt++;
        ESP_LOGI(TAG, "Attempt %d/%d", attempt, OTA_CLIENT_MAX_ATTEMPTS);

        final_err = ota_client_perform_download(ctx, message, sizeof(message));

        if(final_err == ESP_OK)
            break;

        ESP_LOGW(TAG, "Attempt %d failed: %s",
                 attempt, esp_err_to_name(final_err));

        /*
         * Integrity errors do NOT benefit from a retry - the file on the
         * server is corrupted, downloading it again would yield the same
         * hash.
         */
        if(final_err == ESP_ERR_INVALID_CRC)
        {
            ESP_LOGE(TAG, "SHA-256 mismatch: retrying is pointless");
            break;
        }

        if(attempt < OTA_CLIENT_MAX_ATTEMPTS)
        {
            ESP_LOGI(TAG, "Waiting %d ms before retrying",
                     OTA_CLIENT_RETRY_DELAY_MS);
            vTaskDelay(pdMS_TO_TICKS(OTA_CLIENT_RETRY_DELAY_MS));
            /* Clear the message so the next try does not inherit old text. */
            memset(message, 0, sizeof(message));
        }
    }

    if(final_err == ESP_OK)
    {
        ota_set_state(OTA_STATE_SUCCESS);
    }
    else
    {
        ota_set_state(OTA_STATE_ERROR);

        if(message[0] == '\0')
        {
            /* Ensure a non-empty message even if something escaped. */
            snprintf(message, sizeof(message),
                     "OTA failed after %d attempts: %s",
                     attempt, esp_err_to_name(final_err));
        }
    }

    ESP_LOGI(TAG, "Final result: %s - %s",
             esp_err_to_name(final_err), message);

    /* Notify the caller. Callback runs on this task, at priority 5. */
    if(ctx->result_cb != NULL)
        ctx->result_cb(final_err, message);

    /* Release the static context "lock" to allow a new OTA. */
    portENTER_CRITICAL(&s_ctx_lock);
    s_ctx_in_use = false;
    portEXIT_CRITICAL(&s_ctx_lock);

    g_ota_busy = false;
    led_status_set_ota_active(false);

    /* The task deletes itself. Nothing else to do. */
    vTaskDelete(NULL);
}

/* -----------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

esp_err_t ota_https_update_start(const char *url,
                                 const char *expected_sha256_hex,
                                 ota_progress_cb_t progress_cb,
                                 ota_result_cb_t result_cb)
{
    if(url == NULL || url[0] == '\0')
        return ESP_ERR_INVALID_ARG;

    /* Validate hash format before accepting (avoids wasted work). */
    if(expected_sha256_hex != NULL)
    {
        size_t hexlen = strlen(expected_sha256_hex);

        if(hexlen != OTA_SHA256_HEX_LEN)
        {
            ESP_LOGE(TAG, "Expected SHA-256 has %zu chars (expected %d)",
                     hexlen, OTA_SHA256_HEX_LEN);
            return ESP_ERR_INVALID_ARG;
        }
    }

    /* Reject if an operation is already in progress. */
    ota_state_t current = ota_get_state();

    if(current != OTA_STATE_IDLE &&
       current != OTA_STATE_SUCCESS &&
       current != OTA_STATE_ERROR)
    {
        ESP_LOGW(TAG, "OTA already in progress (state=%d)", (int)current);
        return ESP_ERR_INVALID_STATE;
    }

    /* Reserve the static context. If already in use, reject. */
    portENTER_CRITICAL(&s_ctx_lock);

    if(s_ctx_in_use)
    {
        portEXIT_CRITICAL(&s_ctx_lock);
        ESP_LOGW(TAG, "Another OTA has already reserved the context");
        return ESP_ERR_INVALID_STATE;
    }

    s_ctx_in_use = true;
    portEXIT_CRITICAL(&s_ctx_lock);

    /* Copy the URL - fail if it does not fit in the buffer. */
    size_t url_len = strlen(url);

    if(url_len == 0 || url_len >= sizeof(s_ctx.url))
    {
        ESP_LOGE(TAG, "URL too long (%zu chars, max %zu)",
                 url_len, sizeof(s_ctx.url) - 1);
        portENTER_CRITICAL(&s_ctx_lock);
        s_ctx_in_use = false;
        portEXIT_CRITICAL(&s_ctx_lock);
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(s_ctx.url, url, url_len + 1);

    /* Copy the expected SHA, or mark "no verification". */
    if(expected_sha256_hex != NULL)
    {
        size_t hexlen = strlen(expected_sha256_hex);

        if(hexlen != OTA_SHA256_HEX_LEN)
        {
            ESP_LOGE(TAG, "Expected SHA-256 has %zu chars (expected %d)",
                     hexlen, OTA_SHA256_HEX_LEN);
            portENTER_CRITICAL(&s_ctx_lock);
            s_ctx_in_use = false;
            portEXIT_CRITICAL(&s_ctx_lock);
            return ESP_ERR_INVALID_ARG;
        }

        memcpy(s_ctx.sha256, expected_sha256_hex, hexlen + 1);
    }
    else
    {
        s_ctx.sha256[0] = '\0';
    }

    s_ctx.progress_cb = progress_cb;
    s_ctx.result_cb   = result_cb;

    ota_set_state(OTA_STATE_DOWNLOADING);
    g_ota_busy = true;
    led_status_set_ota_active(true);

    /* Create the task. Stack in PSRAM? No - task stack must be internal
     * RAM. That is why OTA_CLIENT_TASK_STACK is 8 KB in internal RAM,
     * allocated by FreeRTOS itself. */
    BaseType_t ok = xTaskCreate(
        ota_client_task,
        "ota_client",
        OTA_CLIENT_TASK_STACK / sizeof(StackType_t),
        &s_ctx,
        OTA_CLIENT_TASK_PRIO,
        NULL);

    if(ok != pdPASS)
    {
        ESP_LOGE(TAG, "xTaskCreate() failed (out of memory?)");

        /* Roll back the reservation and the flags already set above, so
         * that future OTA attempts are not blocked forever. */
        portENTER_CRITICAL(&s_ctx_lock);
        s_ctx_in_use = false;
        portEXIT_CRITICAL(&s_ctx_lock);

        ota_set_state(OTA_STATE_ERROR);
        g_ota_busy = false;
        led_status_set_ota_active(false);

        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Download task started - URL=%s", url);
    return ESP_OK;
}