/* =============================================================================
 * main/wifi_provisioning.c - Provisioning portal via SoftAP
 * ========================================================================== */

/* Native dependencies */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

/* Project dependencies */
#include "app_config.h"
#include "wifi_provisioning.h"

static const char *TAG = "WIFI_PROV";

static httpd_handle_t     s_httpd         = NULL;
static esp_timer_handle_t s_timeout_timer = NULL;

/* -- Event group to synchronize the AP boot -- */
static EventGroupHandle_t s_prov_events = NULL;
#define PROV_AP_STARTED_BIT   BIT0

/* Handler that only signals AP_START */
static void prov_wifi_event_handler(void *arg, esp_event_base_t base,
                                    int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;

    if(base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START)
    {
        ESP_LOGI(TAG, "AP_START received - SoftAP active");
        xEventGroupSetBits(s_prov_events, PROV_AP_STARTED_BIT);
    }
}

/* ---------- HTML form ------------------------------------------------ */
/* No JS redirect: the captive handler (302) performs the correct redirect.
 * Extra JS only caused a loop on mobile when the browser shows :80 in the host. */

static const char HTML_FORM[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>LockMaxxing Setup</title>"
"<style>"
"body{font-family:system-ui,sans-serif;max-width:420px;margin:40px auto;padding:0 20px;"
"background:#f5f5f5;color:#333}"
"h1{font-size:22px;margin-bottom:6px}"
"p{color:#666;font-size:14px;margin-top:0}"
"label{display:block;margin:16px 0 4px;font-weight:600;font-size:14px}"
"input{width:100%;padding:10px;font-size:16px;border:1px solid #ccc;border-radius:6px;box-sizing:border-box}"
"button{width:100%;padding:12px;font-size:16px;background:#0066cc;color:white;"
"border:none;border-radius:6px;margin-top:24px;cursor:pointer}"
"button:active{background:#004499}"
".info{background:#e7f3ff;border-left:4px solid #0066cc;padding:10px;margin-top:20px;"
"font-size:13px;color:#004085}"
"</style></head><body>"
"<h1>LockMaxxing</h1>"
"<p>Configure the Wi-Fi network for the device.</p>"
"<form action='/save' method='POST'>"
"<label>Network name (SSID)</label>"
"<input name='ssid' required maxlength='32' autofocus placeholder='MyWiFiNetwork'>"
"<label>Network password</label>"
"<input name='password' type='password' maxlength='64' placeholder='Leave blank if open'>"
"<button type='submit'>Save and Connect</button>"
"</form>"
"<div class='info'>"
"The server address is already factory-configured. "
"You only need to provide the Wi-Fi network."
"</div>"
"</body></html>";

/* ---------- Success HTML --------------------------------------------- */

static const char HTML_SUCCESS[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<title>Configured</title>"
"<style>body{font-family:system-ui;max-width:420px;margin:60px auto;padding:20px;"
"text-align:center;background:#f5f5f5}"
"h1{color:#00a651}.spinner{display:inline-block;width:40px;height:40px;"
"border:4px solid #ddd;border-top-color:#0066cc;border-radius:50%;"
"animation:spin 1s linear infinite;margin:20px auto}"
"@keyframes spin{to{transform:rotate(360deg)}}</style></head>"
"<body><h1>Configured successfully</h1>"
"<div class='spinner'></div>"
"<p>Restarting the device...</p>"
"<p style='color:#888;font-size:13px'>You can close this page.</p>"
"</body></html>";

/* ---------- Error HTML ------------------------------------------------ */

static const char HTML_ERROR[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<title>Error</title></head><body>"
"<h2>Error saving configuration</h2>"
"<p>Try again. <a href='/'>Back</a></p>"
"</body></html>";

/* ---------- Utility: form-urlencoded parser --------------------------- */

static esp_err_t form_get(const char *body, const char *key,
                          char *out, size_t out_len)
{
    size_t      klen = strlen(key);
    const char *p    = body;

    while(p != NULL && *p != '\0')
    {
        const char *eq = strchr(p, '=');

        if(eq == NULL) break;

        const char *amp = strchr(p, '&');

        if(amp == NULL) amp = p + strlen(p);

        size_t this_key_len = (size_t)(eq - p);

        if(this_key_len == klen && strncmp(p, key, klen) == 0)
        {
            const char *val_start = eq + 1;
            size_t      val_len   = (size_t)(amp - val_start);

            if(val_len >= out_len) return ESP_ERR_INVALID_SIZE;

            size_t j = 0;

            for(size_t i = 0; i < val_len && j < out_len - 1; i++)
            {
                char c = val_start[i];

                if(c == '+')
                {
                    out[j++] = ' ';
                }
                else if(c == '%' && i + 2 < val_len)
                {
                    char hex[3] = { val_start[i + 1], val_start[i + 2], 0 };
                    out[j++] = (char)strtol(hex, NULL, 16);
                    i += 2;
                }
                else
                {
                    out[j++] = c;
                }
            }

            out[j] = '\0';
            return ESP_OK;
        }

        p = (*amp == '&') ? (amp + 1) : NULL;
    }

    return ESP_ERR_NOT_FOUND;
}

/* ============================================================================
 * HANDLERS (defined BEFORE the httpd_uri_t to avoid forward declarations)
 * ========================================================================== */

static esp_err_t handle_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, HTML_FORM, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t handle_save(httpd_req_t *req)
{
    /* 1) Read the POST body */
    char body[512];
    int received = httpd_req_recv(req, body, sizeof(body) - 1);

    if(received <= 0)
    {
        ESP_LOGE(TAG, "httpd_req_recv failed");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    body[received] = '\0';

    /* 2) Extract the fields */
    char ssid[APP_CONFIG_SSID_MAX] = {0};
    char pass[APP_CONFIG_PASS_MAX] = {0};

    if(form_get(body, "ssid", ssid, sizeof(ssid)) != ESP_OK || ssid[0] == '\0')
    {
        ESP_LOGW(TAG, "SSID missing or empty");
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, HTML_ERROR, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    if(form_get(body, "password", pass, sizeof(pass)) != ESP_OK)
        pass[0] = '\0';

    ESP_LOGI(TAG, "Configuration received: SSID='%s'", ssid);

    /* 3) Save to NVS */
    app_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strlcpy(cfg.wifi_ssid,     ssid, sizeof(cfg.wifi_ssid));
    strlcpy(cfg.wifi_password, pass, sizeof(cfg.wifi_password));
    strlcpy(cfg.mqtt_uri, app_config_factory_broker(), sizeof(cfg.mqtt_uri));
    cfg.provisioned = true;

    esp_err_t err = app_config_save(&cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to save to NVS: %s", esp_err_to_name(err));
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    /* 4) Respond and reboot */
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, HTML_SUCCESS, HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Configuration saved - rebooting in 1500 ms");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

/* Generic captive-portal handler: forces a 302 redirect.
 * Used by Android, iOS, Windows, and the catch-all. Returning 302 (instead
 * of "204" or "Success") is what each OS interprets as "there is a portal
 * here". */
static esp_err_t handle_captive_generic(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Captive redirect: %s", req->uri);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, "", 0);
}

/* Android: expects empty 204; 302 forces the portal to open. */
static esp_err_t handle_captive_android(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Captive Android: %s", req->uri);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, "", 0);
}

/* iOS: expects HTML containing "Success"; anything else forces the portal.
 * Returning 302 is the most reliable approach (does not depend on the HTML
 * format). */
static esp_err_t handle_captive_ios(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Captive iOS: %s", req->uri);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, "", 0);
}

/* Favicon: 204 No Content avoids 404 and log pollution. */
static esp_err_t handle_favicon(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ============================================================================
 * URI STRUCTS (all handlers are already defined above)
 * ========================================================================== */

static const httpd_uri_t s_uri_root = {
    .uri = "/", .method = HTTP_GET, .handler = handle_root,
};
static const httpd_uri_t s_uri_save = {
    .uri = "/save", .method = HTTP_POST, .handler = handle_save,
};
/* Android */
static const httpd_uri_t s_uri_android = {
    .uri = "/generate_204", .method = HTTP_GET, .handler = handle_captive_android,
};
static const httpd_uri_t s_uri_android2 = {
    .uri = "/gen_204", .method = HTTP_GET, .handler = handle_captive_android,
};
/* iOS */
static const httpd_uri_t s_uri_ios = {
    .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = handle_captive_ios,
};
static const httpd_uri_t s_uri_ios2 = {
    .uri = "/library/test/success.html", .method = HTTP_GET, .handler = handle_captive_ios,
};
/* Windows */
static const httpd_uri_t s_uri_win = {
    .uri = "/connecttest.txt", .method = HTTP_GET, .handler = handle_captive_generic,
};
static const httpd_uri_t s_uri_win2 = {
    .uri = "/ncsi.txt", .method = HTTP_GET, .handler = handle_captive_generic,
};
static const httpd_uri_t s_uri_win3 = {
    .uri = "/redirect", .method = HTTP_GET, .handler = handle_captive_generic,
};
/* Favicon */
static const httpd_uri_t s_uri_favicon = {
    .uri = "/favicon.ico", .method = HTTP_GET, .handler = handle_favicon,
};
/* Catch-all - MUST be registered last */
static const httpd_uri_t s_uri_catchall = {
    .uri = "/*", .method = HTTP_GET, .handler = handle_captive_generic,
};

/* ---------- DNS captive portal ---------------------------------------- */

static void dns_server_task(void *arg)
{
    (void)arg;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    if(sock < 0)
    {
        ESP_LOGE(TAG, "DNS socket failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if(bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "DNS captive portal running on port 53");

    uint8_t buf[512];

    while(1)
    {
        struct sockaddr_in client;
        socklen_t          client_len = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf), 0,
                           (struct sockaddr *)&client, &client_len);

        if(len < 12)
            continue;

        /* The DNS answer we append is 16 bytes; guard against overflow
         * of the 512-byte response buffer. */
        if(len > (int)(sizeof(buf) - 16))
            continue;

        uint8_t resp[512];
        memcpy(resp, buf, len);

        resp[2] = 0x81;
        resp[3] = 0x80;
        resp[6] = 0x00; resp[7] = 0x01;

        int pos = len;
        resp[pos++] = 0xC0; resp[pos++] = 0x0C;
        resp[pos++] = 0x00; resp[pos++] = 0x01;
        resp[pos++] = 0x00; resp[pos++] = 0x01;
        resp[pos++] = 0x00; resp[pos++] = 0x00;
        resp[pos++] = 0x00; resp[pos++] = 0x3C;
        resp[pos++] = 0x00; resp[pos++] = 0x04;
        resp[pos++] = 192;  resp[pos++] = 168;
        resp[pos++] = 4;    resp[pos++] = 1;

        sendto(sock, resp, pos, 0,
               (struct sockaddr *)&client, client_len);
    }
}

/* ---------- Portal timeout -------------------------------------------- */

static void on_timeout(void *arg)
{
    (void)arg;

    ESP_LOGW(TAG, "Portal timeout - rebooting without configuration");
    esp_restart();
}

/* ---------- Registration helper (detects errors like max_uri_handlers) */

static void register_uri(httpd_handle_t h, const httpd_uri_t *uri)
{
    esp_err_t err = httpd_register_uri_handler(h, uri);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register %s: %s",
                 uri->uri, esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "Handler registered: %s", uri->uri);
    }
}

/* ---------- Main function --------------------------------------------- */

esp_err_t wifi_provisioning_run(void)
{
    ESP_LOGI(TAG, "=== Provisioning mode ===");

    esp_err_t err;

    /* 1) Netif and event loop (idempotent) */
    err = esp_netif_init();

    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    err = esp_event_loop_create_default();

    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    /* 2) Event group to synchronize the AP boot */
    s_prov_events = xEventGroupCreate();

    if(s_prov_events == NULL)
    {
        ESP_LOGE(TAG, "xEventGroupCreate failed");
        return ESP_ERR_NO_MEM;
    }

    /* 3) AP netif with fixed IP and DHCP */
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

    if(ap_netif == NULL)
    {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_ap failed");
        return ESP_FAIL;
    }

    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip,      192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw,      192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

    esp_netif_dhcps_stop(ap_netif);
    esp_netif_set_ip_info(ap_netif, &ip_info);
    esp_netif_dhcps_start(ap_netif);

    /* 4) AP_START handler registered BEFORE start */
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_START,
                                        &prov_wifi_event_handler, NULL, NULL);

    /* 5) Wi-Fi config + start */
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wcfg);

    if(err != ESP_OK) return err;

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid           = "LockMaxxing-Setup",
            .channel        = 1,
            .max_connection = 4,
            .authmode       = (CONFIG_LOCKMAXXING_PROVISIONING_AP_PASSWORD[0] != '\0')
                              ? (WIFI_AUTH_WPA2_PSK)
                              : (WIFI_AUTH_OPEN),
        },
    };

    if(CONFIG_LOCKMAXXING_PROVISIONING_AP_PASSWORD[0] != '\0')
    {
        strlcpy((char *)ap_cfg.ap.password,
                CONFIG_LOCKMAXXING_PROVISIONING_AP_PASSWORD,
                sizeof(ap_cfg.ap.password));
    }

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    esp_wifi_start();

    /* 6) Wait for AP_START (real event, not a delay) */
    ESP_LOGI(TAG, "Waiting for WIFI_EVENT_AP_START...");
    EventBits_t bits = xEventGroupWaitBits(s_prov_events, PROV_AP_STARTED_BIT,
                                           pdTRUE, pdTRUE,
                                           pdMS_TO_TICKS(10000));

    if((bits & PROV_AP_STARTED_BIT) == 0)
    {
        ESP_LOGE(TAG, "Timeout waiting for AP_START - aborting");
        return ESP_ERR_TIMEOUT;
    }

    esp_netif_ip_info_t actual_ip;
    esp_netif_get_ip_info(ap_netif, &actual_ip);
    ESP_LOGI(TAG, "AP IP: " IPSTR, IP2STR(&actual_ip.ip));

    /* 7) HTTP server - max_uri_handlers increased to 16
     *    (default is 8, and we have 10+ handlers: the catch-all would be
     *    truncated) */
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.server_port      = 80;
    hcfg.lru_purge_enable = true;
    hcfg.uri_match_fn     = httpd_uri_match_wildcard;
    hcfg.max_uri_handlers = 16;    /* <- CRITICAL FIX */

    err = httpd_start(&s_httpd, &hcfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 8) Registration - catch-all MUST be last */
    register_uri(s_httpd, &s_uri_root);
    register_uri(s_httpd, &s_uri_save);
    register_uri(s_httpd, &s_uri_android);
    register_uri(s_httpd, &s_uri_android2);
    register_uri(s_httpd, &s_uri_ios);
    register_uri(s_httpd, &s_uri_ios2);
    register_uri(s_httpd, &s_uri_win);
    register_uri(s_httpd, &s_uri_win2);
    register_uri(s_httpd, &s_uri_win3);
    register_uri(s_httpd, &s_uri_favicon);
    register_uri(s_httpd, &s_uri_catchall);   /* last */

    ESP_LOGI(TAG, "SoftAP '%s' active - portal at http://192.168.4.1/",
             ap_cfg.ap.ssid);
    ESP_LOGI(TAG, "Timeout: %d s", CONFIG_LOCKMAXXING_PROVISIONING_TIMEOUT_S);

    /* 9) DNS captive */
    if(xTaskCreate(dns_server_task, "dns_prov", 3072, NULL, 3, NULL) != pdPASS)
        ESP_LOGE(TAG, "Failed to create DNS task");

    /* 10) Timeout timer */
    esp_timer_create_args_t targs = {
        .callback = on_timeout,
        .name     = "prov_timeout",
    };

    err = esp_timer_create(&targs, &s_timeout_timer);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        s_timeout_timer = NULL;
    }
    else
    {
        err = esp_timer_start_once(s_timeout_timer,
                                   (uint64_t)CONFIG_LOCKMAXXING_PROVISIONING_TIMEOUT_S * 1000000ULL);

        if(err != ESP_OK)
            ESP_LOGE(TAG, "esp_timer_start_once failed: %s",
                     esp_err_to_name(err));
    }

    while(1)
    {
        vTaskDelay(pdMS_TO_TICKS(10000));
        ESP_LOGI(TAG, "Waiting for configuration...");
    }

    return ESP_OK;
}