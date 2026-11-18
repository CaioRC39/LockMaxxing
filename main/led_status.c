/* =============================================================================
 * main/led_status.c — LED de status WS2812 (GPIO 48)
 * ========================================================================== */

#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_err.h"
#include "led_strip.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "portmacro.h"

#include "sdkconfig.h"
#include "config.h"
#include "led_status.h"

static const char *TAG = "LED";

/* ============================================================================
 * Tipos internos
 * ========================================================================== */

/* Padrão de pisca baseado no estado da SM. */
typedef struct {
    led_status_color_t color;
    uint16_t           period_ms;
    float              on_fraction;
} led_pattern_t;

/* ============================================================================
 * Estado compartilhado (protegido por s_led_lock)
 * ========================================================================== */

static portMUX_TYPE       s_led_lock = portMUX_INITIALIZER_UNLOCKED;

static sm_state_t         s_current_state     = SM_STATE_INIT;
static bool               s_ota_active        = false;
static bool               s_raw_override      = false;
static led_status_color_t s_raw_color         = {0, 0, 0};

/* Flag que suspende a task de LED enquanto led_status_flash_and_set()
 * está controlando o hardware diretamente. Sem isso, a task de 20 Hz
 * sobrescreveria as cores de flash no meio da sequência. */
static bool               s_flash_in_progress = false;

static led_strip_handle_t s_strip = NULL;

/* ============================================================================
 * Aplicação direta no hardware (chamada com s_led_lock fora do hold)
 * ========================================================================== */

static void apply_color(led_status_color_t c)
{
    if (s_strip == NULL) {
        return;
    }

    /* Brilho global escala cada componente. */
    uint32_t scale = CONFIG_LOCKMAXXING_LED_BRIGHTNESS;
    uint32_t r = ((uint32_t)c.r * scale) / 255;
    uint32_t g = ((uint32_t)c.g * scale) / 255;
    uint32_t b = ((uint32_t)c.b * scale) / 255;

    if (r == 0 && g == 0 && b == 0) {
        led_strip_clear(s_strip);
        return;
    }

    esp_err_t err = led_strip_set_pixel(s_strip, 0, r, g, b);
    if (err == ESP_OK) {
        led_strip_refresh(s_strip);
    }
}

/* ============================================================================
 * Inicialização do driver
 * ========================================================================== */

static esp_err_t strip_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num         = CONFIG_LED_WS2812_GPIO,
        .max_leds               = CONFIG_LED_WS2812_COUNT,
        .led_model              = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = {
            .invert_out = false,
        },
    };

    led_strip_rmt_config_t rmt_cfg = {
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .resolution_hz     = 10 * 1000 * 1000,   /* 10 MHz = 100 ns/tick */
        .mem_block_symbols = 64,
        .flags = {
            .with_dma = false,
        },
    };

    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "led_strip_new_rmt_device falhou: %s",
                 esp_err_to_name(err));
        return err;
    }

    led_strip_clear(s_strip);
    ESP_LOGI(TAG, "LED WS2812 inicializado (GPIO %d, RMT 10 MHz)",
             CONFIG_LED_WS2812_GPIO);
    return ESP_OK;
}

/* ============================================================================
 * Mapeamento estado → padrão
 * ========================================================================== */

static led_pattern_t pattern_for_state(sm_state_t state)
{
    switch (state) {
    case SM_STATE_INIT:
        return (led_pattern_t){ {0, 0, 180}, 1000, 0.5f };

    case SM_STATE_IDLE:
        return (led_pattern_t){ {0, 180, 0}, 1000, 1.0f };

    case SM_STATE_CAPTURING:
        return (led_pattern_t){ {0, 0, 180}, 300, 0.5f };

    case SM_STATE_SENDING:
        return (led_pattern_t){ {180, 180, 0}, 500, 0.6f };

    case SM_STATE_WAITING:
        return (led_pattern_t){ {0, 180, 180}, 1200, 0.3f };

    case SM_STATE_APPLYING:
        /* O tasks.c seta cor explícita via led_status_set_raw() em
         * APPLYING (verde brilhante se aprovado, vermelho se reprovado).
         * Este padrão só serve de fallback caso o raw não seja setado. */
        return (led_pattern_t){ {0, 180, 0}, 1000, 1.0f };

    case SM_STATE_ERROR:
        return (led_pattern_t){ {180, 0, 0}, 500, 0.5f };

    /* --- Estados de burst ---
     * Durante BURST_CAPTURING e BURST_INTERVAL, o tasks.c mantém o LED
     * em W (branco) via led_status_set_raw(). Os flashes em C (laranja)
     * são aplicados por led_status_flash_and_set() na actuator_task.
     * Esses padrões só servem de fallback caso raw não seja setado. */
    case SM_STATE_BURST_CAPTURING:
        return (led_pattern_t){ {180, 180, 180}, 1000, 1.0f };
    case SM_STATE_BURST_INTERVAL:
        return (led_pattern_t){ {180, 180, 180}, 1000, 1.0f };

    /* BURST_FAILED: feedback controlado pelo atuador via flash vermelho.
     * Fallback é vermelho fixo. */
    case SM_STATE_BURST_FAILED:
        return (led_pattern_t){ {180, 0, 0}, 1000, 1.0f };

    default:
        return (led_pattern_t){ {0, 0, 0}, 1000, 0.0f };
    }
}

/* ============================================================================
 * Task de animação (20 Hz)
 * ========================================================================== */

#define LED_TICK_MS  50

static void led_task(void *arg)
{
    (void)arg;
    TickType_t start = xTaskGetTickCount();

    while (1) {
        /* Snapshot do estado (protegido por spinlock). */
        portENTER_CRITICAL(&s_led_lock);
        bool              in_flash = s_flash_in_progress;
        sm_state_t        st       = s_current_state;
        bool              ota      = s_ota_active;
        bool              raw      = s_raw_override;
        led_status_color_t raw_c   = s_raw_color;
        portEXIT_CRITICAL(&s_led_lock);

        /* Durante um flash bloqueante, o LED é controlado por
         * led_status_flash_and_set(). A task só dorme para não brigar. */
        if (in_flash) {
            vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
            continue;
        }

        led_pattern_t p;
        if (raw) {
            p = (led_pattern_t){ raw_c, 1000, 1.0f };
        } else if (ota) {
            p = (led_pattern_t){ {120, 0, 180}, 150, 0.5f };
        } else {
            p = pattern_for_state(st);
        }

        bool on;
        if (p.on_fraction >= 0.99f) {
            on = true;
        } else if (p.on_fraction <= 0.01f) {
            on = false;
        } else if (p.period_ms == 0) {
            on = true;
        } else {
            TickType_t now      = xTaskGetTickCount();
            uint32_t   elapsed  = (uint32_t)((now - start) * portTICK_PERIOD_MS);
            uint32_t   phase_ms = elapsed % p.period_ms;
            uint32_t   on_ms    = (uint32_t)(p.period_ms * p.on_fraction);
            on = (phase_ms < on_ms);
        }

        apply_color(on ? p.color : (led_status_color_t){0, 0, 0});

        vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
    }
}

/* ============================================================================
 * API pública
 * ========================================================================== */

esp_err_t led_status_init(void)
{
#if !CONFIG_LOCKMAXXING_LED_ENABLED
    ESP_LOGW(TAG, "LED de status desabilitado via Kconfig");
    return ESP_OK;
#else
    esp_err_t err = strip_init();
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreate(
        led_task,
        "led_status",
        2048 / sizeof(StackType_t),
        NULL,
        1,
        NULL);

    if (ok != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate falhou");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
#endif
}

void led_status_set(sm_state_t state)
{
    portENTER_CRITICAL(&s_led_lock);
    s_current_state = state;
    s_raw_override  = false;
    portEXIT_CRITICAL(&s_led_lock);
}

void led_status_set_ota_active(bool active)
{
    portENTER_CRITICAL(&s_led_lock);
    s_ota_active = active;
    portEXIT_CRITICAL(&s_led_lock);
}

void led_status_set_raw(uint8_t r, uint8_t g, uint8_t b)
{
    portENTER_CRITICAL(&s_led_lock);
    s_raw_override = true;
    s_raw_color    = (led_status_color_t){ r, g, b };
    portEXIT_CRITICAL(&s_led_lock);
}

void led_status_flash_and_set(const led_status_color_t *color,
                              const led_status_color_t *return_color,
                              uint32_t on_ms,
                              uint32_t off_ms,
                              uint32_t count)
{
    if (color == NULL || return_color == NULL || count == 0) {
        return;
    }
    if (s_strip == NULL) {
        return;
    }

    /* Suspende a task de LED: a partir daqui, somos os únicos donos
     * do hardware até terminar. */
    portENTER_CRITICAL(&s_led_lock);
    s_flash_in_progress = true;
    /* Limpa override/raw: o flash manda no LED enquanto durar. */
    s_raw_override = false;
    s_ota_active   = false;
    portEXIT_CRITICAL(&s_led_lock);

    for (uint32_t i = 0; i < count; i++) {
        apply_color(*color);
        vTaskDelay(pdMS_TO_TICKS(on_ms));

        apply_color((led_status_color_t){ 0, 0, 0 });
        vTaskDelay(pdMS_TO_TICKS(off_ms));
    }

    /* Fixa na cor de retorno. */
    apply_color(*return_color);

    /* Atualiza estado interno para refletir a cor fixada: a task de LED
     * ao retomar vai ver `raw_override = true` com a cor de retorno,
     * evitando um "flash" para o padrão do estado por um tick. */
    portENTER_CRITICAL(&s_led_lock);
    s_raw_override      = true;
    s_raw_color         = *return_color;
    s_flash_in_progress = false;
    portEXIT_CRITICAL(&s_led_lock);
}