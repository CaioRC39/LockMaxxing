/* =============================================================================
 * main/led_status.h — LED de status WS2812 (GPIO 48)
 * =============================================================================
 *
 * Mapeia o estado da máquina de estados para uma cor/padrão no LED RGB
 * onboard. Uma task dedicada (prioridade 1) executa os padrões de blink
 * sem bloquear nenhuma outra task.
 *
 * Uso:
 *   led_status_init();                    // uma vez, em app_main
 *   led_status_set(SM_STATE_IDLE);        // a cada transição da SM
 *   led_status_set_ota_active(true);      // durante OTA
 *   led_status_set_raw(200, 0, 0);        // cor ad-hoc (diagnóstico)
 *
 * Feedback bloqueante (modo burst):
 *   led_status_flash_and_set(&LARANJA, &BRANCO, 100, 100, 2);
 *
 * Thread-safety: todas as funções públicas são seguras de chamar de
 * qualquer task. O estado interno é protegido por spinlock.
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef LED_STATUS_H
#define LED_STATUS_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "state_machine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Tipo público de cor RGB (0-255 por canal, antes do brilho global)
 * -------------------------------------------------------------------------- */

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} led_status_color_t;

/* -----------------------------------------------------------------------------
 * Ciclo de vida
 * -------------------------------------------------------------------------- */

/**
 * @brief Inicializa o driver RMT e cria a task de animação.
 *
 * Deve ser chamada UMA vez em app_main(), antes de actuators_init()
 * (o self-test usa led_status_set_raw() para piscar verde/vermelho).
 *
 * @return ESP_OK em sucesso.
 *         ESP_ERR_NO_MEM se a task ou o driver não puderem ser criados.
 */
esp_err_t led_status_init(void);

/* -----------------------------------------------------------------------------
 * Estado e cor
 * -------------------------------------------------------------------------- */

/**
 * @brief Define o estado atual para o LED refletir.
 *
 * Não bloqueia. A task de animação aplica a cor/padrão no próximo ciclo
 * (≤ 50 ms). Também limpa qualquer override de raw/flash em andamento.
 */
void led_status_set(sm_state_t state);

/**
 * @brief Sobrepõe o LED para o padrão de OTA (roxo piscando rápido).
 *
 * Chamado quando uma OTA começa. Tem prioridade sobre o estado da SM
 * até ser desativado.
 */
void led_status_set_ota_active(bool active);

/**
 * @brief Força uma cor RGB específica (diagnóstico).
 *
 * Substitui o estado da SM até led_status_set() ser chamada de novo.
 */
void led_status_set_raw(uint8_t r, uint8_t g, uint8_t b);

/* -----------------------------------------------------------------------------
 * Feedback bloqueante (pisca N vezes + retorno a uma cor)
 * --------------------------------------------------------------------------
 *
 * Usado pelo modo burst para:
 *   - Após captura aceita: 2 piscadas em laranja (C) + retorno a branco (W)
 *   - Falha do burst:      6 piscadas em vermelho + retorno a apagado
 *
 * A função bloqueia a task chamadora (actuator_task), que já tolera
 * bloqueios longos (o servo sweep dura ~3 s). A task de LED é suspensa
 * durante o flash (flag interna s_flash_in_progress), garantindo que ela
 * não sobrescreva as cores no meio do padrão.
 * -------------------------------------------------------------------------- */

/**
 * @brief Pisca o LED N vezes em `color` e depois fixa em `return_color`.
 *
 * Bloqueia a task chamadora por (on_ms + off_ms) × count + overhead
 * (tipicamente 2×50 ms para as transições).
 *
 * @param color         Cor das piscadas.
 * @param return_color  Cor aplicada ao final (LED fica fixo nela até
 *                      próximo led_status_set ou próximo flash).
 * @param on_ms         Tempo aceso de cada piscada.
 * @param off_ms        Tempo apagado entre piscadas.
 * @param count         Número de piscadas.
 */
void led_status_flash_and_set(const led_status_color_t *color,
                              const led_status_color_t *return_color,
                              uint32_t on_ms,
                              uint32_t off_ms,
                              uint32_t count);

#ifdef __cplusplus
}
#endif

#endif /* LED_STATUS_H */