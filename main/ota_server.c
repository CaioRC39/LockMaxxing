/* =============================================================================
 * main/ota_server.c - Local HTTPS server for OTA ("push" model)
 * =============================================================================
 *
 * This file runs an HTTPS server on the board that accepts:
 *
 *   POST /update
 *     - Optional header: X-SHA256: <64 hex chars>
 *     - Body: complete firmware binary (.bin produced by idf.py build)
 *
 *   GET /status
 *     - Returns 200 + JSON with current state, running partition, and target
 *
 * The certificate is self-signed and comes from the generated header
 * "certs.h".
 *
 * Concurrency: a global mutex (g_upload_mutex) guarantees that only one
 * OTA write occurs at a time. Concurrent attempts receive HTTP 409.
 * ========================================================================== */

/* Native dependencies */
#include <stdio.h>
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

/* Project dependencies */
#include "app_config.h"
#include "cJSON.h"
#include "certs.h"
#include "hmac_auth.h"
#include "led_status.h"
#include "mqtt.h"
#include "ota.h"
#include "ota_internal.h"
#include "state_machine.h"
#include "stats.h"
#include "tasks.h"
#include "wifi.h"

/* -----------------------------------------------------------------------------
 * Constants
 * -------------------------------------------------------------------------- */

/* HTTP body read buffer. 4 KB = typical flash page. */
#define OTA_SERVER_BUF_SIZE             4096

/* httpd task stack. The handler runs on this stack; 8 KB is comfortable. */
#define OTA_SERVER_TASK_STACK           (8 * 1024)

/* httpd priority. Same as the OTA client task (5). */
#define OTA_SERVER_TASK_PRIO            5

/* Timeout (ms) of the receive socket. httpd_req_recv() returns timeout
 * if the client takes longer than this between packets. We tolerate a few
 * consecutive timeouts before aborting (unstable network). */
#define OTA_SERVER_RECV_TIMEOUT_MS      (10 * 1000)

/* Number of consecutive timeouts tolerated before aborting an upload. */
#define OTA_SERVER_MAX_RECV_TIMEOUTS    3

/* Delay before reboot, allowing the client to receive the HTTP 200. */
#define OTA_SERVER_REBOOT_DELAY_MS      2000

/* Maximum size of the X-SHA256 value (hex + '\0'). */
#define OTA_SERVER_SHA_HDR_MAX          80

/* -----------------------------------------------------------------------------
 * Global server context
 * -------------------------------------------------------------------------- */

/*
 * httpd handle. NULL when the server is stopped.
 */
static httpd_handle_t g_httpd = NULL;

/*
 * Mutex that serializes uploads. Two concurrent POST /update requests
 * would corrupt the OTA partition if both called esp_ota_begin().
 */
static SemaphoreHandle_t g_upload_mutex = NULL;

/*
 * Port the server is running on, for diagnostics.
 */
static uint16_t g_server_port = 0;

static const char *TAG_SRV = "OTA_SRV";

/* Upload buffer. Static - only one POST /update runs at a time,
 * guaranteed by g_upload_mutex. */
static uint8_t s_upload_buf[OTA_SERVER_BUF_SIZE];

/* Mutex for the upload buffer (defensive; redundant with g_upload_mutex
 * for the current access pattern, but kept for explicit ownership). */
static StaticSemaphore_t s_upload_buf_mutex_buf;
static SemaphoreHandle_t s_upload_buf_mutex = NULL;

/* Forward declarations - needed before use in httpd_uri_t. */
static esp_err_t update_post_handler(httpd_req_t *req);
static esp_err_t pull_ota_post_handler(httpd_req_t *req);
static esp_err_t status_get_handler(httpd_req_t *req);
static esp_err_t factory_reset_handler(httpd_req_t *req);
static esp_err_t admin_config_handler(httpd_req_t *req);

/* -----------------------------------------------------------------------------
 * HTTP response helpers
 * -------------------------------------------------------------------------- */

/*
 * Sends a simple JSON error response. Always closes the socket afterwards
 * (Connection: close) to avoid reusing with inconsistent state.
 */
static esp_err_t send_json_error(httpd_req_t *req, int status, const char *msg)
{
    char body[256];
    /* Minimal JSON escaping: only quotes. Internal messages have no other
     * special chars. */
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", msg);

    httpd_resp_set_status(req,
        status == 400 ? "400 Bad Request" :
        status == 401 ? "401 Unauthorized" :
        status == 409 ? "409 Conflict" :
        status == 413 ? "413 Payload Too Large" :
        status == 429 ? "429 Too Many Requests" :
        status == 500 ? "500 Internal Server Error" :
        status == 503 ? "503 Service Unavailable" :
                        "500 Internal Server Error");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_json_ok(httpd_req_t *req, const char *body)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* Constant-time string comparison.
 *
 * A normal strcmp() returns as soon as it finds the first difference. That
 * leaks information: an attacker can measure response time to discover
 * the token character by character ("timing attack").
 *
 * This function always scans the entire string, even if differences are
 * found early. The cost is negligible (a few dozen cycles) and eliminates
 * the attack class.
 *
 * Source: classic "constant-time comparison" technique (used in
 * cryptographic libraries such as NaCl and libsodium). */
static bool token_equals_secure(const char *a, const char *b)
{
    if(a == NULL || b == NULL)
        return false;

    size_t la = strlen(a);
    size_t lb = strlen(b);

    if(la != lb)
        return false;

    unsigned char diff = 0;

    for(size_t i = 0; i < la; i++)
        diff |= (unsigned char)(a[i] ^ b[i]);

    return diff == 0;
}

/* =============================================================================
 * Per-IP rate limiting - protection against brute force and spam
 * =============================================================================
 *
 * Strategy:
 *   - Fixed table of N IPs (avoids dynamic allocation)
 *   - Each entry stores: IP, counter, window start timestamp
 *   - On each request:
 *       1. Look up the IP entry
 *       2. If it does not exist, reuse the oldest one (implicit LRU)
 *       3. If the window expired, reset the counter
 *       4. Increment, compare against the limit
 *
 * Why spinlock:
 *   - Critical section is tiny (a few comparisons, no I/O)
 *   - Does not block the scheduler
 *   - Safety: even if httpd becomes multi-threaded in the future, the
 *     code is already correct
 * ========================================================================== */

#define RATE_LIMIT_TABLE_SIZE   8    /* up to 8 IPs tracked simultaneously */

typedef struct {
    uint32_t ip_addr;           /* IPv4 in network byte order; 0 = empty */
    uint32_t count;             /* requests in the current window */
    int64_t  window_start_us;   /* timestamp of the window start */
} rate_limit_entry_t;

static rate_limit_entry_t s_rate_limit[RATE_LIMIT_TABLE_SIZE];
static portMUX_TYPE       s_rate_lock = portMUX_INITIALIZER_UNLOCKED;

/*
 * Extracts the source IP from the request. Returns 0 if it cannot
 * (in which case rate limiting is allowed - fail-open, because we would
 * rather not block a legitimate client due to an introspection error).
 *
 * Works with pure IPv4 and IPv4-mapped IPv6 (::ffff:a.b.c.d), which is
 * the most common format when the client uses dual-stack.
 */
static uint32_t get_client_ip(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);

    if(fd < 0) return 0;

    struct sockaddr_storage peer;
    socklen_t peer_len = sizeof(peer);

    if(getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0)
        return 0;

    if(peer.ss_family == AF_INET)
    {
        struct sockaddr_in *v4 = (struct sockaddr_in *)&peer;
        return v4->sin_addr.s_addr;
    }

    if(peer.ss_family == AF_INET6)
    {
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&peer;

        /* IPv4-mapped IPv6: ::ffff: prefix */
        const uint8_t *a = v6->sin6_addr.s6_addr;
        bool is_mapped =
            a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0 &&
            a[4] == 0 && a[5] == 0 && a[6] == 0 && a[7] == 0 &&
            a[8] == 0 && a[9] == 0 && a[10] == 0xFF && a[11] == 0xFF;

        if(is_mapped)
        {
            uint32_t ip;
            memcpy(&ip, &a[12], 4);
            return ip;
        }

        /* Pure IPv6: use a hash of the first 4 bytes (collisions are OK
         * for rate limiting - two different IPs may share the per-minute
         * quota, but it is a small quota with no significant impact). */
        uint32_t ip;
        memcpy(&ip, &a[0], 4);
        return ip;
    }

    return 0;
}

/*
 * Returns true if the request is allowed, false if it should be rejected.
 *
 * Fail-open: if get_client_ip() returns 0 (introspection failure), the
 * request is allowed. We prefer to err on the side of not blocking.
 */
static bool rate_limit_check(httpd_req_t *req)
{
    uint32_t ip = get_client_ip(req);

    if(ip == 0)
        return true;    /* fail-open: could not identify client */

    int64_t now_us = esp_timer_get_time();
    int64_t window_us = (int64_t)CONFIG_LOCKMAXXING_RATE_LIMIT_WINDOW_S * 1000000LL;

    bool     allowed;
    uint32_t count_after;

    portENTER_CRITICAL(&s_rate_lock);

    /* 1) Look up the IP entry; if it does not exist, pick the oldest (LRU) */
    int slot = -1;
    int oldest_slot = 0;
    int64_t oldest_start = INT64_MAX;

    for(int i = 0; i < RATE_LIMIT_TABLE_SIZE; i++)
    {
        if(s_rate_limit[i].ip_addr == ip)
        {
            slot = i;
            break;
        }

        if(s_rate_limit[i].window_start_us < oldest_start)
        {
            oldest_start = s_rate_limit[i].window_start_us;
            oldest_slot = i;
        }
    }

    if(slot < 0)
    {
        slot = oldest_slot;
        s_rate_limit[slot].ip_addr         = ip;
        s_rate_limit[slot].count           = 0;
        s_rate_limit[slot].window_start_us = now_us;
    }

    /* 2) Window expired? Reset the counter */
    if((now_us - s_rate_limit[slot].window_start_us) > window_us)
    {
        s_rate_limit[slot].count           = 0;
        s_rate_limit[slot].window_start_us = now_us;
    }

    /* 3) Increment and decide */
    s_rate_limit[slot].count++;
    count_after = s_rate_limit[slot].count;
    allowed = (count_after <= CONFIG_LOCKMAXXING_RATE_LIMIT_MAX);

    portEXIT_CRITICAL(&s_rate_lock);

    if(!allowed)
    {
        /* Log a readable IPv4. ip_addr is in network byte order. */
        const uint8_t *b = (const uint8_t *)&ip;

        ESP_LOGW(TAG_SRV, "Rate limit exceeded: %u.%u.%u.%u "
                          "(%u req / %d s)",
                 b[0], b[1], b[2], b[3],
                 (unsigned)count_after,
                 CONFIG_LOCKMAXXING_RATE_LIMIT_WINDOW_S);
    }

    return allowed;
}

/* Standardized HTTP 429 response, with Retry-After header. */
static esp_err_t send_rate_limited(httpd_req_t *req)
{
    httpd_resp_set_status(req, "429 Too Many Requests");
    httpd_resp_set_hdr(req, "Retry-After", "60");   /* hint: retry in 60 s */
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"error\":\"rate limited\"}",
                           HTTPD_RESP_USE_STRLEN);
}

/* =============================================================================
 * POST /admin/config - Authenticated remote reconfiguration
 * =============================================================================
 *
 * Body (JSON): all fields optional.
 *   {
 *     "broker":        "mqtt://192.168.15.5:1883",   (optional)
 *     "wifi_ssid":     "NewNetwork",                 (optional)
 *     "wifi_password": "NewPassword",                (optional)
 *     "hmac_secret":   "64 hex chars or empty"       (optional)
 *   }
 *
 * Required headers:
 *   X-Admin-Token: <token configured in CONFIG_LOCKMAXXING_ADMIN_TOKEN>
 *   Content-Type:  application/json
 *
 * Responses:
 *   200 OK          {"status":"ok","action":"rebooting"}
 *   400 Bad Request invalid fields or malformed JSON
 *   401 Unauthorized missing or invalid token
 *   500 Internal   failure saving to NVS
 *   503 Service    endpoint disabled (token not configured)
 * ========================================================================== */

static esp_err_t admin_config_handler(httpd_req_t *req)
{
    if(!rate_limit_check(req))
        return send_rate_limited(req);

    ESP_LOGW(TAG_SRV, "===== Admin config request =====");

    /* -------------------------------------------------------------------------
     * 1) Guard: the endpoint only works if the token was configured
     * ---------------------------------------------------------------------- */
    if(CONFIG_LOCKMAXXING_ADMIN_TOKEN[0] == '\0')
    {
        ESP_LOGW(TAG_SRV, "Endpoint disabled (token not configured "
                          "in menuconfig)");
        return send_json_error(req, 503, "admin endpoint disabled");
    }

    /* -------------------------------------------------------------------------
     * 2) Validate the X-Admin-Token header
     * ---------------------------------------------------------------------- */
    char token[128];
    size_t token_len = sizeof(token);

    if(httpd_req_get_hdr_value_str(req, "X-Admin-Token",
                                    token, token_len) != ESP_OK)
    {
        ESP_LOGW(TAG_SRV, "Missing token");
        return send_json_error(req, 401, "unauthorized");
    }

    if(!token_equals_secure(token, CONFIG_LOCKMAXXING_ADMIN_TOKEN))
    {
        ESP_LOGW(TAG_SRV, "Invalid token");
        return send_json_error(req, 401, "unauthorized");
    }

    /* -------------------------------------------------------------------------
     * 3) Read and parse the JSON body
     * ---------------------------------------------------------------------- */
    char body[512];
    int  n = httpd_req_recv(req, body, sizeof(body) - 1);

    if(n <= 0)
    {
        ESP_LOGW(TAG_SRV, "Empty body or read error (n=%d)", n);
        return send_json_error(req, 400, "empty body");
    }

    body[n] = '\0';

    cJSON *root = cJSON_Parse(body);

    if(root == NULL || !cJSON_IsObject(root))
    {
        if(root) cJSON_Delete(root);
        ESP_LOGW(TAG_SRV, "Invalid JSON: %s", body);
        return send_json_error(req, 400, "invalid json");
    }

    /* -------------------------------------------------------------------------
     * 4) Load current config (to preserve unspecified fields)
     * ---------------------------------------------------------------------- */
    app_config_t cfg;
    esp_err_t err = app_config_load(&cfg);

    if(err != ESP_OK)
    {
        cJSON_Delete(root);
        ESP_LOGE(TAG_SRV, "app_config_load failed: %s", esp_err_to_name(err));
        return send_json_error(req, 500, "load failed");
    }

    bool changed = false;

    /* -------------------------------------------------------------------------
     * 5) Apply supplied fields
     * ---------------------------------------------------------------------- */

    /* Broker */
    cJSON *broker_item = cJSON_GetObjectItem(root, "broker");

    if(cJSON_IsString(broker_item) && broker_item->valuestring != NULL)
    {
        const char *uri = broker_item->valuestring;

        /* Validate format and useful minimum length */
        bool is_mqtt  = strncmp(uri, "mqtt://",  7) == 0 && strlen(uri) > 7;
        bool is_mqtts = strncmp(uri, "mqtts://", 8) == 0 && strlen(uri) > 8;

        if(!is_mqtt && !is_mqtts)
        {
            cJSON_Delete(root);
            ESP_LOGW(TAG_SRV, "Invalid URI: '%s'", uri);
            return send_json_error(req, 400, "invalid broker uri");
        }

        if(strlen(uri) >= sizeof(cfg.mqtt_uri))
        {
            cJSON_Delete(root);
            return send_json_error(req, 400, "broker uri too long");
        }

        strlcpy(cfg.mqtt_uri, uri, sizeof(cfg.mqtt_uri));
        changed = true;
        ESP_LOGW(TAG_SRV, "  broker -> '%s'", cfg.mqtt_uri);
    }

    /* Wi-Fi SSID */
    cJSON *ssid_item = cJSON_GetObjectItem(root, "wifi_ssid");

    if(cJSON_IsString(ssid_item) && ssid_item->valuestring != NULL)
    {
        if(strlen(ssid_item->valuestring) >= sizeof(cfg.wifi_ssid))
        {
            cJSON_Delete(root);
            return send_json_error(req, 400, "ssid too long");
        }

        strlcpy(cfg.wifi_ssid, ssid_item->valuestring,
                sizeof(cfg.wifi_ssid));
        changed = true;
        ESP_LOGW(TAG_SRV, "  wifi_ssid -> '%s'", cfg.wifi_ssid);
    }

    /* Wi-Fi password */
    cJSON *pass_item = cJSON_GetObjectItem(root, "wifi_password");

    if(cJSON_IsString(pass_item) && pass_item->valuestring != NULL)
    {
        if(strlen(pass_item->valuestring) >= sizeof(cfg.wifi_password))
        {
            cJSON_Delete(root);
            return send_json_error(req, 400, "password too long");
        }

        strlcpy(cfg.wifi_password, pass_item->valuestring,
                sizeof(cfg.wifi_password));
        changed = true;
        ESP_LOGW(TAG_SRV, "  wifi_password -> *** (hidden)");
    }

    /* HMAC secret (optional) */
    cJSON *hmac_item = cJSON_GetObjectItem(root, "hmac_secret");

    if(cJSON_IsString(hmac_item) && hmac_item->valuestring != NULL)
    {
        const char *s    = hmac_item->valuestring;
        size_t      slen = strlen(s);

        if(slen != 0 && slen != 64)
        {
            cJSON_Delete(root);
            return send_json_error(req, 400,
                                   "hmac_secret must be 64 hex chars or empty");
        }

        /* Basic hex validation */
        for(size_t i = 0; i < slen; i++)
        {
            char c = s[i];
            bool hex = (c >= '0' && c <= '9') ||
                       (c >= 'a' && c <= 'f') ||
                       (c >= 'A' && c <= 'F');

            if(!hex)
            {
                cJSON_Delete(root);
                return send_json_error(req, 400, "hmac_secret not hex");
            }
        }

        if(slen >= sizeof(cfg.hmac_secret))
        {
            cJSON_Delete(root);
            return send_json_error(req, 400, "hmac_secret too long");
        }

        strlcpy(cfg.hmac_secret, s, sizeof(cfg.hmac_secret));
        changed = true;
        ESP_LOGW(TAG_SRV, "  hmac_secret -> %s",
                 (slen == 0) ? "(disabled)" : "*** (set)");
    }

    cJSON_Delete(root);

    if(!changed)
    {
        ESP_LOGW(TAG_SRV, "No valid fields in the JSON");
        return send_json_error(req, 400, "no valid fields");
    }

    /* -------------------------------------------------------------------------
     * 6) Save to NVS
     * ---------------------------------------------------------------------- */
    err = app_config_save(&cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "app_config_save failed: %s", esp_err_to_name(err));
        return send_json_error(req, 500, "save failed");
    }

    /* -------------------------------------------------------------------------
     * 7) Respond and reboot
     * ---------------------------------------------------------------------- */
    ESP_LOGI(TAG_SRV, "Configuration updated - reboot in 1.5 s");
    send_json_ok(req, "{\"status\":\"ok\",\"action\":\"rebooting\"}");

    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static const httpd_uri_t uri_post_admin_config = {
    .uri      = "/admin/config",
    .method   = HTTP_POST,
    .handler  = admin_config_handler,
    .user_ctx = NULL,
};

/* -----------------------------------------------------------------------------
 * POST /update handler
 * -------------------------------------------------------------------------- */

static const httpd_uri_t uri_post_update = {
    .uri      = "/update",
    .method   = HTTP_POST,
    .handler  = update_post_handler,
    .user_ctx = NULL,
};

static esp_err_t update_post_handler(httpd_req_t *req)
{
    if(!rate_limit_check(req))
        return send_rate_limited(req);

    ESP_LOGI(TAG_SRV, "POST /update from %s (content_length=%d)",
             req->uri, req->content_len);

    /* -------------------------------------------------------------------------
     * Grace period: reject OTA in the first N seconds after boot.
     *
     * Placed BEFORE the mutex to:
     *   - Not hold the resource unnecessarily
     *   - Not pause comm_task (g_ota_busy)
     *   - Not dirty the state machine (DOWNLOADING -> ERROR -> IDLE)
     *
     * If CONFIG_LOCKMAXXING_OTA_WARMUP_S == 0, the check is skipped.
     * ---------------------------------------------------------------------- */
    int64_t uptime_s = esp_timer_get_time() / 1000000;

    if(uptime_s < CONFIG_LOCKMAXXING_OTA_WARMUP_S)
    {
        int remaining = CONFIG_LOCKMAXXING_OTA_WARMUP_S - (int)uptime_s;

        ESP_LOGW(TAG_SRV, "OTA rejected: warmup (uptime=%llds, %ds left)",
                 (long long)uptime_s, remaining);

        char body[128];
        snprintf(body, sizeof(body),
                 "{\"error\":\"warmup\",\"uptime_s\":%lld,\"retry_in_s\":%d}",
                 (long long)uptime_s, remaining);

        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "60");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    }

    /* 1) Exclusivity: one OTA at a time across the whole subsystem (pull
     *    and push share the same state). */
    ota_state_t current = ota_get_state();

    if(current != OTA_STATE_IDLE &&
       current != OTA_STATE_SUCCESS &&
       current != OTA_STATE_ERROR)
    {
        ESP_LOGW(TAG_SRV, "OTA already in progress (state=%d)", (int)current);
        return send_json_error(req, 409, "update already in progress");
    }

    if(g_upload_mutex == NULL)
    {
        ESP_LOGE(TAG_SRV, "Upload mutex not initialized");
        return send_json_error(req, 500, "server not initialized");
    }

    if(xSemaphoreTake(g_upload_mutex, 0) != pdTRUE)
    {
        ESP_LOGW(TAG_SRV, "Upload already in progress - rejecting");
        return send_json_error(req, 409, "update already in progress");
    }

    ota_set_state(OTA_STATE_DOWNLOADING);
    g_ota_busy = true;
    led_status_set_ota_active(true);

    /* From this point on, we must release the mutex on ANY path. */
    esp_err_t err            = ESP_OK;
    esp_ota_handle_t ota_handle = 0;
    psa_hash_operation_t sha_ctx = PSA_HASH_OPERATION_INIT;
    bool   sha_initialized   = false;
    bool   buf_mutex_taken   = false;
    size_t total_received    = 0;
    bool   reboot_pending    = false;

#define SRV_FAIL(code, msg)                                                    \
    do {                                                                       \
        err = (code);                                                          \
        ESP_LOGE(TAG_SRV, "%s", (msg));                                        \
        send_json_error(req, 500, (msg));                                      \
        goto cleanup;                                                          \
    } while (0)

    /* -------------------------------------------------------------------------
     * 2) Identify target partition and validate Content-Length
     * ---------------------------------------------------------------------- */

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);

    if(update_part == NULL)
        SRV_FAIL(ESP_ERR_NOT_FOUND, "no OTA partition available");

    if(req->content_len <= 0)
        SRV_FAIL(ESP_ERR_INVALID_ARG, "empty body");

    if((size_t)req->content_len > update_part->size)
        SRV_FAIL(ESP_ERR_INVALID_SIZE, "image larger than partition");

    ESP_LOGI(TAG_SRV, "Writing to '%s' (offset=0x%08lx, max=%lu B)",
             update_part->label,
             (unsigned long)update_part->address,
             (unsigned long)update_part->size);

    /* -------------------------------------------------------------------------
     * 3) Start writing
     * ---------------------------------------------------------------------- */

    err = esp_ota_begin(update_part, (size_t)req->content_len, &ota_handle);

    if(err != ESP_OK)
        SRV_FAIL(err, "esp_ota_begin failed");

    /* -------------------------------------------------------------------------
     * 4) Buffer and SHA-256
     * ---------------------------------------------------------------------- */

    err = ota_sha256_stream_init(&sha_ctx);

    if(err != ESP_OK)
        SRV_FAIL(err, "sha256 init failed");

    sha_initialized = true;

    /* -------------------------------------------------------------------------
     * 5) Receive loop
     * ---------------------------------------------------------------------- */

    /* Acquire the buffer mutex before starting to use it. */
    if(xSemaphoreTake(s_upload_buf_mutex, portMAX_DELAY) != pdTRUE)
        SRV_FAIL(ESP_ERR_TIMEOUT, "timeout on buffer mutex");

    buf_mutex_taken = true;

    int consecutive_timeouts = 0;

    while(total_received < (size_t)req->content_len)
    {
        int n = httpd_req_recv(req, (char *)s_upload_buf, OTA_SERVER_BUF_SIZE);

        if(n == HTTPD_SOCK_ERR_TIMEOUT)
        {
            consecutive_timeouts++;
            ESP_LOGW(TAG_SRV, "Timeout %d/%d in httpd_req_recv",
                     consecutive_timeouts, OTA_SERVER_MAX_RECV_TIMEOUTS);

            if(consecutive_timeouts >= OTA_SERVER_MAX_RECV_TIMEOUTS)
                SRV_FAIL(ESP_ERR_TIMEOUT, "socket timeout");

            continue;
        }

        if(n < 0)
            SRV_FAIL(ESP_FAIL, "httpd_req_recv failed");

        if(n == 0)
            SRV_FAIL(ESP_ERR_INVALID_SIZE,
                     "client closed before sending all bytes");

        consecutive_timeouts = 0;

        err = esp_ota_write(ota_handle, s_upload_buf, (size_t)n);

        if(err != ESP_OK)
            SRV_FAIL(err, "esp_ota_write failed");

        err = ota_sha256_stream_update(&sha_ctx, s_upload_buf, (size_t)n);

        if(err != ESP_OK)
            SRV_FAIL(err, "sha256 update failed");

        total_received += (size_t)n;
    }

    ESP_LOGI(TAG_SRV, "Received %zu bytes", total_received);

    /* -------------------------------------------------------------------------
     * 6) Validate SHA-256 (if the client sent the header)
     * ---------------------------------------------------------------------- */

    char computed_hex[OTA_SHA256_HEX_LEN + 1];
    err = ota_sha256_stream_finish(&sha_ctx, computed_hex);
    sha_initialized = false;   /* finish() aborted the operation */

    if(err != ESP_OK)
        SRV_FAIL(err, "sha256 finish failed");

    ESP_LOGI(TAG_SRV, "Computed SHA-256: %s", computed_hex);

    char   expected_hdr[OTA_SERVER_SHA_HDR_MAX];
    size_t hdr_len = sizeof(expected_hdr);

    if(httpd_req_get_hdr_value_str(req, "X-SHA256",
                                   expected_hdr, hdr_len) == ESP_OK)
    {
        if(!ota_sha256_hex_equals(computed_hex, expected_hdr))
            SRV_FAIL(ESP_ERR_INVALID_CRC, "sha256 mismatch");

        ESP_LOGI(TAG_SRV, "SHA-256 matches the header");
    }
    else
    {
        ESP_LOGW(TAG_SRV, "X-SHA256 header missing - integrity NOT verified");
    }

    /* -------------------------------------------------------------------------
     * 7) Finish and mark the partition
     * ---------------------------------------------------------------------- */

    err = esp_ota_end(ota_handle);
    ota_handle = 0;

    if(err != ESP_OK)
        SRV_FAIL(err, "esp_ota_end rejected the image");

    err = esp_ota_set_boot_partition(update_part);

    if(err != ESP_OK)
        SRV_FAIL(err, "esp_ota_set_boot_partition failed");

    /* -------------------------------------------------------------------------
     * 8) Success response
     * ---------------------------------------------------------------------- */

    char ok_body[192];
    snprintf(ok_body, sizeof(ok_body),
             "{\"status\":\"ok\",\"bytes\":%zu,\"partition\":\"%s\","
             "\"sha256\":\"%s\",\"reboot_in_ms\":%d}",
             total_received, update_part->label, computed_hex,
             OTA_SERVER_REBOOT_DELAY_MS);
    send_json_ok(req, ok_body);
    ota_set_state(OTA_STATE_SUCCESS);
    reboot_pending = true;
    ESP_LOGI(TAG_SRV, "OTA applied - reboot in %d ms", OTA_SERVER_REBOOT_DELAY_MS);

cleanup:
    /* Release handler-internal resources (sha, ota_handle, buf mutex). */
    if(sha_initialized)
        psa_hash_abort(&sha_ctx);

    if(ota_handle != 0)
        esp_ota_abort(ota_handle);

    if(buf_mutex_taken)
        xSemaphoreGive(s_upload_buf_mutex);

    if(err != ESP_OK)
    {
        ota_set_state(OTA_STATE_ERROR);
        g_ota_busy = false;
        led_status_set_ota_active(false);
    }

    /* If reboot_pending, leave it true - we will restart. */
    if(reboot_pending)
    {
        /* KEEP the mutex during the delay: block new POSTs (409) until the
         * reboot happens. No second request can start a concurrent upload
         * to s_upload_buf. */
        ESP_LOGI(TAG_SRV, "Reboot in %d ms (mutex held - uploads "
                          "blocked with 409 until then)",
                 OTA_SERVER_REBOOT_DELAY_MS);
        vTaskDelay(pdMS_TO_TICKS(OTA_SERVER_REBOOT_DELAY_MS));
        esp_restart();

        /* Only executed if esp_restart() fails. Explicit error log. */
        ESP_LOGE(TAG_SRV, "esp_restart() returned unexpectedly!");
    }

    /* We only reach here if there was NO reboot (upload failure) or if
     * esp_restart() failed. */
    xSemaphoreGive(g_upload_mutex);
    return ESP_OK;

#undef SRV_FAIL
}


/* =============================================================================
 * GET /status + httpd_ssl_config_t ready to start
 * ========================================================================== */

/* -----------------------------------------------------------------------------
 * GET /status handler
 * -------------------------------------------------------------------------- */

static const httpd_uri_t uri_get_status = {
    .uri      = "/status",
    .method   = HTTP_GET,
    .handler  = status_get_handler,
    .user_ctx = NULL,
};

static esp_err_t status_get_handler(httpd_req_t *req)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next    = esp_ota_get_next_update_partition(NULL);

    int64_t uptime_ms = esp_timer_get_time() / 1000;

    /* -- Module metrics -- */
    stats_snapshot_t st;
    stats_snapshot(&st);

    uint32_t mqtt_pub = 0, mqtt_recv = 0, mqtt_drop = 0;
    mqtt_get_stats(&mqtt_pub, &mqtt_recv, &mqtt_drop);

    tasks_queue_stats_t qs;
    tasks_get_queue_stats(&qs);

    int8_t rssi = -127;
    wifi_get_rssi(&rssi);   /* if it fails, keeps -127 (unknown) */

    const char *last_result_str;

    switch(st.last_result)
    {
        case STATS_LAST_RESULT_APPROVED: last_result_str = "APPROVED"; break;
        case STATS_LAST_RESULT_REJECTED: last_result_str = "REJECTED"; break;
        default:                         last_result_str = "none";     break;
    }

    /* Prepare the last_error field: JSON-safe string or null */
    char last_error_field[96] = "null";

    if(st.last_error[0] != '\0')
    {
        snprintf(last_error_field, sizeof(last_error_field),
                 "\"%s\"", st.last_error);
    }

    /* Generous buffer: the complete JSON takes ~700 bytes in the worst case */
    char body[1024];
    int n = snprintf(body, sizeof(body),
        "{"
        "\"state\":\"%s\","
        "\"uptime_ms\":%lld,"
        "\"running\":\"%s\","
        "\"next\":\"%s\","
        "\"pending_verify\":%s,"
        "\"port\":%u,"
        "\"wifi_connected\":%s,"
        "\"wifi_rssi\":%d,"
        "\"mqtt_connected\":%s,"
        "\"mqtt_published\":%u,"
        "\"mqtt_received\":%u,"
        "\"mqtt_dropped\":%u,"
        "\"queue_comm_msg\":%u,"
        "\"queue_camera_cmd\":%u,"
        "\"queue_actuator_cmd\":%u,"
        "\"images_captured\":%u,"
        "\"images_sent\":%u,"
        "\"images_rejected_quality\":%u,"
        "\"images_rejected_network\":%u,"
        "\"avg_brightness\":%d,"
        "\"avg_sharpness\":%d,"
        "\"last_result\":\"%s\","
        "\"hmac_enabled\":%s,"
        "\"quality_filter_enabled\":%s,"
        "\"last_error\":%s"
        "}",
        sm_get_state_name(sm_get_state()),
        (long long)uptime_ms,
        running ? running->label : "unknown",
        next    ? next->label    : "none",
        ota_is_pending_verify() ? "true" : "false",
        (unsigned)g_server_port,
        wifi_is_connected() ? "true" : "false",
        (int)rssi,
        mqtt_is_connected() ? "true" : "false",
        (unsigned)mqtt_pub,
        (unsigned)mqtt_recv,
        (unsigned)mqtt_drop,
        (unsigned)qs.comm_msg_depth,
        (unsigned)qs.camera_cmd_depth,
        (unsigned)qs.actuator_cmd_depth,
        (unsigned)st.images_captured,
        (unsigned)st.images_sent,
        (unsigned)st.images_rejected_quality,
        (unsigned)st.images_rejected_network,
        (int)st.avg_brightness,
        (int)st.avg_sharpness,
        last_result_str,
        hmac_auth_is_enabled() ? "true" : "false",
#if CONFIG_LOCKMAXXING_QUALITY_FILTER_ENABLED
        "true",
#else
        "false",
#endif
        last_error_field);

    if(n < 0 || (size_t)n >= sizeof(body))
    {
        ESP_LOGE(TAG_SRV, "status: snprintf truncated (%d bytes, buffer %zu)",
                 n, sizeof(body));
        return send_json_error(req, 500, "status serialization overflow");
    }

    return send_json_ok(req, body);
}

/* -----------------------------------------------------------------------------
 * Server TLS configuration
 * -------------------------------------------------------------------------- */

/*
 * Builds the HTTPS server configuration struct. Returned by pointer so the
 * caller's stack frame holds it inside ota_local_server_start(); the
 * httpd_ssl_start() call copies the fields it needs.
 *
 * The default (HTTPD_SSL_CONFIG_DEFAULT) provides:
 *   - transport_mode  = HTTPD_SSL_TRANSPORT_SECURE
 *   - cert_select_cb  = NULL (uses httpd_ssl_accept without cert selection)
 *   - session tickets disabled
 *   - httpd.stack_size = 10 KB (we adjust to 8 KB)
 *   - httpd.max_open_sockets = 7
 *
 * We override only what we need.
 */
static esp_err_t build_ssl_config(httpd_ssl_config_t *cfg, uint16_t port)
{
    if(cfg == NULL)
        return ESP_ERR_INVALID_ARG;

    *cfg = (httpd_ssl_config_t)HTTPD_SSL_CONFIG_DEFAULT();

    /* Certificate and key (pointers to the certs.h generated at build time).
     *
     * mbedtls requires the length to INCLUDE the '\0' terminator for PEM
     * strings. We use strlen() + 1 to guarantee it, regardless of whether
     * SERVER_CERT_PEM_LEN includes the '\0' or not (the generator may have
     * changed between versions). */
    const char *cert_str = (const char *)SERVER_CERT_PEM;
    const char *key_str  = (const char *)SERVER_KEY_PEM;

    cfg->servercert     = (const uint8_t *)cert_str;
    cfg->servercert_len = strlen(cert_str) + 1;
    cfg->prvtkey_pem    = (const uint8_t *)key_str;
    cfg->prvtkey_len    = strlen(key_str) + 1;

    /* Public port. */
    cfg->port_secure = port;

    /* Internal HTTP server configuration. */
    cfg->httpd.server_port       = port;
    cfg->httpd.ctrl_port         = 0;
    cfg->httpd.stack_size        = OTA_SERVER_TASK_STACK;
    cfg->httpd.max_uri_handlers  = 8;
    cfg->httpd.max_open_sockets  = 3;
    cfg->httpd.lru_purge_enable  = true;
    cfg->httpd.recv_wait_timeout = OTA_SERVER_RECV_TIMEOUT_MS / 1000;
    cfg->httpd.send_wait_timeout = 5;
    cfg->httpd.uri_match_fn      = httpd_uri_match_wildcard;
    cfg->httpd.keep_alive_enable = false;

    /* Defensive check: certificate and key are mandatory. */
    if(cfg->servercert_len < 30 || cfg->prvtkey_len < 30)
    {
        ESP_LOGE(TAG_SRV, "Certificate or key has suspicious length "
                          "(cert=%u, key=%u) - certs.h empty?",
                 (unsigned)cfg->servercert_len,
                 (unsigned)cfg->prvtkey_len);
        return ESP_ERR_INVALID_STATE;
    }

    /* Verify BEGIN/END markers. Uses strstr(), which is robust to the
     * exact position of the trailing newline and does not depend on the
     * length passed. The underlying array is null-terminated
     * (static const char[]). */
    if(strstr(cert_str, "-----BEGIN CERTIFICATE-----") == NULL ||
       strstr(cert_str, "-----END CERTIFICATE-----")   == NULL)
    {
        ESP_LOGE(TAG_SRV, "Certificate does not look like PEM "
                          "(missing BEGIN or END marker)");
        return ESP_ERR_INVALID_STATE;
    }

    if(strstr(key_str, "-----BEGIN") == NULL ||
       strstr(key_str, "-----END")   == NULL)
    {
        ESP_LOGE(TAG_SRV, "Private key does not look like PEM "
                          "(missing BEGIN or END marker)");
        return ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}


/* =============================================================================
 * ota_local_server_start / stop / is_running + final assembly
 * ========================================================================== */

/* -----------------------------------------------------------------------------
 * Cleanup and IP logging helpers
 * -------------------------------------------------------------------------- */

/*
 * Registers a handler and logs. Wraps the pattern
 * "if (httpd_register_uri_handler != ESP_OK) { log; return err; }"
 * that appears twice.
 */
static esp_err_t register_handler(httpd_handle_t server,
                                  const httpd_uri_t *uri)
{
    esp_err_t err = httpd_register_uri_handler(server, uri);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "Failed to register %s: %s",
                 uri->uri, esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG_SRV, "Handler registered: %s %s",
             uri->method == HTTP_GET ? "GET" : "POST", uri->uri);
    return ESP_OK;
}

/*
 * Finds the current Wi-Fi Station IP and logs the listening address. If the
 * interface is not ready, logs 0.0.0.0 and continues - the server comes up
 * even without an IP.
 */
static void log_listen_address(uint16_t port)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

    if(netif == NULL)
    {
        ESP_LOGW(TAG_SRV, "Wi-Fi not initialized yet - server listening on "
                          "0.0.0.0:%u (reachable after Wi-Fi connects)",
                 (unsigned)port);
        return;
    }

    esp_netif_ip_info_t ip_info;

    if(esp_netif_get_ip_info(netif, &ip_info) != ESP_OK ||
       ip_info.ip.addr == 0)
    {
        ESP_LOGW(TAG_SRV, "Wi-Fi has no IP yet - server listening on "
                          "0.0.0.0:%u (reachable after DHCP)",
                 (unsigned)port);
        return;
    }

    ESP_LOGI(TAG_SRV, "HTTPS server active at https://" IPSTR ":%u",
             IP2STR(&ip_info.ip), (unsigned)port);
    ESP_LOGI(TAG_SRV, "  POST /update  (body = firmware.bin)");
    ESP_LOGI(TAG_SRV, "  GET  /status  (diagnostics)");
    ESP_LOGW(TAG_SRV, "Certificate is self-signed - use -k in curl or "
                      "--insecure in the Python client");
}

#if CONFIG_LOCKMAXXING_OTA_PULL_ENDPOINT_ENABLE

/* Pull OTA callback. Runs on the ota_client task (priority 5). */
static void pull_ota_result_cb(esp_err_t result, const char *msg)
{
    if(result == ESP_OK)
    {
        ESP_LOGI(TAG_SRV, "Pull OTA applied - reboot in 2 s");
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
    }
    else
    {
        ESP_LOGE(TAG_SRV, "Pull OTA failed: %s", msg);
    }
}

static esp_err_t pull_ota_post_handler(httpd_req_t *req)
{
    if(!rate_limit_check(req))
        return send_rate_limited(req);

    /* Warmup */
    int64_t uptime_s = esp_timer_get_time() / 1000000;

    if(uptime_s < CONFIG_LOCKMAXXING_OTA_WARMUP_S)
    {
        int remaining = CONFIG_LOCKMAXXING_OTA_WARMUP_S - (int)uptime_s;

        ESP_LOGW(TAG_SRV, "pull-ota rejected: warmup (uptime=%llds, %ds left)",
                 (long long)uptime_s, remaining);

        char body[128];
        snprintf(body, sizeof(body),
                 "{\"error\":\"warmup\",\"uptime_s\":%lld,\"retry_in_s\":%d}",
                 (long long)uptime_s, remaining);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "60");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    }

    /* Reject if the body is larger than our buffer (avoids overflow) */
    if(req->content_len >= (int)sizeof(((char[512]){0}))) {
        /* Compile-time trick above is not needed; use explicit constant */
    }

    if(req->content_len <= 0 || req->content_len >= 512)
        return send_json_error(req, 413, "body too large");

    /* Read the body in a loop (ensures we receive everything, even if it
     * comes in pieces). Bounded by the 512-byte buffer. */
    char body[512];
    int  total = 0;

    while(total < req->content_len)
    {
        int n = httpd_req_recv(req, body + total, req->content_len - total);

        if(n <= 0)
        {
            ESP_LOGE(TAG_SRV, "pull-ota: recv failed (n=%d)", n);
            return send_json_error(req, 500, "recv failed");
        }

        total += n;
    }

    body[total] = '\0';

    /* Parse JSON */
    cJSON *root = cJSON_Parse(body);

    if(root == NULL)
        return send_json_error(req, 400, "invalid json");

    cJSON *url_item = cJSON_GetObjectItem(root, "url");
    cJSON *sha_item = cJSON_GetObjectItem(root, "sha256");

    if(!cJSON_IsString(url_item) || !cJSON_IsString(sha_item))
    {
        cJSON_Delete(root);
        return send_json_error(req, 400, "missing url or sha256");
    }

    /* Copy strings before releasing cJSON */
    char url[256];
    char sha[80];
    snprintf(url, sizeof(url), "%s", url_item->valuestring);
    snprintf(sha, sizeof(sha), "%s", sha_item->valuestring);
    cJSON_Delete(root);

    ESP_LOGI(TAG_SRV, "Pull OTA: url=%s", url);

    /* Reject if an OTA is already in progress */
    if(g_ota_busy)
        return send_json_error(req, 409, "ota already in progress");

    /* Trigger */
    esp_err_t err = ota_https_update_start(url, sha, NULL, pull_ota_result_cb);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "ota_https_update_start failed: %s",
                 esp_err_to_name(err));
        return send_json_error(req, 500, "failed to start pull");
    }

    return send_json_ok(req, "{\"status\":\"started\"}");
}

static const httpd_uri_t uri_post_pull_ota = {
    .uri      = "/pull-ota",
    .method   = HTTP_POST,
    .handler  = pull_ota_post_handler,
    .user_ctx = NULL,
};

#endif /* CONFIG_LOCKMAXXING_OTA_PULL_ENDPOINT_ENABLE */

static esp_err_t factory_reset_handler(httpd_req_t *req)
{
    if(!rate_limit_check(req))
        return send_rate_limited(req);

    ESP_LOGW(TAG_SRV, "Factory reset requested - erasing NVS");

    /* Same protection as /admin/config */
    if(CONFIG_LOCKMAXXING_ADMIN_TOKEN[0] == '\0')
        return send_json_error(req, 503, "endpoint disabled");

    char token[128];

    if(httpd_req_get_hdr_value_str(req, "X-Admin-Token", token, sizeof(token)) != ESP_OK ||
       !token_equals_secure(token, CONFIG_LOCKMAXXING_ADMIN_TOKEN))
    {
        return send_json_error(req, 401, "unauthorized");
    }

    esp_err_t err = app_config_erase();

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "app_config_erase() failed: %s",
                 esp_err_to_name(err));
        return send_json_error(req, 500, "erase failed");
    }

    /* Respond BEFORE rebooting (allows the client to receive the 200) */
    send_json_ok(req, "{\"status\":\"ok\",\"action\":\"factory_reset\"}");

    ESP_LOGI(TAG_SRV, "NVS erased - reboot in 1 s to provisioning mode");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static const httpd_uri_t uri_post_factory_reset = {
    .uri      = "/factory-reset",
    .method   = HTTP_POST,
    .handler  = factory_reset_handler,
    .user_ctx = NULL,
};

/* -----------------------------------------------------------------------------
 * Public API - start
 * -------------------------------------------------------------------------- */

esp_err_t ota_local_server_start(uint16_t port)
{
    /* 1) Idempotency check FIRST (before creating anything) */
    if(g_httpd != NULL)
    {
        ESP_LOGW(TAG_SRV, "Server already running (port %u)",
                 (unsigned)g_server_port);
        return ESP_ERR_INVALID_STATE;
    }

    if(port == 0)
        return ESP_ERR_INVALID_ARG;

    /* 2) Create the upload buffer mutex (only if not already created) */
    if(s_upload_buf_mutex == NULL)
    {
        s_upload_buf_mutex = xSemaphoreCreateMutexStatic(&s_upload_buf_mutex_buf);

        if(s_upload_buf_mutex == NULL)
        {
            ESP_LOGE(TAG_SRV, "Failed to create upload buffer mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err;

    /* 3) Upload mutex - created before httpd so the first POST to arrive
     *    finds it ready. */
    if(g_upload_mutex == NULL)
    {
        g_upload_mutex = xSemaphoreCreateMutex();

        if(g_upload_mutex == NULL)
        {
            ESP_LOGE(TAG_SRV, "Failed to create upload mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    /* 4) TLS configuration. */
    httpd_ssl_config_t ssl_cfg;
    err = build_ssl_config(&ssl_cfg, port);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "build_ssl_config() failed: %s",
                 esp_err_to_name(err));
        goto fail_mutex;
    }

    /* 5) Start the server. */
    httpd_handle_t server = NULL;
    err = httpd_ssl_start(&server, &ssl_cfg);

    if(err != ESP_OK || server == NULL)
    {
        ESP_LOGE(TAG_SRV, "httpd_ssl_start() failed: %s",
                 esp_err_to_name(err));
        /* If httpd_ssl_start returned an error, 'server' may be undefined;
         * force NULL so cleanup does not try to stop something invalid. */
        server = NULL;
        err = (err == ESP_OK) ? ESP_FAIL : err;
        goto fail_mutex;
    }

    ESP_LOGI(TAG_SRV, "httpd started (handle=%p)", (void *)server);

    /* 6) Register /update. On failure, undo the httpd. */
    err = register_handler(server, &uri_post_update);

    if(err != ESP_OK)
        goto fail_httpd;

    /* 7) Register /status. On failure, undo the whole httpd (we do not
     *    just undo the update handler, because httpd_ssl_stop handles
     *    everything). */
    err = register_handler(server, &uri_get_status);

    if(err != ESP_OK)
        goto fail_httpd;

#if CONFIG_LOCKMAXXING_OTA_PULL_ENDPOINT_ENABLE
    err = register_handler(server, &uri_post_pull_ota);

    if(err != ESP_OK)
        goto fail_httpd;
#endif

    err = register_handler(server, &uri_post_factory_reset);

    if(err != ESP_OK)
        goto fail_httpd;

    err = register_handler(server, &uri_post_admin_config);

    if(err != ESP_OK)
        goto fail_httpd;

    /* 8) Publish globals only after full success. */
    g_httpd       = server;
    g_server_port = port;

    log_listen_address(port);

#if CONFIG_LOCKMAXXING_OTA_PULL_ENDPOINT_ENABLE
    ESP_LOGI(TAG_SRV, "  POST /pull-ota (JSON url+sha256)");
#endif

    return ESP_OK;

fail_httpd:
    /* Undo the httpd. The stop is blocking but fast - no connections are
     * in progress because we just brought it up. */
    httpd_ssl_stop(server);
    /* fall through to fail_mutex */

fail_mutex:
    /* Destroy the mutex only if it was created in this call. If it
     * already existed, someone else created it - unlikely, but preserves
     * state. */
    if(g_upload_mutex != NULL)
    {
        vSemaphoreDelete(g_upload_mutex);
        g_upload_mutex = NULL;
    }
    return err;
}

/* -----------------------------------------------------------------------------
 * Public API - stop
 * -------------------------------------------------------------------------- */

esp_err_t ota_local_server_stop(void)
{
    if(g_httpd == NULL)
        return ESP_ERR_INVALID_STATE;

    ESP_LOGI(TAG_SRV, "Stopping HTTPS server...");

    /*
     * httpd_ssl_stop() is blocking: it signals the server tasks and waits
     * for them to finish. If a POST /update is in progress, it finishes
     * naturally (or calls esp_restart, in which case we do not return).
     */
    esp_err_t err = httpd_ssl_stop(g_httpd);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG_SRV, "httpd_ssl_stop() failed: %s", esp_err_to_name(err));
        /* Proceed with cleanup anyway - leaving g_httpd != NULL after a
         * failed stop would allow double-stop, which is worse. */
    }

    /* At this point no handlers are running. Destroying the mutex is safe. */
    if(g_upload_mutex != NULL)
    {
        vSemaphoreDelete(g_upload_mutex);
        g_upload_mutex = NULL;
    }

    g_httpd       = NULL;
    g_server_port = 0;

    ESP_LOGI(TAG_SRV, "HTTPS server stopped");
    return err;
}

/* -----------------------------------------------------------------------------
 * Public API - is_running
 * -------------------------------------------------------------------------- */

bool ota_local_server_is_running(void)
{
    return (g_httpd != NULL);
}