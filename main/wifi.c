/* =============================================================================
 * main/wifi.c - Wi-Fi connection (station mode) with auto-reconnect
 * =============================================================================
 *
 * Responsibilities:
 *   - Initialize netif, event loop, and Wi-Fi driver
 *   - Connect with the credentials from NVS (Kconfig fallback)
 *   - Reconnect with exponential backoff (1s, 2s, 4s ... up to 30s)
 *   - Expose state via event group for other tasks to block on
 *   - Report IP and statistics
 *
 * CRITICAL POINTS:
 *   - The normal event-handling path does NOT block (backoff is scheduled
 *     via esp_timer). EXCEPTION: the factory-reset fallback path does
 *     vTaskDelay(500) right before esp_restart() (intentional; see section
 *     "factory fallback" below).
 *   - WIFI_REASON_ASSOC_LEAVE does not reconnect (intentional disconnect).
 *   - WIFI_GOT_IP_BIT is the bit that indicates "usable network".
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "sdkconfig.h"

/* Project dependencies */
#include "app_config.h"
#include "config.h"
#include "wifi.h"

static const char *TAG = CONFIG_LOG_TAG_WIFI;

/* -----------------------------------------------------------------------------
 * Internal constants
 * -------------------------------------------------------------------------- */

/* Backoff: 1s, 2s, 4s, 8s, 16s, 30s, 30s, ... */
#define WIFI_BACKOFF_BASE_MS        1000
#define WIFI_BACKOFF_MAX_MS         30000

/* -----------------------------------------------------------------------------
 * Internal state
 * -------------------------------------------------------------------------- */

static bool               s_initialized     = false;
static EventGroupHandle_t s_event_group     = NULL;
static esp_netif_t       *s_netif           = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;

static esp_event_handler_instance_t s_wifi_handler = NULL;
static esp_event_handler_instance_t s_ip_handler   = NULL;

/* Counters protected by a spinlock (the event handler and the timer
 * callback run on different tasks). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t     s_retry_count   = 0;
static uint32_t     s_failure_count = 0;

/* -----------------------------------------------------------------------------
 * Forward declarations
 * -------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data);

static void reconnect_timer_cb(void *arg);

static void schedule_reconnect(void);

/* -----------------------------------------------------------------------------
 * Reconnect with backoff
 * -------------------------------------------------------------------------- */

/*
 * Schedules a reconnect attempt after the computed delay.
 *
 * Formula: delay = min(1000 * 2^(retry_count-1), 30000)
 *   retry 1 -> 1000 ms
 *   retry 2 -> 2000 ms
 *   retry 3 -> 4000 ms
 *   retry 4 -> 8000 ms
 *   retry 5 -> 16000 ms
 *   retry 6+ -> 30000 ms
 *
 * The counter is reset when IP_EVENT_STA_GOT_IP arrives.
 */
static void schedule_reconnect(void)
{
    portENTER_CRITICAL(&s_lock);

    s_retry_count++;

    uint32_t delay = WIFI_BACKOFF_BASE_MS;

    for(uint32_t i = 1; i < s_retry_count && delay < WIFI_BACKOFF_MAX_MS; i++)
        delay *= 2;

    if(delay > WIFI_BACKOFF_MAX_MS)
        delay = WIFI_BACKOFF_MAX_MS;

    uint32_t attempt = s_retry_count;

    portEXIT_CRITICAL(&s_lock);

    ESP_LOGW(TAG, "Reconnecting in %u ms (attempt %u)",
             (unsigned)delay, (unsigned)attempt);

    /*
     * esp_timer_start_once fails if the timer is already active. We stop
     * first and ignore ESP_ERR_INVALID_STATE (timer was not running).
     */
    esp_timer_stop(s_reconnect_timer);

    esp_err_t err = esp_timer_start_once(s_reconnect_timer,
                                         (uint64_t)delay * 1000ULL);

    if(err != ESP_OK)
        ESP_LOGE(TAG, "Failed to schedule reconnect: %s", esp_err_to_name(err));
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Attempting to reconnect...");

    /*
     * esp_wifi_connect() is thread-safe and may be called from the
     * esp_timer task. If Wi-Fi is still in the middle of connecting,
     * it returns ESP_ERR_WIFI_CONN - we treat it as a warning.
     */
    esp_err_t err = esp_wifi_connect();

    if(err != ESP_OK && err != ESP_ERR_WIFI_CONN)
        ESP_LOGW(TAG, "esp_wifi_connect() returned %s", esp_err_to_name(err));
}

/* -----------------------------------------------------------------------------
 * Event handler
 * -------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    (void)arg;

    if(event_base == WIFI_EVENT)
    {
        switch(event_id)
        {
            case WIFI_EVENT_STA_START:
                ESP_LOGI(TAG, "STA started - connecting to '%s'",
                         CONFIG_LOCKMAXXING_WIFI_SSID);
                esp_wifi_connect();
                break;

            case WIFI_EVENT_STA_CONNECTED:
                ESP_LOGI(TAG, "Associated to AP");
                esp_wifi_set_ps(WIFI_PS_NONE);   /* Disable power save */
                xEventGroupSetBits(s_event_group, WIFI_CONNECTED_BIT);
                xEventGroupClearBits(s_event_group, WIFI_DISCONNECTED_BIT);
                break;

            case WIFI_EVENT_STA_DISCONNECTED:
            {
                wifi_event_sta_disconnected_t *evt =
                    (wifi_event_sta_disconnected_t *)event_data;

                ESP_LOGW(TAG, "Disconnected (reason=%d)", evt->reason);

                /* 1. Clear state bits */
                xEventGroupClearBits(s_event_group,
                                     WIFI_CONNECTED_BIT | WIFI_GOT_IP_BIT);
                xEventGroupSetBits(s_event_group, WIFI_DISCONNECTED_BIT);

                /* 2. Increment failure counter (protected by spinlock) */
                portENTER_CRITICAL(&s_lock);
                s_failure_count++;
                uint32_t failures = s_failure_count;
                portEXIT_CRITICAL(&s_lock);

                /* 3. If reason == ASSOC_LEAVE (intentional disconnect),
                 *    do not reconnect */
                if(evt->reason == WIFI_REASON_ASSOC_LEAVE)
                {
                    ESP_LOGI(TAG, "Intentional disconnect - not reconnecting");
                    break;
                }

                /* 4. Factory fallback: after N failures, erase NVS and
                 *    reboot into portal mode.
                 *    NOTE: this is the only branch that blocks the event
                 *    handler, for the vTaskDelay(500) right before the
                 *    reboot. */
                if(CONFIG_LOCKMAXXING_PROVISIONING_RESTART_ON_FAIL > 0 &&
                   failures >= CONFIG_LOCKMAXXING_PROVISIONING_RESTART_ON_FAIL)
                {
                    ESP_LOGW(TAG, "%u consecutive failures (limit=%d) - "
                                  "erasing config and re-entering portal mode",
                             (unsigned)failures,
                             CONFIG_LOCKMAXXING_PROVISIONING_RESTART_ON_FAIL);
                    app_config_erase();
                    vTaskDelay(pdMS_TO_TICKS(500));
                    esp_restart();
                    break;
                }

                /* 5. Schedule reconnect with backoff (1s, 2s, 4s ... up to 30s) */
                schedule_reconnect();
                break;
            }

            default:
                /* Other events (SCAN_DONE, etc.) are ignored. */
                break;
        }
    }
    else if(event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)event_data;

        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&evt->ip_info.ip));

        /* Reset the backoff: the next drop starts at 1 s. */
        portENTER_CRITICAL(&s_lock);
        s_failure_count = 0;
        s_retry_count   = 0;
        portEXIT_CRITICAL(&s_lock);

        /* Cancel any pending reconnect. */
        esp_timer_stop(s_reconnect_timer);

        xEventGroupSetBits(s_event_group, WIFI_GOT_IP_BIT);
        xEventGroupClearBits(s_event_group, WIFI_DISCONNECTED_BIT);
    }
}

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

esp_err_t wifi_init(void)
{
    if(s_initialized)
    {
        ESP_LOGW(TAG, "wifi_init() called again - ignoring");
        return ESP_OK;
    }

    app_config_t cfg;
    esp_err_t err = app_config_load(&cfg);

    if(err != ESP_OK || cfg.wifi_ssid[0] == '\0' ||
       strcmp(cfg.wifi_ssid, "SUA_REDE_AQUI") == 0)
    {
        ESP_LOGE(TAG, "No valid Wi-Fi credentials "
                      "(configure via portal or main/config.h)");
        return ESP_ERR_INVALID_STATE;
    }

    /* 1) Netif and event loop. Both may already exist (another component
     *    initialized them). ESP_ERR_INVALID_STATE means "already exists" -
     *    that is OK. */
    err = esp_netif_init();

    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "esp_netif_init() failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();

    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "esp_event_loop_create_default() failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* 2) Event group. */
    s_event_group = xEventGroupCreate();

    if(s_event_group == NULL)
    {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_ERR_NO_MEM;
    }

    /* 3) Station network interface. */
    s_netif = esp_netif_create_default_wifi_sta();

    if(s_netif == NULL)
    {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta() returned NULL");
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
        return ESP_FAIL;
    }

    /* 4) Wi-Fi driver. */
    wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wifi_init_cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_wifi_init() failed: %s", esp_err_to_name(err));
        goto fail;
    }

    /* 5) Handlers. */
    err = esp_event_handler_instance_register(WIFI_EVENT,
                                              ESP_EVENT_ANY_ID,
                                              &wifi_event_handler,
                                              NULL,
                                              &s_wifi_handler);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register WIFI_EVENT handler: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    err = esp_event_handler_instance_register(IP_EVENT,
                                              IP_EVENT_STA_GOT_IP,
                                              &wifi_event_handler,
                                              NULL,
                                              &s_ip_handler);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register IP_EVENT handler: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    /* 6) Station configuration. */
    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));

    /*
     * ssid and password are uint8_t[] in the driver, but C strings in
     * config.h. strlcpy ensures null-termination and truncates if needed.
     */
    strlcpy((char *)wifi_cfg.sta.ssid, cfg.wifi_ssid,
            sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, cfg.wifi_password,
            sizeof(wifi_cfg.sta.password));

    /*
     * WPA2-PSK covers most home networks. If your network is WPA3-only,
     * switch to WIFI_AUTH_WPA3_PSK. If it is open, use WIFI_AUTH_OPEN.
     */
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    err = esp_wifi_set_mode(WIFI_MODE_STA);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_wifi_set_mode() failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_wifi_set_config() failed: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    /* 7) Reconnect timer. */
    esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .arg      = NULL,
        .name     = "wifi_reconnect",
    };

    err = esp_timer_create(&timer_args, &s_reconnect_timer);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_timer_create() failed: %s", esp_err_to_name(err));
        goto fail;
    }

    /* 8) Start. Triggers WIFI_EVENT_STA_START -> handler calls connect. */
    err = esp_wifi_start();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_wifi_start() failed: %s", esp_err_to_name(err));
        goto fail;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "Wi-Fi initialized - SSID='%s'", cfg.wifi_ssid);

    return ESP_OK;

fail:
    /* Partial cleanup. Since s_initialized is still false, wifi_teardown()
     * cannot be called; we do it manually. */
    if(s_reconnect_timer != NULL)
    {
        esp_timer_delete(s_reconnect_timer);
        s_reconnect_timer = NULL;
    }

    if(s_ip_handler != NULL)
    {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              s_ip_handler);
        s_ip_handler = NULL;
    }

    if(s_wifi_handler != NULL)
    {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              s_wifi_handler);
        s_wifi_handler = NULL;
    }

    esp_wifi_deinit();

    if(s_event_group != NULL)
    {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }

    return err;
}

esp_err_t wifi_teardown(void)
{
    if(!s_initialized)
        return ESP_OK;

    if(s_reconnect_timer != NULL)
    {
        esp_timer_stop(s_reconnect_timer);
        esp_timer_delete(s_reconnect_timer);
        s_reconnect_timer = NULL;
    }

    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();

    if(s_ip_handler != NULL)
    {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              s_ip_handler);
        s_ip_handler = NULL;
    }

    if(s_wifi_handler != NULL)
    {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              s_wifi_handler);
        s_wifi_handler = NULL;
    }

    if(s_event_group != NULL)
    {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }

    s_initialized = false;

    ESP_LOGI(TAG, "Wi-Fi torn down");

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * State and wait
 * -------------------------------------------------------------------------- */

esp_err_t wifi_wait_connected(uint32_t timeout_ms)
{
    if(!s_initialized || s_event_group == NULL)
        return ESP_ERR_INVALID_STATE;

    /* Zero timeout: check only, no blocking. */
    if(timeout_ms == 0)
    {
        EventBits_t bits = xEventGroupGetBits(s_event_group);
        return (bits & WIFI_GOT_IP_BIT) ? (ESP_OK) : (ESP_ERR_TIMEOUT);
    }

    TickType_t ticks = (timeout_ms == portMAX_DELAY)
                       ? (portMAX_DELAY)
                       : (pdMS_TO_TICKS(timeout_ms));

    EventBits_t bits = xEventGroupWaitBits(s_event_group,
                                           WIFI_GOT_IP_BIT,
                                           pdFALSE,   /* do not clear on exit */
                                           pdTRUE,    /* wait for all bits   */
                                           ticks);

    return (bits & WIFI_GOT_IP_BIT) ? (ESP_OK) : (ESP_ERR_TIMEOUT);
}

bool wifi_is_connected(void)
{
    if(!s_initialized || s_event_group == NULL)
        return false;

    EventBits_t bits = xEventGroupGetBits(s_event_group);

    return (bits & WIFI_GOT_IP_BIT) != 0;
}

esp_err_t wifi_get_ip(char *buf, size_t buf_len)
{
    if(buf == NULL || buf_len < 16)
        return ESP_ERR_INVALID_ARG;

    if(!s_initialized || s_netif == NULL)
    {
        snprintf(buf, buf_len, "0.0.0.0");
        return ESP_ERR_INVALID_STATE;
    }

    esp_netif_ip_info_t ip_info;
    esp_err_t err = esp_netif_get_ip_info(s_netif, &ip_info);

    if(err != ESP_OK)
    {
        snprintf(buf, buf_len, "0.0.0.0");
        return err;
    }

    if(ip_info.ip.addr == 0)
    {
        snprintf(buf, buf_len, "0.0.0.0");
        return ESP_ERR_INVALID_STATE;
    }

    snprintf(buf, buf_len, IPSTR, IP2STR(&ip_info.ip));

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Event group
 * -------------------------------------------------------------------------- */

EventGroupHandle_t wifi_get_event_group(void)
{
    return s_event_group;
}

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

void wifi_get_stats(uint32_t *attempts_out, uint32_t *failures_out)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t attempts = s_retry_count;
    uint32_t failures = s_failure_count;
    portEXIT_CRITICAL(&s_lock);

    if(attempts_out != NULL)
        *attempts_out = attempts;

    if(failures_out != NULL)
        *failures_out = failures;
}

esp_err_t wifi_disconnect(void)
{
    if(!s_initialized)
        return ESP_ERR_INVALID_STATE;

    /*
     * Generates WIFI_EVENT_STA_DISCONNECTED with reason WIFI_REASON_ASSOC_LEAVE.
     * The handler recognizes that reason and does NOT schedule a reconnect.
     */
    return esp_wifi_disconnect();
}

esp_err_t wifi_get_rssi(int8_t *out_rssi)
{
    if(!wifi_is_connected())
        return ESP_ERR_INVALID_STATE;

    wifi_ap_record_t ap;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);

    if(err != ESP_OK)
        return err;

    if(out_rssi != NULL)
        *out_rssi = ap.rssi;

    return ESP_OK;
}