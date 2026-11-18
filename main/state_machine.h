/* =============================================================================
 * main/state_machine.h — Máquina de estados do fluxo geral
 * =============================================================================
 *
 * Autômato passivo que rastreia onde o sistema está no ciclo.
 *
 * Existem DOIS fluxos possíveis, escolhidos em COMPILE-TIME por macro
 * (ver main/config.h §0):
 *
 *   SINGLE_SHOT definido:
 *     INIT → IDLE → CAPTURING → SENDING → WAITING → APPLYING → IDLE
 *                        ↓ (falhas)
 *                      ERROR → IDLE
 *
 *   SINGLE_SHOT indefinido (padrão, modo burst):
 *     INIT → IDLE → BURST_CAPTURING ⇄ BURST_INTERVAL → SENDING →
 *           WAITING → APPLYING → IDLE
 *                        ↓ (falhas de captura/filtro/timeout)
 *                   BURST_FAILED → IDLE
 *
 * O fluxo single-shot permanece no firmware para depuração — o
 * comportamento é idêntico ao projeto original antes do burst.
 *
 * CARACTERÍSTICAS DO DESIGN:
 *
 *   - Função PURA: recebe evento, decide estado. Não bloqueia, não aloca,
 *     não chama APIs de hardware, não toca em MQTT.
 *
 *   - Sem timeout interno: quem controla tempo é a comm_task, com
 *     xQueueReceive(timeout). Ao expirar, ela sintetiza o evento e passa
 *     para sm_process_event().
 *
 *   - Sem concorrência: chamada apenas pela comm_task.
 *
 *   - Sem ações: as AÇÕES (capturar, enviar, acionar atuador) são
 *     executadas pela comm_task, comparando sm_get_state() com o que
 *     acabou de receber. A máquina de estados só decide o estado.
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef STATE_MACHINE_H
#define STATE_MACHINE_H

#include <stdint.h>
#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Estados
 * --------------------------------------------------------------------------
 *
 * Estados do fluxo SINGLE-SHOT (valores 0..6, preservados por compatibilidade):
 *
 *   SM_STATE_INIT      — antes da rede estar pronta (boot)
 *   SM_STATE_IDLE      — ocioso, aguardando trigger
 *   SM_STATE_CAPTURING — pediu imagem à camera_task, aguardando frame
 *   SM_STATE_SENDING   — publicando chunks ao broker
 *   SM_STATE_WAITING   — enviou tudo, aguardando resposta em /result
 *   SM_STATE_APPLYING  — resultado recebido, actuator_task executando
 *   SM_STATE_ERROR     — erro recuperável, aguardando RESET
 *
 * Estados do fluxo BURST (valores 7..9):
 *
 *   SM_STATE_BURST_CAPTURING — capturando a foto [burst_index] do burst
 *   SM_STATE_BURST_INTERVAL  — aguardando delay entre fotos (3 s) ou
 *                              entre retries (500 ms), dependendo de
 *                              ctx->burst_waiting_retry
 *   SM_STATE_BURST_FAILED    — burst abortado, executando feedback de
 *                              falha (beep longo + N piscadas vermelhas)
 *                              antes de retornar a IDLE
 *
 * Por que não há APPROVED/REJECTED como estados:
 *   São EVENTOS (RESULT_APPROVED/RESULT_REJECTED), não estados. Depois
 *   do resultado, o sistema entra em APPLYING para executar a sequência,
 *   e volta a IDLE.
 * -------------------------------------------------------------------------- */

typedef enum {
    /* Fluxo single-shot (preservados) */
    SM_STATE_INIT             = 0,
    SM_STATE_IDLE             = 1,
    SM_STATE_CAPTURING        = 2,
    SM_STATE_SENDING          = 3,
    SM_STATE_WAITING          = 4,
    SM_STATE_APPLYING         = 5,
    SM_STATE_ERROR            = 6,

    /* Fluxo burst (novos) */
    SM_STATE_BURST_CAPTURING  = 7,
    SM_STATE_BURST_INTERVAL   = 8,
    SM_STATE_BURST_FAILED     = 9,
} sm_state_t;

/* -----------------------------------------------------------------------------
 * Eventos
 * --------------------------------------------------------------------------
 *
 * Eventos marcados como [SS] só são emitidos no fluxo single-shot.
 * Eventos marcados como [BU] só são emitidos no fluxo burst.
 * Eventos sem marca são comuns aos dois fluxos.
 *
 * Os valores 0..15 foram preservados para compatibilidade com qualquer
 * código que já logue o evento por número (não é o caso hoje, mas é
 * seguro manter).
 * -------------------------------------------------------------------------- */

typedef enum {
    /* ---- Comuns ---- */
    SM_EVENT_NETWORK_READY    = 0,   /* Wi-Fi + MQTT conectados */
    SM_EVENT_NETWORK_DOWN     = 1,   /* perda de rede */
    SM_EVENT_ABORT            = 14,  /* desligamento ou reboot iminente */
    SM_EVENT_RESET            = 13,  /* ERROR → IDLE (após delay) */

    /* ---- Single-shot [SS] ---- */
    SM_EVENT_TRIGGER_CAPTURE  = 2,   /* IDLE → CAPTURING */
    SM_EVENT_CAPTURE_OK       = 3,   /* CAPTURING → SENDING */
    SM_EVENT_CAPTURE_FAILED   = 4,   /* CAPTURING → ERROR */
    SM_EVENT_CAPTURE_TIMEOUT  = 5,   /* CAPTURING → ERROR */
    SM_EVENT_SEND_OK          = 6,   /* SENDING → WAITING */
    SM_EVENT_SEND_FAILED      = 7,   /* SENDING → ERROR */
    SM_EVENT_RESULT_APPROVED  = 8,   /* WAITING → APPLYING */
    SM_EVENT_RESULT_REJECTED  = 9,   /* WAITING → APPLYING */
    SM_EVENT_RESULT_TIMEOUT   = 10,  /* WAITING → ERROR */
    SM_EVENT_RESULT_INVALID   = 11,  /* WAITING → ERROR */
    SM_EVENT_APPLY_DONE       = 12,  /* APPLYING → IDLE */
    SM_EVENT_CAPTURE_REJECTED = 15,  /* CAPTURING → IDLE (filtro) */

    /* ---- Burst [BU] ---- */
    /*
     * Fluxo feliz:
     *   IDLE --[TRIGGER_BURST]--> BURST_CAPTURING
     *   BURST_CAPTURING --[BURST_CAPTURE_OK]--> BURST_INTERVAL
     *   BURST_INTERVAL --[BURST_NEXT_PHOTO]--> BURST_CAPTURING
     *   ...
     *   BURST_INTERVAL --[BURST_ALL_DONE]--> SENDING
     *   SENDING --[SEND_OK]--> WAITING
     *   WAITING --[RESULT_APPROVED/REJECTED]--> APPLYING
     *   APPLYING --[APPLY_DONE]--> IDLE
     *
     * Retry de filtro (foto N rejeitada):
     *   BURST_CAPTURING --[BURST_CAPTURE_REJECTED]--> BURST_INTERVAL
     *   BURST_INTERVAL --[BURST_RETRY_PHOTO]--> BURST_CAPTURING
     *
     * Falha do burst (filtro esgota, timeout global, captura falha):
     *   BURST_CAPTURING/BURST_INTERVAL --[BURST_FAILED]--> BURST_FAILED
     *   BURST_FAILED --[BURST_FAILED_DONE]--> IDLE
     */
    SM_EVENT_TRIGGER_BURST          = 16,  /* IDLE → BURST_CAPTURING */
    SM_EVENT_BURST_CAPTURE_OK       = 17,  /* BURST_CAPTURING → BURST_INTERVAL */
    SM_EVENT_BURST_CAPTURE_REJECTED = 18,  /* BURST_CAPTURING → BURST_INTERVAL (retry) */
    SM_EVENT_BURST_NEXT_PHOTO       = 19,  /* BURST_INTERVAL → BURST_CAPTURING (próxima foto) */
    SM_EVENT_BURST_RETRY_PHOTO      = 20,  /* BURST_INTERVAL → BURST_CAPTURING (mesma foto) */
    SM_EVENT_BURST_ALL_DONE         = 21,  /* BURST_INTERVAL → SENDING */
    SM_EVENT_BURST_FAILED           = 22,  /* BURST_CAPTURING/BURST_INTERVAL → BURST_FAILED */
    SM_EVENT_BURST_FAILED_DONE      = 23,  /* BURST_FAILED → IDLE */
} sm_event_t;

/* -----------------------------------------------------------------------------
 * Ciclo de vida
 * -------------------------------------------------------------------------- */

/**
 * @brief Inicializa a máquina de estados em SM_STATE_INIT.
 *
 * Chamar UMA vez em app_main(), antes de qualquer sm_process_event().
 * Idempotente.
 *
 * @return ESP_OK.
 */
esp_err_t sm_init(void);

/* -----------------------------------------------------------------------------
 * Processamento de eventos
 * -------------------------------------------------------------------------- */

/**
 * @brief Processa um evento e retorna o (possivelmente novo) estado.
 *
 * Evento inválido para o estado atual → loga warning e mantém estado.
 *
 * @param event  Evento recebido.
 *
 * @return Estado APÓS o processamento.
 */
sm_state_t sm_process_event(sm_event_t event);

/* -----------------------------------------------------------------------------
 * Consulta de estado
 * -------------------------------------------------------------------------- */

/**
 * @brief Retorna o estado atual. Não bloqueia.
 */
sm_state_t sm_get_state(void);

/**
 * @brief Nome legível do estado (para log).
 *
 * Ex: "IDLE", "BURST_CAPTURING". "UNKNOWN" para valores inválidos.
 */
const char *sm_get_state_name(sm_state_t state);

/**
 * @brief Nome legível do evento (para log).
 *
 * Ex: "TRIGGER_BURST". "UNKNOWN" para valores inválidos.
 */
const char *sm_get_event_name(sm_event_t event);

/* -----------------------------------------------------------------------------
 * Reset forçado
 * -------------------------------------------------------------------------- */

/**
 * @brief Força o estado para SM_STATE_IDLE.
 *
 * Usado em abortos controlados. Loga a transição.
 *
 * @return ESP_OK.
 */
esp_err_t sm_force_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* STATE_MACHINE_H */