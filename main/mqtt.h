/* =============================================================================
 * main/mqtt.h - MQTT client (image publish + result subscribe)
 * =============================================================================
 *
 * This module wraps esp-mqtt. The rest of the firmware NEVER calls
 * esp_mqtt_client_* - only the functions below.
 *
 * Topics (defined in config.h):
 *   CONFIG_MQTT_TOPIC_REQUEST  -> JSON with capture metadata
 *   CONFIG_MQTT_TOPIC_IMAGE    -> binary: [id 4B][idx 2B][total 2B][jpeg]
 *   CONFIG_MQTT_TOPIC_RESULT   -> server JSON: {"id":N,"resultado":"..."}
 *
 * RESULT PROTOCOL (JSON expected on the RESULT topic):
 *   {"id": 12345, "resultado": "aprovado"}
 *   {"id": 12345, "resultado": "reprovado"}
 *
 *   - "id" may be a number or a string (both accepted for robustness)
 *   - "resultado" accepts only "aprovado" / "reprovado" (case-insensitive)
 *   - Invalid messages are dropped with a warning log; the callback is NOT
 *     invoked.
 *
 * THREADING - IMPORTANT:
 *   The result callback runs on the ESP-MQTT INTERNAL TASK.
 *   It must NOT block. Only enqueue (xQueueSend) and return immediately.
 *   If you call something like actuators_apply_result() directly from the
 *   callback, MQTT reception will stall for several seconds.
 *
 *   Correct architecture:
 *     mqtt callback -> xQueueSend(actuator_cmd_queue, ...)
 *     actuator_task -> xQueueReceive(...) -> actuators_apply_result()
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef MQTT_H
#define MQTT_H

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
 * -------------------------------------------------------------------------- */

/* Connected to the broker (CONNACK received). */
#define MQTT_CONNECTED_BIT      BIT0

/* Disconnected (DISCONNECTED event received). */
#define MQTT_DISCONNECTED_BIT   BIT1

/* -----------------------------------------------------------------------------
 * Public types
 * -------------------------------------------------------------------------- */

/*
 * Result interpreted by the module. If the JSON is valid but the
 * "resultado" value is not one of these, the module drops the message and
 * does NOT invoke the callback.
 */
typedef enum {
    MQTT_RESULT_APPROVED = 0,   /* "aprovado" */
    MQTT_RESULT_REJECTED = 1,   /* "reprovado" */
} mqtt_result_t;

/*
 * Result callback.
 *
 * CALLED ON THE ESP-MQTT INTERNAL TASK. Do not block.
 *
 * @param image_id  Image ID (uint32) extracted from the "id" JSON field.
 * @param result    Typed result (APPROVED / REJECTED).
 */
typedef void (*mqtt_result_cb_t)(uint32_t image_id, mqtt_result_t result);

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the MQTT client, connects to the broker, and
 *        subscribes to the result topic.
 *
 * Does not block waiting for CONNACK - returns after the client is created.
 * To wait for the connection, use mqtt_wait_connected().
 *
 * Idempotent: calling it twice returns ESP_OK the second time.
 *
 * Requires Wi-Fi already initialized (call wifi_init() first). If you call
 * mqtt_init() before Wi-Fi is up, esp-mqtt will fail to resolve the broker
 * address.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_STATE if the NVS config has no valid broker URI
 *         (or app_config_load() failed).
 *         ESP_ERR_NO_MEM if a FreeRTOS object (event group / mutex) could
 *         not be created.
 *         ESP_FAIL if esp_mqtt_client_init() returned NULL (invalid URI).
 *         Any error from esp_mqtt_client_register_event() or
 *         esp_mqtt_client_start().
 */
esp_err_t mqtt_init(void);

/**
 * @brief Stops the MQTT client and releases resources.
 *
 * Normally not called. Useful in tests.
 */
esp_err_t mqtt_deinit(void);

/* -----------------------------------------------------------------------------
 * State and wait
 * -------------------------------------------------------------------------- */

/**
 * @brief Waits until MQTT is connected to the broker, or until the timeout.
 *
 * Blocks the calling task on the event group. If MQTT drops during the wait,
 * it keeps waiting until the timeout.
 *
 * @param timeout_ms  Maximum time in ms. 0 = non-blocking check.
 *                    portMAX_DELAY = wait forever.
 *
 * @return ESP_OK if connected before the timeout.
 *         ESP_ERR_TIMEOUT if the timeout expired.
 *         ESP_ERR_INVALID_STATE if mqtt_init() was not called.
 */
esp_err_t mqtt_wait_connected(uint32_t timeout_ms);

/**
 * @brief Returns true if MQTT is connected to the broker. Non-blocking.
 */
bool mqtt_is_connected(void);

/**
 * @brief Returns the MQTT event group. Valid after mqtt_init().
 *
 * Usage in tasks that depend on MQTT:
 *
 *   EventGroupHandle_t eg = mqtt_get_event_group();
 *   if(eg != NULL)
 *   {
 *       xEventGroupWaitBits(eg, MQTT_CONNECTED_BIT,
 *                           pdFALSE, pdTRUE, portMAX_DELAY);
 *   }
 */
EventGroupHandle_t mqtt_get_event_group(void);

/* -----------------------------------------------------------------------------
 * Result callback
 * -------------------------------------------------------------------------- */

/**
 * @brief Registers the callback that receives results from the server.
 *
 * The callback is invoked on the esp-mqtt internal task whenever a valid
 * message arrives on CONFIG_MQTT_TOPIC_RESULT.
 *
 * Replaces any previously registered callback. If NULL, no callback is
 * invoked (messages are still logged).
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_STATE if mqtt_init() was not called.
 */
esp_err_t mqtt_set_result_callback(mqtt_result_cb_t cb);

/* -----------------------------------------------------------------------------
 * Publishing
 * --------------------------------------------------------------------------
 *
 * WARNING: these functions MAY BLOCK if the esp-mqtt outgoing queue is full
 * (slow broker). This is intentional - it is backpressure. Call them from
 * tasks that can tolerate waiting (comm_task does).
 *
 * All return:
 *   ESP_OK                 message queued successfully
 *   ESP_ERR_INVALID_STATE  MQTT is not connected
 *   ESP_ERR_INVALID_ARG    invalid parameter
 *   ESP_FAIL               driver error (e.g., no message ID available)
 * -------------------------------------------------------------------------- */

/**
 * @brief Publishes JSON metadata on the REQUEST topic.
 *
 * Generated payload:
 *   {"id": <image_id>, "size": <total_size>, "chunks": <total_chunks>,
 *    "hmac": "<64 hex>"}
 *
 * The "hmac" field is omitted if hmac_hex == NULL or empty.
 *
 * @param hmac_hex  HMAC-SHA256 hex signature (64 chars + '\0'),
 *                  or NULL/"" to omit.
 */
esp_err_t mqtt_publish_request(uint32_t image_id,
                               uint32_t total_size,
                               uint16_t total_chunks,
                               const char *hmac_hex);

/**
 * @brief Publishes one image chunk on the IMAGE topic.
 *
 * Binary format (big-endian):
 *   [0..3]  image_id      uint32
 *   [4..5]  chunk_index   uint16
 *   [6..7]  total_chunks  uint16
 *   [8..N]  payload       JPEG bytes
 *
 * Total size: CONFIG_MQTT_CHUNK_HEADER_SIZE (8) + len.
 *
 * The `data` buffer is COPIED internally; the caller may free it immediately
 * after the call returns (whether ESP_OK or an error).
 *
 * @param image_id       Image ID (must match the one sent in the request).
 * @param chunk_index    0-based chunk index.
 * @param total_chunks   Total number of chunks.
 * @param data           JPEG bytes (non-NULL).
 * @param len            Size of `data` (0 < len <= CONFIG_MQTT_CHUNK_SIZE).
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if len=0, len>CONFIG_MQTT_CHUNK_SIZE,
 *         data=NULL, or chunk_index >= total_chunks.
 */
esp_err_t mqtt_publish_chunk(uint32_t image_id,
                             uint16_t chunk_index,
                             uint16_t total_chunks,
                             const uint8_t *data,
                             size_t len);

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

/**
 * @brief Counters since boot. Useful in logs.
 *
 * @param published_out       Messages published successfully (chunks + requests).
 *                            Note: the MQTT_EVENT_PUBLISHED event only fires
 *                            for QoS >= 1, so this counter stays at 0 when
 *                            CONFIG_MQTT_QOS is 0.
 * @param received_out        Valid result messages received.
 * @param dropped_out         Result messages DISCARDED by validation
 *                            (invalid JSON, missing field, unknown value).
 *
 * All may be NULL.
 */
void mqtt_get_stats(uint32_t *published_out,
                    uint32_t *received_out,
                    uint32_t *dropped_out);

#ifdef __cplusplus
}
#endif

#endif /* MQTT_H */