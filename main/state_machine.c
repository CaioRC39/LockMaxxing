/* =============================================================================
 * main/state_machine.c — Implementação da máquina de estados
 * =============================================================================
 *
 * Função pura: recebe evento, decide o novo estado, loga a transição.
 * NÃO bloqueia, NÃO aloca, NÃO chama APIs de hardware.
 *
 * Quem executa ações é a comm_task, que:
 *   1. Recebe evento via fila (ou timeout)
 *   2. Chama sm_process_event()
 *   3. Compara sm_get_state() para decidir a próxima ação
 *
 * A ÚNICA diretiva de compilação condicional está no case SM_STATE_IDLE,
 * onde o trigger aceito depende do modo (SINGLE_SHOT ou burst). Isso
 * garante que o firmware não aceite o trigger "errado" por engano. Os
 * demais estados são compilados sempre, mesmo que inalcançáveis no modo
 * atual — não causam bug, apenas código não usado.
 *
 * Thread-safety: chamada apenas pela comm_task. Sem locks.
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#include <stddef.h>

#include "esp_log.h"

#include "config.h"
#include "state_machine.h"

static const char *TAG = CONFIG_LOG_TAG_STATE;

/* -----------------------------------------------------------------------------
 * Estado atual
 * -------------------------------------------------------------------------- */

static sm_state_t s_current_state = SM_STATE_INIT;

/* -----------------------------------------------------------------------------
 * Tabelas de nomes (para logging)
 * --------------------------------------------------------------------------
 *
 * Designated initializers garantem que o índice coincide com o valor do
 * enum. Tamanho inferido pelo compilador (maior índice + 1).
 * -------------------------------------------------------------------------- */

static const char *const k_state_names[] = {
    [SM_STATE_INIT]            = "INIT",
    [SM_STATE_IDLE]            = "IDLE",
    [SM_STATE_CAPTURING]       = "CAPTURING",
    [SM_STATE_SENDING]         = "SENDING",
    [SM_STATE_WAITING]         = "WAITING",
    [SM_STATE_APPLYING]        = "APPLYING",
    [SM_STATE_ERROR]           = "ERROR",
    [SM_STATE_BURST_CAPTURING] = "BURST_CAPTURING",
    [SM_STATE_BURST_INTERVAL]  = "BURST_INTERVAL",
    [SM_STATE_BURST_FAILED]    = "BURST_FAILED",
};

static const char *const k_event_names[] = {
    [SM_EVENT_NETWORK_READY]           = "NETWORK_READY",
    [SM_EVENT_NETWORK_DOWN]            = "NETWORK_DOWN",
    [SM_EVENT_TRIGGER_CAPTURE]         = "TRIGGER_CAPTURE",
    [SM_EVENT_CAPTURE_OK]              = "CAPTURE_OK",
    [SM_EVENT_CAPTURE_FAILED]          = "CAPTURE_FAILED",
    [SM_EVENT_CAPTURE_TIMEOUT]         = "CAPTURE_TIMEOUT",
    [SM_EVENT_SEND_OK]                 = "SEND_OK",
    [SM_EVENT_SEND_FAILED]             = "SEND_FAILED",
    [SM_EVENT_RESULT_APPROVED]         = "RESULT_APPROVED",
    [SM_EVENT_RESULT_REJECTED]         = "RESULT_REJECTED",
    [SM_EVENT_RESULT_TIMEOUT]          = "RESULT_TIMEOUT",
    [SM_EVENT_RESULT_INVALID]          = "RESULT_INVALID",
    [SM_EVENT_APPLY_DONE]              = "APPLY_DONE",
    [SM_EVENT_RESET]                   = "RESET",
    [SM_EVENT_ABORT]                   = "ABORT",
    [SM_EVENT_CAPTURE_REJECTED]        = "CAPTURE_REJECTED",
    [SM_EVENT_TRIGGER_BURST]           = "TRIGGER_BURST",
    [SM_EVENT_BURST_CAPTURE_OK]        = "BURST_CAPTURE_OK",
    [SM_EVENT_BURST_CAPTURE_REJECTED]  = "BURST_CAPTURE_REJECTED",
    [SM_EVENT_BURST_NEXT_PHOTO]        = "BURST_NEXT_PHOTO",
    [SM_EVENT_BURST_RETRY_PHOTO]       = "BURST_RETRY_PHOTO",
    [SM_EVENT_BURST_ALL_DONE]          = "BURST_ALL_DONE",
    [SM_EVENT_BURST_FAILED]            = "BURST_FAILED",
    [SM_EVENT_BURST_FAILED_DONE]       = "BURST_FAILED_DONE",
};

/* -----------------------------------------------------------------------------
 * Nomes para log
 * -------------------------------------------------------------------------- */

const char *sm_get_state_name(sm_state_t state)
{
    size_t n = sizeof(k_state_names) / sizeof(k_state_names[0]);
    if ((size_t)state < n && k_state_names[state] != NULL) {
        return k_state_names[state];
    }
    return "UNKNOWN";
}

const char *sm_get_event_name(sm_event_t event)
{
    size_t n = sizeof(k_event_names) / sizeof(k_event_names[0]);
    if ((size_t)event < n && k_event_names[event] != NULL) {
        return k_event_names[event];
    }
    return "UNKNOWN";
}

/* -----------------------------------------------------------------------------
 * Ciclo de vida e consulta
 * -------------------------------------------------------------------------- */

esp_err_t sm_init(void)
{
    s_current_state = SM_STATE_INIT;
    ESP_LOGI(TAG, "Máquina de estados inicializada em %s",
             sm_get_state_name(s_current_state));
    return ESP_OK;
}

sm_state_t sm_get_state(void)
{
    return s_current_state;
}

esp_err_t sm_force_idle(void)
{
    sm_state_t old = s_current_state;
    s_current_state = SM_STATE_IDLE;

    if (old != SM_STATE_IDLE) {
        ESP_LOGW(TAG, "FORCE IDLE: %s → IDLE", sm_get_state_name(old));
    }
    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Processamento de eventos
 * --------------------------------------------------------------------------
 *
 * Estrutura: switch (estado_atual) → switch (evento) → transição.
 *
 * A diretiva #ifdef SINGLE_SHOT aparece apenas em IDLE (trigger) e no
 * bloco de retorno para estados de burst, garantindo que o trigger certo
 * seja aceito em cada modo.
 * -------------------------------------------------------------------------- */

sm_state_t sm_process_event(sm_event_t event)
{
    sm_state_t old_state = s_current_state;
    sm_state_t new_state = old_state;

    switch (old_state) {

    /* =========================================================================
     * INIT — aguardando rede pronta
     * ====================================================================== */
    case SM_STATE_INIT:
        switch (event) {
        case SM_EVENT_NETWORK_READY:
            new_state = SM_STATE_IDLE;
            break;

        case SM_EVENT_NETWORK_DOWN:
            ESP_LOGW(TAG, "Rede caiu em INIT — continuando a aguardar");
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em INIT — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * IDLE — ocioso, espera trigger (single-shot ou burst, conforme compilação)
     * ====================================================================== */
    case SM_STATE_IDLE:
        switch (event) {
#ifdef SINGLE_SHOT
        case SM_EVENT_TRIGGER_CAPTURE:
            new_state = SM_STATE_CAPTURING;
            break;
#else
        case SM_EVENT_TRIGGER_BURST:
            new_state = SM_STATE_BURST_CAPTURING;
            break;
#endif

        case SM_EVENT_NETWORK_DOWN:
            ESP_LOGW(TAG, "Rede caiu em IDLE — reconexão automática em curso");
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em IDLE — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * CAPTURING — fluxo single-shot, camera_task acionado
     * ====================================================================== */
    case SM_STATE_CAPTURING:
        switch (event) {
        case SM_EVENT_CAPTURE_OK:
            new_state = SM_STATE_SENDING;
            break;

        case SM_EVENT_CAPTURE_FAILED:
            ESP_LOGW(TAG, "Falha na captura — indo para ERROR");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_CAPTURE_TIMEOUT:
            ESP_LOGW(TAG, "Timeout na captura — indo para ERROR");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_CAPTURE_REJECTED:
            ESP_LOGW(TAG, "Frame rejeitado pelo filtro de qualidade — "
                          "voltando a IDLE");
            new_state = SM_STATE_IDLE;
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em CAPTURING — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * SENDING — publicando chunks (comum aos dois fluxos)
     * ====================================================================== */
    case SM_STATE_SENDING:
        switch (event) {
        case SM_EVENT_SEND_OK:
            new_state = SM_STATE_WAITING;
            break;

        case SM_EVENT_SEND_FAILED:
            ESP_LOGW(TAG, "Falha no envio — indo para ERROR");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_NETWORK_DOWN:
            ESP_LOGW(TAG, "Rede caiu durante envio — abortando");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em SENDING — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * WAITING — aguardando resultado (comum aos dois fluxos)
     * ====================================================================== */
    case SM_STATE_WAITING:
        switch (event) {
        case SM_EVENT_RESULT_APPROVED:
            ESP_LOGI(TAG, "Resultado: APROVADO");
            new_state = SM_STATE_APPLYING;
            break;

        case SM_EVENT_RESULT_REJECTED:
            ESP_LOGI(TAG, "Resultado: REPROVADO");
            new_state = SM_STATE_APPLYING;
            break;

        case SM_EVENT_RESULT_TIMEOUT:
            ESP_LOGW(TAG, "Timeout aguardando resultado — indo para ERROR");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_RESULT_INVALID:
            ESP_LOGW(TAG, "Resposta inválida (id/burst_id diferente ou "
                          "JSON malformado) — indo para ERROR");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_NETWORK_DOWN:
            ESP_LOGW(TAG, "Rede caiu aguardando resultado — abortando");
            new_state = SM_STATE_ERROR;
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em WAITING — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * APPLYING — actuator_task executando sequência (comum aos dois fluxos)
     * ====================================================================== */
    case SM_STATE_APPLYING:
        switch (event) {
        case SM_EVENT_APPLY_DONE:
            new_state = SM_STATE_IDLE;
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_ERROR;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em APPLYING — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * ERROR — estado transitório; aguarda RESET
     * ====================================================================== */
    case SM_STATE_ERROR:
        switch (event) {
        case SM_EVENT_RESET:
            new_state = SM_STATE_IDLE;
            break;

        case SM_EVENT_ABORT:
            ESP_LOGW(TAG, "ABORT em ERROR — ignorando (já em ERROR)");
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em ERROR — ignorando "
                          "(precisa de RESET)", sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * BURST_CAPTURING — capturando a foto [burst_index]
     * ======================================================================
     * Rede caiu não aborta o burst (ele é local). Se a rede estiver fora
     * no SENDING subsequente, essa transição é que falha — não esta.
     * ====================================================================== */
    case SM_STATE_BURST_CAPTURING:
        switch (event) {
        case SM_EVENT_BURST_CAPTURE_OK:
            /* Foto capturada e aceita pelo filtro → aguardar intervalo */
            new_state = SM_STATE_BURST_INTERVAL;
            break;

        case SM_EVENT_BURST_CAPTURE_REJECTED:
            /* Foto rejeitada pelo filtro → retry no BURST_INTERVAL,
             * que decidirá (pelo ctx) se é retry ou próxima foto. */
            new_state = SM_STATE_BURST_INTERVAL;
            break;

        case SM_EVENT_BURST_FAILED:
            /* Falha irrecuperável do burst (filtro esgotou tentativas,
             * captura falhou, timeout de captura, timeout global). */
            ESP_LOGW(TAG, "Burst abortado em BURST_CAPTURING — indo para "
                          "BURST_FAILED");
            new_state = SM_STATE_BURST_FAILED;
            break;

        case SM_EVENT_NETWORK_DOWN:
            /* Burst é local — não depende de rede. Ignora. */
            ESP_LOGW(TAG, "Rede caiu durante captura de burst — ignorando");
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_BURST_FAILED;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em BURST_CAPTURING — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * BURST_INTERVAL — aguardando delay (entre fotos ou entre retries)
     * ======================================================================
     * O contexto (comm_task) decide qual evento emitir ao final do delay:
     *   - BURST_NEXT_PHOTO   → próxima foto do burst
     *   - BURST_RETRY_PHOTO  → retry da mesma foto (rejeitada pelo filtro)
     *   - BURST_ALL_DONE     → última foto foi aceita, ir para SENDING
     * ====================================================================== */
    case SM_STATE_BURST_INTERVAL:
        switch (event) {
        case SM_EVENT_BURST_NEXT_PHOTO:
            new_state = SM_STATE_BURST_CAPTURING;
            break;

        case SM_EVENT_BURST_RETRY_PHOTO:
            new_state = SM_STATE_BURST_CAPTURING;
            break;

        case SM_EVENT_BURST_ALL_DONE:
            ESP_LOGI(TAG, "Todas as fotos do burst capturadas — indo para "
                          "SENDING");
            new_state = SM_STATE_SENDING;
            break;

        case SM_EVENT_BURST_FAILED:
            ESP_LOGW(TAG, "Burst abortado em BURST_INTERVAL — indo para "
                          "BURST_FAILED");
            new_state = SM_STATE_BURST_FAILED;
            break;

        case SM_EVENT_NETWORK_DOWN:
            ESP_LOGW(TAG, "Rede caiu durante intervalo de burst — ignorando");
            break;

        case SM_EVENT_ABORT:
            new_state = SM_STATE_BURST_FAILED;
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em BURST_INTERVAL — ignorando",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * BURST_FAILED — executando feedback de falha (beep longo + piscadas)
     * ======================================================================
     * A permanência neste estado é controlada pelo atuador: quando o
     * feedback termina, ele enfileira COMM_MSG_BURST_FAILED_DONE, que a
     * comm_task converte em SM_EVENT_BURST_FAILED_DONE. Só então a SM
     * volta para IDLE.
     *
     * Não faz sentido abortar daqui — já estamos no estado de falha.
     * ====================================================================== */
    case SM_STATE_BURST_FAILED:
        switch (event) {
        case SM_EVENT_BURST_FAILED_DONE:
            ESP_LOGI(TAG, "Feedback de falha concluído — voltando a IDLE");
            new_state = SM_STATE_IDLE;
            break;

        case SM_EVENT_ABORT:
            ESP_LOGW(TAG, "ABORT em BURST_FAILED — ignorando "
                          "(já em falha)");
            break;

        default:
            ESP_LOGW(TAG, "Evento %s inválido em BURST_FAILED — ignorando "
                          "(precisa de BURST_FAILED_DONE)",
                     sm_get_event_name(event));
            break;
        }
        break;

    /* =========================================================================
     * Estado corrompido — não deveria acontecer
     * ====================================================================== */
    default:
        ESP_LOGE(TAG, "Estado interno corrompido: %d — forçando ERROR",
                 (int)old_state);
        new_state = SM_STATE_ERROR;
        break;
    }

    /* -------------------------------------------------------------------------
     * Log e commit da transição
     * ---------------------------------------------------------------------- */

    if (new_state != old_state) {
        ESP_LOGI(TAG, "TRANSITION: %s --[%s]--> %s",
                 sm_get_state_name(old_state),
                 sm_get_event_name(event),
                 sm_get_state_name(new_state));
        s_current_state = new_state;
    }

    return s_current_state;
}