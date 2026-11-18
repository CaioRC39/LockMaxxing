/* =============================================================================
 * main/mqtt.h — Cliente MQTT com mTLS + publish de imagem + subscribe de resultado
 * =============================================================================
 *
 * Encapsula esp-mqtt. O resto do firmware NUNCA chama esp_mqtt_client_*.
 *
 * Tópicos (definidos em config.h):
 *   <base>/request  → JSON com metadados (single-shot ou burst)
 *   <base>/image    → binário: [id 4B][idx 2B][total 2B][jpeg]
 *   <base>/result   → JSON do servidor
 *
 * PROTOCOLO DE RESULTADO (JSON esperado no tópico RESULT):
 *
 *   Single-shot (1 foto por ciclo):
 *     {"id": 12345, "resultado": "aprovado"}
 *     {"id": 12345, "resultado": "reprovado"}
 *
 *   Burst (N fotos por ciclo):
 *     {"burst_id": 7, "resultado": "aprovado"}
 *
 *   O parser aceita "burst_id" (preferencial) OU "id" (fallback). Ambos
 *   são convertidos para uint32_t e passados ao callback como "id". A
 *   desambiguação (image_id individual vs burst_id do conjunto) é feita
 *   pela comm_task, que conhece o estado e o contexto.
 *
 *   Mensagens inválidas (JSON malformado, campo ausente, valor desconhecido)
 *   são descartadas com log; o callback NÃO é chamado.
 *
 * THREADING:
 *   O callback de resultado roda na TASK INTERNA do esp-mqtt. Não bloqueia.
 *   Só enfileira o resultado; a comm_task processa depois.
 * ========================================================================== */

#ifndef MQTT_H
#define MQTT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Bits do event group
 * -------------------------------------------------------------------------- */

#define MQTT_CONNECTED_BIT      BIT0
#define MQTT_DISCONNECTED_BIT   BIT1

/* -----------------------------------------------------------------------------
 * Tipos públicos
 * -------------------------------------------------------------------------- */

typedef enum {
    MQTT_RESULT_APPROVED = 0,
    MQTT_RESULT_REJECTED = 1,
} mqtt_result_t;

/**
 * Callback de resultado.
 *
 * CHAMADO NA TASK INTERNA DO ESP-MQTT. Não bloqueie.
 *
 * @param id      Valor do campo "burst_id" OU "id" no JSON de resultado.
 *                Em single-shot, é o image_id da foto. Em burst, é o
 *                burst_id do conjunto. A comm_task desambigua.
 * @param result  Resultado tipado (APPROVED / REJECTED).
 */
typedef void (*mqtt_result_cb_t)(uint32_t id, mqtt_result_t result);

/* -----------------------------------------------------------------------------
 * Ciclo de vida
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_init(void);
esp_err_t mqtt_deinit(void);

/* -----------------------------------------------------------------------------
 * Estado e espera
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_wait_connected(uint32_t timeout_ms);
bool mqtt_is_connected(void);
EventGroupHandle_t mqtt_get_event_group(void);

/* -----------------------------------------------------------------------------
 * Callback de resultado
 * -------------------------------------------------------------------------- */

esp_err_t mqtt_set_result_callback(mqtt_result_cb_t cb);

/* -----------------------------------------------------------------------------
 * Publicação
 * -------------------------------------------------------------------------- */

/**
 * @brief Publica metadados JSON no tópico REQUEST.
 *
 * Payload single-shot (burst_id == 0):
 *   {"id": <image_id>, "size": <total_size>, "chunks": <total_chunks>
 *    [, "hmac": "<64 hex>"]}
 *
 * Payload burst (burst_id != 0):
 *   {"id": <image_id>, "burst_id": <burst_id>, "position": <position>,
 *    "size": <total_size>, "chunks": <total_chunks>
 *    [, "hmac": "<64 hex>"]}
 *
 * @param image_id       ID individual da foto (sequencial global).
 * @param burst_id       ID do conjunto (0 = single-shot).
 * @param position       Índice da foto no burst (0..N-1; ignorado se
 *                       burst_id == 0).
 * @param total_size     Tamanho total do JPEG em bytes.
 * @param total_chunks   Número de chunks.
 * @param hmac_hex       Assinatura HMAC-SHA256 hex (64 chars + '\0'),
 *                       ou NULL/"" para omitir.
 */
esp_err_t mqtt_publish_request(uint32_t image_id,
                               uint32_t burst_id,
                               uint8_t position,
                               uint32_t total_size,
                               uint16_t total_chunks,
                               const char *hmac_hex);

/**
 * @brief Publica um chunk de imagem no tópico IMAGE.
 *
 * Formato binário (big-endian):
 *   [0..3]  image_id      uint32
 *   [4..5]  chunk_index   uint16
 *   [6..7]  total_chunks  uint16
 *   [8..N]  payload       bytes do JPEG
 *
 * O buffer é COPIADO internamente; o chamador pode liberá-lo após retorno.
 */
esp_err_t mqtt_publish_chunk(uint32_t image_id,
                             uint16_t chunk_index,
                             uint16_t total_chunks,
                             const uint8_t *data,
                             size_t len);

/* -----------------------------------------------------------------------------
 * Diagnóstico
 * -------------------------------------------------------------------------- */

void mqtt_get_stats(uint32_t *published_out,
                    uint32_t *received_out,
                    uint32_t *dropped_out);

#ifdef __cplusplus
}
#endif

#endif /* MQTT_H */