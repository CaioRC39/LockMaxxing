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
 * @brief Configures the BOOT GPIO and starts the monitoring task.
 *
 * Configures GPIO0 as an input with pull-up, then creates the polling
 * task.
 *
 * The task:
 *   1. Waits FACTORY_RESET_BOOT_DELAY_MS (5 s) after this call
 *      (ensures the strapping pin has been released)
 *   2. Polls GPIO0 every FACTORY_RESET_POLL_MS (50 ms)
 *   3. If pressed, logs progress at 25/50/75%
 *   4. At 100%, calls app_config_erase() and reboots
 *
 * If the user releases before the hold time, the counter resets (no effect).
 *
 * The GPIO is configured synchronously in this function (before the task
 * is created) so that any hardware failure is reported to the caller
 * immediately. Previously the GPIO was configured inside the task, so a
 * failure would only be logged and the caller would see ESP_OK.
 *
 * @return ESP_OK if the GPIO was configured and the task was created.
 *         The esp_err_t from gpio_config() if the GPIO setup failed.
 *         ESP_ERR_NO_MEM if the task could not be created.
 */
esp_err_t factory_reset_button_init(void);

#endif /* FACTORY_RESET_BUTTON_H */