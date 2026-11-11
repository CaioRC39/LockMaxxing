/* =============================================================================
 * main/mqtt.c - MQTT client (image publish + result subscribe)
 * =============================================================================
 *
 * Wraps esp-mqtt. The rest of the firmware NEVER calls esp_mqtt_client_*.
 *
 * Topics (config.h):
 *   CONFIG_MQTT_TOPIC_REQUEST  -> JSON {"id":N,"size":S,"chunks":C}
 *   CONFIG_MQTT_TOPIC_IMAGE    -> binary: [id 4B][idx 2B][total 2B][jpeg]
 *   CONFIG_MQTT_TOPIC_RESULT   -> server JSON
 *
 * Compatible with ESP-IDF 6.1.0 (esp-mqtt 5.0+ nested API).
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>       /* strcasecmp (POSIX, provided by newlib) */

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "mqtt_client.h"

/* Third-party dependencies */
#include "cJSON.h"

/* Project dependencies */
#include "app_config.h"
#include "config.h"
#include "mqtt.h"
#include "mqtt_certs.h"

static const char *TAG = CONFIG_LOG_TAG_MQTT;

/* -----------------------------------------------------------------------------
 * Internal state
 * -------------------------------------------------------------------------- */

static bool                     s_initialized = false;
static esp_mqtt_client_handle_t s_client      = NULL;
static EventGroupHandle_t       s_event_group = NULL;
static mqtt_result_cb_t         s_result_cb   = NULL;

/* Counters guarded by a spinlock (the esp-mqtt handler and firmware tasks
 * may query them concurrently). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* Static buffer for the MQTT chunk. Safe because mqtt_publish_chunk() is
 * only called sequentially by comm_task - never concurrently. Not
 * thread-safe; if there is ever more than one publisher, protect it with
 * a mutex. (A mutex is used below to serialize access anyway.) */
static uint8_t s_chunk_buf[CONFIG_MQTT_CHUNK_HEADER_SIZE + CONFIG_MQTT_CHUNK_SIZE];

static uint32_t s_published = 0;
static uint32_t s_received  = 0;
static uint32_t s_dropped   = 0;

/* Buffer for the mutex (avoids the FreeRTOS internal malloc). */
static StaticSemaphore_t s_chunk_mutex_buf;
static SemaphoreHandle_t s_chunk_mutex = NULL;

/* -----------------------------------------------------------------------------
 * Helpers - big-endian packing (binary protocol)
 * -------------------------------------------------------------------------- */

static inline void put_u32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >>  8) & 0xFF);
    p[3] = (uint8_t)( v        & 0xFF);
}

static inline void put_u16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFF);
    p[1] = (uint8_t)( v       & 0xFF);
}

/* -----------------------------------------------------------------------------
 * Result parser (cJSON)
 * --------------------------------------------------------------------------
 *
 * Expected format:
 *   {"id": <uint32 or "uint32">, "resultado": "aprovado"|"reprovado"}
 *
 * Accepts extra fields, any order, "id" as a number or as a numeric string.
 * Rejects truncated JSON, wrong types, or unknown values.
 *
 * cJSON allocates a temporary tree (~200-500 B for this message), freed
 * with cJSON_Delete at the end. Transient allocation, no persistent
 * fragmentation.
 *
 * Runs on the esp-mqtt internal task. DO NOT BLOCK here.
 * -------------------------------------------------------------------------- */

/* Converts a numeric cJSON string to uint32, with strict validation. */
static bool json_id_from_string(const char *s, uint32_t *out)
{
    if(s == NULL || *s == '\0')
        return false;

    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 10);

    if(endp == s || *endp != '\0' || v > UINT32_MAX)
        return false;

    *out = (uint32_t)v;
    return true;
}

static void handle_result_message(const char *data, int len)
{
    if(data == NULL || len <= 0)
    {
        ESP_LOGW(TAG, "Empty result - dropping");

        portENTER_CRITICAL(&s_lock);
        s_dropped++;
        portEXIT_CRITICAL(&s_lock);

        return;
    }

    /* cJSON_ParseWithLength accepts a buffer without a null terminator
     * (which is what event->data provides). cJSON_Parse would require
     * '\0' and would read garbage. */
    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);

    if(root == NULL)
    {
        ESP_LOGW(TAG, "Invalid JSON in result (len=%d)", len);

        portENTER_CRITICAL(&s_lock);
        s_dropped++;
        portEXIT_CRITICAL(&s_lock);

        return;
    }

    /* Reject anything that is not an object at the top level. */
    if(!cJSON_IsObject(root))
    {
        ESP_LOGW(TAG, "Result is not a JSON object");
        goto drop;
    }

    /* ----- Field "id" ----- */
    cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    uint32_t image_id = 0;
    bool id_ok = false;

    if(id_item == NULL)
    {
        ESP_LOGW(TAG, "Field 'id' missing");
    }
    else if(cJSON_IsNumber(id_item))
    {
        double v = id_item->valuedouble;

        if(v < 0.0 || v > (double)UINT32_MAX)
        {
            /* The raw value cannot be printed: %lld and %f are unavailable under
            * CONFIG_NEWLIB_NANO_FORMAT. Log the failure category instead, which
            * is more actionable: "negative" suggests a sign-confusion bug on the
            * sender, "too large" suggests an id generation bug. */
            ESP_LOGW(TAG, "Field 'id' out of uint32 range (%s)",
                    (v < 0.0) ? "negative" : "too large");
        }
        else
        {
            image_id = (uint32_t)v;
            id_ok    = true;
        }
    }
    else if(cJSON_IsString(id_item))
    {
        if(json_id_from_string(id_item->valuestring, &image_id))
        {
            id_ok = true;
        }
        else
        {
            ESP_LOGW(TAG, "Field 'id' string is not numeric: '%s'",
                     id_item->valuestring ? id_item->valuestring : "");
        }
    }
    else
    {
        ESP_LOGW(TAG, "Field 'id' has unexpected type");
    }

    if(!id_ok)
        goto drop;

    /* ----- Field "resultado" ----- */
    cJSON *res_item = cJSON_GetObjectItemCaseSensitive(root, "resultado");

    if(res_item == NULL || !cJSON_IsString(res_item) ||
       res_item->valuestring == NULL)
    {
        ESP_LOGW(TAG, "Field 'resultado' missing or not a string");
        goto drop;
    }

    mqtt_result_t result;

    if(strcasecmp(res_item->valuestring, "aprovado") == 0)
    {
        result = MQTT_RESULT_APPROVED;
    }
    else if(strcasecmp(res_item->valuestring, "reprovado") == 0)
    {
        result = MQTT_RESULT_REJECTED;
    }
    else
    {
        ESP_LOGW(TAG, "Unknown 'resultado' value: '%s'",
                 res_item->valuestring);
        goto drop;
    }

    ESP_LOGI(TAG, "Result received: id=%u, %s",
             (unsigned)image_id,
             result == MQTT_RESULT_APPROVED ? "APPROVED" : "REJECTED");

    portENTER_CRITICAL(&s_lock);
    s_received++;
    portEXIT_CRITICAL(&s_lock);

    /* Callback runs HERE, on the esp-mqtt task. Whoever registered it
     * should only enqueue the result for actuator_task to process. */
    if(s_result_cb != NULL)
        s_result_cb(image_id, result);

    cJSON_Delete(root);
    return;

drop:
    portENTER_CRITICAL(&s_lock);
    s_dropped++;
    portEXIT_CRITICAL(&s_lock);

    cJSON_Delete(root);
}

/* -----------------------------------------------------------------------------
 * esp-mqtt event handler
 * -------------------------------------------------------------------------- */

static void mqtt_event_handler(void *args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch((esp_mqtt_event_id_t)event_id)
    {
        case MQTT_EVENT_CONNECTED:
        {
            ESP_LOGI(TAG, "Connected to broker");
            xEventGroupSetBits(s_event_group, MQTT_CONNECTED_BIT);
            xEventGroupClearBits(s_event_group, MQTT_DISCONNECTED_BIT);

            /* Re-subscribe on every connection (clean_session=false still
             * requires re-subscribe after reconnect in esp-mqtt). */
            int sub_id = esp_mqtt_client_subscribe(s_client,
                                                   CONFIG_MQTT_TOPIC_RESULT,
                                                   CONFIG_MQTT_QOS);

            if(sub_id < 0)
            {
                ESP_LOGE(TAG, "Failed to subscribe to '%s'",
                         CONFIG_MQTT_TOPIC_RESULT);
            }
            else
            {
                ESP_LOGI(TAG, "Subscribed to '%s' (msg_id=%d)",
                         CONFIG_MQTT_TOPIC_RESULT, sub_id);
            }

            break;
        }

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Disconnected from broker");
            xEventGroupClearBits(s_event_group, MQTT_CONNECTED_BIT);
            xEventGroupSetBits(s_event_group, MQTT_DISCONNECTED_BIT);
            break;

        case MQTT_EVENT_DATA:
        {
            /* Only handle messages from the result topic. */
            size_t expected_len = strlen(CONFIG_MQTT_TOPIC_RESULT);

            if(event->topic != NULL && (size_t)event->topic_len == expected_len &&
               strncmp(event->topic, CONFIG_MQTT_TOPIC_RESULT, expected_len) == 0)
            {
                /* Fragmented messages (total_data_len != data_len) should
                 * not occur for small JSONs. If they do, the JSON will not
                 * parse - which is the correct behavior (drop). */
                if(event->total_data_len != event->data_len)
                {
                    ESP_LOGW(TAG, "Fragmented result (data_len=%d, total=%d) "
                                  "- dropping",
                             event->data_len, event->total_data_len);

                    portENTER_CRITICAL(&s_lock);
                    s_dropped++;
                    portEXIT_CRITICAL(&s_lock);
                }
                else
                {
                    handle_result_message(event->data, event->data_len);
                }
            }
            else
            {
                ESP_LOGD(TAG, "Message on unhandled topic: %.*s",
                         event->topic_len, event->topic ? event->topic : "");
            }

            break;
        }

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT error (type=%d)",
                     (int)event->error_handle->error_type);

            if(event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT)
            {
                ESP_LOGE(TAG, "  errno=%d",
                         event->error_handle->esp_transport_sock_errno);
                ESP_LOGE(TAG, "  esp_tls_last_esp_err=0x%x",
                         event->error_handle->esp_tls_last_esp_err);
            }

            break;

        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "Subscribe confirmed (msg_id=%d)", event->msg_id);
            break;

        case MQTT_EVENT_UNSUBSCRIBED:
            ESP_LOGI(TAG, "Unsubscribe confirmed (msg_id=%d)", event->msg_id);
            break;

        case MQTT_EVENT_PUBLISHED:
            /* Increments on every published message. No log (spam - a
             * large JPEG yields 20+ chunks). Note: this event fires only
             * for QoS >= 1. */
            portENTER_CRITICAL(&s_lock);
            s_published++;
            portEXIT_CRITICAL(&s_lock);
            break;

        case MQTT_EVENT_BEFORE_CONNECT:
            ESP_LOGD(TAG, "Pre-connect (DNS/TCP in progress)");
            break;

        default:
            ESP_LOGD(TAG, "Unhandled MQTT event: %d", (int)event_id);
            break;
    }
}

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_init(void)
{
    if(s_initialized)
    {
        ESP_LOGW(TAG, "mqtt_init() called again - ignoring");
        return ESP_OK;
    }

    /* Load the configuration from NVS */
    app_config_t cfg;
    esp_err_t err = app_config_load(&cfg);

    if(err != ESP_OK || cfg.mqtt_uri[0] == '\0')
    {
        ESP_LOGE(TAG, "No valid broker URI in NVS");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Broker URI: %s", cfg.mqtt_uri);

    /* Create the event group */
    s_event_group = xEventGroupCreate();

    if(s_event_group == NULL)
    {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_ERR_NO_MEM;
    }

    /* Create the chunk buffer mutex */
    s_chunk_mutex = xSemaphoreCreateMutexStatic(&s_chunk_mutex_buf);

    if(s_chunk_mutex == NULL)
    {
        ESP_LOGE(TAG, "Failed to create chunk mutex");
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        return ESP_ERR_NO_MEM;
    }

    /* ------------------------------------------------------------------
     * MQTT client configuration
     * ------------------------------------------------------------------ */
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri                  = cfg.mqtt_uri,
        .credentials.client_id               = CONFIG_LOCKMAXXING_MQTT_CLIENT_ID,
        .credentials.username                = CONFIG_LOCKMAXXING_MQTT_USERNAME,
        .credentials.authentication.password = CONFIG_LOCKMAXXING_MQTT_PASSWORD,
        .session.keepalive                   = CONFIG_MQTT_KEEPALIVE_S,
        .session.disable_clean_session       = false,
        .network.reconnect_timeout_ms        = CONFIG_MQTT_RECONNECT_MS,
        .network.timeout_ms                  = CONFIG_MQTT_CONNECT_TIMEOUT_MS,
        .network.disable_auto_reconnect      = false,
    };

    /* ------------------------------------------------------------------
     * TLS - configured with embedded certificates (mqtt_certs.h)
     * ------------------------------------------------------------------
     *
     * CONFIG_LOCKMAXXING_MQTT_TLS_MODE:
     *   0 = no TLS (mqtt://) - development only
     *   1 = plain TLS (mqtts://) - ESP32 verifies the broker
     *   2 = mTLS (mqtts://) - ESP32 verifies the broker and identifies
     *       itself
     *
     * Certificates come from main/mqtt_certs.h, generated at build time
     * by tools/gen_mqtt_certs.sh from tools/certs/.
     * ------------------------------------------------------------------ */
#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 1 || CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 2
    /* Verify the broker against the embedded CA */
    mqtt_cfg.broker.verification.certificate = MQTT_CA_PEM;

    ESP_LOGI(TAG, "TLS active: broker verified against embedded CA (%u bytes)",
             (unsigned)MQTT_CA_PEM_LEN);
#endif

#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 2
    /* Present the client certificate to the broker (mTLS) */
    mqtt_cfg.credentials.authentication.certificate = MQTT_CLIENT_PEM;
    mqtt_cfg.credentials.authentication.key         = MQTT_CLIENT_KEY_PEM;

    ESP_LOGI(TAG, "mTLS active: client cert (%u bytes), key (%u bytes)",
             (unsigned)MQTT_CLIENT_PEM_LEN,
             (unsigned)MQTT_CLIENT_KEY_PEM_LEN);
#endif

#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 0
    ESP_LOGW(TAG, "TLS DISABLED (TLS_MODE=0) - unencrypted connection. "
                  "Enable it in menuconfig for production.");
#endif

    /* ------------------------------------------------------------------
     * Create the client
     * ------------------------------------------------------------------ */
    s_client = esp_mqtt_client_init(&mqtt_cfg);

    if(s_client == NULL)
    {
        ESP_LOGE(TAG, "esp_mqtt_client_init() returned NULL (invalid URI?)");
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
        return ESP_FAIL;
    }

    /* Register the event handler */
    err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                         mqtt_event_handler, NULL);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_mqtt_client_register_event() failed: %s",
                 esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
        return err;
    }

    /* Start the client */
    err = esp_mqtt_client_start(s_client);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_mqtt_client_start() failed: %s",
                 esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
        return err;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "MQTT client started: broker='%s', client_id='%s'",
             cfg.mqtt_uri, CONFIG_LOCKMAXXING_MQTT_CLIENT_ID);

    return ESP_OK;
}

esp_err_t mqtt_deinit(void)
{
    if(!s_initialized)
        return ESP_OK;

    if(s_client != NULL)
    {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }

    if(s_event_group != NULL)
    {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }

    if(s_chunk_mutex != NULL)
    {
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
    }

    s_result_cb   = NULL;
    s_initialized = false;

    ESP_LOGI(TAG, "MQTT client finalized");

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * State and wait
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_wait_connected(uint32_t timeout_ms)
{
    if(!s_initialized || s_event_group == NULL)
        return ESP_ERR_INVALID_STATE;

    if(timeout_ms == 0)
    {
        EventBits_t bits = xEventGroupGetBits(s_event_group);
        return (bits & MQTT_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
    }

    TickType_t ticks = (timeout_ms == portMAX_DELAY)
                       ? portMAX_DELAY
                       : pdMS_TO_TICKS(timeout_ms);

    EventBits_t bits = xEventGroupWaitBits(s_event_group, MQTT_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, ticks);

    return (bits & MQTT_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool mqtt_is_connected(void)
{
    if(!s_initialized || s_event_group == NULL)
        return false;

    EventBits_t bits = xEventGroupGetBits(s_event_group);

    return (bits & MQTT_CONNECTED_BIT) != 0;
}

EventGroupHandle_t mqtt_get_event_group(void)
{
    return s_event_group;
}

/* -----------------------------------------------------------------------------
 * Result callback
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_set_result_callback(mqtt_result_cb_t cb)
{
    if(!s_initialized)
        return ESP_ERR_INVALID_STATE;

    s_result_cb = cb;

    ESP_LOGI(TAG, "Result callback %s",
             cb != NULL ? "registered" : "removed");

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Publishing
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_publish_request(uint32_t image_id,
                               uint32_t total_size,
                               uint16_t total_chunks,
                               const char *hmac_hex)
{
    if(!s_initialized || !mqtt_is_connected())
        return ESP_ERR_INVALID_STATE;

    char payload[256];
    int n;

    if(hmac_hex != NULL && hmac_hex[0] != '\0')
    {
        n = snprintf(payload, sizeof(payload),
                     "{\"id\":%u,\"size\":%u,\"chunks\":%u,\"hmac\":\"%s\"}",
                     (unsigned)image_id,
                     (unsigned)total_size,
                     (unsigned)total_chunks,
                     hmac_hex);
    }
    else
    {
        n = snprintf(payload, sizeof(payload),
                     "{\"id\":%u,\"size\":%u,\"chunks\":%u}",
                     (unsigned)image_id,
                     (unsigned)total_size,
                     (unsigned)total_chunks);
    }

    if(n < 0 || (size_t)n >= sizeof(payload))
    {
        ESP_LOGE(TAG, "snprintf truncated the request payload");
        return ESP_FAIL;
    }

    int msg_id = esp_mqtt_client_publish(s_client,
                                         CONFIG_MQTT_TOPIC_REQUEST,
                                         payload, n,
                                         CONFIG_MQTT_QOS,
                                         0);

    if(msg_id < 0)
    {
        ESP_LOGE(TAG, "Failed to publish request (id=%u)", (unsigned)image_id);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Request published: id=%u, size=%u, chunks=%u%s (msg_id=%d)",
             (unsigned)image_id, (unsigned)total_size,
             (unsigned)total_chunks,
             (hmac_hex && hmac_hex[0]) ? ", signed" : "",
             msg_id);

    return ESP_OK;
}

esp_err_t mqtt_publish_chunk(uint32_t image_id,
                             uint16_t chunk_index,
                             uint16_t total_chunks,
                             const uint8_t *data, size_t len)
{
    /* 1) VALIDATIONS - no lock, all early returns here */
    if(!s_initialized || !mqtt_is_connected()) return ESP_ERR_INVALID_STATE;
    if(s_chunk_mutex == NULL)                  return ESP_ERR_INVALID_STATE;
    if(data == NULL || len == 0 || len > CONFIG_MQTT_CHUNK_SIZE)
                                               return ESP_ERR_INVALID_ARG;
    if(chunk_index >= total_chunks)            return ESP_ERR_INVALID_ARG;

    size_t buf_len = CONFIG_MQTT_CHUNK_HEADER_SIZE + len;

    /* 2) ACQUIRE - only now, after everything has been validated */
    if(xSemaphoreTake(s_chunk_mutex, portMAX_DELAY) != pdTRUE)
    {
        ESP_LOGE(TAG, "Timeout acquiring the chunk buffer mutex");
        return ESP_FAIL;
    }

    /* 3) CRITICAL SECTION - only the use of s_chunk_buf */
    put_u32_be(s_chunk_buf + 0, image_id);
    put_u16_be(s_chunk_buf + 4, chunk_index);
    put_u16_be(s_chunk_buf + 6, total_chunks);
    memcpy(s_chunk_buf + CONFIG_MQTT_CHUNK_HEADER_SIZE, data, len);

    int msg_id = esp_mqtt_client_publish(s_client,
                                         CONFIG_MQTT_TOPIC_IMAGE,
                                         (const char *)s_chunk_buf,
                                         (int)buf_len,
                                         CONFIG_MQTT_QOS, 0);

    /* 4) RELEASE - immediately after the last use of the buffer.
     *    esp_mqtt_client_publish() has already copied the data, so
     *    s_chunk_buf is no longer needed. */
    xSemaphoreGive(s_chunk_mutex);

    /* 5) POST-PROCESSING - no lock */
    if(msg_id < 0)
    {
        ESP_LOGE(TAG, "Failed to publish chunk %u/%u (id=%u)",
                 (unsigned)(chunk_index + 1), (unsigned)total_chunks,
                 (unsigned)image_id);
        return ESP_FAIL;
    }

    if(chunk_index % 5 == 0 || chunk_index == (uint16_t)(total_chunks - 1))
    {
        ESP_LOGI(TAG, "Chunk %u/%u sent (id=%u, %u bytes)",
                 (unsigned)(chunk_index + 1), (unsigned)total_chunks,
                 (unsigned)image_id, (unsigned)len);
    }

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

void mqtt_get_stats(uint32_t *published_out,
                    uint32_t *received_out,
                    uint32_t *dropped_out)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t p = s_published;
    uint32_t r = s_received;
    uint32_t d = s_dropped;
    portEXIT_CRITICAL(&s_lock);

    if(published_out != NULL) *published_out = p;
    if(received_out  != NULL) *received_out  = r;
    if(dropped_out   != NULL) *dropped_out   = d;
}