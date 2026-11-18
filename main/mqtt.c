/* =============================================================================
 * main/mqtt.c — Cliente MQTT com mTLS + publish + parser de resultado
 * ========================================================================== */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_err.h"
#include "mqtt_client.h"
#include "esp_crt_bundle.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "sdkconfig.h"
#include "config.h"
#include "mqtt.h"
#include "app_config.h"
#include "mqtt_certs.h"       /* MQTT_CA_PEM, MQTT_CLIENT_PEM, MQTT_CLIENT_KEY_PEM */
#include "cJSON.h"

static const char *TAG = CONFIG_LOG_TAG_MQTT;

/* ============================================================================
 * Estado interno
 * ========================================================================== */

static bool                     s_initialized = false;
static esp_mqtt_client_handle_t s_client      = NULL;
static EventGroupHandle_t       s_event_group = NULL;
static mqtt_result_cb_t         s_result_cb   = NULL;

/* Buffer estático do chunk MQTT (protegido por mutex) */
static StaticSemaphore_t s_chunk_mutex_buf;
static SemaphoreHandle_t s_chunk_mutex = NULL;
static uint8_t           s_chunk_buf[CONFIG_MQTT_CHUNK_HEADER_SIZE
                                      + CONFIG_MQTT_CHUNK_SIZE];

/* Contadores protegidos por spinlock */
static portMUX_TYPE s_lock      = portMUX_INITIALIZER_UNLOCKED;
static uint32_t     s_published = 0;
static uint32_t     s_received  = 0;
static uint32_t     s_dropped   = 0;

/* ============================================================================
 * Helpers — big-endian packing
 * ========================================================================== */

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

/* ============================================================================
 * Parser de resultado (cJSON)
 * ============================================================================
 *
 * Aceita:
 *   {"burst_id": N, "resultado": "aprovado"|"reprovado"}   ← burst
 *   {"id":       N, "resultado": "aprovado"|"reprovado"}   ← single-shot
 *
 * Preferência: se ambos existirem, usa burst_id (é o desambiguador
 * inequívoco em burst).
 *
 * Chamado na task interna do esp-mqtt. NÃO BLOQUEAR.
 * ========================================================================== */

/* Converte cJSON string numérica para uint32, com validação estrita. */
static bool json_id_from_string(const char *s, uint32_t *out)
{
    if (s == NULL || *s == '\0') return false;
    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 10);
    if (endp == s || *endp != '\0' || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

/* Extrai um uint32 de um cJSON number ou string. */
static bool json_extract_u32(const cJSON *item, uint32_t *out)
{
    if (item == NULL) return false;

    if (cJSON_IsNumber(item)) {
        double v = item->valuedouble;
        if (v < 0.0 || v > (double)UINT32_MAX) return false;
        *out = (uint32_t)v;
        return true;
    }
    if (cJSON_IsString(item)) {
        return json_id_from_string(item->valuestring, out);
    }
    return false;
}

static void handle_result_message(const char *data, int len)
{
    if (data == NULL || len <= 0) {
        ESP_LOGW(TAG, "Resultado vazio — descartando");
        portENTER_CRITICAL(&s_lock); s_dropped++; portEXIT_CRITICAL(&s_lock);
        return;
    }

    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON inválido no resultado (len=%d)", len);
        portENTER_CRITICAL(&s_lock); s_dropped++; portEXIT_CRITICAL(&s_lock);
        return;
    }

    if (!cJSON_IsObject(root)) {
        ESP_LOGW(TAG, "Resultado não é um objeto JSON");
        goto drop;
    }

    /* ----- ID: burst_id preferido, fallback para id ----- */
    uint32_t id_value = 0;
    const char *id_field = NULL;

    cJSON *burst_item = cJSON_GetObjectItemCaseSensitive(root, "burst_id");
    cJSON *id_item    = cJSON_GetObjectItemCaseSensitive(root, "id");

    if (json_extract_u32(burst_item, &id_value)) {
        id_field = "burst_id";
        if (cJSON_IsNumber(id_item) || cJSON_IsString(id_item)) {
            ESP_LOGD(TAG, "Resultado contém ambos 'id' e 'burst_id'; "
                          "usando burst_id");
        }
    } else if (json_extract_u32(id_item, &id_value)) {
        id_field = "id";
    } else {
        ESP_LOGW(TAG, "Campos 'burst_id' e 'id' ausentes ou inválidos");
        goto drop;
    }

    /* ----- Resultado ----- */
    cJSON *res_item = cJSON_GetObjectItemCaseSensitive(root, "resultado");
    if (res_item == NULL || !cJSON_IsString(res_item) ||
        res_item->valuestring == NULL) {
        ESP_LOGW(TAG, "Campo 'resultado' ausente ou não é string");
        goto drop;
    }

    mqtt_result_t result;
    if (strcasecmp(res_item->valuestring, "aprovado") == 0) {
        result = MQTT_RESULT_APPROVED;
    } else if (strcasecmp(res_item->valuestring, "reprovado") == 0) {
        result = MQTT_RESULT_REJECTED;
    } else {
        ESP_LOGW(TAG, "Valor 'resultado' desconhecido: '%s'",
                 res_item->valuestring);
        goto drop;
    }

    ESP_LOGI(TAG, "Resultado recebido: %s=%u, %s",
             id_field, (unsigned)id_value,
             result == MQTT_RESULT_APPROVED ? "APROVADO" : "REPROVADO");

    portENTER_CRITICAL(&s_lock); s_received++; portEXIT_CRITICAL(&s_lock);

    if (s_result_cb != NULL) {
        s_result_cb(id_value, result);
    }

    cJSON_Delete(root);
    return;

drop:
    portENTER_CRITICAL(&s_lock); s_dropped++; portEXIT_CRITICAL(&s_lock);
    cJSON_Delete(root);
}

/* ============================================================================
 * Event handler do esp-mqtt
 * ========================================================================== */

static void mqtt_event_handler(void *args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {

    case MQTT_EVENT_CONNECTED: {
        ESP_LOGI(TAG, "Conectado ao broker");
        xEventGroupSetBits(s_event_group, MQTT_CONNECTED_BIT);
        xEventGroupClearBits(s_event_group, MQTT_DISCONNECTED_BIT);

        int sub_id = esp_mqtt_client_subscribe(s_client,
                                                CONFIG_MQTT_TOPIC_RESULT,
                                                CONFIG_MQTT_QOS);
        if (sub_id < 0) {
            ESP_LOGE(TAG, "Falha ao assinar '%s'", CONFIG_MQTT_TOPIC_RESULT);
        } else {
            ESP_LOGI(TAG, "Assinado '%s' (msg_id=%d)",
                     CONFIG_MQTT_TOPIC_RESULT, sub_id);
        }
        break;
    }

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Desconectado do broker");
        xEventGroupClearBits(s_event_group, MQTT_CONNECTED_BIT);
        xEventGroupSetBits(s_event_group, MQTT_DISCONNECTED_BIT);
        break;

    case MQTT_EVENT_DATA: {
        size_t expected_len = strlen(CONFIG_MQTT_TOPIC_RESULT);
        if (event->topic != NULL && (size_t)event->topic_len == expected_len &&
            strncmp(event->topic, CONFIG_MQTT_TOPIC_RESULT, expected_len) == 0) {

            if (event->total_data_len != event->data_len) {
                ESP_LOGW(TAG, "Resultado fragmentado (data_len=%d, total=%d) "
                              "— descartando",
                         event->data_len, event->total_data_len);
                portENTER_CRITICAL(&s_lock); s_dropped++;
                portEXIT_CRITICAL(&s_lock);
            } else {
                handle_result_message(event->data, event->data_len);
            }
        } else {
            ESP_LOGD(TAG, "Mensagem em tópico não tratado: %.*s",
                     event->topic_len, event->topic ? event->topic : "");
        }
        break;
    }

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "Erro MQTT (tipo=%d)", (int)event->error_handle->error_type);
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            ESP_LOGE(TAG, "  errno=%d",
                     event->error_handle->esp_transport_sock_errno);
            ESP_LOGE(TAG, "  esp_tls_last_esp_err=0x%x",
                     event->error_handle->esp_tls_last_esp_err);
        }
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "Subscribe confirmado (msg_id=%d)", event->msg_id);
        break;

    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(TAG, "Unsubscribe confirmado (msg_id=%d)", event->msg_id);
        break;

    case MQTT_EVENT_PUBLISHED:
        portENTER_CRITICAL(&s_lock); s_published++; portEXIT_CRITICAL(&s_lock);
        break;

    case MQTT_EVENT_BEFORE_CONNECT:
        ESP_LOGD(TAG, "Pré-conexão (DNS/TCP in progress)");
        break;

    default:
        ESP_LOGD(TAG, "Evento MQTT não tratado: %d", (int)event_id);
        break;
    }
}

/* ============================================================================
 * Ciclo de vida
 * ========================================================================== */

esp_err_t mqtt_init(void)
{
    if (s_initialized) {
        ESP_LOGW(TAG, "mqtt_init() chamada novamente — ignorando");
        return ESP_OK;
    }

    /* Carrega config da NVS (URI + credenciais) */
    app_config_t cfg;
    esp_err_t err = app_config_load(&cfg);
    if (err != ESP_OK || cfg.mqtt_uri[0] == '\0') {
        ESP_LOGE(TAG, "Sem URI de broker válida na NVS");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "URI do broker: %s", cfg.mqtt_uri);

    /* Mutex do chunk buffer */
    s_chunk_mutex = xSemaphoreCreateMutexStatic(&s_chunk_mutex_buf);
    if (s_chunk_mutex == NULL) {
        ESP_LOGE(TAG, "Falha ao criar mutex do chunk");
        return ESP_ERR_NO_MEM;
    }

    /* Event group */
    s_event_group = xEventGroupCreate();
    if (s_event_group == NULL) {
        ESP_LOGE(TAG, "Falha ao criar event group");
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }

    /* Config do cliente */
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri                  = cfg.mqtt_uri,
        .credentials.client_id               = CONFIG_MQTT_CLIENT_ID,
        .credentials.username                = CONFIG_MQTT_USERNAME,
        .credentials.authentication.password = CONFIG_MQTT_PASSWORD,
        .session.keepalive                   = CONFIG_MQTT_KEEPALIVE_S,
        .session.disable_clean_session       = false,
        .network.reconnect_timeout_ms        = CONFIG_MQTT_RECONNECT_MS,
        .network.timeout_ms                  = CONFIG_MQTT_CONNECT_TIMEOUT_MS,
        .network.disable_auto_reconnect      = false,
    };

    /* TLS: certificados embutidos (mqtt_certs.h) */
#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 1 || CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 2
    mqtt_cfg.broker.verification.certificate = MQTT_CA_PEM;
    /* NÃO setar certificate_len: esp-mqtt usa strlen + 1 automaticamente,
     * incluindo o '\0' exigido por mbedtls_x509_crt_parse. */
    ESP_LOGI(TAG, "TLS: broker verificado contra CA embutido (%u bytes)",
             (unsigned)MQTT_CA_PEM_LEN);
#endif

#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 2
    mqtt_cfg.credentials.authentication.certificate = MQTT_CLIENT_PEM;
    mqtt_cfg.credentials.authentication.key         = MQTT_CLIENT_KEY_PEM;
    ESP_LOGI(TAG, "mTLS: client cert (%u bytes), key (%u bytes)",
             (unsigned)MQTT_CLIENT_PEM_LEN,
             (unsigned)MQTT_CLIENT_KEY_PEM_LEN);
#endif

#if CONFIG_LOCKMAXXING_MQTT_TLS_MODE == 0
    ESP_LOGW(TAG, "TLS DESABILITADO (TLS_MODE=0) — conexão não cifrada");
#endif

    /* Cria cliente */
    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init() retornou NULL (URI inválida?)");
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
        return ESP_FAIL;
    }

    /* Registra handler e inicia */
    err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                          mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao registrar handler: %s", esp_err_to_name(err));
        goto fail;
    }

    err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start() falhou: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Cliente MQTT iniciado: broker='%s', client_id='%s'",
             cfg.mqtt_uri, CONFIG_MQTT_CLIENT_ID);
    return ESP_OK;

fail:
    if (s_client != NULL) {
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    vEventGroupDelete(s_event_group);
    s_event_group = NULL;
    vSemaphoreDelete(s_chunk_mutex);
    s_chunk_mutex = NULL;
    return err;
}

esp_err_t mqtt_deinit(void)
{
    if (!s_initialized) return ESP_OK;

    if (s_client != NULL) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    if (s_event_group != NULL) {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }
    if (s_chunk_mutex != NULL) {
        vSemaphoreDelete(s_chunk_mutex);
        s_chunk_mutex = NULL;
    }
    s_result_cb   = NULL;
    s_initialized = false;
    ESP_LOGI(TAG, "Cliente MQTT finalizado");
    return ESP_OK;
}

/* ============================================================================
 * Estado e espera
 * ========================================================================== */

esp_err_t mqtt_wait_connected(uint32_t timeout_ms)
{
    if (!s_initialized || s_event_group == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (timeout_ms == 0) {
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
    if (!s_initialized || s_event_group == NULL) return false;
    EventBits_t bits = xEventGroupGetBits(s_event_group);
    return (bits & MQTT_CONNECTED_BIT) != 0;
}

EventGroupHandle_t mqtt_get_event_group(void)
{
    return s_event_group;
}

esp_err_t mqtt_set_result_callback(mqtt_result_cb_t cb)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    s_result_cb = cb;
    ESP_LOGI(TAG, "Callback de resultado %s",
             cb != NULL ? "registrado" : "removido");
    return ESP_OK;
}

/* ============================================================================
 * Publicação
 * ========================================================================== */

esp_err_t mqtt_publish_request(uint32_t image_id,
                               uint32_t burst_id,
                               uint8_t position,
                               uint32_t total_size,
                               uint16_t total_chunks,
                               const char *hmac_hex)
{
    if (!s_initialized || !mqtt_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    bool has_hmac = (hmac_hex != NULL && hmac_hex[0] != '\0');

    char payload[256];
    int n;

    if (burst_id != 0) {
        /* Payload burst */
        if (has_hmac) {
            n = snprintf(payload, sizeof(payload),
                "{\"id\":%u,\"burst_id\":%u,\"position\":%u,"
                "\"size\":%u,\"chunks\":%u,\"hmac\":\"%s\"}",
                (unsigned)image_id, (unsigned)burst_id, (unsigned)position,
                (unsigned)total_size, (unsigned)total_chunks, hmac_hex);
        } else {
            n = snprintf(payload, sizeof(payload),
                "{\"id\":%u,\"burst_id\":%u,\"position\":%u,"
                "\"size\":%u,\"chunks\":%u}",
                (unsigned)image_id, (unsigned)burst_id, (unsigned)position,
                (unsigned)total_size, (unsigned)total_chunks);
        }
    } else {
        /* Payload single-shot (compatível com versões anteriores) */
        if (has_hmac) {
            n = snprintf(payload, sizeof(payload),
                "{\"id\":%u,\"size\":%u,\"chunks\":%u,\"hmac\":\"%s\"}",
                (unsigned)image_id, (unsigned)total_size,
                (unsigned)total_chunks, hmac_hex);
        } else {
            n = snprintf(payload, sizeof(payload),
                "{\"id\":%u,\"size\":%u,\"chunks\":%u}",
                (unsigned)image_id, (unsigned)total_size,
                (unsigned)total_chunks);
        }
    }

    if (n < 0 || (size_t)n >= sizeof(payload)) {
        ESP_LOGE(TAG, "snprintf truncou payload de request (n=%d)", n);
        return ESP_FAIL;
    }

    int msg_id = esp_mqtt_client_publish(s_client,
                                         CONFIG_MQTT_TOPIC_REQUEST,
                                         payload, n,
                                         CONFIG_MQTT_QOS,
                                         0);
    if (msg_id < 0) {
        ESP_LOGE(TAG, "Falha ao publicar request (image_id=%u, burst_id=%u)",
                 (unsigned)image_id, (unsigned)burst_id);
        return ESP_FAIL;
    }

    if (burst_id != 0) {
        ESP_LOGI(TAG, "Request publicado: image_id=%u, burst_id=%u, "
                      "position=%u, size=%u, chunks=%u%s (msg_id=%d)",
                 (unsigned)image_id, (unsigned)burst_id, (unsigned)position,
                 (unsigned)total_size, (unsigned)total_chunks,
                 has_hmac ? ", assinado" : "", msg_id);
    } else {
        ESP_LOGI(TAG, "Request publicado: id=%u, size=%u, chunks=%u%s "
                      "(msg_id=%d)",
                 (unsigned)image_id, (unsigned)total_size,
                 (unsigned)total_chunks,
                 has_hmac ? ", assinado" : "", msg_id);
    }
    return ESP_OK;
}

esp_err_t mqtt_publish_chunk(uint32_t image_id,
                             uint16_t chunk_index,
                             uint16_t total_chunks,
                             const uint8_t *data,
                             size_t len)
{
    if (!s_initialized || !mqtt_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == NULL || len == 0 || len > CONFIG_MQTT_CHUNK_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (chunk_index >= total_chunks) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t buf_len = CONFIG_MQTT_CHUNK_HEADER_SIZE + len;

    /* Buffer estático protegido por mutex (defensivo; um único publisher
     * no projeto atual — mas mantemos o mutex caso surja um segundo). */
    if (xSemaphoreTake(s_chunk_mutex, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(TAG, "Timeout ao adquirir mutex do chunk buffer");
        return ESP_FAIL;
    }

    put_u32_be(s_chunk_buf + 0, image_id);
    put_u16_be(s_chunk_buf + 4, chunk_index);
    put_u16_be(s_chunk_buf + 6, total_chunks);
    memcpy(s_chunk_buf + CONFIG_MQTT_CHUNK_HEADER_SIZE, data, len);

    int msg_id = esp_mqtt_client_publish(s_client,
                                         CONFIG_MQTT_TOPIC_IMAGE,
                                         (const char *)s_chunk_buf,
                                         (int)buf_len,
                                         CONFIG_MQTT_QOS, 0);

    xSemaphoreGive(s_chunk_mutex);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Falha ao publicar chunk %u/%u (id=%u)",
                 (unsigned)(chunk_index + 1), (unsigned)total_chunks,
                 (unsigned)image_id);
        return ESP_FAIL;
    }

    if (chunk_index % 5 == 0 || chunk_index == (uint16_t)(total_chunks - 1)) {
        ESP_LOGI(TAG, "Chunk %u/%u enviado (id=%u, %u bytes)",
                 (unsigned)(chunk_index + 1), (unsigned)total_chunks,
                 (unsigned)image_id, (unsigned)len);
    }
    return ESP_OK;
}

/* ============================================================================
 * Diagnóstico
 * ========================================================================== */

void mqtt_get_stats(uint32_t *published_out,
                    uint32_t *received_out,
                    uint32_t *dropped_out)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t p = s_published;
    uint32_t r = s_received;
    uint32_t d = s_dropped;
    portEXIT_CRITICAL(&s_lock);

    if (published_out != NULL) *published_out = p;
    if (received_out  != NULL) *received_out  = r;
    if (dropped_out   != NULL) *dropped_out   = d;
}