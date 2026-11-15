/* =============================================================================
 * main/main.c - Firmware entry point
 * =============================================================================
 *
 * Responsibility: initialization, self-test, and task creation.
 * Does NOT contain business logic - that lives in tasks.c, state_machine.c,
 * camera.c, wifi.c, mqtt.c, actuators.c.
 *
 * Flow:
 *   1. NVS init
 *   2. OTA init (detects PENDING_VERIFY after OTA)
 *   3. Boot info (chip, PSRAM, reset reason)
 *   4. Actuators init + quick self-test (LEDs, buzzer, servo)
 *   5. Camera init + test capture
 *   6. Provisioning portal (if not yet provisioned)
 *   7. Wi-Fi init + wait connected (timeout)
 *   8. MQTT init + wait connected (timeout)
 *   9. Boot confirmation (cancels rollback if critical OK)
 *  10. FreeRTOS task start
 *  11. Local HTTPS OTA server (optional)
 *  12. Recovery mode: idle loop
 *  13. app_main returns - tasks take over
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

/* Native dependencies */
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

/* Project dependencies */
#include "actuators.h"
#include "app_config.h"
#include "camera.h"
#include "config.h"
#include "factory_reset_button.h"
#include "hmac_auth.h"
#include "led_status.h"
#include "mqtt.h"
#include "ota.h"
#include "stats.h"
#include "tasks.h"
#include "wifi.h"
#include "wifi_provisioning.h"

static const char *TAG = CONFIG_LOG_TAG_MAIN;

/* -----------------------------------------------------------------------------
 * Boot info
 * -------------------------------------------------------------------------- */

static void log_boot_info(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    const char *model_name;

    switch(chip.model)
    {
        case CHIP_ESP32:    model_name = "ESP32";       break;
        case CHIP_ESP32S2:  model_name = "ESP32-S2";    break;
        case CHIP_ESP32S3:  model_name = "ESP32-S3";    break;
        case CHIP_ESP32C3:  model_name = "ESP32-C3";    break;
        case CHIP_ESP32C6:  model_name = "ESP32-C6";    break;
        case CHIP_ESP32H2:  model_name = "ESP32-H2";    break;
        default:            model_name = "unknown";     break;
    }

    ESP_LOGI(TAG, "Chip: %s, %d core(s), rev v%d.%d",
             model_name, chip.cores,
             chip.revision / 100, chip.revision % 100);
    ESP_LOGI(TAG, "ESP-IDF: %s", esp_get_idf_version());

    const char *reason_str;

    switch(esp_reset_reason())
    {
        case ESP_RST_POWERON:   reason_str = "power-on";   break;
        case ESP_RST_SW:        reason_str = "software";   break;
        case ESP_RST_PANIC:     reason_str = "panic";      break;
        case ESP_RST_WDT:       reason_str = "watchdog";   break;
        case ESP_RST_BROWNOUT:  reason_str = "brownout";   break;
        case ESP_RST_EXT:       reason_str = "external";   break;
        case ESP_RST_TASK_WDT:  reason_str = "task-wdt";   break;
        case ESP_RST_INT_WDT:   reason_str = "int-wdt";    break;
        case ESP_RST_DEEPSLEEP: reason_str = "deep-sleep"; break;
        default:                reason_str = "unknown";    break;
    }

    ESP_LOGI(TAG, "Reset reason: %s", reason_str);

    size_t psram_size = esp_psram_get_size();

    if(psram_size > 0)
    {
        ESP_LOGI(TAG, "PSRAM: %zu bytes total", psram_size);
    }
    else
    {
        ESP_LOGW(TAG, "PSRAM NOT detected - check sdkconfig.defaults "
                      "(CONFIG_SPIRAM=y, CONFIG_SPIRAM_MODE_OCT=y)");
    }

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t free_psram    = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "Heap free at boot: %zu B internal, %zu B PSRAM",
             free_internal, free_psram);
}

/* -----------------------------------------------------------------------------
 * NVS
 * -------------------------------------------------------------------------- */

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();

    if(err == ESP_ERR_NVS_NO_FREE_PAGES ||
       err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_LOGW(TAG, "NVS problem (%s) - erasing and reinitializing",
                 esp_err_to_name(err));

        err = nvs_flash_erase();

        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "nvs_flash_erase() failed: %s", esp_err_to_name(err));
            return err;
        }

        err = nvs_flash_init();
    }

    return err;
}

/* -----------------------------------------------------------------------------
 * Reboot with delay (allows logs to flush over UART first)
 * -------------------------------------------------------------------------- */

static void force_reboot(const char *reason, uint32_t delay_ms)
{
    ESP_LOGE(TAG, "Rebooting in %u ms - reason: %s",
             (unsigned)delay_ms, reason);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    esp_restart();
    /* Does not return. */
}

/* -----------------------------------------------------------------------------
 * Halt mode - used when CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY == 2
 * -------------------------------------------------------------------------- */

/*
 * Does not return. Shows a solid red LED and beeps the buzzer every 5 s
 * until the user takes action (factory reset via BOOT button, or reflash
 * via USB).
 *
 * The factory reset button task (started earlier in app_main by
 * factory_reset_button_init) continues to poll GPIO0, so holding BOOT for
 * the configured duration still triggers app_config_erase() + reboot.
 *
 * The 5 s loop period stays under CONFIG_ESP_TASK_WDT_TIMEOUT_S (10 s),
 * so the Task WDT does not fire.
 */
static void enter_halt_mode(void) __attribute__((noreturn));

static void enter_halt_mode(void)
{
    ESP_LOGE(TAG, "===============================================");
    ESP_LOGE(TAG, " HALT MODE - critical hardware failure");
    ESP_LOGE(TAG, "===============================================");
    ESP_LOGE(TAG, " Solid red LED, beep every 5 s.");
    ESP_LOGE(TAG, " HOLD THE BOOT BUTTON for %d s to factory reset.",
             CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS / 1000);
    ESP_LOGE(TAG, " Or reflash via USB.");

    /* Force the LED to solid red (overrides the state-machine pattern) */
    led_status_set_raw(200, 0, 0);

    while(1)
    {
        /* Beep 100 ms */
        actuators_set_buzzer(true);
        vTaskDelay(pdMS_TO_TICKS(100));
        actuators_set_buzzer(false);

        /* 4.9 s silent - total cycle 5 s */
        vTaskDelay(pdMS_TO_TICKS(4900));
    }
}

/* -----------------------------------------------------------------------------
 * app_main
 * -------------------------------------------------------------------------- */

void app_main(void)
{
    esp_err_t err;
    bool critical_ok            = true;
    bool wifi_ok                = false;
    bool network_ok             = false;
    bool skip_tasks_for_recovery = false;

    ESP_LOGI(TAG, "===============================================");
    ESP_LOGI(TAG, " ESP32-CAM MQTT + OTA + Secure - boot V3");
    ESP_LOGI(TAG, "===============================================");

    /* -------------------------------------------------------------------------
     * 1) NVS
     * ---------------------------------------------------------------------- */

    err = init_nvs();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize NVS: %s", esp_err_to_name(err));
        force_reboot("NVS init failed", 3000);
    }

    ESP_LOGI(TAG, "NVS initialized");

    app_stats_init();

    app_config_t cfg;
    err = app_config_load(&cfg);

    if(err != ESP_OK)
    {
        /* app_config_load() zeroes the struct on failure, so cfg.provisioned
         * will be false below and the portal will open. */
        ESP_LOGW(TAG, "app_config_load failed: %s - using defaults",
                 esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "BOOT CHECK: provisioned=%d, ssid='%s' (len=%zu)",
             cfg.provisioned, cfg.wifi_ssid, strlen(cfg.wifi_ssid));

    /* NOTE: the provisioning-portal decision is made LATER (just before
     * wifi_init), after all hardware self-tests have run. This ensures
     * that on a non-provisioned boot the user still sees:
     *   - the boot_info logs (chip, PSRAM, reset reason)
     *   - the WS2812 status LED initialized
     *   - the actuator self-test (green/red/beep/servo)
     *   - the camera self-test result
     *   - the factory reset button is active (F2-6)
     * before being asked to configure the portal. */

    ESP_LOGI(TAG, "Configuration found: SSID='%s'", cfg.wifi_ssid);

    /* HMAC needs the config loaded and PSA Crypto initialized (the latter
     * is done inside hmac_auth_init()). */
    err = hmac_auth_init();

    if(err != ESP_OK)
    {
        ESP_LOGW(TAG, "HMAC init failed: %s (images will be unsigned)",
                 esp_err_to_name(err));
        /* Not critical - the system continues, the server decides. */
    }

    /* -------------------------------------------------------------------------
     * 2) OTA subsystem
     * ---------------------------------------------------------------------- */

    err = ota_init();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize OTA: %s", esp_err_to_name(err));
        /* Not critical for normal operation - without OTA, but with camera,
         * LEDs, etc., the firmware still does what it needs to. */
    }

    /* Status LED - must be active before the self-tests that use it as
     * visual feedback (actuators_self_test uses led_status_set_raw to blink
     * green/red). */
    err = led_status_init();

    if(err != ESP_OK)
    {
        ESP_LOGW(TAG, "Status LED not started: %s (system continues)",
                 esp_err_to_name(err));
    }

    /* -------------------------------------------------------------------------
     * 3) Boot diagnostics
     * ---------------------------------------------------------------------- */

    log_boot_info();

    /* -------------------------------------------------------------------------
     * Factory reset button - early, so it is available even if the
     * self-tests below fail and we enter a reboot loop.
     * ---------------------------------------------------------------------- */

    err = factory_reset_button_init();

    if(err != ESP_OK)
    {
        /* Not critical for normal operation, but the user loses the only
         * recovery mechanism if the camera later fails to init. */
        ESP_LOGE(TAG, "Factory reset button NOT available: %s",
                 esp_err_to_name(err));
    }

    /* -------------------------------------------------------------------------
     * 4) Actuators + quick self-test
     * ---------------------------------------------------------------------- */

    err = actuators_init();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize actuators: %s",
                 esp_err_to_name(err));
        critical_ok = false;
    }
    else
    {
        /* Quick self-test: green, red, beep, servo sweep.
         * Lasts ~1 second. Proves on hardware that GPIO/PWM work. */
        err = actuators_self_test();

        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "Actuator self-test failed: %s",
                     esp_err_to_name(err));
            critical_ok = false;
        }
        else
        {
            ESP_LOGI(TAG, "Actuator self-test: OK");
        }
    }

    /* -------------------------------------------------------------------------
     * 5) Camera + test capture
     * ---------------------------------------------------------------------- */

    err = camera_init();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize camera: %s", esp_err_to_name(err));
        critical_ok = false;
    }
    else
    {
        camera_frame_t *test_fb = NULL;
        err = camera_capture(&test_fb);

        if(err != ESP_OK || test_fb == NULL)
        {
            ESP_LOGE(TAG, "Camera self-test failed: %s",
                     esp_err_to_name(err));
            critical_ok = false;
        }
        else
        {
            ESP_LOGI(TAG, "Camera self-test: OK (%zu bytes)", test_fb->len);
            camera_release(test_fb);
        }
    }

    /* -------------------------------------------------------------------------
     * 6) Provisioning portal (if not yet provisioned)
     * -------------------------------------------------------------------------
     *
     * Placed here - after all hardware self-tests - so that on a first
     * boot the user sees the LED, actuator and camera diagnostics before
     * being asked to configure Wi-Fi.
     *
     * wifi_provisioning_run() does not return: it reboots the board on
     * both success (via the /save handler) and timeout (via the timer
     * callback). On the next boot, cfg.provisioned will be true and the
     * flow continues directly to wifi_init() below.
     * ---------------------------------------------------------------------- */

    if(!cfg.provisioned)
    {
        if(!critical_ok)
        {
            ESP_LOGE(TAG, "Hardware self-test FAILED but device is not "
                          "provisioned. The portal will still open, but "
                          "expect the device to reboot into a failure "
                          "loop after configuration.");
            ESP_LOGE(TAG, "Consider reflashing firmware or checking the "
                          "camera/actuator hardware before proceeding.");
        }

        ESP_LOGI(TAG, "Not provisioned - starting configuration portal");
        wifi_provisioning_run();   /* does not return on success or timeout */
    }

    ESP_LOGI(TAG, "Configuration found: SSID='%s'", cfg.wifi_ssid);

    /* -------------------------------------------------------------------------
     * 7) Wi-Fi
     * ---------------------------------------------------------------------- */

    err = wifi_init();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize Wi-Fi: %s", esp_err_to_name(err));
    }
    else
    {
        err = wifi_wait_connected(CONFIG_WIFI_CONNECT_TIMEOUT_MS);

        if(err != ESP_OK)
        {
            ESP_LOGW(TAG, "Wi-Fi did not connect in %d ms: %s",
                     CONFIG_WIFI_CONNECT_TIMEOUT_MS, esp_err_to_name(err));
            ESP_LOGW(TAG, "Tasks will keep retrying in background");
        }
        else
        {
            wifi_ok    = true;
            network_ok = true;
            ESP_LOGI(TAG, "Wi-Fi connected");
        }
    }

    /* -------------------------------------------------------------------------
     * 8) MQTT (only if critical hardware passed and Wi-Fi is up)
     *
     * critical_ok is already known here (determined by the actuator and
     * camera self-tests in steps 4 and 5). Skipping mqtt_init() when it
     * is false avoids connecting to the broker only to disconnect 15 s
     * later (policy REBOOT) or to stay connected without ever publishing
     * anything (policy RECOVERY) or to consume resources pointlessly
     * (policy HALT).
     *
     * mqtt_is_connected(), mqtt_get_stats() and mqtt_get_event_group()
     * remain safe to call after this skip: they check !s_initialized
     * internally and return false/zero/NULL. The /status endpoint
     * therefore reports mqtt_connected: false correctly.
     * ---------------------------------------------------------------------- */

    if(!critical_ok)
    {
        ESP_LOGW(TAG, "Critical hardware failed - MQTT not initialized "
                      "(device will enter the configured failure policy)");
    }
    else if(network_ok)
    {
        err = mqtt_init();
        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize MQTT: %s",
                     esp_err_to_name(err));
            network_ok = false;
        }
        else
        {
            err = mqtt_wait_connected(CONFIG_MQTT_CONNECT_TIMEOUT_MS);
            if(err != ESP_OK)
            {
                ESP_LOGW(TAG, "MQTT did not connect in %d ms: %s",
                         CONFIG_MQTT_CONNECT_TIMEOUT_MS,
                         esp_err_to_name(err));
                ESP_LOGW(TAG, "Communication task will keep retrying");
                network_ok = false;
            }
            else
            {
                ESP_LOGI(TAG, "MQTT connected");
            }
        }
    }
    else
    {
        ESP_LOGW(TAG, "Wi-Fi not connected - MQTT init postponed");
    }

    /* -------------------------------------------------------------------------
     * 9) Boot confirmation (rollback)
     * ---------------------------------------------------------------------- */

    if(critical_ok)
    {
        /*
         * A new firmware confirmed: camera and actuators work. Network may
         * be down - that is a transient problem, not the firmware's fault.
         */
        if(ota_is_pending_verify())
        {
            err = ota_mark_app_valid();

            if(err == ESP_OK)
            {
                ESP_LOGI(TAG, "Firmware confirmed - rollback cancelled");
            }
            else
            {
                ESP_LOGW(TAG, "Could not confirm firmware: %s",
                         esp_err_to_name(err));
            }
        }
        else
        {
            ESP_LOGI(TAG, "Firmware already confirmed (not a post-OTA boot)");
        }

        if(!network_ok)
        {
            ESP_LOGW(TAG, "Network unavailable - tasks will reconnect");
        }
    }
    else
    {
        /*
         * Critical failure (camera or actuators). If we are in post-OTA
         * boot, the new image is considered bad -> rollback.
         */
        if(ota_is_pending_verify())
        {
            ESP_LOGE(TAG, "Critical self-test failed AND PENDING_VERIFY active");
            ESP_LOGE(TAG, "Triggering rollback to the previous partition...");
            ota_mark_app_invalid_and_reboot();   /* does not return on success */
            /* Only reachable if rollback fails. */
            force_reboot("rollback failed", 3000);
        }
        else
        {
            ESP_LOGE(TAG, "Critical self-test failed on non-OTA boot");

#if CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY == 0
            /* -- Policy 0: reboot loop -- */
            ESP_LOGE(TAG, "Policy REBOOT: rebooting in 15 s");
            ESP_LOGE(TAG, "HOLD THE BOOT BUTTON for 5+ s within the next "
                          "15 s to trigger factory reset.");
            force_reboot("self-test failed (policy=REBOOT)", 15000);
            /* does not return */

#elif CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY == 1
            /* -- Policy 1: recovery mode -- */
            ESP_LOGE(TAG, "Policy RECOVERY: entering recovery mode");
            ESP_LOGE(TAG, "OTA HTTPS server will start on port %d",
                     OTA_DEFAULT_LOCAL_PORT);
            ESP_LOGE(TAG, "Push new firmware via POST /update, or hold "
                          "BOOT for %d s to factory reset.",
                     CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS / 1000);

            /* Solid red LED - clear "broken" indicator visible even
             * before anyone connects via OTA. */
            led_status_set_raw(200, 0, 0);

            skip_tasks_for_recovery = true;

#elif CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY == 2
            /* -- Policy 2: halt -- */
            ESP_LOGE(TAG, "Policy HALT: entering permanent halt");
            enter_halt_mode();
            /* does not return */

#else
#error "CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY must be 0, 1, or 2"
#endif
        }
    }

    /* -------------------------------------------------------------------------
     * 10) Task start
     * ---------------------------------------------------------------------- */

    if(!skip_tasks_for_recovery)
    {
        err = tasks_start_all();
        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start tasks: %s", esp_err_to_name(err));
            force_reboot("tasks_start_all failed", 3000);
        }
        ESP_LOGI(TAG, "Tasks started - app_main returning");
    }
    else
    {
        ESP_LOGI(TAG, "Recovery mode: skipping task start");
    }

    /* -------------------------------------------------------------------------
     * 11) Local HTTPS OTA server (optional, non-critical)
     * ---------------------------------------------------------------------- */

    err = ota_local_server_start(OTA_DEFAULT_LOCAL_PORT);
    if(err == ESP_OK)
    {
        ESP_LOGI(TAG, "Local HTTPS OTA server active (port %u)",
                 (unsigned)OTA_DEFAULT_LOCAL_PORT);
    }
    else
    {
        ESP_LOGW(TAG, "Local HTTPS server did not start: %s "
                      "(remote OTA still available)",
                 esp_err_to_name(err));

        if(skip_tasks_for_recovery)
        {
            /* Recovery without an OTA server is useless - fall back to
             * reboot loop so the BOOT button escape remains available. */
            ESP_LOGE(TAG, "Recovery mode REQUIRES the OTA server. "
                          "Falling back to reboot loop.");
            force_reboot("recovery: OTA server failed", 15000);
        }
    }

    /* Recovery mode also requires Wi-Fi - without it the OTA server is
     * unreachable even if it started successfully. */
    if(skip_tasks_for_recovery && !wifi_ok)
    {
        ESP_LOGE(TAG, "Recovery mode REQUIRES Wi-Fi connectivity. "
                      "Falling back to reboot loop.");
        force_reboot("recovery: Wi-Fi failed", 15000);
    }

    /* -------------------------------------------------------------------------
     * 12) Recovery mode: idle loop
     * ---------------------------------------------------------------------- */

    if(skip_tasks_for_recovery)
    {
        ESP_LOGE(TAG, "===============================================");
        ESP_LOGE(TAG, " RECOVERY MODE ACTIVE");
        ESP_LOGE(TAG, " Critical hardware failed. Push new firmware via");
        ESP_LOGE(TAG, " POST /update, or hold BOOT for %d s to factory",
                 CONFIG_LOCKMAXXING_FACTORY_RESET_HOLD_MS / 1000);
        ESP_LOGE(TAG, " reset. Staying idle until one of these happens.");
        ESP_LOGE(TAG, "===============================================");

        while(1)
        {
            /* 5 s stays under CONFIG_ESP_TASK_WDT_TIMEOUT_S (10 s) */
            vTaskDelay(pdMS_TO_TICKS(5000));
            ESP_LOGW(TAG, "Recovery mode: hardware failed, waiting for "
                          "OTA or factory reset");
        }
    }

    /* -------------------------------------------------------------------------
     * 13) End (happy path only)
     * -------------------------------------------------------------------------
     * No loop here. The tasks take over. The FreeRTOS task running app_main
     * deletes itself after returning.
     */
    ESP_LOGI(TAG, "app_main finished - system in steady state");
}