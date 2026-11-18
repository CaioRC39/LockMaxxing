/* =============================================================================
 * main/actuators.h — Controle dos atuadores (servo e buzzer)
 * =============================================================================
 *
 * Hardware controlado:
 *   - Buzzer ativo (GPIO 3): liga/desliga digital
 *   - Servo SG90 (GPIO 21): PWM via LEDC timer 1, canal 1
 *
 * O LED verde/vermelho discretos foram removidos. Toda a sinalização
 * visual usa o WS2812 onboard (ver led_status.h). Este módulo chama
 * led_status_flash_and_set() para o feedback de captura do burst.
 *
 * O servo usa LEDC_TIMER_1 / LEDC_CHANNEL_1 porque o driver da câmera
 * ocupa TIMER_0/CHANNEL_0 para o XCLK. Essa separação é obrigatória
 * (ver config.h).
 *
 * CONTEXTO DE USO:
 *   - actuators_init() / actuators_self_test(): app_main, sem concorrência
 *   - actuators_apply_result(): actuator_task, ~3 s bloqueante (single-shot)
 *   - actuators_photo_flash(): actuator_task, ~500 ms bloqueante (burst)
 *   - actuators_burst_failed_feedback(): actuator_task, ~4,4 s bloqueante (burst)
 *   - Setters individuais: apenas actuator_task (self-test/diagnóstico)
 *
 * Thread-safety: as funções chamam led_status_* e GPIO, ambos internamente
 * protegidos. O servo é acessado apenas por actuator_task (comunicação
 * via fila), então não há race no LEDC.
 *
 * Compatível com ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef ACTUATORS_H
#define ACTUATORS_H

#include <stdint.h>
#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Tipos públicos
 * -------------------------------------------------------------------------- */

/*
 * Resultado de uma "análise" a ser materializado pelos atuadores no fluxo
 * single-shot. No fluxo burst, o resultado agregado chega por
 * COMM_MSG_RESULT e a actuator_task chama actuators_apply_result() uma
 * única vez ao final do burst.
 */
typedef enum {
    ACTUATOR_RESULT_APPROVED = 0,
    ACTUATOR_RESULT_REJECTED = 1,
} actuator_result_t;

/* -----------------------------------------------------------------------------
 * Ciclo de vida
 * -------------------------------------------------------------------------- */

/**
 * @brief Inicializa o buzzer (GPIO) e o canal LEDC do servo.
 *
 * Deve ser chamada uma única vez em app_main(). Requer led_status_init()
 * já ter sido chamada (o self-test usa o WS2812 como feedback).
 *
 * @return ESP_OK em sucesso.
 *         ESP_FAIL se gpio_config ou ledc_config falhar.
 */
esp_err_t actuators_init(void);

/**
 * @brief Executa uma sequência curta de self-test (~1 s).
 *
 * Pisca o WS2812 verde, depois vermelho, toca o buzzer 100 ms, e faz o
 * servo ir para 0° → 180° → 0°. Bloqueia a task chamadora.
 *
 * @return ESP_OK se tudo completou.
 */
esp_err_t actuators_self_test(void);

/* -----------------------------------------------------------------------------
 * Ações de alto nível — fluxo single-shot
 * -------------------------------------------------------------------------- */

/**
 * @brief Materializa o resultado de uma análise (modo single-shot).
 *
 * Bloqueia ~3 s. Chamada pela actuator_task ao receber
 * ACTUATOR_CMD_APPLY_RESULT.
 *
 * Sequência APROVADO: servo sweep (0°→180°→hold→0°) + WS2812 verde
 * Sequência REPROVADO: buzzer 3 s + WS2812 vermelho
 *
 * @param result  ACTUATOR_RESULT_APPROVED ou ACTUATOR_RESULT_REJECTED.
 *
 * @return ESP_OK em sucesso.
 *         ESP_ERR_INVALID_ARG se result inválido.
 *         ESP_ERR_INVALID_STATE se actuators_init() não foi chamada.
 */
esp_err_t actuators_apply_result(actuator_result_t result);

/**
 * @brief Desliga tudo imediatamente (servo em HOME, buzzer off, WS2812 off).
 *
 * Não bloqueia exceto pelo tempo de movimento do servo.
 *
 * @return ESP_OK.
 */
esp_err_t actuators_all_off(void);

/* -----------------------------------------------------------------------------
 * Feedback do modo burst
 * --------------------------------------------------------------------------
 *
 * Chamadas pela actuator_task quando recebe ACTUATOR_CMD_PHOTO_FLASH ou
 * ACTUATOR_CMD_BURST_FAILED. Bloqueiam a actuator_task durante a execução,
 * mas a captura em si (camera_task) continua em paralelo — a actuator_task
 * não participa do fluxo de captura.
 * -------------------------------------------------------------------------- */

/**
 * @brief Feedback de captura bem-sucedida (uma foto do burst).
 *
 * Sequência:
 *   1. Beep curto (CONFIG_BURST_QUICK_BEEP_MS)
 *   2. Pisca o WS2812 em C (laranja) CONFIG_BURST_FLASH_COUNT vezes
 *      com CONFIG_BURST_FLASH_ON_MS aceso / CONFIG_BURST_FLASH_OFF_MS
 *      apagado entre elas
 *   3. Deixa o WS2812 fixo em W (branco) para aguardar a próxima foto
 *
 * Bloqueia por ~(QUICK_BEEP_MS + FLASH_COUNT × (ON+OFF) + overhead).
 * Com defaults: ~100 + 2×(100+100) + ~50 = ~450 ms.
 */
void actuators_photo_flash(void);

/**
 * @brief Feedback de falha do burst (filtro esgotou, timeout global, etc.).
 *
 * Sequência:
 *   1. Beep longo (CONFIG_BURST_FAILED_BEEP_MS)
 *   2. Pisca o WS2812 em vermelho CONFIG_BURST_FAILED_FLASH_COUNT vezes
 *      com CONFIG_BURST_FAILED_FLASH_ON_MS aceso / OFF_MS apagado
 *   3. Deixa o WS2812 apagado
 *
 * Bloqueia por ~(FAILED_BEEP_MS + FAILED_FLASH_COUNT × (ON+OFF)).
 * Com defaults: ~2000 + 6×(200+200) = ~4,4 s.
 *
 * Após esta função retornar, a actuator_task enfileira
 * COMM_MSG_BURST_FAILED_DONE para a máquina de estados transicionar
 * BURST_FAILED → IDLE.
 */
void actuators_burst_failed_feedback(void);

/**
 * @brief Feedback de rejeição de uma foto (filtro rejeitou, vai retentar).
 *
 * Beep curto + piscada vermelha 1× rápida, depois volta a W (branco).
 * Distinto do feedback de captura OK (laranja) e do feedback de falha
 * do burst (vermelho 6× + beep longo).
 */
void actuators_reject_flash(void);

/* -----------------------------------------------------------------------------
 * Controle individual (diagnóstico dentro da actuator_task)
 * -------------------------------------------------------------------------- */

esp_err_t actuators_set_buzzer(bool on);
esp_err_t actuators_set_servo_angle(uint8_t degrees);

#ifdef __cplusplus
}
#endif

#endif /* ACTUATORS_H */