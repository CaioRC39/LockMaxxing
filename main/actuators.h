/* =============================================================================
 * main/actuators.h - Actuator control (buzzer, servo; visual LED via WS2812)
 * =============================================================================
 *
 * Hardware controlled:
 *   - Buzzer      (GPIO 3)  → rejection (active: on/off)
 *   - Servo SG90  (GPIO 21) → approval (PWM via LEDC timer 1, channel 1)
 *
 * Visual feedback (green for approval, red for rejection) is provided by the
 * onboard WS2812 through led_status.h. This module does not drive any
 * dedicated GPIO LEDs.
 *
 * The servo uses LEDC_TIMER_1 / LEDC_CHANNEL_1 because the camera driver
 * already occupies TIMER_0 / CHANNEL_0 to generate XCLK. This separation is
 * mandatory (see config.h).
 *
 * USAGE CONTEXT:
 *   - actuators_init() / actuators_self_test(): called from app_main,
 *     before the tasks start. No concurrency.
 *   - actuators_apply_result(): called by actuator_task, once per received
 *     command. Blocks for ~4 s.
 *   - Individual setters (set_buzzer, set_servo_angle): use only in self-test
 *     or diagnostics inside actuator_task. Do not call from multiple tasks -
 *     the GPIOs have no mutex.
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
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
 * Public types
 * -------------------------------------------------------------------------- */

/*
 * Result of an "analysis" to be materialized by the actuators.
 * The state machine decides this value from the MQTT server response and
 * forwards it to actuator_task, which calls actuators_apply_result().
 */
typedef enum {
    ACTUATOR_RESULT_APPROVED = 0,   /* WS2812 green + servo sweep */
    ACTUATOR_RESULT_REJECTED = 1,   /* WS2812 red + buzzer        */
} actuator_result_t;

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the buzzer GPIO and the servo LEDC channel.
 *
 * Must be called exactly once, from app_main().
 *
 * Effects:
 *   - Configures the buzzer as a digital output and leaves it off.
 *   - Configures LEDC_TIMER_1 at 50 Hz with the resolution set by
 *     CONFIG_SERVO_TIMER_RES.
 *   - Configures LEDC_CHANNEL_1 bound to CONFIG_GPIO_SERVO.
 *   - Positions the servo at HOME (~0°) and waits for the motion to finish.
 *
 * Visual feedback (green/red) is provided by the WS2812 through
 * led_status.h, not by dedicated GPIO LEDs.
 *
 * @return ESP_OK on success.
 *         The esp_err_t returned by the failing gpio_config() or ledc_*()
 *         call otherwise (e.g., ESP_ERR_INVALID_ARG, ESP_FAIL).
 */
esp_err_t actuators_init(void);

/**
 * @brief Runs a quick self-test sequence (~1.2 s).
 *
 * Drives the WS2812 through green (200 ms) → red (200 ms) → off (100 ms),
 * beeps the buzzer (100 ms), and sweeps the servo to ~180° and back to
 * ~0° (300 ms at each end).
 *
 * Serves as a hardware sanity check right after actuators_init().
 * Blocks the calling task for the duration of the test.
 *
 * @return ESP_OK if all operations completed.
 */
esp_err_t actuators_self_test(void);

/* -----------------------------------------------------------------------------
 * High-level actions
 * -------------------------------------------------------------------------- */

/**
 * @brief Materializes the result of an analysis.
 *
 * Blocks until the sequence finishes. Must be called by actuator_task when
 * it receives a result command via the queue.
 *
 * The WS2812 LED is NOT touched here - visual feedback is handled by
 * tasks.c in on_enter_state(APPLYING), which already knows the outcome.
 *
 * APPROVED sequence:
 *   1. Servo moves to CONFIG_SERVO_DUTY_APPROVED and waits
 *      CONFIG_SERVO_RETURN_MS.
 *   2. Waits CONFIG_SERVO_HOLD_MS.
 *   3. Servo returns to HOME (~0°) and waits CONFIG_SERVO_RETURN_MS.
 *
 * REJECTED sequence:
 *   1. Buzzer on.
 *   2. Waits CONFIG_BUZZER_DURATION_MS.
 *   3. Buzzer off.
 *
 * Total time:
 *   Approved: ~ (RETURN_MS + HOLD_MS + RETURN_MS) ≈ 3.1 s
 *   Rejected: ~ BUZZER_DURATION_MS ≈ 3.0 s
 *
 * @param result  ACTUATOR_RESULT_APPROVED or ACTUATOR_RESULT_REJECTED.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if result is not a valid value.
 *         ESP_ERR_INVALID_STATE if actuators_init() has not been called.
 */
esp_err_t actuators_apply_result(actuator_result_t result);

/**
 * @brief Turns everything off immediately.
 *
 * Buzzer off, servo at HOME position, and WS2812 reset to black. Useful on
 * error paths or as a "panic button". Non-blocking (except for the servo
 * motion time, which is irrelevant here since we do not wait).
 *
 * @return ESP_OK.
 */
esp_err_t actuators_all_off(void);

/* -----------------------------------------------------------------------------
 * Individual control (diagnostics)
 * --------------------------------------------------------------------------
 * Green/red LEDs have been replaced by the onboard WS2812 (see led_status.h).
 * Visual feedback for approval/rejection is now driven by the state machine
 * via led_status_set_raw() in on_enter_state(APPLYING).
 *
 * These setters exist for diagnostics inside actuator_task.
 * -------------------------------------------------------------------------- */
esp_err_t actuators_set_buzzer(bool on);
esp_err_t actuators_set_servo_angle(uint8_t degrees);

#ifdef __cplusplus
}
#endif

#endif /* ACTUATORS_H */