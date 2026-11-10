/* =============================================================================
 * main/actuators.c - Servo and buzzer (visual LED feedback delegated to WS2812)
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

static esp_err_t gpio_write(int pin, bool on, int active_level)
{
    return gpio_set_level((gpio_num_t)pin,
                          (on) ? (active_level) : (!active_level));
}

static uint32_t angle_to_duty(uint8_t degrees)
{
    if(degrees > 180) degrees = 180;

    uint32_t range = CONFIG_SERVO_DUTY_MAX - CONFIG_SERVO_DUTY_MIN;

    return CONFIG_SERVO_DUTY_MIN + ((uint32_t)degrees * range / 180U);
}

static esp_err_t servo_set_duty(uint32_t duty)
{
    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE,
                                  CONFIG_SERVO_CHANNEL, duty);

    if(err != ESP_OK) return err;

    return ledc_update_duty(LEDC_LOW_SPEED_MODE, CONFIG_SERVO_CHANNEL);
}

/* ============================================================================
 * Init / self-test
 * ========================================================================== */

esp_err_t actuators_init(void)
{
    if(g_initialized)
    {
        ESP_LOGW(TAG, "actuators_init() called again - ignoring");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initializing actuators (buzzer + servo; LED via WS2812)");

    /* -------------------------------------------------------------------------
     * Buzzer - digital output
     * ---------------------------------------------------------------------- */
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_GPIO_BUZZER),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&io_cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "gpio_config(buzzer) failed: %s", esp_err_to_name(err));
        return err;
    }

    gpio_write(CONFIG_GPIO_BUZZER, false, CONFIG_LEVEL_BUZZER_ON);

    /* -------------------------------------------------------------------------
     * Servo - LEDC timer and channel (channel 1, camera uses channel 0)
     * ---------------------------------------------------------------------- */
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = CONFIG_SERVO_TIMER_RES,
        .timer_num       = CONFIG_SERVO_TIMER,
        .freq_hz         = CONFIG_SERVO_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };

    err = ledc_timer_config(&timer_cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "ledc_timer_config(servo) failed: %s",
                 esp_err_to_name(err));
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

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "ledc_channel_config(servo) failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    servo_set_duty(angle_to_duty(0));
    vTaskDelay(pdMS_TO_TICKS(400));

    g_initialized = true;

    ESP_LOGI(TAG, "Actuators ready: buzzer=GPIO%d, servo=GPIO%d "
                  "(timer=%d, channel=%d)",
             CONFIG_GPIO_BUZZER, CONFIG_GPIO_SERVO,
             CONFIG_SERVO_TIMER, CONFIG_SERVO_CHANNEL);

    return ESP_OK;
}

esp_err_t actuators_self_test(void)
{
    if(!g_initialized) return ESP_ERR_INVALID_STATE;

    /* Visual feedback via WS2812 (led_status task must be running) */
    ESP_LOGI(TAG, "Self-test: green (WS2812)");
    led_status_set_raw(0, 200, 0);
    vTaskDelay(pdMS_TO_TICKS(200));

    ESP_LOGI(TAG, "Self-test: red (WS2812)");
    led_status_set_raw(200, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(200));

    led_status_set_raw(0, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_LOGI(TAG, "Self-test: buzzer");
    actuators_set_buzzer(true);
    vTaskDelay(pdMS_TO_TICKS(100));
    actuators_set_buzzer(false);

    ESP_LOGI(TAG, "Self-test: servo");
    servo_set_duty(angle_to_duty(180));
    vTaskDelay(pdMS_TO_TICKS(300));
    servo_set_duty(angle_to_duty(0));
    vTaskDelay(pdMS_TO_TICKS(300));

    ESP_LOGI(TAG, "Self-test complete");
    return ESP_OK;
}

/* ============================================================================
 * Result sequences
 * ============================================================================
 * NOTE: the WS2812 LED is driven by tasks.c in on_enter_state(APPLYING),
 * which already knows the outcome (pending_apply_approved). This function
 * does not touch the LED - only servo and buzzer.
 * ========================================================================== */

esp_err_t actuators_apply_result(actuator_result_t result)
{
    if(!g_initialized) return ESP_ERR_INVALID_STATE;

    switch(result)
    {
    case ACTUATOR_RESULT_APPROVED:
        ESP_LOGI(TAG, "APPROVED: servo sweep");

        servo_set_duty(CONFIG_SERVO_DUTY_APPROVED);
        vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_RETURN_MS));

        vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_HOLD_MS));

        servo_set_duty(angle_to_duty(0));
        vTaskDelay(pdMS_TO_TICKS(CONFIG_SERVO_RETURN_MS));

        ESP_LOGI(TAG, "Approval sequence complete");
        return ESP_OK;

    case ACTUATOR_RESULT_REJECTED:
        ESP_LOGI(TAG, "REJECTED: buzzer");

        actuators_set_buzzer(true);
        vTaskDelay(pdMS_TO_TICKS(CONFIG_BUZZER_DURATION_MS));
        actuators_set_buzzer(false);

        ESP_LOGI(TAG, "Rejection sequence complete");
        return ESP_OK;

    default:
        ESP_LOGE(TAG, "Invalid result: %d", (int)result);
        return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t actuators_all_off(void)
{
    gpio_write(CONFIG_GPIO_BUZZER, false, CONFIG_LEVEL_BUZZER_ON);

    if(g_initialized)
        servo_set_duty(angle_to_duty(0));

    /* Reset the WS2812 to black. The SM should transition to IDLE shortly
     * after (via sm_force_idle), which will call led_status_set(IDLE)
     * and restore the state color. */
    led_status_set_raw(0, 0, 0);

    return ESP_OK;
}

/* ============================================================================
 * Individual setters
 * ========================================================================== */

esp_err_t actuators_set_buzzer(bool on)
{
    return gpio_write(CONFIG_GPIO_BUZZER, on, CONFIG_LEVEL_BUZZER_ON);
}

esp_err_t actuators_set_servo_angle(uint8_t degrees)
{
    if(!g_initialized) return ESP_ERR_INVALID_STATE;

    return servo_set_duty(angle_to_duty(degrees));
}