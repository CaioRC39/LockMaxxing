/* =============================================================================
 * main/factory_reset_button.c - Physical factory-reset button
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* Project dependencies */
#include "app_config.h"
#include "factory_reset_button.h"

static const char *TAG = "BTN_RESET";

/* ============================================================================
 * Configuration
 * ========================================================================== */

/* N16R8 BOOT button (GPIO0). Strapping during reset, regular GPIO after. */
#define FACTORY_RESET_BUTTON_GPIO       0

/* Time to let the system stabilize before monitoring starts.
 * Required to avoid confusing GPIO0's strapping state at boot. */
#define FACTORY_RESET_BOOT_DELAY_MS     5000

/* Button polling interval (natural debounce) */
#define FACTORY_RESET_POLL_MS           50

/* Minimum press duration to trigger the reset */
#ifndef CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS
#define CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS  5000
#endif

/* Task stack (in BYTES, as required by ESP-IDF's xTaskCreate) and priority.
 * Low priority: the task is idle 99% of the time. */
#define FACTORY_RESET_TASK_STACK        3072
#define FACTORY_RESET_TASK_PRIO         1

/* ============================================================================
 * Main task
 * ========================================================================== */

static void factory_reset_button_task(void *arg)
{
    (void)arg;

    /* The GPIO was already configured in factory_reset_button_init(). */

    /* --- Wait for the system to stabilize --- */
    /* ... */

    /* --- 2) Wait for the system to stabilize ---
     * During boot, GPIO0 is a strapping pin. If the user held it at power-on,
     * the board would have entered download mode - but since we are running
     * app_main, that did not happen. After the chip has booted successfully,
     * GPIO0 is released for use as a regular input.
     *
     * We still wait 5 s to ensure Wi-Fi, MQTT, and other tasks have started
     * (stable context). */
    ESP_LOGI(TAG, "Factory reset button active after %u s of boot",
             (unsigned)(FACTORY_RESET_BOOT_DELAY_MS / 1000));
    vTaskDelay(pdMS_TO_TICKS(FACTORY_RESET_BOOT_DELAY_MS));

    ESP_LOGI(TAG, "Monitoring GPIO%d - hold for %d s to factory reset",
             FACTORY_RESET_BUTTON_GPIO,
             CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS / 1000);

    /* --- 3) Monitoring loop --- */
    bool       was_pressed           = false;
    TickType_t press_start           = 0;
    int        last_logged_threshold = 0;

    while(1)
    {
        int  level   = gpio_get_level(FACTORY_RESET_BUTTON_GPIO);
        bool pressed = (level == 0);   /* pull-up: pressed = LOW */

        /* --- Falling edge: button was just pressed --- */
        if(pressed && !was_pressed)
        {
            press_start           = xTaskGetTickCount();
            last_logged_threshold = 0;
            ESP_LOGI(TAG, "Button pressed - keep holding for %d s",
                     CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS / 1000);
        }

        /* --- Rising edge: button was released --- */
        if(!pressed && was_pressed)
        {
            TickType_t held   = xTaskGetTickCount() - press_start;
            TickType_t needed = pdMS_TO_TICKS(CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS);

            if(held < needed)
            {
                uint32_t held_ms = (uint32_t)(held * portTICK_PERIOD_MS);
                ESP_LOGI(TAG, "Button released after %u ms - cancelled",
                         (unsigned)held_ms);
            }

            last_logged_threshold = 0;
        }

        /* --- While pressed, check progress --- */
        if(pressed)
        {
            TickType_t held   = xTaskGetTickCount() - press_start;
            TickType_t needed = pdMS_TO_TICKS(CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS);

            /* Progress logs at 25%, 50%, 75% */
            int pct = (needed > 0) ? ((int)((held * 100U) / needed)) : (100);

            if(pct >= 25 && last_logged_threshold < 25)
            {
                ESP_LOGW(TAG, "  ... 25%% (%d s remaining)",
                         (int)((needed - held) * portTICK_PERIOD_MS / 1000));
                last_logged_threshold = 25;
            }

            if(pct >= 50 && last_logged_threshold < 50)
            {
                ESP_LOGW(TAG, "  ... 50%% (%d s remaining)",
                         (int)((needed - held) * portTICK_PERIOD_MS / 1000));
                last_logged_threshold = 50;
            }

            if(pct >= 75 && last_logged_threshold < 75)
            {
                ESP_LOGW(TAG, "  ... 75%% (%d s remaining)",
                         (int)((needed - held) * portTICK_PERIOD_MS / 1000));
                last_logged_threshold = 75;
            }

            /* --- Time reached: fire the reset --- */
            if(held >= needed)
            {
                ESP_LOGW(TAG, "==========================================");
                ESP_LOGW(TAG, " FACTORY RESET TRIGGERED");
                ESP_LOGW(TAG, " Erasing NVS and restarting...");
                ESP_LOGW(TAG, "==========================================");

                esp_err_t er = app_config_erase();

                if(er == ESP_OK)
                {
                    /* Success: reboot in 500 ms (leaves time to log) */
                    vTaskDelay(pdMS_TO_TICKS(500));
                    esp_restart();
                    /* does not return */
                }
                else
                {
                    ESP_LOGE(TAG, "app_config_erase() failed: %s - cancelling",
                             esp_err_to_name(er));

                    /* Wait for the user to release, to avoid an immediate
                     * retry loop while the button is still held. */
                    while(gpio_get_level(FACTORY_RESET_BUTTON_GPIO) == 0)
                    {
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }

                    last_logged_threshold = 0;
                }
            }
        }

        was_pressed = pressed;
        vTaskDelay(pdMS_TO_TICKS(FACTORY_RESET_POLL_MS));
    }
}

/* ============================================================================
 * Public API
 * ========================================================================== */

esp_err_t factory_reset_button_init(void)
{
    /* 1) Configure the GPIO first, so any failure is reported to the
     *    caller (previously the failure was logged inside the task and
     *    the task died silently, while _init() had already returned
     *    ESP_OK). */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << FACTORY_RESET_BUTTON_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&io);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "gpio_config failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 2) Create the monitoring task. */
    BaseType_t ok = xTaskCreate(
        factory_reset_button_task,
        "btn_reset",
        FACTORY_RESET_TASK_STACK,
        NULL,
        FACTORY_RESET_TASK_PRIO,
        NULL);

    if(ok != pdPASS)
    {
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}