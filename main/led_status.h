/* =============================================================================
 * main/led_status.h - WS2812 status LED (GPIO 48)
 * =============================================================================
 *
 * Maps the state machine state to a color/pattern on the onboard RGB LED.
 * A dedicated task (priority 1) runs the blink patterns without blocking
 * any other task.
 *
 * Usage:
 *   led_status_init();                    // once, in app_main
 *   led_status_set(SM_STATE_IDLE);        // on every SM transition
 *   led_status_set_ota_active(true);      // during OTA
 *
 * Thread-safe: led_status_set() can be called from any task.
 * Internal state is guarded by a spinlock (nanoseconds-long critical
 * section).
 * ========================================================================== */

#ifndef LED_STATUS_H
#define LED_STATUS_H

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"

/* Project dependencies */
#include "state_machine.h"

/**
 * @brief Initializes the RMT driver and creates the animation task.
 *
 * Should be called ONCE, in app_main(), before tasks_start_all()
 * (or right after - the LED task is independent).
 *
 * @return ESP_OK on success.
 *         The error from the LED strip driver initialization if the driver
 *         could not be created.
 *         ESP_ERR_NO_MEM if the task could not be created.
 */
esp_err_t led_status_init(void);

/**
 * @brief Sets the current state for the LED to reflect.
 *
 * Non-blocking. The animation task applies the color/pattern on the next
 * cycle (<= 50 ms). Also clears any previous raw override set by
 * led_status_set_raw().
 */
void led_status_set(sm_state_t state);

/**
 * @brief Overrides the LED with the OTA pattern (fast purple blink).
 *
 * Called when an OTA starts. The OTA pattern takes priority over the state
 * machine state until it is disabled.
 */
void led_status_set_ota_active(bool active);

/**
 * @brief Forces a specific RGB color (diagnostics).
 *
 * Useful for testing the hardware or for indicating an ad-hoc event.
 * Replaces the SM state until led_status_set() is called again.
 */
void led_status_set_raw(uint8_t r, uint8_t g, uint8_t b);

#endif /* LED_STATUS_H */