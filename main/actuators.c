/* =============================================================================
 * main/actuators.c — Servo e buzzer (LED delegado ao WS2812)
 * ========================================================================== */

#include <stdbool.h>
#include <stdint.h>

#include "esp_log.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config.h"
#include "led_status.h"
#include "actuators.h"

static const char *TAG = CONFIG_LOG_TAG_ACTUATOR;

static bool g_initialized = false;

/* ============================================================================
 * Helpers
 * ========================================================================== */

//static esp_err_t gpio_write(int pin, bool on, int active_level)
//{
//    return gpio_set_level((gpio_num_t)pin, on ? active_level : !active_level);
//}

static uint32_t angle_to_duty(uint8_t degrees)
{
    if (degrees > 180) degrees = 180;
    uint32_t range = CONFIG_SERVO_DUTY_MAX - CONFIG_SERVO_DUTY_MIN;
    return CONFIG_SERVO_DUTY_MIN + ((uint32_t)degrees * range / 180U);
}

static esp_err_t servo_set_duty(uint32_t duty)
{
    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE,
                                  CONFIG_SERVO_CHANNEL, duty);
    if (err != ESP_OK) {
        return err;
    }
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_SERVO_CHANNEL);
}

/* ============================================================================
 * Buzzer — mecanismo de notas (freq dinâmica + sequência)
 * ============================================================================
 *
 * Padrão importado de zelda.c: cada nota é um par (freq, duração). Para
 * cada nota ajusta-se a frequência do timer LEDC, liga-se o canal,
 * espera-se a duração e desliga-se com pausa staccato. A melodia do
 * Zelda NÃO é usada — cada evento abaixo tem sua própria sequência.
 * ========================================================================== */

typedef struct {
    uint32_t freq;
    uint32_t duration_ms;
} buzzer_note_t;

#ifndef ARRAY_SIZE
    #define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif  /* ARRAY_SIZE */

static void buzzer_play_note(uint32_t freq, uint32_t duration_ms)
{
    esp_err_t err = ledc_set_freq(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_TIMER, freq);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ledc_set_freq(%lu Hz) falhou: %s",
                 (unsigned long)freq, esp_err_to_name(err));
    }

    ledc_set_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL,
                  CONFIG_BUZZER_DUTY_ON);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL);

    vTaskDelay(pdMS_TO_TICKS(duration_ms));

    ledc_set_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL);

    vTaskDelay(pdMS_TO_TICKS(CONFIG_BUZZER_NOTE_GAP_MS));
}

static void buzzer_play_melody(const buzzer_note_t *notes, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        buzzer_play_note(notes[i].freq, notes[i].duration_ms);
    }
}

/* ============================================================================
 * Padrões de feedback
 * ========================================================================== */

/* Self-test: dois toques ascendentes (C5 → E5). */
static const buzzer_note_t melody_self_test[] = {
    { CONFIG_NOTE_C5, 100 },
    { CONFIG_NOTE_E5, 150 },
};

/* Aprovado: arpejo maior ascendente (C5 → E5 → G5 → C6). */
static const buzzer_note_t melody_approved[] = {
    { CONFIG_NOTE_C5, 80 },
    { CONFIG_NOTE_E5, 80 },
    { CONFIG_NOTE_G5, 80 },
    { CONFIG_NOTE_C6, 250 },
};

/* Reprovado: arpejo descendente (E5 → C5 → A4 → F4). */
static const buzzer_note_t melody_rejected[] = {
    { CONFIG_NOTE_E5, 200 },
    { CONFIG_NOTE_C5, 200 },
    { CONFIG_NOTE_A4, 200 },
    { CONFIG_NOTE_F4, 400 },
};

/* Photo flash: bipe duplo curto e agudo (G5 → C6). */
static const buzzer_note_t melody_photo_flash[] = {
    { CONFIG_NOTE_G5, 40 },
    { CONFIG_NOTE_C6, 60 },
};

/* Burst failed: três notas descendentes (C5 → A4 → G4). */
static const buzzer_note_t melody_burst_failed[] = {
    { CONFIG_NOTE_C5, 150 },
    { CONFIG_NOTE_A4, 150 },
    { CONFIG_NOTE_G4, 300 },
};

/* Reject flash: duas notas descendentes (E5 → C5). */
static const buzzer_note_t melody_reject_flash[] = {
    { CONFIG_NOTE_E5, 80 },
    { CONFIG_NOTE_C5, 150 },
};

/* ============================================================================
 * Init / self-test
 * ========================================================================== */

esp_err_t actuators_init(void)
{
    if (g_initialized) {
        ESP_LOGW(TAG, "actuators_init() chamada novamente — ignorando");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Inicializando atuadores (buzzer + servo; LED via WS2812)");

    /* --- Buzzer passivo (LEDC timer 2, canal 2) --- */
    ledc_timer_config_t buzzer_timer_cfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = CONFIG_BUZZER_DUTY_RES,
        .timer_num       = CONFIG_BUZZER_TIMER,
        .freq_hz         = CONFIG_BUZZER_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&buzzer_timer_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config(buzzer) falhou: %s", esp_err_to_name(err));
        return err;
    }

    ledc_channel_config_t buzzer_ch_cfg = {
        .gpio_num   = CONFIG_GPIO_BUZZER,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = CONFIG_BUZZER_CHANNEL,
        .timer_sel  = CONFIG_BUZZER_TIMER,
        .duty       = 0,
        .hpoint     = 0,
        .intr_type  = LEDC_INTR_DISABLE,
    };
    err = ledc_channel_config(&buzzer_ch_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config(buzzer) falhou: %s", esp_err_to_name(err));
        return err;
    }

    /* --- Servo (LEDC timer 1, canal 1) --- */
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = CONFIG_SERVO_TIMER_RES,
        .timer_num       = CONFIG_SERVO_TIMER,
        .freq_hz         = CONFIG_SERVO_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config(servo) falhou: %s", esp_err_to_name(err));
        return err;
    }

    ledc_channel_config_t ch_cfg = {
        .gpio_num   = CONFIG_GPIO_SERVO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = CONFIG_SERVO_CHANNEL,
        .timer_sel  = CONFIG_SERVO_TIMER,
        .duty       = angle_to_duty(0),
        .hpoint     = 0,
        .intr_type  = LEDC_INTR_DISABLE,
    };
    err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config(servo) falhou: %s",
                 esp_err_to_name(err));
        return err;
    }

    servo_set_duty(angle_to_duty(0));
    vTaskDelay(pdMS_TO_TICKS(400));

    g_initialized = true;
    ESP_LOGI(TAG, "Atuadores prontos: buzzer=GPIO%d, servo=GPIO%d "
                  "(timer=%d, canal=%d)",
             CONFIG_GPIO_BUZZER, CONFIG_GPIO_SERVO,
             CONFIG_SERVO_TIMER, CONFIG_SERVO_CHANNEL);
    return ESP_OK;
}

esp_err_t actuators_self_test(void)
{
    if (!g_initialized) return ESP_ERR_INVALID_STATE;

    /* Feedback visual via WS2812 (a task de LED precisa estar ativa;
     * led_status_init() deve ter sido chamada antes em app_main). */
    static const led_status_color_t green = {0, 200, 0};
    static const led_status_color_t red   = {200, 0, 0};
    static const led_status_color_t off   = {0, 0, 0};

    ESP_LOGI(TAG, "Self-test: LED verde (WS2812)");
    led_status_flash_and_set(&green, &off, 200, 0, 1);

    ESP_LOGI(TAG, "Self-test: LED vermelho (WS2812)");
    led_status_flash_and_set(&red, &off, 200, 0, 1);

    ESP_LOGI(TAG, "Self-test: buzzer");
    buzzer_play_melody(melody_self_test, ARRAY_SIZE(melody_self_test));

    ESP_LOGI(TAG, "Self-test: servo");
    servo_set_duty(angle_to_duty(180));
    vTaskDelay(pdMS_TO_TICKS(300));
    //vTaskDelay(pdMS_TO_TICKS(15000));
    servo_set_duty(angle_to_duty(0));
    vTaskDelay(pdMS_TO_TICKS(300));
    //vTaskDelay(pdMS_TO_TICKS(15000));

    ESP_LOGI(TAG, "Self-test concluído");
    return ESP_OK;
}

/* ============================================================================
 * Sequência de resultado (single-shot)
 * ========================================================================== */

esp_err_t actuators_apply_result(actuator_result_t result)
{
    if (!g_initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t status = ESP_OK;

    switch (result)
    {
        case ACTUATOR_RESULT_APPROVED:
            ESP_LOGI(TAG, "APROVADO: arpejo + servo sweep");

            led_status_set_raw(0, 200, 0);

            /* NOVO: arpejo ascendente (o aprovado antes não tinha buzzer). */
            buzzer_play_melody(melody_approved, ARRAY_SIZE(melody_approved));

            servo_set_duty(CONFIG_SERVO_DUTY_APPROVED);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_RETURN_MS));
            vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_HOLD_MS));
            servo_set_duty(angle_to_duty(0));
            vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_RETURN_MS));

            led_status_set_raw(0, 0, 0);
            ESP_LOGI(TAG, "Aprovação concluída");
            status = ESP_OK;
            break;

        case ACTUATOR_RESULT_REJECTED:
            ESP_LOGI(TAG, "REPROVADO: melodia descendente + LED vermelho");

            led_status_set_raw(200, 0, 0);

            /* Substitui o beep contínuo de 3 s por uma melodia descendente. */
            buzzer_play_melody(melody_rejected, ARRAY_SIZE(melody_rejected));

            led_status_set_raw(0, 0, 0);
            ESP_LOGI(TAG, "Reprovação concluída");
            status = ESP_OK;
            break;

        default:
            ESP_LOGE(TAG, "Resultado inválido: %d", (int)result);
            status = ESP_ERR_INVALID_ARG;
            break;
    }

    return status;
}

esp_err_t actuators_all_off(void)
{
    // Buzzer
    ledc_set_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL);

    // Servo
    if (g_initialized) {
        servo_set_duty(angle_to_duty(0));
    }

    // LED
    led_status_set_raw(0, 0, 0);

    return ESP_OK;
}

/* ============================================================================
 * Feedback do modo burst
 * ========================================================================== */

void actuators_photo_flash(void)
{
    if (!g_initialized) {
        ESP_LOGW(TAG, "actuators_photo_flash: atuadores não inicializados");
        return;
    }

    ESP_LOGD(TAG, "Photo flash: beep %d ms + %d piscadas em C (laranja)",
             CONFIG_BURST_QUICK_BEEP_MS, CONFIG_BURST_FLASH_COUNT);

    /* Bipe duplo curto */
    buzzer_play_melody(melody_photo_flash, ARRAY_SIZE(melody_photo_flash));

    /* Pisca C (laranja) N vezes e retorna a W (branco) */
    static const led_status_color_t flash_color  = CONFIG_LED_COLOR_BURST_FLASH;
    static const led_status_color_t return_color = CONFIG_LED_COLOR_BURST_WAIT;

    led_status_flash_and_set(&flash_color, &return_color,
                             CONFIG_BURST_FLASH_ON_MS,
                             CONFIG_BURST_FLASH_OFF_MS,
                             CONFIG_BURST_FLASH_COUNT);
}

void actuators_burst_failed_feedback(void)
{
    if (!g_initialized) {
        ESP_LOGW(TAG, "actuators_burst_failed_feedback: atuadores não "
                      "inicializados");
        return;
    }

    ESP_LOGW(TAG, "Burst failed feedback: beep %d ms + %d piscadas "
                  "vermelhas",
             CONFIG_BURST_FAILED_BEEP_MS, CONFIG_BURST_FAILED_FLASH_COUNT);

    /* Melodia descendente de falha */
    buzzer_play_melody(melody_burst_failed, ARRAY_SIZE(melody_burst_failed));

    /* Pisca vermelho N vezes e apaga */
    static const led_status_color_t flash_color  = CONFIG_LED_COLOR_BURST_FAILED;
    static const led_status_color_t return_color = { 0, 0, 0 };

    led_status_flash_and_set(&flash_color, &return_color,
                             CONFIG_BURST_FAILED_FLASH_ON_MS,
                             CONFIG_BURST_FAILED_FLASH_OFF_MS,
                             CONFIG_BURST_FAILED_FLASH_COUNT);
}


void actuators_reject_flash(void)
{
    if (!g_initialized) {
        ESP_LOGW(TAG, "actuators_reject_flash: atuadores não inicializados");
        return;
    }

    ESP_LOGD(TAG, "Reject flash: beep %d ms + %d piscada(s) vermelha(s)",
             CONFIG_BURST_REJECT_BEEP_MS, CONFIG_BURST_REJECT_FLASH_COUNT);

    /* Duas notas descendentes */
    buzzer_play_melody(melody_reject_flash, ARRAY_SIZE(melody_reject_flash));

    static const led_status_color_t flash_color  = CONFIG_LED_COLOR_BURST_FAILED;
    static const led_status_color_t return_color = CONFIG_LED_COLOR_BURST_WAIT;

    led_status_flash_and_set(&flash_color, &return_color,
                             CONFIG_BURST_REJECT_FLASH_ON_MS,
                             CONFIG_BURST_REJECT_FLASH_OFF_MS,
                             CONFIG_BURST_REJECT_FLASH_COUNT);
}

/* ============================================================================
 * Setters individuais
 * ========================================================================== */

esp_err_t actuators_set_buzzer(bool on)
{
    esp_err_t err;

    if (on)
    {
        /* Restaura a frequência padrão — chamadores legados esperam
         * o tom de CONFIG_BUZZER_FREQ_HZ, e não o último da melodia. */
        err = ledc_set_freq(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_TIMER,
                            CONFIG_BUZZER_FREQ_HZ);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "ledc_set_freq(%d) falhou: %s",
                     CONFIG_BUZZER_FREQ_HZ, esp_err_to_name(err));
        }
    }

    err = ledc_set_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL,
                        on ? CONFIG_BUZZER_DUTY_ON : 0);
    if (err != ESP_OK) return err;
    
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_BUZZER_CHANNEL);
}

esp_err_t actuators_set_servo_angle(uint8_t degrees)
{
    if (!g_initialized) return ESP_ERR_INVALID_STATE;
    return servo_set_duty(angle_to_duty(degrees));
}