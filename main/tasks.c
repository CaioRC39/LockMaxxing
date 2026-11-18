/* =============================================================================
 * main/tasks.c — PARTE 9a/3
 * =============================================================================
 *
 * Este arquivo implementa as 4 tasks FreeRTOS e a orquestração do ciclo,
 * nos dois modos compiláveis:
 *
 *   SINGLE_SHOT definido    → 1 foto por ciclo (debug)
 *   SINGLE_SHOT indefinido  → N fotos por ciclo em burst (produção)
 *
 *   wifi_mqtt_task → monitora rede, emite NETWORK_READY/NETWORK_DOWN
 *   camera_task    → atende comandos de captura, entrega frames
 *   comm_task      → máquina de estados, envios, timeouts, orquestração
 *   actuator_task  → servo, buzzer, WS2812 (via led_status)
 *
 * PARTE 9a: includes, tipos, filas/tasks estáticas, contexto da comm_task,
 *           callback MQTT, forward declarations.
 * PARTE 9b: camera_task, actuator_task, publish_image, do_send_pending,
 *           do_send_burst, on_mqtt_result helper.
 * PARTE 9c: on_enter_state, process_comm_msg, check_state_timeouts,
 *           compute_state_timeout, comm_task, tasks_start_all,
 *           tasks_trigger_capture, tasks_get_queue_stats.
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_err.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#include "config.h"
#include "tasks.h"
#include "state_machine.h"
#include "camera.h"
#include "wifi.h"
#include "mqtt.h"
#include "actuators.h"
#include "quality_filter.h"
#include "hmac_auth.h"
#include "stats.h"
#include "led_status.h"
#include "ota.h"          /* g_ota_busy (flag volatile do subsistema OTA) */
#include "esp_heap_caps.h"

static const char *TAG = CONFIG_LOG_TAG_TASKS;

/* Timeouts específicos da comm_task (não no config.h porque são
 * detalhes internos do orquestrador, não parâmetros de produto). */
#define TASKS_APPLY_TIMEOUT_MS      8000    /* actuator_task: 3 s típico + margem */
#define TASKS_ERROR_RECOVERY_MS     3000    /* delay antes de ERROR → IDLE */


/* True se o subsistema OTA está ativamente usando rede e flash.
 * Quando true, a comm_task pausa o ciclo de captura para não competir
 * com o download/upload OTA. Flag volatile, sem mutex — leitura atômica
 * no Xtensa, e evita o deadlock que ocorria com ota_get_state(). */
static inline bool is_ota_busy(void) { return g_ota_busy; }

/* =============================================================================
 * Tipos internos — comando do atuador (discriminado)
 * =============================================================================
 *
 * Antes da migração para burst, actuator_cmd_t era um simples wrapper de
 * actuator_result_t. Agora é um discriminador com union: cada comando tem
 * um `type` que a actuator_task lê para despachar.
 *
 * Por que discriminated union e não três filas:
 *   Uma única fila preserva a ordem FIFO dos comandos de atuador — se um
 *   PHOTO_FLASH e um APPLY_RESULT chegarem quase juntos, o APPLY deve
 *   rodar depois (é o resultado do burst). Com três filas, o scheduler
 *   não garante essa ordem.
 * ========================================================================== */

typedef enum {
    ACTUATOR_CMD_APPLY_RESULT = 0,   /* servo sweep + buzzer + WS2812 resultado */
    ACTUATOR_CMD_PHOTO_FLASH  = 1,   /* beep curto + 2 piscadas em C (burst) */
    ACTUATOR_CMD_BURST_FAILED = 2,   /* beep longo + 6 piscadas vermelhas (burst) */
    ACTUATOR_CMD_REJECT_FLASH = 3,
} actuator_cmd_type_t;

typedef struct {
    actuator_cmd_type_t type;
    union {
        actuator_result_t result;    /* válido apenas quando type == APPLY_RESULT */
    } payload;
} actuator_cmd_t;

/* =============================================================================
 * Tipos internos — comando da câmera
 * ============================================================================= */

typedef struct {
    uint32_t reserved;
} camera_cmd_t;

/* =============================================================================
 * Tipos internos — mensagens para a comm_task
 * =============================================================================
 *
 * O union `data` carrega o payload específico de cada tipo. `COMM_MSG_BURST_FAILED_DONE`
 * não carrega payload (é só um sinal do atuador para a SM).
 *
 * O campo `result.image_id` carrega o que o servidor respondeu no campo "id"
 * do JSON — em single-shot é o image_id da foto; em burst é o burst_id.
 * A comm_task desambigua baseado no estado atual.
 * ========================================================================== */

typedef enum {
    COMM_MSG_NETWORK_READY,
    COMM_MSG_NETWORK_DOWN,
    COMM_MSG_CAMERA_FRAME,
    COMM_MSG_CAMERA_FAILED,
    COMM_MSG_CAMERA_REJECTED,
    COMM_MSG_RESULT,
    COMM_MSG_APPLY_DONE,
    COMM_MSG_BURST_FAILED_DONE,     /* atuador terminou o feedback de falha do burst */
    COMM_MSG_TRIGGER_CAPTURE,       /* trigger externo (botão, HTTP, etc.) */
} comm_msg_type_t;

typedef struct {
    comm_msg_type_t type;
    union {
        struct {
            uint32_t image_id;      /* image_id OU burst_id, conforme o modo */
            bool     approved;
        } result;
        camera_frame_t *frame;
        struct {
            quality_result_t  reason;
            quality_metrics_t metrics;
        } rejection;
    } data;
} comm_msg_t;

/* =============================================================================
 * Contexto persistente da comm_task
 * =============================================================================
 *
 * Todos os campos são escritos APENAS pela comm_task (nenhum lock
 * necessário). Os campos de burst são zerados entre bursts.
 *
 * Em SINGLE_SHOT, os campos de burst permanecem em zero — ficam no
 * struct, mas não são tocados. Custo desprezível (~40 bytes).
 * ========================================================================== */

typedef struct {
    /* --- Estado base (ambos os modos) --- */
    TickType_t        state_start_tick;   /* início do estado atual (timeouts) */
    sm_state_t        last_state;         /* último estado processado */
    camera_frame_t   *pending_frame;      /* frame em envio (single-shot) */
    uint32_t          pending_image_id;   /* image_id do frame em envio */
    bool              pending_apply_approved; /* resultado a aplicar em APPLYING */

    /* --- Estado do burst (zerado em IDLE) --- */
    uint32_t          burst_id;           /* ID do burst atual (0 = inativo) */
    uint8_t           burst_index;        /* foto atual: 0..N-1 */
    uint8_t           burst_attempts[CONFIG_BURST_COUNT];  /* tentativas por foto */
    bool              burst_waiting_retry;
    bool              burst_all_captured;
    TickType_t        burst_start_tick;
    /* NOTA: os bytes das fotos NÃO ficam no contexto. Ficam numa arena
     * em PSRAM (s_burst_arena) alocada em tasks_start_all(). Ver abaixo. */
} comm_task_ctx_t;

/* =============================================================================
 * Filas estáticas
 * ========================================================================== */

static StaticQueue_t s_camera_cmd_queue_static;
static uint8_t       s_camera_cmd_storage[TASKS_CAMERA_CMD_QUEUE_LEN * sizeof(camera_cmd_t)];
static QueueHandle_t s_camera_cmd_queue = NULL;

static StaticQueue_t s_comm_msg_queue_static;
static uint8_t       s_comm_msg_storage[TASKS_COMM_MSG_QUEUE_LEN * sizeof(comm_msg_t)];
static QueueHandle_t s_comm_msg_queue = NULL;

static StaticQueue_t s_actuator_cmd_queue_static;
static uint8_t       s_actuator_cmd_storage[TASKS_ACTUATOR_CMD_QUEUE_LEN * sizeof(actuator_cmd_t)];
static QueueHandle_t s_actuator_cmd_queue = NULL;

/* =============================================================================
 * Tasks estáticas
 * ========================================================================== */

static StaticTask_t s_wifi_mqtt_task_static;
static StackType_t  s_wifi_mqtt_stack[CONFIG_TASK_WIFI_MQTT_STACK / sizeof(StackType_t)];

static StaticTask_t s_camera_task_static;
static StackType_t  s_camera_stack[CONFIG_TASK_CAMERA_STACK / sizeof(StackType_t)];

static StaticTask_t s_comm_task_static;
static StackType_t  s_comm_stack[CONFIG_TASK_COMM_STACK / sizeof(StackType_t)];

static StaticTask_t s_actuator_task_static;
static StackType_t  s_actuator_stack[CONFIG_TASK_ACTUATOR_STACK / sizeof(StackType_t)];

/* =============================================================================
 * Estado compartilhado do módulo
 * ========================================================================== */

static bool     s_started        = false;
static uint32_t s_next_image_id  = 1;   /* sequencial por foto (qualquer modo) */
static uint32_t s_next_burst_id  = 1;   /* sequencial por burst (só em burst mode) */

/* Arena PSRAM que guarda cópias das fotos do burst.
 *
 * Por que cópias e não ponteiros para os framebuffers do driver:
 *   O driver da câmera mantém fb_count=2 framebuffers. Se a aplicação
 *   segura um FB depois de fb_get(), o driver só consegue produzir o
 *   próximo frame se sobrar pelo menos 1 FB livre. Com 2 capturas
 *   retidas, a 3ª captura trava até o timeout (Failed to get frame).
 *
 *   Copiar os bytes para a arena e chamar camera_release() imediatamente
 *   após a cópia preserva o driver em seu regime normal (fb_count=2) e
 *   move o custo para a PSRAM, que tem folga de sobra. */
static uint8_t  *s_burst_arena   = NULL;
static size_t    s_burst_lens[CONFIG_BURST_COUNT];
static uint16_t  s_burst_widths[CONFIG_BURST_COUNT];
static uint16_t  s_burst_heights[CONFIG_BURST_COUNT];
static bool      s_burst_valid[CONFIG_BURST_COUNT];

/* O contexto é persistente entre iterações e lido/escreito só pela
 * comm_task. Static por dois motivos: (a) inicialização determinística
 * em tasks_start_all, (b) ~200 bytes a menos de stack na comm_task. */
static comm_task_ctx_t s_comm_ctx = {
    .state_start_tick       = 0,
    .last_state             = SM_STATE_INIT,
    .pending_frame          = NULL,
    .pending_image_id       = 0,
    .pending_apply_approved = false,
    .burst_id               = 0,
    .burst_index            = 0,
    .burst_waiting_retry    = false,
    .burst_all_captured     = false,
    .burst_start_tick       = 0,
    /* burst_attempts[] e burst_frames[] são zero-inicializados */
};

/* =============================================================================
 * Callback MQTT (roda na task interna do esp-mqtt)
 * =============================================================================
 *
 * REGRA DE OURO: não bloqueia. Só enfileira e retorna. Se bloquear,
 * trava a recepção de mensagens MQTT inteira (PUBACK, PINGRESP, etc),
 * causando desconexão por keepalive.
 *
 * O primeiro argumento carrega o valor do campo "id" OU "burst_id" do
 * JSON de resultado. A comm_task decide qual é qual baseado no estado:
 *   - Em WAITING com pending_frame != NULL       → é image_id (single-shot)
 *   - Em WAITING com burst_id != 0               → é burst_id (burst)
 * ========================================================================== */

static void on_mqtt_result(uint32_t image_id, mqtt_result_t result)
{
    if (s_comm_msg_queue == NULL) {
        ESP_LOGW(TAG, "MQTT callback sem fila inicializada (bug?)");
        return;
    }

    comm_msg_t msg = {
        .type = COMM_MSG_RESULT,
        .data.result = {
            .image_id = image_id,
            .approved = (result == MQTT_RESULT_APPROVED),
        },
    };

    if (xQueueSend(s_comm_msg_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Fila comm cheia — resultado descartado "
                      "(id=%u, %s)",
                 (unsigned)image_id,
                 msg.data.result.approved ? "APROVADO" : "REPROVADO");
    }
}

/* =============================================================================
 * Forward declarations
 * ========================================================================== */

/* Tasks */
static void wifi_mqtt_task(void *arg);
static void camera_task(void *arg);
static void comm_task(void *arg);
static void actuator_task(void *arg);

/* Orquestração (comm_task) */
static void on_enter_state(comm_task_ctx_t *ctx, sm_state_t new_state);
static void process_comm_msg(comm_task_ctx_t *ctx, const comm_msg_t *msg);
static void handle_transitions(comm_task_ctx_t *ctx);
static TickType_t compute_state_timeout(comm_task_ctx_t *ctx);
static void check_state_timeouts(comm_task_ctx_t *ctx);

/* Envio de imagens (comum a single-shot e burst) */
static esp_err_t publish_image(uint32_t image_id,
                                uint32_t burst_id,   /* 0 = single-shot */
                                uint8_t position,    /* 0 = single-shot */
                                const uint8_t *data,
                                size_t len);
static void do_send_pending(comm_task_ctx_t *ctx);
static void do_send_burst(comm_task_ctx_t *ctx);

/* Helpers de burst */
static void burst_reset(comm_task_ctx_t *ctx);
static void burst_clear_slots(comm_task_ctx_t *ctx);

/* =============================================================================
 * main/tasks.c — PARTE 9b/3
 * =============================================================================
 * Conteúdo: mqtt_task, camera_task, actuator_task, publish_image, do_send_pending,
 *           do_send_burst, burst_reset, burst_release_all_frames
 * ========================================================================== */

/* =============================================================================
 * wifi_mqtt_task — monitora rede, emite NETWORK_READY / NETWORK_DOWN
 * =============================================================================
 *
 * Polling a cada 500 ms:
 *   - Lê wifi_is_connected() e mqtt_is_connected() (retorno rápido, só
 *     consulta event group).
 *   - Se o estado combinado (wifi && mqtt) mudou desde a última iteração,
 *     enfileira NETWORK_READY ou NETWORK_DOWN.
 *
 * Não reconecta nada — wifi.c (backoff exponencial) e mqtt.c (reconnect
 * automático do esp-mqtt) fazem isso. Esta task é apenas o "sensor de
 * estado" para a comm_task.
 *
 * Polling em vez de xEventGroupWaitBits: os dois event groups
 * (WIFI_CONNECTED_BIT e MQTT_CONNECTED_BIT) precisariam ser combinados,
 * e não há primitiva portátil para isso. O custo de duas consultas por
 * 500 ms é desprezível (~5 µs de CPU).
 * ========================================================================== */

static void wifi_mqtt_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "wifi_mqtt_task iniciada (core %d)", (int)xPortGetCoreID());

    bool was_up = false;

    while (true) {
        bool wifi_ok = wifi_is_connected();
        bool mqtt_ok = mqtt_is_connected();
        bool now_up  = wifi_ok && mqtt_ok;

        if (now_up != was_up) {
            comm_msg_t msg = {
                .type = now_up ? COMM_MSG_NETWORK_READY : COMM_MSG_NETWORK_DOWN,
            };

            /* Timeout zero: nunca bloqueia o monitor. Se a fila estiver
             * cheia, perdemos o evento — mas o próximo poll (500 ms) vai
             * reenviar se o estado continuar divergente. */
            if (xQueueSend(s_comm_msg_queue, &msg, 0) != pdTRUE) {
                ESP_LOGW(TAG, "Fila comm cheia — evento de rede perdido");
            } else if (now_up) {
                ESP_LOGI(TAG, "Rede UP (wifi=%d, mqtt=%d)",
                         (int)wifi_ok, (int)mqtt_ok);
            } else {
                ESP_LOGW(TAG, "Rede DOWN (wifi=%d, mqtt=%d)",
                         (int)wifi_ok, (int)mqtt_ok);
            }

            was_up = now_up;
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* =============================================================================
 * camera_task — atendendo comandos de captura
 * =============================================================================
 *
 * Estrutura IDÊNTICA ao fluxo single-shot anterior. A task não sabe se o
 * resultado será usado em burst ou em single-shot — quem orquestra é a
 * comm_task. Ela só:
 *
 *   1. Aguarda camera_cmd_t em s_camera_cmd_queue
 *   2. camera_capture()
 *   3. Se filtro habilitado: quality_analyze_jpeg()
 *   4. Enfileira COMM_MSG_CAMERA_FRAME / REJECTED / FAILED em s_comm_msg_queue
 *
 * Não faz delay. Não faz feedback visual. Não sabe do burst. Toda a
 * inteligência de sequência está na comm_task.
 * ========================================================================== */

static void camera_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "camera_task iniciada (core %d)", (int)xPortGetCoreID());

    while (true) {
        camera_cmd_t cmd;
        if (xQueueReceive(s_camera_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        ESP_LOGI(TAG, "Capturando frame...");

        camera_frame_t *frame = NULL;
        esp_err_t err = camera_capture(&frame);

        if (err != ESP_OK || frame == NULL) {
            ESP_LOGE(TAG, "Captura falhou: %s", esp_err_to_name(err));
            stats_set_last_error("CAPTURE_FAILED");

            comm_msg_t msg = { .type = COMM_MSG_CAMERA_FAILED };
            if (xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "Fila comm cheia — falha de captura perdida");
            }
            continue;
        }

#if CONFIG_LOCKMAXXING_QUALITY_FILTER_ENABLED
        /* Analisa o JPEG efetivo (o mesmo que seria enviado) */
        quality_metrics_t metrics;
        quality_result_t result = quality_analyze_jpeg(frame->buf, frame->len,
                                                       &metrics);

        stats_inc_captured();

        if (result != QUALITY_OK) {
            stats_inc_rejected_quality();
            stats_set_last_error(quality_result_name(result));
            ESP_LOGW(TAG, "Frame rejeitado: %s", quality_result_name(result));
            camera_release(frame);

            comm_msg_t msg = {
                .type = COMM_MSG_CAMERA_REJECTED,
                .data.rejection = {
                    .reason  = result,
                    .metrics = metrics,
                },
            };
            if (xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "Fila comm cheia — rejeição perdida");
            }
            continue;
        }

        stats_record_quality(metrics.brightness, metrics.sharpness);
        ESP_LOGI(TAG, "Frame aprovado: %u bytes (brilho=%.1f, nitidez=%.1f)",
                 (unsigned)frame->len,
                 metrics.brightness, metrics.sharpness);
#else
        stats_inc_captured();
        ESP_LOGI(TAG, "Frame capturado: %u×%u, %u bytes",
                 (unsigned)frame->width, (unsigned)frame->height,
                 (unsigned)frame->len);
#endif

        comm_msg_t msg = {
            .type = COMM_MSG_CAMERA_FRAME,
            .data.frame = frame,
        };
        if (xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "Fila comm cheia — frame descartado");
            camera_release(frame);
        }
        /* Se xQueueSend OK, ownership passou para comm_task. */
    }
}

/* =============================================================================
 * actuator_task — servo, buzzer, WS2812 por tipo de comando
 * =============================================================================
 *
 * Recebe actuator_cmd_t discriminado e despacha:
 *
 *   ACTUATOR_CMD_APPLY_RESULT  → actuators_apply_result()  (bloqueante ~3 s)
 *                                Ao final, envia COMM_MSG_APPLY_DONE.
 *
 *   ACTUATOR_CMD_PHOTO_FLASH   → actuators_photo_flash()   (bloqueante ~450 ms)
 *                                Sem mensagem de retorno — o LED já sinalizou
 *                                e o estado da SM é BURST_INTERVAL (a
 *                                comm_task está aguardando por timeout,
 *                                não por mensagem).
 *
 *   ACTUATOR_CMD_BURST_FAILED  → actuators_burst_failed_feedback()  (bloqueante ~4,4 s)
 *                                Ao final, envia COMM_MSG_BURST_FAILED_DONE
 *                                para a SM transitar BURST_FAILED → IDLE.
 * ========================================================================== */

static void actuator_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "actuator_task iniciada (core %d)", (int)xPortGetCoreID());

    while (true) {
        actuator_cmd_t cmd;
        if (xQueueReceive(s_actuator_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (cmd.type) {

        case ACTUATOR_CMD_APPLY_RESULT:
            ESP_LOGI(TAG, "Aplicando resultado: %s",
                     cmd.payload.result == ACTUATOR_RESULT_APPROVED
                         ? "APROVADO" : "REPROVADO");
            {
                esp_err_t err = actuators_apply_result(cmd.payload.result);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "actuators_apply_result falhou: %s",
                             esp_err_to_name(err));
                }
            }
            {
                comm_msg_t msg = { .type = COMM_MSG_APPLY_DONE };
                if (xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
                    ESP_LOGW(TAG, "Fila comm cheia — APPLY_DONE perdido");
                }
            }
            break;

        case ACTUATOR_CMD_PHOTO_FLASH:
            /* Feedback de captura. Não envia mensagem de volta — o
             * estado BURST_INTERVAL é governado por timeout. */
            actuators_photo_flash();
            break;

        case ACTUATOR_CMD_BURST_FAILED:
            ESP_LOGW(TAG, "Executando feedback de falha do burst");
            actuators_burst_failed_feedback();
            {
                comm_msg_t msg = { .type = COMM_MSG_BURST_FAILED_DONE };
                if (xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
                    ESP_LOGW(TAG, "Fila comm cheia — BURST_FAILED_DONE perdido");
                }
            }
            break;

        case ACTUATOR_CMD_REJECT_FLASH:
            actuators_reject_flash();
            break;

        default:
            ESP_LOGE(TAG, "actuator_cmd_t com tipo inválido: %d", (int)cmd.type);
            break;
        }
    }
}

/* =============================================================================
 * publish_image — envio puro de uma imagem (sem side-effects de estado)
 * =============================================================================
 *
 * Calcula o total de chunks, computa o HMAC (se configurado), publica o
 * /request e depois os chunks. NÃO libera o frame — o chamador é dono.
 * NÃO toca no estado da SM nem no contexto.
 *
 * Usada tanto por do_send_pending (single-shot) quanto por do_send_burst.
 * Isso garante comportamento idêntico de HMAC, logs e yield entre chunks,
 * sem duplicação.
 *
 * @param burst_id  0 → single-shot (JSON do /request sem "burst_id").
 * @param position  0..N-1 → burst; ignorado se burst_id == 0.
 * ========================================================================== */

static esp_err_t publish_image(uint32_t image_id,
                                uint32_t burst_id,
                                uint8_t position,
                                const uint8_t *data,
                                size_t len)
{
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Tamanho máximo de uma imagem (proteção contra overflow de uint16) */
    if (len > CONFIG_IMAGE_MAX_SIZE) {
        ESP_LOGE(TAG, "Imagem id=%u excede tamanho máximo (%zu > %d)",
                 (unsigned)image_id, len, CONFIG_IMAGE_MAX_SIZE);
        return ESP_ERR_INVALID_SIZE;
    }

    uint16_t total_chunks = (uint16_t)((len + CONFIG_MQTT_CHUNK_SIZE - 1)
                                        / CONFIG_MQTT_CHUNK_SIZE);

    /* HMAC (se habilitado) */
    char hmac_hex[65] = {0};
    if (hmac_auth_is_enabled()) {
        esp_err_t hres = hmac_sign_image(image_id, (uint32_t)len,
                                         total_chunks,
                                         data, len, hmac_hex);
        if (hres != ESP_OK) {
            ESP_LOGE(TAG, "HMAC falhou para id=%u: %s",
                     (unsigned)image_id, esp_err_to_name(hres));
            hmac_hex[0] = '\0';   /* envia sem assinatura; servidor decide */
        }
    }

    /* /request */
    esp_err_t err = mqtt_publish_request(image_id, burst_id, position,
                                          (uint32_t)len, total_chunks,
                                          hmac_hex);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_publish_request falhou id=%u: %s",
                 (unsigned)image_id, esp_err_to_name(err));
        return err;
    }

    /* Chunks */
    for (uint16_t i = 0; i < total_chunks; i++) {
        size_t offset    = (size_t)i * CONFIG_MQTT_CHUNK_SIZE;
        size_t remaining = len - offset;
        size_t chunk_len = (remaining > CONFIG_MQTT_CHUNK_SIZE)
                           ? CONFIG_MQTT_CHUNK_SIZE : remaining;

        err = mqtt_publish_chunk(image_id, i, total_chunks,
                                 data + offset, chunk_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Chunk %u/%u falhou (id=%u): %s",
                     (unsigned)(i + 1), (unsigned)total_chunks,
                     (unsigned)image_id, esp_err_to_name(err));
            return err;
        }

        /* Cede CPU a cada 5 chunks para não monopolizar o Core 0
         * (o esp-mqtt precisa processar PUBACKs e PINGRESP). */
        if ((i % 5) == 4) {
            taskYIELD();
        }
    }

    ESP_LOGI(TAG, "Imagem id=%u enviada%s",
             (unsigned)image_id,
             (burst_id != 0) ? " (burst)" : "");
    return ESP_OK;
}

/* =============================================================================
 * do_send_pending — envio do frame pendente (fluxo single-shot)
 * ==========================================================================
 *
 * Chamado por on_enter_state(SENDING) quando NÃO estamos em modo burst.
 * Usa ctx->pending_frame (que deve estar setado) e transita para WAITING
 * ou ERROR via SEND_OK / SEND_FAILED.
 * ========================================================================== */

static void do_send_pending(comm_task_ctx_t *ctx)
{
    if (ctx->pending_frame == NULL) {
        ESP_LOGE(TAG, "do_send_pending: sem pending_frame (bug)");
        sm_process_event(SM_EVENT_SEND_FAILED);
        return;
    }

    camera_frame_t *frame = ctx->pending_frame;
    uint32_t image_id = s_next_image_id++;
    ctx->pending_image_id = image_id;

    ESP_LOGI(TAG, "Enviando imagem id=%u: %u bytes, "
                  "%u chunks%s",
             (unsigned)image_id, (unsigned)frame->len,
             (unsigned)((frame->len + CONFIG_MQTT_CHUNK_SIZE - 1)
                        / CONFIG_MQTT_CHUNK_SIZE),
             hmac_auth_is_enabled() ? " (assinada)" : "");

    esp_err_t err = publish_image(image_id, 0, 0, frame->buf, frame->len);

    /* Libera o frame ANTES de emitir o evento — se algo der errado na
     * transição, não fica frame pendurado. */
    camera_release(frame);
    ctx->pending_frame = NULL;

    if (err == ESP_OK) {
        stats_inc_sent();
        sm_process_event(SM_EVENT_SEND_OK);
    } else {
        stats_inc_rejected_network();
        stats_set_last_error("SEND_FAILED");
        sm_process_event(SM_EVENT_SEND_FAILED);
    }
}

/* =============================================================================
 * do_send_burst — envio de todos os N frames do burst
 * ==========================================================================
 *
 * Chamado por on_enter_state(SENDING) quando estamos em modo burst
 * (ctx->burst_id != 0). Itera sobre burst_frames[0..N-1], publica cada
 * foto com o mesmo burst_id e position incremental.
 *
 * Em caso de falha no meio, libera TODOS os frames remanescentes e vai
 * para ERROR — as imagens já enviadas viram órfãs no broker, mas o
 * servidor descarta o burst incompleto por timeout (ou por contagem de
 * position).
 * ========================================================================== */

static void do_send_burst(comm_task_ctx_t *ctx)
{
    if (ctx->burst_id == 0) {
        ESP_LOGE(TAG, "do_send_burst: burst_id == 0 (bug de estado)");
        sm_process_event(SM_EVENT_SEND_FAILED);
        return;
    }

    ESP_LOGI(TAG, "Enviando burst_id=%u com %d imagens",
             (unsigned)ctx->burst_id, CONFIG_BURST_COUNT);

    for (uint8_t i = 0; i < CONFIG_BURST_COUNT; i++) {
        if (!s_burst_valid[i]) {
            ESP_LOGE(TAG, "do_send_burst: foto %u inválida — abortando", i);
            goto fail;
        }

        uint32_t image_id = s_next_image_id++;
        size_t   off      = (size_t)i * CONFIG_BURST_FRAME_MAX_BYTES;

        ESP_LOGI(TAG, "  Foto %u/%u: image_id=%u, %u bytes",
                 (unsigned)(i + 1), (unsigned)CONFIG_BURST_COUNT,
                 (unsigned)image_id, (unsigned)s_burst_lens[i]);

        esp_err_t err = publish_image(image_id, ctx->burst_id, i,
                                       s_burst_arena + off,
                                       s_burst_lens[i]);

        /* Marca o slot como livre mesmo em falha — o dado está corrompido
         * ou foi enviado; em ambos os casos, o slot deve ser reutilizável
         * no próximo burst. */
        s_burst_valid[i] = false;

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Envio da foto %u/%u falhou — abortando burst",
                     (unsigned)(i + 1), (unsigned)CONFIG_BURST_COUNT);
            goto fail;
        }

        stats_inc_sent();
    }

    ESP_LOGI(TAG, "Burst_id=%u enviado com sucesso", (unsigned)ctx->burst_id);
    sm_process_event(SM_EVENT_SEND_OK);
    return;

fail:
    burst_clear_slots(ctx);
    stats_inc_rejected_network();
    stats_set_last_error("BURST_SEND_FAILED");
    sm_process_event(SM_EVENT_SEND_FAILED);
}

/* =============================================================================
 * burst_reset — reseta os campos de burst do contexto
 * ==========================================================================
 *
 * Chamado em on_enter_state(IDLE) para garantir que o próximo burst
 * comece limpo. NÃO libera frames — se houver algum pendurado, é bug
 * (on_enter_state(BURST_FAILED)/ERROR já devem ter chamado
 * burst_release_all_frames).
 * ========================================================================== */

static void burst_reset(comm_task_ctx_t *ctx)
{
    ctx->burst_id            = 0;
    ctx->burst_index         = 0;
    ctx->burst_waiting_retry = false;
    ctx->burst_all_captured  = false;
    ctx->burst_start_tick    = 0;
    memset(ctx->burst_attempts, 0, sizeof(ctx->burst_attempts));
    memset(s_burst_valid, 0, sizeof(s_burst_valid));
}

/* *********************  DESATUALIZADO  *********************************
 * =============================================================================
 * burst_release_all_frames — libera frames pendentes do burst
 * ==========================================================================
 *
 * Chamado em on_enter_state(BURST_FAILED) e em on_enter_state(ERROR) quando
 * o burst estava em andamento. Também é chamado em do_send_burst.fail.
 * Idempotente (frames já liberados têm ponteiro NULL e são ignorados).
 * ========================================================================== */

static void burst_clear_slots(comm_task_ctx_t *ctx)
{
    (void)ctx;   /* ctx não é mais necessário; mantido por simetria */
    memset(s_burst_valid, 0, sizeof(s_burst_valid));
}

/* =============================================================================
 * main/tasks.c — PARTE 9c/3
 * =============================================================================
 * Conteúdo: on_enter_state, process_comm_msg, check_state_timeouts,
 *           compute_state_timeout, handle_transitions, comm_task,
 *           tasks_start_all, tasks_trigger_capture, tasks_get_queue_stats
 * ========================================================================== */

/* =============================================================================
 * on_enter_state — ações de entrada de cada estado
 * ==========================================================================
 *
 * Chamado por handle_transitions APÓS state_start_tick já ter sido
 * atualizado. Pode emitir eventos de SM (transições encadeadas); o
 * chamador (handle_transitions) lida com isso em loop.
 * ========================================================================== */

static void on_enter_state(comm_task_ctx_t *ctx, sm_state_t new_state)
{
    /* Espelha o estado no LED (padrão default). Estados de burst sobrescrevem
     * via led_status_set_raw quando querem uma cor mais específica. */
    led_status_set(new_state);

    switch (new_state) {

    case SM_STATE_INIT:
        break;

    case SM_STATE_IDLE:
        /* Fim de um burst bem-sucedido: contabiliza. burst_id só está setado
         * aqui se o burst chegou ao fim (BURST_FAILED reseta antes de IDLE). */
        if (ctx->burst_id != 0) {
            stats_inc_burst_completed();
            ESP_LOGI(TAG, "Burst_id=%u concluído com sucesso",
                     (unsigned)ctx->burst_id);
        }
        /* Limpa contexto de burst. Idempotente. */
        burst_reset(ctx);
        break;

    case SM_STATE_CAPTURING:
        /* Fluxo single-shot: enfileira captura */
        {
            camera_cmd_t cmd = { .reserved = 0 };
            if (xQueueSend(s_camera_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGE(TAG, "Fila da câmera cheia — não foi possível capturar");
                sm_process_event(SM_EVENT_CAPTURE_FAILED);
            }
        }
        break;

    case SM_STATE_SENDING:
        /* Despacha para o fluxo correto baseado em burst_id.
         * Ambas as funções são SÍNCRONAS: ao retornar, a SM já está em
         * WAITING (sucesso) ou ERROR (falha), e handle_transitions vai
         * processar a transição encadeada. */
        if (ctx->burst_id != 0) {
            do_send_burst(ctx);
        } else {
            do_send_pending(ctx);
        }
        break;

    case SM_STATE_WAITING:
        /* Nada — timeout controla */
        break;

    case SM_STATE_APPLYING:
        /* Feedback visual imediato via WS2812. O atuador também seta a cor
         * (em actuators_apply_result), mas fazer aqui garante que a cor
         * aparece antes de o atuador acordar. */
        if (ctx->pending_apply_approved) {
            led_status_set_raw(0, 200, 0);   /* verde brilhante */
        } else {
            led_status_set_raw(200, 0, 0);   /* vermelho brilhante */
        }
        {
            actuator_cmd_t cmd = {
                .type = ACTUATOR_CMD_APPLY_RESULT,
                .payload.result = ctx->pending_apply_approved
                                  ? ACTUATOR_RESULT_APPROVED
                                  : ACTUATOR_RESULT_REJECTED,
            };
            if (xQueueSend(s_actuator_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGE(TAG, "Fila do atuador cheia — abortando");
                sm_process_event(SM_EVENT_ABORT);
            }
        }
        break;

    case SM_STATE_ERROR:
        /* Defesa: libera qualquer frame pendurado (single-shot ou burst) */
        if (ctx->pending_frame != NULL) {
            ESP_LOGW(TAG, "pending_frame em ERROR — liberando");
            camera_release(ctx->pending_frame);
            ctx->pending_frame = NULL;
        }
        burst_clear_slots(ctx);
        break;

    /* =========================================================================
     * Estados de burst
     * ====================================================================== */

    case SM_STATE_BURST_CAPTURING:
        /* Início de um novo burst? (burst_id == 0 é a sentinela) */
        if (ctx->burst_id == 0) {
            ctx->burst_id            = s_next_burst_id++;
            ctx->burst_index         = 0;
            ctx->burst_start_tick    = xTaskGetTickCount();
            ctx->burst_waiting_retry = false;
            ctx->burst_all_captured  = false;
            memset(ctx->burst_attempts, 0, sizeof(ctx->burst_attempts));
            ESP_LOGI(TAG, "Iniciando burst_id=%u com %d fotos",
                     (unsigned)ctx->burst_id, CONFIG_BURST_COUNT);
        } else {
            ESP_LOGI(TAG, "Capturando foto %u/%u do burst_id=%u",
                     (unsigned)(ctx->burst_index + 1),
                     (unsigned)CONFIG_BURST_COUNT,
                     (unsigned)ctx->burst_id);
        }

        /* LED em W (branco) — aguardando captura.
         * led_status_set() no topo já mapeia BURST_CAPTURING → W via
         * pattern_for_state(). Reforço via raw não é necessário. */

        /* Enfileira captura */
        {
            camera_cmd_t cmd = { .reserved = 0 };
            if (xQueueSend(s_camera_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGE(TAG, "Fila da câmera cheia — abortando burst");
                sm_process_event(SM_EVENT_BURST_FAILED);
            }
        }
        break;

    case SM_STATE_BURST_INTERVAL:
        /* Nada a fazer. O timeout decide o próximo evento:
         *   - waiting_retry=true  → BURST_RETRY_PHOTO (500 ms)
         *   - waiting_retry=false + all_captured=true  → BURST_ALL_DONE (3 s)
         *   - waiting_retry=false + all_captured=false → BURST_NEXT_PHOTO (3 s)
         * LED continua em W (padrão de pattern_for_state). */
        break;

    case SM_STATE_BURST_FAILED:
        ESP_LOGW(TAG, "Burst_id=%u FALHOU — executando feedback",
                 (unsigned)ctx->burst_id);
        stats_inc_burst_failed();

        /* Libera quaisquer frames capturados antes da falha */
        burst_clear_slots(ctx);

        /* Enfileira feedback no atuador. Ao terminar, ele envia
         * COMM_MSG_BURST_FAILED_DONE, que dispara SM_EVENT_BURST_FAILED_DONE
         * e transita para IDLE. */
        {
            actuator_cmd_t cmd = {
                .type = ACTUATOR_CMD_BURST_FAILED,
            };
            if (xQueueSend(s_actuator_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGE(TAG, "Fila do atuador cheia — BURST_FAILED_DONE "
                              "será perdido, SM travará até watchdog");
                /* Não há um bom fallback: sem o feedback, a SM não sai
                 * de BURST_FAILED. O watchdog (10 s) reinicia a placa. */
            }
        }

        /* Reseta o burst_id IMEDIATAMENTE para que on_enter_state(IDLE)
         * não contabilize este burst como "completed". */
        ctx->burst_id = 0;
        break;

    default:
        break;
    }
}

/* =============================================================================
 * process_comm_msg — traduz mensagens em eventos da SM
 * ==========================================================================
 *
 * Pode emitir transições. handle_transitions() as processa em seguida.
 * A desambiguação entre single-shot e burst é feita aqui, baseada no
 * estado atual (sm_get_state) e no conteúdo do contexto.
 * ========================================================================== */

static void process_comm_msg(comm_task_ctx_t *ctx, const comm_msg_t *msg)
{
    sm_state_t state = sm_get_state();

    switch (msg->type) {

    case COMM_MSG_NETWORK_READY:
        sm_process_event(SM_EVENT_NETWORK_READY);
        break;

    case COMM_MSG_NETWORK_DOWN:
        sm_process_event(SM_EVENT_NETWORK_DOWN);
        break;

    case COMM_MSG_CAMERA_FRAME:
        /* --- Fluxo single-shot --- */
        if (state == SM_STATE_CAPTURING) {
            if (ctx->pending_frame == NULL) {
                ctx->pending_frame = msg->data.frame;
                sm_process_event(SM_EVENT_CAPTURE_OK);
            } else {
                ESP_LOGW(TAG, "Frame inesperado em CAPTURING (pending != NULL) "
                              "— descarta");
                camera_release(msg->data.frame);
            }
            break;
        }
        /* --- Fluxo burst --- */
        if (state == SM_STATE_BURST_CAPTURING) {
            if (ctx->burst_index >= CONFIG_BURST_COUNT ||
                s_burst_valid[ctx->burst_index]) {
                ESP_LOGW(TAG, "Frame inesperado em BURST_CAPTURING "
                              "(index=%u, valid=%d) — descarta",
                         (unsigned)ctx->burst_index,
                         (int)s_burst_valid[ctx->burst_index]);
                camera_release(msg->data.frame);
                break;
            }
            if (msg->data.frame->len > CONFIG_BURST_FRAME_MAX_BYTES) {
                ESP_LOGE(TAG, "Frame %u bytes > slot %d bytes — "
                              "abortando burst",
                         (unsigned)msg->data.frame->len,
                         CONFIG_BURST_FRAME_MAX_BYTES);
                camera_release(msg->data.frame);
                sm_process_event(SM_EVENT_BURST_FAILED);
                break;
            }

            uint8_t slot = ctx->burst_index;
            size_t  off  = (size_t)slot * CONFIG_BURST_FRAME_MAX_BYTES;

            /* Copia bytes para a arena e libera o FB IMEDIATAMENTE.
             * Este é o ponto central da correção: sem este release,
             * o driver fica sem framebuffers e a próxima captura
             * dá timeout. */
            memcpy(s_burst_arena + off,
                   msg->data.frame->buf,
                   msg->data.frame->len);
            s_burst_lens[slot]    = msg->data.frame->len;
            s_burst_widths[slot]  = (uint16_t)msg->data.frame->width;
            s_burst_heights[slot] = (uint16_t)msg->data.frame->height;
            s_burst_valid[slot]   = true;

            camera_release(msg->data.frame);

            ctx->burst_index++;
            if (ctx->burst_index >= CONFIG_BURST_COUNT) {
                ctx->burst_all_captured = true;
            }
            ctx->burst_waiting_retry = false;

            /* Feedback visual (beep + piscada em C) */
            {
                actuator_cmd_t act_cmd = { .type = ACTUATOR_CMD_PHOTO_FLASH };
                if (xQueueSend(s_actuator_cmd_queue, &act_cmd,
                               pdMS_TO_TICKS(100)) != pdTRUE) {
                    ESP_LOGW(TAG, "Fila do atuador cheia — feedback da "
                                  "foto %u perdido", (unsigned)(slot + 1));
                }
            }
            sm_process_event(SM_EVENT_BURST_CAPTURE_OK);
            break;
        }
        /* Fora de qualquer estado de captura: descarta */
        ESP_LOGW(TAG, "Frame recebido em estado %s — descarta",
                 sm_get_state_name(state));
        camera_release(msg->data.frame);
        break;

    case COMM_MSG_CAMERA_FAILED:
        stats_set_last_error("CAPTURE_FAILED");
        if (state == SM_STATE_BURST_CAPTURING) {
            ESP_LOGW(TAG, "Falha de captura durante burst — abortando");
            sm_process_event(SM_EVENT_BURST_FAILED);
        } else {
            sm_process_event(SM_EVENT_CAPTURE_FAILED);
        }
        break;

    case COMM_MSG_CAMERA_REJECTED:
        stats_inc_rejected_quality();
        stats_set_last_error(quality_result_name(msg->data.rejection.reason));

        if (state == SM_STATE_BURST_CAPTURING) {
            uint8_t idx = ctx->burst_index;
            if (idx < CONFIG_BURST_COUNT) {
                ctx->burst_attempts[idx]++;
                ESP_LOGW(TAG, "Foto %u/%u rejeitada (%s, tentativa %u/%u)",
                         (unsigned)(idx + 1), (unsigned)CONFIG_BURST_COUNT,
                         quality_result_name(msg->data.rejection.reason),
                         (unsigned)ctx->burst_attempts[idx],
                         (unsigned)CONFIG_BURST_MAX_ATTEMPTS_PER_PHOTO);

                if (ctx->burst_attempts[idx] >=
                    CONFIG_BURST_MAX_ATTEMPTS_PER_PHOTO) {
                    ESP_LOGW(TAG, "Limite de tentativas esgotado na foto %u "
                                  "— abortando burst",
                             (unsigned)(idx + 1));
                    /* NÃO enfileira reject flash — o BURST_FAILED já vai
                     * enfileirar ACTUATOR_CMD_BURST_FAILED. Enfileirar
                     * os dois encheria a fila (QUEUE_LEN=2). */
                    sm_process_event(SM_EVENT_BURST_FAILED);
                    break;
                }
            }
            /* Retry vai acontecer — sinaliza ao usuário */
            {
                actuator_cmd_t act_cmd = { .type = ACTUATOR_CMD_REJECT_FLASH };
                if (xQueueSend(s_actuator_cmd_queue, &act_cmd,
                               pdMS_TO_TICKS(100)) != pdTRUE) {
                    ESP_LOGW(TAG, "Fila do atuador cheia — feedback de "
                                  "rejeição perdido");
                }
            }
            ctx->burst_waiting_retry = true;
            sm_process_event(SM_EVENT_BURST_CAPTURE_REJECTED);
        } else {
            sm_process_event(SM_EVENT_CAPTURE_REJECTED);
        }
        break;

    case COMM_MSG_RESULT:
        if (state != SM_STATE_WAITING) {
            ESP_LOGW(TAG, "Resultado fora de WAITING (estado=%s) — descarta",
                     sm_get_state_name(state));
            break;
        }
        /* Desambiguação: em burst, o servidor devolve burst_id em "id".
         * Em single-shot, devolve image_id. */
        if (ctx->burst_id != 0) {
            if (msg->data.result.image_id != ctx->burst_id) {
                ESP_LOGW(TAG, "Resultado para burst_id=%u, esperando burst_id=%u "
                              "— inválido",
                         (unsigned)msg->data.result.image_id,
                         (unsigned)ctx->burst_id);
                stats_set_last_error("RESULT_INVALID");
                sm_process_event(SM_EVENT_RESULT_INVALID);
                break;
            }
        } else {
            if (msg->data.result.image_id != ctx->pending_image_id) {
                ESP_LOGW(TAG, "Resultado para id=%u, esperando id=%u — inválido",
                         (unsigned)msg->data.result.image_id,
                         (unsigned)ctx->pending_image_id);
                stats_set_last_error("RESULT_INVALID");
                sm_process_event(SM_EVENT_RESULT_INVALID);
                break;
            }
        }

        /* Resultado válido */
        stats_set_last_result(msg->data.result.approved);
        ctx->pending_apply_approved = msg->data.result.approved;
        sm_process_event(msg->data.result.approved
                         ? SM_EVENT_RESULT_APPROVED
                         : SM_EVENT_RESULT_REJECTED);
        break;

    case COMM_MSG_APPLY_DONE:
        sm_process_event(SM_EVENT_APPLY_DONE);
        break;

    case COMM_MSG_BURST_FAILED_DONE:
        if (state == SM_STATE_BURST_FAILED) {
            sm_process_event(SM_EVENT_BURST_FAILED_DONE);
        } else {
            ESP_LOGW(TAG, "BURST_FAILED_DONE recebido em %s — descarta",
                     sm_get_state_name(state));
        }
        break;

    case COMM_MSG_TRIGGER_CAPTURE:
        /* Trigger externo (botão, HTTP). Decide por macro qual trigger
         * emitir. Em estado != IDLE, o evento é ignorado pela SM. */
#ifdef SINGLE_SHOT
        sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
#else
        sm_process_event(SM_EVENT_TRIGGER_BURST);
#endif
        break;

    default:
        ESP_LOGW(TAG, "Mensagem desconhecida: %d", (int)msg->type);
        break;
    }
}

/* =============================================================================
 * compute_state_timeout — quanto tempo bloqueia no xQueueReceive
 * ==========================================================================
 *
 * Chamado a cada iteração. Retorna ticks até o timeout do estado atual
 * ou portMAX_DELAY se o estado não tem timeout (aguarda mensagem).
 * ========================================================================== */

static TickType_t compute_state_timeout(comm_task_ctx_t *ctx)
{
    TickType_t now     = xTaskGetTickCount();
    TickType_t elapsed = now - ctx->state_start_tick;
    TickType_t timeout_ticks;

    switch (sm_get_state()) {
    case SM_STATE_IDLE:
        timeout_ticks = pdMS_TO_TICKS(CONFIG_CAPTURE_INTERVAL_MS);
        break;
    case SM_STATE_CAPTURING:
        timeout_ticks = pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS);
        break;
    case SM_STATE_WAITING:
        timeout_ticks = pdMS_TO_TICKS(CONFIG_MQTT_RESULT_TIMEOUT_MS);
        break;
    case SM_STATE_APPLYING:
        timeout_ticks = pdMS_TO_TICKS(TASKS_APPLY_TIMEOUT_MS);
        break;
    case SM_STATE_ERROR:
        timeout_ticks = pdMS_TO_TICKS(TASKS_ERROR_RECOVERY_MS);
        break;

    case SM_STATE_BURST_CAPTURING:
        timeout_ticks = pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS);
        break;

    case SM_STATE_BURST_INTERVAL:
        /* Retry tem 500 ms; próxima foto tem 3 s (defaults). */
        if (ctx->burst_waiting_retry) {
            timeout_ticks = pdMS_TO_TICKS(CONFIG_BURST_RETRY_INTERVAL_MS);
        } else {
            timeout_ticks = pdMS_TO_TICKS(CONFIG_BURST_INTERVAL_MS);
        }
        break;

    case SM_STATE_BURST_FAILED:
        /* Governado por mensagem do atuador, não por timeout */
        return portMAX_DELAY;

    default:
        return portMAX_DELAY;
    }

    return (elapsed >= timeout_ticks) ? 0 : (timeout_ticks - elapsed);
}

/* =============================================================================
 * check_state_timeouts — verifica timeouts e emite eventos sintetizados
 * ========================================================================== */

static void check_state_timeouts(comm_task_ctx_t *ctx)
{
    TickType_t now     = xTaskGetTickCount();
    TickType_t elapsed = now - ctx->state_start_tick;

    sm_state_t state = sm_get_state();

    /* -------------------------------------------------------------------------
     * Timeout global de proteção do burst (45 s por padrão).
     * Verificado ANTES do timeout do estado — se estourou o global,
     * abortamos independentemente do timeout específico do estado.
     * ---------------------------------------------------------------------- */
    if (state == SM_STATE_BURST_CAPTURING || state == SM_STATE_BURST_INTERVAL) {
        if (ctx->burst_start_tick != 0) {
            TickType_t burst_elapsed = now - ctx->burst_start_tick;
            if (burst_elapsed >= pdMS_TO_TICKS(CONFIG_BURST_TIMEOUT_MS)) {
                ESP_LOGE(TAG, "Timeout global do burst (%d ms) — abortando",
                         CONFIG_BURST_TIMEOUT_MS);
                sm_process_event(SM_EVENT_BURST_FAILED);
                return;
            }
        }
    }

    switch (state) {

    case SM_STATE_IDLE:
        if (elapsed >= pdMS_TO_TICKS(CONFIG_CAPTURE_INTERVAL_MS)) {
            if (is_ota_busy()) {
                ctx->state_start_tick = now;
                break;
            }
            if (mqtt_is_connected()) {
                ESP_LOGI(TAG, "Timer de captura expirou — disparando ciclo");
#ifdef SINGLE_SHOT
                sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
#else
                sm_process_event(SM_EVENT_TRIGGER_BURST);
#endif
            } else {
                ESP_LOGD(TAG, "Timer expirou mas MQTT offline — adiando");
                ctx->state_start_tick = now;
            }
        }
        break;

    case SM_STATE_CAPTURING:
        if (elapsed >= pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Timeout aguardando frame da câmera");
            stats_set_last_error("CAPTURE_TIMEOUT");
            sm_process_event(SM_EVENT_CAPTURE_TIMEOUT);
        }
        break;

    case SM_STATE_WAITING:
        if (elapsed >= pdMS_TO_TICKS(CONFIG_MQTT_RESULT_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Timeout aguardando resultado do servidor");
            stats_set_last_error("RESULT_TIMEOUT");
            sm_process_event(SM_EVENT_RESULT_TIMEOUT);
        }
        break;

    case SM_STATE_APPLYING:
        if (elapsed >= pdMS_TO_TICKS(TASKS_APPLY_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Timeout aguardando actuator_task");
            stats_set_last_error("APPLY_TIMEOUT");
            sm_process_event(SM_EVENT_ABORT);
        }
        break;

    case SM_STATE_ERROR:
        if (elapsed >= pdMS_TO_TICKS(TASKS_ERROR_RECOVERY_MS)) {
            ESP_LOGI(TAG, "Recuperação concluída: ERROR → IDLE");
            sm_process_event(SM_EVENT_RESET);
        }
        break;

    case SM_STATE_BURST_CAPTURING:
        if (elapsed >= pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Timeout aguardando frame do burst");
            stats_set_last_error("BURST_CAPTURE_TIMEOUT");
            sm_process_event(SM_EVENT_BURST_FAILED);
        }
        break;

    case SM_STATE_BURST_INTERVAL: {
        TickType_t wait_ticks = ctx->burst_waiting_retry
                                ? pdMS_TO_TICKS(CONFIG_BURST_RETRY_INTERVAL_MS)
                                : pdMS_TO_TICKS(CONFIG_BURST_INTERVAL_MS);
        if (elapsed >= wait_ticks) {
            if (ctx->burst_all_captured) {
                ESP_LOGI(TAG, "Todas as fotos capturadas — indo para SENDING");
                sm_process_event(SM_EVENT_BURST_ALL_DONE);
            } else if (ctx->burst_waiting_retry) {
                ESP_LOGI(TAG, "Retry da foto %u/%u",
                         (unsigned)(ctx->burst_index + 1),
                         (unsigned)CONFIG_BURST_COUNT);
                sm_process_event(SM_EVENT_BURST_RETRY_PHOTO);
            } else {
                ESP_LOGI(TAG, "Próxima foto do burst (%u/%u)",
                         (unsigned)(ctx->burst_index + 1),
                         (unsigned)CONFIG_BURST_COUNT);
                sm_process_event(SM_EVENT_BURST_NEXT_PHOTO);
            }
        }
        break;
    }

    case SM_STATE_BURST_FAILED:
        /* Só sai via BURST_FAILED_DONE (mensagem do atuador) */
        break;

    default:
        break;
    }
}

/* =============================================================================
 * handle_transitions — consome transições encadeadas
 * ==========================================================================
 *
 * Executa on_enter_state() para cada transição. Se on_enter_state()
 * emitir mais transições, o loop continua. safety=5 protege contra
 * loop infinito.
 * ========================================================================== */

static void handle_transitions(comm_task_ctx_t *ctx)
{
    int safety = 5;

    while (sm_get_state() != ctx->last_state) {
        if (safety-- <= 0) {
            ESP_LOGE(TAG, "Loop de transições não convergiu — forçando ERROR");
            sm_process_event(SM_EVENT_ABORT);
            ctx->last_state = sm_get_state();
            ctx->state_start_tick = xTaskGetTickCount();
            return;
        }

        sm_state_t new_state = sm_get_state();
        ctx->last_state       = new_state;
        ctx->state_start_tick = xTaskGetTickCount();
        on_enter_state(ctx, new_state);
    }
}

/* =============================================================================
 * comm_task — orquestrador
 * ========================================================================== */

static void comm_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "comm_task iniciada (core %d)", (int)xPortGetCoreID());

    sm_init();
    s_comm_ctx.last_state       = SM_STATE_INIT;
    s_comm_ctx.state_start_tick = xTaskGetTickCount();

    while (true) {
        /* OTA em andamento: aborta qualquer ciclo de captura e dorme */
        if (is_ota_busy()) {
            sm_state_t cur = sm_get_state();
            if (cur != SM_STATE_INIT && cur != SM_STATE_IDLE &&
                cur != SM_STATE_ERROR) {
                ESP_LOGW(TAG, "OTA ativa — abortando ciclo (estado=%s)",
                         sm_get_state_name(cur));
                if (s_comm_ctx.pending_frame != NULL) {
                    camera_release(s_comm_ctx.pending_frame);
                    s_comm_ctx.pending_frame = NULL;
                }
                burst_clear_slots(&s_comm_ctx);
                sm_process_event(SM_EVENT_ABORT);
                handle_transitions(&s_comm_ctx);
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* 1) Bloqueia pela duração do timeout do estado atual */
        TickType_t wait = compute_state_timeout(&s_comm_ctx);

        /* 2) Aguarda mensagem (ou timeout) */
        comm_msg_t msg;
        if (xQueueReceive(s_comm_msg_queue, &msg, wait) == pdTRUE) {
            process_comm_msg(&s_comm_ctx, &msg);
        }

        /* 3) Checa timeouts do estado (pode emitir eventos) */
        check_state_timeouts(&s_comm_ctx);

        /* 4) Consome transições pendentes */
        handle_transitions(&s_comm_ctx);
    }
}

/* =============================================================================
 * API pública
 * ========================================================================== */

esp_err_t tasks_start_all(void)
{
    if (s_started) {
        ESP_LOGW(TAG, "tasks_start_all() chamada novamente — ignorando");
        return ESP_OK;
    }

    /* Filas estáticas */
    s_camera_cmd_queue = xQueueCreateStatic(
        TASKS_CAMERA_CMD_QUEUE_LEN, sizeof(camera_cmd_t),
        s_camera_cmd_storage, &s_camera_cmd_queue_static);
    if (s_camera_cmd_queue == NULL) {
        ESP_LOGE(TAG, "Falha ao criar s_camera_cmd_queue");
        return ESP_ERR_NO_MEM;
    }

    s_comm_msg_queue = xQueueCreateStatic(
        TASKS_COMM_MSG_QUEUE_LEN, sizeof(comm_msg_t),
        s_comm_msg_storage, &s_comm_msg_queue_static);
    if (s_comm_msg_queue == NULL) {
        ESP_LOGE(TAG, "Falha ao criar s_comm_msg_queue");
        return ESP_ERR_NO_MEM;
    }

    s_actuator_cmd_queue = xQueueCreateStatic(
        TASKS_ACTUATOR_CMD_QUEUE_LEN, sizeof(actuator_cmd_t),
        s_actuator_cmd_storage, &s_actuator_cmd_queue_static);
    if (s_actuator_cmd_queue == NULL) {
        ESP_LOGE(TAG, "Falha ao criar s_actuator_cmd_queue");
        return ESP_ERR_NO_MEM;
    }

    /* Aloca a arena de burst em PSRAM. Feita uma única vez. */
    size_t arena_bytes = (size_t)CONFIG_BURST_COUNT
                         * CONFIG_BURST_FRAME_MAX_BYTES;
    s_burst_arena = heap_caps_malloc(arena_bytes, MALLOC_CAP_SPIRAM);
    if (s_burst_arena == NULL) {
        ESP_LOGE(TAG, "Falha ao alocar arena de burst (%zu B)", arena_bytes);
        return ESP_ERR_NO_MEM;
    }
    memset(s_burst_arena, 0, arena_bytes);
    memset(s_burst_valid, 0, sizeof(s_burst_valid));
    ESP_LOGI(TAG, "Arena de burst: %d slots × %d KB = %zu KB em PSRAM",
             CONFIG_BURST_COUNT, CONFIG_BURST_FRAME_MAX_BYTES / 1024,
             arena_bytes / 1024);

    /* Callback de resultado MQTT */
    esp_err_t err = mqtt_set_result_callback(on_mqtt_result);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_set_result_callback() falhou: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* Tasks pinadas */
    TaskHandle_t h;

    h = xTaskCreateStaticPinnedToCore(
        wifi_mqtt_task, "wifi_mqtt",
        CONFIG_TASK_WIFI_MQTT_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_WIFI_MQTT_PRIO,
        s_wifi_mqtt_stack, &s_wifi_mqtt_task_static,
        CONFIG_TASK_WIFI_MQTT_CORE);
    if (h == NULL) { ESP_LOGE(TAG, "Falha em wifi_mqtt_task"); return ESP_ERR_NO_MEM; }

    h = xTaskCreateStaticPinnedToCore(
        camera_task, "camera",
        CONFIG_TASK_CAMERA_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_CAMERA_PRIO,
        s_camera_stack, &s_camera_task_static,
        CONFIG_TASK_CAMERA_CORE);
    if (h == NULL) { ESP_LOGE(TAG, "Falha em camera_task"); return ESP_ERR_NO_MEM; }

    h = xTaskCreateStaticPinnedToCore(
        comm_task, "comm",
        CONFIG_TASK_COMM_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_COMM_PRIO,
        s_comm_stack, &s_comm_task_static,
        CONFIG_TASK_COMM_CORE);
    if (h == NULL) { ESP_LOGE(TAG, "Falha em comm_task"); return ESP_ERR_NO_MEM; }

    h = xTaskCreateStaticPinnedToCore(
        actuator_task, "actuator",
        CONFIG_TASK_ACTUATOR_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_ACTUATOR_PRIO,
        s_actuator_stack, &s_actuator_task_static,
        CONFIG_TASK_ACTUATOR_CORE);
    if (h == NULL) { ESP_LOGE(TAG, "Falha em actuator_task"); return ESP_ERR_NO_MEM; }

    s_started = true;
    ESP_LOGI(TAG, "Todas as 4 tasks iniciadas");
    return ESP_OK;
}

esp_err_t tasks_trigger_capture(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    comm_msg_t msg = { .type = COMM_MSG_TRIGGER_CAPTURE };
    return (xQueueSend(s_comm_msg_queue, &msg, 0) == pdTRUE)
           ? ESP_OK
           : ESP_ERR_TIMEOUT;
}

void tasks_get_queue_stats(tasks_queue_stats_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_comm_msg_queue != NULL) {
        out->comm_msg_depth    = (uint32_t)uxQueueMessagesWaiting(s_comm_msg_queue);
        out->comm_msg_capacity = (uint32_t)TASKS_COMM_MSG_QUEUE_LEN;
    }
    if (s_camera_cmd_queue != NULL) {
        out->camera_cmd_depth = (uint32_t)uxQueueMessagesWaiting(s_camera_cmd_queue);
    }
    if (s_actuator_cmd_queue != NULL) {
        out->actuator_cmd_depth = (uint32_t)uxQueueMessagesWaiting(s_actuator_cmd_queue);
    }
}