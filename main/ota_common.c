/* =============================================================================
 * main/ota_common.c - Shared core of the OTA subsystem
 * =============================================================================
 *
 * This file implements the "base" that the HTTPS client (pull) and the
 * local HTTPS server (push) share:
 *
 *   - Global mutex and OTA state
 *   - Lifecycle (init)
 *   - Boot confirmation and rollback
 *   - Partition queries
 *   - SHA-256 helpers
 *   - Progress computation
 * ========================================================================== */

/* Native dependencies */
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_log.h"
#include "esp_partition.h"

/* Project dependencies */
#include "ota_internal.h"

/* Centralized log tag for the entire OTA subsystem. */
static const char *TAG = "OTA_COMMON";

/* -----------------------------------------------------------------------------
 * Global subsystem variables
 * -------------------------------------------------------------------------- */

/*
 * Mutex created once in ota_init(). Never destroyed - the firmware lives
 * until reboot, and destroying the mutex would introduce an invalid state
 * if another module were still using it.
 */
SemaphoreHandle_t g_ota_mutex = NULL;

/*
 * Current subsystem state. Accessed ONLY via ota_set_state() and
 * ota_get_state(), both of which take g_ota_mutex. Never access this
 * directly from outside this file.
 */
static ota_state_t g_ota_state = OTA_STATE_IDLE;

volatile bool g_ota_busy = false;

/* -----------------------------------------------------------------------------
 * State (get/set with mutex)
 * -------------------------------------------------------------------------- */

void ota_set_state(ota_state_t state)
{
    if(g_ota_mutex != NULL)
    {
        if(xSemaphoreTake(g_ota_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
        {
            /*
             * Do not block indefinitely: if the mutex has been held for more
             * than 1 s, something is very wrong. Log and continue - a
             * diverging state is better than a task stuck forever.
             */
            ESP_LOGW(TAG, "Timeout acquiring mutex (set_state=%d)", (int)state);
            return;
        }
    }
    else
    {
        ESP_LOGW(TAG, "Mutex not initialized - call ota_init() first");
    }

    g_ota_state = state;

    if(g_ota_mutex != NULL)
        xSemaphoreGive(g_ota_mutex);
}

ota_state_t ota_get_state(void)
{
    ota_state_t snapshot;

    if(g_ota_mutex != NULL)
    {
        if(xSemaphoreTake(g_ota_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
            return g_ota_state;   /* best-effort on timeout */
    }

    snapshot = g_ota_state;

    if(g_ota_mutex != NULL)
        xSemaphoreGive(g_ota_mutex);

    return snapshot;
}

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

esp_err_t ota_init(void)
{
    /* Create the mutex only once. Subsequent calls are idempotent. */
    if(g_ota_mutex == NULL)
    {
        g_ota_mutex = xSemaphoreCreateMutex();

        if(g_ota_mutex == NULL)
        {
            ESP_LOGE(TAG, "Failed to create OTA mutex");
            return ESP_ERR_NO_MEM;
        }

        ESP_LOGI(TAG, "OTA mutex created");
    }

    ota_set_state(OTA_STATE_IDLE);

    /* Partition log - useful to confirm the partition table is correct. */
    const esp_partition_t *running = esp_ota_get_running_partition();

    if(running != NULL)
    {
        ESP_LOGI(TAG, "Running from partition '%s' (offset=0x%08lx, size=0x%lx, "
                      "subtype=0x%02x)",
                 running->label,
                 (unsigned long)running->address,
                 (unsigned long)running->size,
                 (unsigned int)running->subtype);
    }
    else
    {
        ESP_LOGE(TAG, "esp_ota_get_running_partition() returned NULL");
    }

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    if(next != NULL)
    {
        ESP_LOGI(TAG, "Next OTA target: '%s' (offset=0x%08lx)",
                 next->label, (unsigned long)next->address);
    }
    else
    {
        ESP_LOGW(TAG, "No OTA partition available for update");
    }

    /* Pending rollback state, if any. */
    if(ota_is_pending_verify())
    {
        ESP_LOGW(TAG, "Current firmware is PENDING_VERIFY - awaiting confirmation");
        ESP_LOGW(TAG, "Call ota_mark_app_valid() after the self-test passes");
    }
    else
    {
        ESP_LOGI(TAG, "Current firmware confirmed (no pending rollback)");
    }

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Rollback / confirmation
 * -------------------------------------------------------------------------- */

bool ota_is_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();

    if(running == NULL)
        return false;

    esp_ota_img_states_t state;
    esp_err_t err = esp_ota_get_state_partition(running, &state);

    if(err != ESP_OK)
    {
        /*
         * ESP_ERR_NOT_SUPPORTED means "not an OTA partition" (e.g., factory).
         * Any other error also does not indicate a pending state.
         */
        return false;
    }

    return (state == ESP_OTA_IMG_PENDING_VERIFY);
}

esp_err_t ota_mark_app_valid(void)
{
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();

    if(err == ESP_OK)
        ESP_LOGI(TAG, "Firmware confirmed as valid - rollback cancelled");
    else
        ESP_LOGE(TAG, "Failed to confirm firmware: %s", esp_err_to_name(err));

    return err;
}

esp_err_t ota_mark_app_invalid_and_reboot(void)
{
    ESP_LOGW(TAG, "Marking current firmware as INVALID and rebooting...");
    ESP_LOGW(TAG, "The bootloader will roll back to the previous partition");

    /*
     * On success, this IDF function calls esp_restart() and does NOT
     * return. The code below is reached only on failure.
     */
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();

    ESP_LOGE(TAG, "Failed to trigger rollback: %s", esp_err_to_name(err));
    return err;
}

/* -----------------------------------------------------------------------------
 * Partition queries
 * -------------------------------------------------------------------------- */

esp_err_t ota_get_running_partition_info(const esp_partition_t **part_out)
{
    if(part_out == NULL)
        return ESP_ERR_INVALID_ARG;

    const esp_partition_t *p = esp_ota_get_running_partition();

    if(p == NULL)
        return ESP_ERR_NOT_FOUND;

    *part_out = p;
    return ESP_OK;
}

esp_err_t ota_get_next_update_partition_info(const esp_partition_t **part_out)
{
    if(part_out == NULL)
        return ESP_ERR_INVALID_ARG;

    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);

    if(p == NULL)
        return ESP_ERR_NOT_FOUND;

    *part_out = p;
    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Progress
 * -------------------------------------------------------------------------- */

void ota_fill_progress(ota_progress_t *p, size_t received, size_t total)
{
    if(p == NULL)
        return;

    p->bytes_received = received;
    p->bytes_total    = total;

    if(total > 0 && received <= total)
    {
        /* uint64_t avoids overflow on images > 42 MB (unlikely, but safe). */
        p->percent = (uint8_t)(((uint64_t)received * 100ULL) / (uint64_t)total);
    }
    else
    {
        p->percent = 0;
    }
}

/* -----------------------------------------------------------------------------
 * SHA-256 helpers
 * -------------------------------------------------------------------------- */

/* Lowercase hex table, avoiding sprintf(). */
static const char k_hexchars[] = "0123456789abcdef";

esp_err_t ota_sha256_hex(const uint8_t *data, size_t len,
                         char out_hex[OTA_SHA256_HEX_LEN + 1])
{
    if(out_hex == NULL)
        return ESP_ERR_INVALID_ARG;

    if(data == NULL && len > 0)
        return ESP_ERR_INVALID_ARG;

    uint8_t digest[32];
    size_t  digest_len = 0;

    psa_status_t ret = psa_hash_compute(
        PSA_ALG_SHA_256,
        data,
        len,
        digest,
        sizeof(digest),
        &digest_len
    );

    if(ret != PSA_SUCCESS || digest_len != sizeof(digest))
    {
        ESP_LOGE(TAG, "psa_hash_compute() failed: %d", (int)ret);
        return ESP_FAIL;
    }

    for(int i = 0; i < 32; i++)
    {
        out_hex[i * 2]     = k_hexchars[(digest[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = k_hexchars[digest[i] & 0x0F];
    }

    out_hex[OTA_SHA256_HEX_LEN] = '\0';

    return ESP_OK;
}

esp_err_t ota_sha256_stream_init(psa_hash_operation_t *ctx)
{
    if(ctx == NULL)
        return ESP_ERR_INVALID_ARG;

    *ctx = psa_hash_operation_init();

    psa_status_t ret = psa_hash_setup(ctx, PSA_ALG_SHA_256);

    if(ret != PSA_SUCCESS)
    {
        ESP_LOGE(TAG, "psa_hash_setup() failed: %d", (int)ret);
        (void)psa_hash_abort(ctx);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/* Compares two SHA-256 hex strings (case-insensitive).
 * Returns true if both are non-NULL, have exactly 64 chars, and are equal.
 * Does not use mbedtls/PSA - just character comparison. */
bool ota_sha256_hex_equals(const char *a, const char *b)
{
    if(a == NULL || b == NULL)
        return false;

    for(int i = 0; i < OTA_SHA256_HEX_LEN; i++)
    {
        char ca = a[i];
        char cb = b[i];

        if(ca == '\0' || cb == '\0')
            return false;

        /* Normalize hex to lowercase. */
        if(ca >= 'A' && ca <= 'F') ca = (char)(ca - 'A' + 'a');
        if(cb >= 'A' && cb <= 'F') cb = (char)(cb - 'A' + 'a');

        if(ca != cb)
            return false;
    }

    return (a[OTA_SHA256_HEX_LEN] == '\0' && b[OTA_SHA256_HEX_LEN] == '\0');
}

esp_err_t ota_sha256_stream_update(psa_hash_operation_t *ctx,
                                   const uint8_t *data,
                                   size_t len)
{
    if(ctx == NULL || (data == NULL && len != 0))
        return ESP_ERR_INVALID_ARG;

    psa_status_t ret = psa_hash_update(ctx, data, len);

    if(ret != PSA_SUCCESS)
    {
        ESP_LOGE(TAG, "psa_hash_update() failed: %d", (int)ret);
        (void)psa_hash_abort(ctx);
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t ota_sha256_stream_finish(psa_hash_operation_t *ctx,
                                   char hex_out[65])
{
    if(ctx == NULL || hex_out == NULL)
        return ESP_ERR_INVALID_ARG;

    uint8_t digest[32];
    size_t  digest_len = 0;

    psa_status_t ret = psa_hash_finish(
        ctx,
        digest,
        sizeof(digest),
        &digest_len
    );

    if(ret != PSA_SUCCESS || digest_len != sizeof(digest))
    {
        ESP_LOGE(TAG, "psa_hash_finish() failed: %d", (int)ret);
        (void)psa_hash_abort(ctx);
        return ESP_FAIL;
    }

    static const char hex[] = "0123456789abcdef";

    for(size_t i = 0; i < sizeof(digest); i++)
    {
        hex_out[i * 2]     = hex[digest[i] >> 4];
        hex_out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }

    hex_out[64] = '\0';
    return ESP_OK;
}