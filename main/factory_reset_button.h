/* =============================================================================
 * main/factory_reset_button.h - Physical factory-reset button
 * =============================================================================
 *
 * Uses the N16R8 BOOT button (GPIO0) to trigger a factory reset:
 *   - The user holds the button for CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS
 *   - The board erases NVS and reboots into provisioning mode
 *
 * Safety: polling only starts after a boot delay (avoids conflict with the
 * GPIO0 strapping pin). During boot, the button still works as "download
 * mode" - the application logic does not interfere.
 *
 * Usage:
 *   In app_main(), AFTER tasks_start_all():
 *       factory_reset_button_init();
 * ========================================================================== */

#ifndef FACTORY_RESET_BUTTON_H
#define FACTORY_RESET_BUTTON_H

/* ESP-IDF dependencies */
#include "esp_err.h"

/**
 * @brief Starts the task that monitors the factory-reset button.
 *
 * The task:
 *   1. Waits FACTORY_RESET_BOOT_DELAY_MS (5 s) after boot
 *      (ensures the strapping pin has been released)
 *   2. Polls GPIO0 every FACTORY_RESET_POLL_MS (50 ms)
 *   3. If pressed, logs progress at 25/50/75%
 *   4. At 100%, calls app_config_erase() and reboots
 *
 * If the user releases before the hold time, the counter resets (no effect).
 *
 * Note: this function only creates the task. GPIO configuration happens
 * inside the task; if that configuration fails, the task logs the error and
 * terminates, but this function still returns ESP_OK because the task was
 * created successfully. There is no way to signal the GPIO failure back to
 * the caller synchronously (a diagnostic API would be needed).
 *
 * @return ESP_OK if the task was created.
 *         ESP_ERR_NO_MEM if there is no memory for the task.
 */
esp_err_t factory_reset_button_init(void);

#endif /* FACTORY_RESET_BUTTON_H */