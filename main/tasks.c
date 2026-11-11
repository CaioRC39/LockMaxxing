/* =============================================================================
 * main/tasks.c - FreeRTOS task orchestration and cycle management
 * =============================================================================
 *
 * Implements the 4 FreeRTOS tasks and the cycle orchestration:
 *
 *   wifi_mqtt_task -> monitors the network, emits NETWORK_READY / NETWORK_DOWN
 *   camera_task    -> handles capture commands, delivers frames
 *   comm_task      -> state machine, sends the image, waits for the result
 *   actuator_task  -> runs the APPROVED / REJECTED sequences
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* ESP-IDF dependencies */
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/* Project dependencies */
#include "actuators.h"
#include "camera.h"
#include "config.h"
#include "hmac_auth.h"
#include "led_status.h"
#include "mqtt.h"
#include "ota.h"
#include "quality_filter.h"
#include "state_machine.h"
#include "stats.h"
#include "tasks.h"
#include "wifi.h"

/* Timeouts specific to this module (kept out of config.h to avoid clutter) */
#define TASKS_APPLY_TIMEOUT_MS      8000    /* actuator_task: ~3 s typ. + margin */
#define TASKS_ERROR_RECOVERY_MS     3000    /* delay before ERROR -> IDLE       */

static const char *TAG = CONFIG_LOG_TAG_TASKS;

/* Returns true if OTA is actively using network/flash. */
static inline bool is_ota_busy(void)
{
    return g_ota_busy;   /* atomic read of a volatile flag - non-blocking */
}

/* =============================================================================
 * Internal types
 * ============================================================================= */

/*
 * Command for camera_task. Currently has no fields - the command is just
 * "capture now". We keep a struct (rather than a simple int) so that
 * parameters can be added in the future (e.g., per-command resolution)
 * without breaking the queue.
 */
typedef struct {
    uint32_t reserved;
} camera_cmd_t;

/*
 * Message types that flow to comm_task.
 */
typedef enum {
    COMM_MSG_NETWORK_READY,   /* wifi and mqtt connected                  */
    COMM_MSG_NETWORK_DOWN,    /* wifi or mqtt dropped                     */
    COMM_MSG_CAMERA_FRAME,    /* data.frame = captured JPEG frame         */
    COMM_MSG_CAMERA_FAILED,   /* camera_task could not capture            */
    COMM_MSG_CAMERA_REJECTED, /* camera rejected the image                */
    COMM_MSG_RESULT,          /* data.result = result from the broker     */
    COMM_MSG_APPLY_DONE,      /* actuator_task finished the sequence      */
    COMM_MSG_TRIGGER_CAPTURE, /* external trigger (tasks_trigger_capture) */
} comm_msg_type_t;

/*
 * Unified message on the s_comm_msg_queue.
 *
 * All producers (wifi_mqtt_task, camera_task, actuator_task, the MQTT
 * callback, and tasks_trigger_capture) write here. comm_task is the only
 * consumer. The union only carries the fields relevant to `type` -
 * union size = size of the largest member (the rejection struct,
 * ~16 bytes on ESP32-S3, dominates over the pointer/frame and the
 * result pair).
 */
typedef struct {
    comm_msg_type_t type;
    union {
        struct {
            uint32_t image_id;
            bool     approved;
        } result;
        camera_frame_t *frame;
        struct {
            quality_result_t  reason;
            quality_metrics_t metrics;
        } rejection;
    } data;
} comm_msg_t;

/*
 * Command for actuator_task.
 */
typedef struct {
    actuator_result_t result;
} actuator_cmd_t;

/*
 * Internal state of comm_task.
 *
 * Each field has a specific purpose:
 *   state_start_tick        : when we entered the current state
 *   last_state              : to detect transitions at the top of each iteration
 *   pending_frame           : captured frame, awaiting send (SENDING)
 *   pending_image_id        : image ID (to correlate with the result)
 *   pending_apply_approved  : decided result, consumed by on_enter_state(APPLYING)
 */
typedef struct {
    TickType_t       state_start_tick;
    sm_state_t       last_state;
    camera_frame_t  *pending_frame;
    uint32_t         pending_image_id;
    bool             pending_apply_approved;
} comm_task_ctx_t;

/* =============================================================================
 * Static queues
 * =============================================================================
 *
 * Each queue uses xQueueCreateStatic: a StaticQueue_t + a storage buffer.
 * Exact size: N items * sizeof(item). Zero malloc.
 * ========================================================================== */

static StaticQueue_t s_camera_cmd_queue_static;
static uint8_t       s_camera_cmd_storage[TASKS_CAMERA_CMD_QUEUE_LEN * sizeof(camera_cmd_t)];
static QueueHandle_t s_camera_cmd_queue = NULL;

static StaticQueue_t s_comm_msg_queue_static;
static uint8_t       s_comm_msg_storage[TASKS_COMM_MSG_QUEUE_LEN * sizeof(comm_msg_t)];
static QueueHandle_t s_comm_msg_queue = NULL;

static StaticQueue_t s_actuator_cmd_queue_static;
static uint8_t       s_actuator_cmd_storage[TASKS_ACTUATOR_CMD_QUEUE_LEN * sizeof(actuator_cmd_t)];
static QueueHandle_t s_actuator_cmd_queue = NULL;

/* =============================================================================
 * Static tasks
 * =============================================================================
 *
 * Each task uses xTaskCreateStaticPinnedToCore: a StaticTask_t + a
 * StackType_t array (StackType_t is uint8_t in ESP-IDF). Stack size in
 * bytes divided by sizeof(StackType_t) yields the number of stack slots.
 * ========================================================================== */

static StaticTask_t s_wifi_mqtt_task_static;
static StackType_t  s_wifi_mqtt_stack[CONFIG_TASK_WIFI_MQTT_STACK / sizeof(StackType_t)];

static StaticTask_t s_camera_task_static;
static StackType_t  s_camera_stack[CONFIG_TASK_CAMERA_STACK / sizeof(StackType_t)];

static StaticTask_t s_comm_task_static;
static StackType_t  s_comm_stack[CONFIG_TASK_COMM_STACK / sizeof(StackType_t)];

static StaticTask_t s_actuator_task_static;
static StackType_t  s_actuator_stack[CONFIG_TASK_ACTUATOR_STACK / sizeof(StackType_t)];

/* =============================================================================
 * Module shared state
 * ========================================================================== */

/* Initialization flag (tasks_start_all is idempotent). */
static bool s_started = false;

/* Monotonic image ID counter (1, 2, 3, ...). Reset on reboot. */
static uint32_t s_next_image_id = 1;

/* Persistent comm_task context. Only comm_task reads/writes. */
static comm_task_ctx_t s_comm_ctx = {
    .state_start_tick       = 0,
    .last_state             = SM_STATE_INIT,
    .pending_frame          = NULL,
    .pending_image_id       = 0,
    .pending_apply_approved = false,
};

/* =============================================================================
 * MQTT callback (runs on the esp-mqtt internal task)
 * =============================================================================
 *
 * GOLDEN RULE: this callback does NOT block. It only enqueues and returns.
 * Blocking here would freeze the entire MQTT receive path (including
 * PUBACK, PINGRESP, etc.), causing keepalive disconnection.
 *
 * The xQueueSend(..., 0) call is intentional: zero timeout. If the queue
 * is full (unlikely with TASKS_COMM_MSG_QUEUE_LEN=10), the result is lost -
 * and comm_task will eventually time out in WAITING. This is preferable to
 * blocking esp-mqtt.
 * ========================================================================== */

static void on_mqtt_result(uint32_t image_id, mqtt_result_t result)
{
    if(s_comm_msg_queue == NULL)
    {
        ESP_LOGW(TAG, "MQTT callback without an initialized queue (bug?)");
        return;
    }

    comm_msg_t msg = {
        .type = COMM_MSG_RESULT,
        .data.result = {
            .image_id = image_id,
            .approved = (result == MQTT_RESULT_APPROVED),
        },
    };

    if(xQueueSend(s_comm_msg_queue, &msg, 0) != pdTRUE)
    {
        ESP_LOGW(TAG, "Comm queue full - result dropped "
                      "(image_id=%u, %s)",
                 (unsigned)image_id,
                 (msg.data.result.approved) ? ("APPROVED") : ("REJECTED"));
    }
}

/* =============================================================================
 * wifi_mqtt_task - monitors the network, emits NETWORK_READY / NETWORK_DOWN
 * =============================================================================
 *
 * Polls every 500 ms:
 *   - Reads wifi_is_connected() and mqtt_is_connected() (fast; only reads
 *     the event group).
 *   - If the combined state (wifi && mqtt) changed since the last iteration,
 *     enqueues NETWORK_READY or NETWORK_DOWN.
 *
 * Does not reconnect anything - reconnection is handled automatically by
 * wifi.c (exponential backoff) and mqtt.c (auto-reconnect from esp-mqtt).
 * This task is only a "state sensor" for comm_task.
 * ========================================================================== */

static void wifi_mqtt_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "wifi_mqtt_task started (core %d)", (int)xPortGetCoreID());

    bool was_up = false;

    while(true)
    {
        bool wifi_ok = wifi_is_connected();
        bool mqtt_ok = mqtt_is_connected();
        bool now_up  = wifi_ok && mqtt_ok;

        if(now_up != was_up)
        {
            comm_msg_t msg = {
                .type = (now_up) ? (COMM_MSG_NETWORK_READY)
                                 : (COMM_MSG_NETWORK_DOWN),
            };

            /* Zero timeout: never blocks the monitor. If the queue is full,
             * the event is lost - but the next poll (500 ms) will resend
             * if the state is still divergent. */
            if(xQueueSend(s_comm_msg_queue, &msg, 0) != pdTRUE)
            {
                ESP_LOGW(TAG, "Comm queue full - network event lost");
            }
            else if(now_up)
            {
                ESP_LOGI(TAG, "Network UP (wifi=%d, mqtt=%d)",
                         (int)wifi_ok, (int)mqtt_ok);
            }
            else
            {
                ESP_LOGW(TAG, "Network DOWN (wifi=%d, mqtt=%d)",
                         (int)wifi_ok, (int)mqtt_ok);
            }

            was_up = now_up;
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* =============================================================================
 * camera_task - handles capture commands, delivers frames
 * =============================================================================
 *
 * Blocks on s_camera_cmd_queue. For each received command:
 *   1. Calls camera_capture() (blocking; ~50-200 ms typical at SVGA).
 *   2. On success, enqueues COMM_MSG_CAMERA_FRAME with the pointer.
 *   3. On failure, enqueues COMM_MSG_CAMERA_FAILED.
 *
 * FRAME OWNERSHIP:
 *   - On success AND xQueueSend OK    -> ownership moves to comm_task.
 *   - On success AND xQueueSend FAILS -> camera_task MUST release the
 *     frame via camera_release() (otherwise ~40 KB of PSRAM leaks per
 *     failure).
 *   - On capture failure              -> no frame to release.
 * ========================================================================== */

static void camera_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "camera_task started (core %d)", (int)xPortGetCoreID());

    while(true)
    {
        camera_cmd_t cmd;

        if(xQueueReceive(s_camera_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE)
            continue;

        ESP_LOGI(TAG, "Capturing frame...");

        camera_frame_t *frame = NULL;
        esp_err_t err = camera_capture(&frame);

        if(err != ESP_OK || frame == NULL)
        {
            ESP_LOGE(TAG, "Capture failed: %s", esp_err_to_name(err));
            stats_set_last_error("CAPTURE_FAILED");

            comm_msg_t msg = { .type = COMM_MSG_CAMERA_FAILED };

            if(xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE)
                ESP_LOGW(TAG, "Queue full - failure lost");

            continue;
        }

#if CONFIG_LOCKMAXXING_QUALITY_FILTER_ENABLED
        /* Analyze the effective JPEG (the same one that will be sent) */
        quality_metrics_t metrics;
        quality_result_t result = quality_analyze_jpeg(frame->buf, frame->len,
                                                       &metrics);

        stats_inc_captured();

        if(result != QUALITY_OK)
        {
            stats_inc_rejected_quality();
            stats_set_last_error(quality_result_name(result));

            ESP_LOGW(TAG, "Frame rejected: %s", quality_result_name(result));
            camera_release(frame);

            comm_msg_t msg = {
                .type = COMM_MSG_CAMERA_REJECTED,
                .data.rejection = {
                    .reason  = result,
                    .metrics = metrics,
                },
            };

            if(xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE)
                ESP_LOGW(TAG, "Queue full - rejection lost");

            continue;
        }

        stats_record_quality(metrics.brightness, metrics.sharpness);
        {
            f1_parts_t b = f1_parts(metrics.brightness);
            f1_parts_t s = f1_parts(metrics.sharpness);
            ESP_LOGI(TAG, "Frame approved: %zu bytes (brightness=%d.%d, "
                        "sharpness=%d.%d)",
                    frame->len, b.whole, b.frac, s.whole, s.frac);
        }
#else
        ESP_LOGI(TAG, "Frame captured: %zux%zu, %zu bytes",
                 frame->width, frame->height,
                 frame->len);

        stats_inc_captured();
#endif

        comm_msg_t msg = {
            .type = COMM_MSG_CAMERA_FRAME,
            .data.frame = frame,
        };

        if(xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE)
        {
            ESP_LOGW(TAG, "Queue full - frame dropped");
            camera_release(frame);
        }
    }
}

/* =============================================================================
 * actuator_task - runs APPROVED / REJECTED sequences
 * =============================================================================
 *
 * Blocks on s_actuator_cmd_queue. For each command:
 *   1. Calls actuators_apply_result() - blocks for ~3 s.
 *   2. Notifies comm_task with COMM_MSG_APPLY_DONE.
 *
 * The 3 s block is intentional: while the sequence runs, comm_task is in
 * APPLYING waiting for APPLY_DONE, and no other task depends on this one.
 * The internal vTaskDelay of actuators_apply_result releases the CPU.
 *
 * About failures in actuators_apply_result:
 *   Even on failure, we send APPLY_DONE. This forces the state machine to
 *   leave APPLYING and return to IDLE - better than waiting forever on a
 *   timeout that does not exist for APPLYING. The error is logged and kept
 *   in the actuators module's internal state.
 * ========================================================================== */

static void actuator_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "actuator_task started (core %d)", (int)xPortGetCoreID());

    while(true)
    {
        actuator_cmd_t cmd;

        if(xQueueReceive(s_actuator_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE)
            continue;

        ESP_LOGI(TAG, "Applying result: %s",
                 (cmd.result == ACTUATOR_RESULT_APPROVED)
                 ? ("APPROVED")
                 : ("REJECTED"));

        esp_err_t err = actuators_apply_result(cmd.result);

        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "actuators_apply_result failed: %s",
                     esp_err_to_name(err));
            /* Proceeds to send APPLY_DONE - see the comment above. */
        }

        comm_msg_t msg = { .type = COMM_MSG_APPLY_DONE };

        if(xQueueSend(s_comm_msg_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE)
        {
            ESP_LOGW(TAG, "Comm queue full - APPLY_DONE lost");
            /* comm_task will detect a timeout in APPLYING (if any) or
             * continue waiting - the next action only happens after
             * APPLY_DONE, so this case should not occur in practice: the
             * queue has 10 slots and the only producer at this moment is
             * this task. */
        }
    }
}

/* =============================================================================
 * do_send_chunked - publishes the entire image
 * =============================================================================
 *
 * OWNERSHIP: pending_frame is released on ALL paths before the final
 * sm_process_event(). If a publish fails midway, the chunks already sent
 * are orphaned on the server - but the next cycle sends a new image_id
 * and the server drops the incomplete one by timeout.
 * ========================================================================== */

static void do_send_chunked(comm_task_ctx_t *ctx)
{
    if(ctx->pending_frame == NULL)
    {
        ESP_LOGE(TAG, "do_send_chunked() without pending_frame - aborting");
        sm_process_event(SM_EVENT_SEND_FAILED);
        return;
    }

    camera_frame_t *frame    = ctx->pending_frame;
    uint32_t        image_id = s_next_image_id++;
    uint16_t        total_chunks =
        (uint16_t)((frame->len + CONFIG_MQTT_CHUNK_SIZE - 1) / CONFIG_MQTT_CHUNK_SIZE);

    ctx->pending_image_id = image_id;

    ESP_LOGI(TAG, "Sending image id=%u: %u bytes, %u chunks%s",
             (unsigned)image_id, (unsigned)frame->len,
             (unsigned)total_chunks,
             (hmac_auth_is_enabled()) ? (" (signed)") : (""));

    /* Compute the HMAC if enabled */
    char hmac_hex[65] = {0};

    if(hmac_auth_is_enabled())
    {
        esp_err_t hres = hmac_sign_image(image_id, frame->len, total_chunks,
                                         frame->buf, frame->len, hmac_hex);

        if(hres != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to sign image: %s", esp_err_to_name(hres));
            /* Continues without signature - server decides whether to reject */
            hmac_hex[0] = '\0';
        }
    }

    /* 1) Request with metadata (now with HMAC if configured) */
    esp_err_t err = mqtt_publish_request(image_id, frame->len, total_chunks,
                                         hmac_hex);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "mqtt_publish_request failed: %s", esp_err_to_name(err));
        goto fail;
    }

    /* 2) Chunks */
    for(uint16_t i = 0; i < total_chunks; i++)
    {
        /* If OTA started mid-send, abort the rest. */
        if(is_ota_busy())
        {
            ESP_LOGW(TAG, "OTA started mid-send (chunk %u/%u) - aborting",
                     (unsigned)(i + 1), (unsigned)total_chunks);
            goto fail;
        }

        size_t offset    = (size_t)i * CONFIG_MQTT_CHUNK_SIZE;
        size_t remaining = frame->len - offset;
        size_t chunk_len = (remaining > CONFIG_MQTT_CHUNK_SIZE)
                           ? (CONFIG_MQTT_CHUNK_SIZE)
                           : (remaining);

        err = mqtt_publish_chunk(image_id, i, total_chunks,
                                 frame->buf + offset, chunk_len);

        if(err != ESP_OK)
        {
            ESP_LOGE(TAG, "mqtt_publish_chunk %u/%u failed: %s",
                     (unsigned)(i + 1), (unsigned)total_chunks,
                     esp_err_to_name(err));
            goto fail;
        }

        /* Every 5 chunks, yield the CPU - avoids monopolizing Core 0 for
         * too long, which would delay wifi_mqtt_task and esp-mqtt itself
         * from processing its events. */
        if((i % 5) == 4)
            taskYIELD();
    }

    ESP_LOGI(TAG, "Image id=%u sent successfully", (unsigned)image_id);
    stats_inc_sent();
    camera_release(frame);
    ctx->pending_frame = NULL;
    sm_process_event(SM_EVENT_SEND_OK);
    return;

fail:
    stats_inc_rejected_network();
    stats_set_last_error("SEND_FAILED");
    camera_release(frame);
    ctx->pending_frame = NULL;
    sm_process_event(SM_EVENT_SEND_FAILED);
}

/* =============================================================================
 * on_enter_state - entry actions per state
 * =============================================================================
 *
 * Called by handle_transitions() AFTER state_start_tick has already been
 * updated. May emit SM events (chained transitions) - the caller
 * (handle_transitions) handles them in a loop.
 * ========================================================================== */

static void on_enter_state(comm_task_ctx_t *ctx, sm_state_t new_state)
{
    led_status_set(new_state);

    switch(new_state)
    {
        case SM_STATE_INIT:
            /* Nothing to do - waits for NETWORK_READY */
            break;

        case SM_STATE_IDLE:
            /* Nothing to do - the trigger timer is derived from
             * state_start_tick in compute_state_timeout/check_state_timeouts. */
            break;

        case SM_STATE_CAPTURING:
        {
            /* Enqueue a capture command for camera_task */
            camera_cmd_t cmd = { .reserved = 0 };

            if(xQueueSend(s_camera_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE)
            {
                ESP_LOGE(TAG, "Camera queue full - cannot capture");
                sm_process_event(SM_EVENT_CAPTURE_FAILED);
            }

            break;
        }

        case SM_STATE_SENDING:
            /* Synchronous - do_send_chunked() transitions to WAITING or
             * ERROR before returning. handle_transitions handles the new
             * transition. */
            do_send_chunked(ctx);
            break;

        case SM_STATE_WAITING:
            /* Nothing - just waits for the result. Timeout via
             * state_start_tick. */
            break;

        case SM_STATE_APPLYING:
        {
            /* Immediate visual feedback via WS2812: green or red,
             * depending on the result that caused the transition. Stays
             * active for the ~3 s of the actuator sequence and returns to
             * normal when the SM transitions to IDLE. */
            if(ctx->pending_apply_approved)
                led_status_set_raw(0, 200, 0);   /* bright green */
            else
                led_status_set_raw(200, 0, 0);   /* bright red   */

            actuator_cmd_t cmd = {
                .result = (ctx->pending_apply_approved)
                          ? (ACTUATOR_RESULT_APPROVED)
                          : (ACTUATOR_RESULT_REJECTED),
            };

            if(xQueueSend(s_actuator_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE)
            {
                ESP_LOGE(TAG, "Actuator queue full - aborting");
                sm_process_event(SM_EVENT_ABORT);
            }

            break;
        }

        case SM_STATE_ERROR:
            /* Defensive: if for some reason we still have a pending frame,
             * release it. */
            if(ctx->pending_frame != NULL)
            {
                ESP_LOGW(TAG, "Pending frame in ERROR - releasing");
                camera_release(ctx->pending_frame);
                ctx->pending_frame = NULL;
            }
            break;

        default:
            break;
    }
}

/* =============================================================================
 * process_comm_msg - translates messages into state machine events
 * =============================================================================
 *
 * May emit transitions. handle_transitions() processes them next.
 * ========================================================================== */

static void process_comm_msg(comm_task_ctx_t *ctx, const comm_msg_t *msg)
{
    sm_state_t state = sm_get_state();

    switch(msg->type)
    {
        case COMM_MSG_NETWORK_READY:
            sm_process_event(SM_EVENT_NETWORK_READY);
            break;

        case COMM_MSG_NETWORK_DOWN:
            sm_process_event(SM_EVENT_NETWORK_DOWN);
            break;

        case COMM_MSG_CAMERA_FRAME:
            /* Only accept a frame if we are actually in CAPTURING and
             * without a pending frame. Otherwise, release - the frame
             * belongs to the context that produced it, but has no consumer
             * right now. */
            if(state == SM_STATE_CAPTURING && ctx->pending_frame == NULL)
            {
                ctx->pending_frame = msg->data.frame;
                sm_process_event(SM_EVENT_CAPTURE_OK);
            }
            else
            {
                ESP_LOGW(TAG, "Unexpected frame (state=%s, pending=%d) - dropping",
                         sm_get_state_name(state),
                         ctx->pending_frame != NULL);
                camera_release(msg->data.frame);
            }
            break;

        case COMM_MSG_CAMERA_FAILED:
            sm_process_event(SM_EVENT_CAPTURE_FAILED);
            break;

        case COMM_MSG_CAMERA_REJECTED:
        {
            f1_parts_t br = f1_parts(msg->data.rejection.metrics.brightness);
            f1_parts_t sh = f1_parts(msg->data.rejection.metrics.sharpness);
            ESP_LOGW(TAG, "Frame rejected by quality (%s) - "
                        "brightness=%d.%d, sharpness=%d.%d",
                    quality_result_name(msg->data.rejection.reason),
                    br.whole, br.frac, sh.whole, sh.frac);
            sm_process_event(SM_EVENT_CAPTURE_REJECTED);
            break;
        }

        case COMM_MSG_RESULT:
            if(state != SM_STATE_WAITING)
            {
                /* Outside WAITING: discard. May happen if the server
                 * replied late (after a timeout) - correct behavior. */
                ESP_LOGW(TAG, "Result outside WAITING (state=%s) - dropping",
                         sm_get_state_name(state));
                break;
            }

            if(msg->data.result.image_id != ctx->pending_image_id)
            {
                ESP_LOGW(TAG, "Result for id=%u, expected id=%u - invalid",
                         (unsigned)msg->data.result.image_id,
                         (unsigned)ctx->pending_image_id);
                stats_set_last_error("RESULT_INVALID");
                sm_process_event(SM_EVENT_RESULT_INVALID);
                break;
            }

            /* Store the decision before emitting the event
             * (on_enter_state(APPLYING) needs to know whether it is
             * approved or rejected). */
            stats_set_last_result(msg->data.result.approved);
            ctx->pending_apply_approved = msg->data.result.approved;
            sm_process_event((msg->data.result.approved)
                             ? (SM_EVENT_RESULT_APPROVED)
                             : (SM_EVENT_RESULT_REJECTED));
            break;

        case COMM_MSG_APPLY_DONE:
            sm_process_event(SM_EVENT_APPLY_DONE);
            break;

        case COMM_MSG_TRIGGER_CAPTURE:
            sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
            break;

        default:
            ESP_LOGW(TAG, "Unknown message: %d", (int)msg->type);
            break;
    }
}

/* =============================================================================
 * handle_transitions - consumes pending transitions
 * =============================================================================
 *
 * Runs on_enter_state() for each transition. If on_enter_state() emits
 * more transitions (e.g., SENDING -> WAITING via do_send_chunked), the
 * loop continues, updating state_start_tick before each on_enter_state.
 * safety=5 protects against infinite loops.
 * ========================================================================== */

static void handle_transitions(comm_task_ctx_t *ctx)
{
    int safety = 5;

    while(sm_get_state() != ctx->last_state)
    {
        if(safety-- <= 0)
        {
            ESP_LOGE(TAG, "Transition loop did not converge - forcing ERROR");
            sm_process_event(SM_EVENT_ABORT);
            ctx->last_state       = sm_get_state();
            ctx->state_start_tick = xTaskGetTickCount();
            return;
        }

        sm_state_t new_state = sm_get_state();
        ctx->last_state       = new_state;
        ctx->state_start_tick = xTaskGetTickCount();
        on_enter_state(ctx, new_state);
    }
}

/* =============================================================================
 * compute_state_timeout / check_state_timeouts
 * ========================================================================== */

static TickType_t compute_state_timeout(comm_task_ctx_t *ctx)
{
    TickType_t now     = xTaskGetTickCount();
    TickType_t elapsed = now - ctx->state_start_tick;
    TickType_t timeout_ticks;

    switch(sm_get_state())
    {
        case SM_STATE_IDLE:
            timeout_ticks = pdMS_TO_TICKS(CONFIG_LOCKMAXXING_CAPTURE_INTERVAL_MS);
            break;

        case SM_STATE_CAPTURING:
            timeout_ticks = pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS);
            break;

        case SM_STATE_WAITING:
            timeout_ticks = pdMS_TO_TICKS(CONFIG_MQTT_RESULT_TIMEOUT_MS);
            break;

        case SM_STATE_APPLYING:
            timeout_ticks = pdMS_TO_TICKS(TASKS_APPLY_TIMEOUT_MS);
            break;

        case SM_STATE_ERROR:
            timeout_ticks = pdMS_TO_TICKS(TASKS_ERROR_RECOVERY_MS);
            break;

        default:
            return portMAX_DELAY;
    }

    return (elapsed >= timeout_ticks) ? (0) : (timeout_ticks - elapsed);
}

static void check_state_timeouts(comm_task_ctx_t *ctx)
{
    TickType_t now     = xTaskGetTickCount();
    TickType_t elapsed = now - ctx->state_start_tick;

    switch(sm_get_state())
    {
        case SM_STATE_IDLE:
            if(elapsed >= pdMS_TO_TICKS(CONFIG_LOCKMAXXING_CAPTURE_INTERVAL_MS))
            {
                if(is_ota_busy())
                {
                    /* OTA will reboot soon, not worth capturing. */
                    ctx->state_start_tick = now;
                    break;
                }

                if(mqtt_is_connected())
                {
                    ESP_LOGI(TAG, "Capture timer expired - starting cycle");
                    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
                }
                else
                {
                    /* No network: no point capturing. Reset the timer. */
                    ESP_LOGD(TAG, "Timer expired but MQTT offline - deferring");
                    ctx->state_start_tick = now;
                }
            }
            break;

        case SM_STATE_CAPTURING:
            if(elapsed >= pdMS_TO_TICKS(CONFIG_CAMERA_CAPTURE_TIMEOUT_MS))
            {
                ESP_LOGW(TAG, "Timeout waiting for camera frame");
                stats_set_last_error("CAPTURE_TIMEOUT");
                sm_process_event(SM_EVENT_CAPTURE_TIMEOUT);
            }
            break;

        case SM_STATE_WAITING:
            if(elapsed >= pdMS_TO_TICKS(CONFIG_MQTT_RESULT_TIMEOUT_MS))
            {
                ESP_LOGW(TAG, "Timeout waiting for server result");
                stats_set_last_error("RESULT_TIMEOUT");
                sm_process_event(SM_EVENT_RESULT_TIMEOUT);
            }
            break;

        case SM_STATE_APPLYING:
            if(elapsed >= pdMS_TO_TICKS(TASKS_APPLY_TIMEOUT_MS))
            {
                ESP_LOGW(TAG, "Timeout waiting for actuator_task");
                stats_set_last_error("APPLY_TIMEOUT");
                sm_process_event(SM_EVENT_ABORT);
            }
            break;

        case SM_STATE_ERROR:
            if(elapsed >= pdMS_TO_TICKS(TASKS_ERROR_RECOVERY_MS))
            {
                ESP_LOGI(TAG, "Recovery complete: ERROR -> IDLE");
                sm_process_event(SM_EVENT_RESET);
            }
            break;

        default:
            break;
    }
}

/* =============================================================================
 * comm_task - the orchestrator
 * ========================================================================== */

static void comm_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "comm_task started (core %d)", (int)xPortGetCoreID());

    sm_init();
    s_comm_ctx.last_state       = SM_STATE_INIT;
    s_comm_ctx.state_start_tick = xTaskGetTickCount();

    while(true)
    {
        /* ---------------------------------------------------------------------
         * OTA in progress: abort any active cycle and sleep.
         * Without this, comm_task competes with the upload (WiFi + flash)
         * and OTA becomes 3x slower (66 s instead of ~20 s).
         * ------------------------------------------------------------------ */
        if(is_ota_busy())
        {
            sm_state_t cur = sm_get_state();

            if(cur != SM_STATE_INIT && cur != SM_STATE_IDLE &&
               cur != SM_STATE_ERROR)
            {
                ESP_LOGW(TAG, "OTA active - aborting cycle (state=%s)",
                         sm_get_state_name(cur));

                if(s_comm_ctx.pending_frame != NULL)
                {
                    camera_release(s_comm_ctx.pending_frame);
                    s_comm_ctx.pending_frame = NULL;
                }

                sm_process_event(SM_EVENT_ABORT);
                handle_transitions(&s_comm_ctx);
            }

            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* ---------------------------------------------------------------------
         * Normal loop - only runs when there is NO active OTA.
         * ------------------------------------------------------------------ */

        /* 1) Block for the duration of the current state's timeout. */
        TickType_t wait = compute_state_timeout(&s_comm_ctx);

        /* 2) Wait for a message (or timeout). */
        comm_msg_t msg;

        if(xQueueReceive(s_comm_msg_queue, &msg, wait) == pdTRUE)
            process_comm_msg(&s_comm_ctx, &msg);

        /* 3) Check the state timeouts (may emit events). */
        check_state_timeouts(&s_comm_ctx);

        /* 4) Consume all pending transitions. */
        handle_transitions(&s_comm_ctx);
    }
}

/* =============================================================================
 * Public API
 * ========================================================================== */

esp_err_t tasks_start_all(void)
{
    if(s_started)
    {
        ESP_LOGW(TAG, "tasks_start_all() called again - ignoring");
        return ESP_OK;
    }

    /* 1) Static queues */
    s_camera_cmd_queue = xQueueCreateStatic(
        TASKS_CAMERA_CMD_QUEUE_LEN, sizeof(camera_cmd_t),
        s_camera_cmd_storage, &s_camera_cmd_queue_static);

    if(s_camera_cmd_queue == NULL)
    {
        ESP_LOGE(TAG, "Failed to create s_camera_cmd_queue");
        return ESP_ERR_NO_MEM;
    }

    s_comm_msg_queue = xQueueCreateStatic(
        TASKS_COMM_MSG_QUEUE_LEN, sizeof(comm_msg_t),
        s_comm_msg_storage, &s_comm_msg_queue_static);

    if(s_comm_msg_queue == NULL)
    {
        ESP_LOGE(TAG, "Failed to create s_comm_msg_queue");
        return ESP_ERR_NO_MEM;
    }

    s_actuator_cmd_queue = xQueueCreateStatic(
        TASKS_ACTUATOR_CMD_QUEUE_LEN, sizeof(actuator_cmd_t),
        s_actuator_cmd_storage, &s_actuator_cmd_queue_static);

    if(s_actuator_cmd_queue == NULL)
    {
        ESP_LOGE(TAG, "Failed to create s_actuator_cmd_queue");
        return ESP_ERR_NO_MEM;
    }

    /* 2) MQTT result callback */
    esp_err_t err = mqtt_set_result_callback(on_mqtt_result);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "mqtt_set_result_callback() failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    /* 3) Static tasks (pinned to the cores from config.h) */
    TaskHandle_t h;

    h = xTaskCreateStaticPinnedToCore(
        wifi_mqtt_task, "wifi_mqtt",
        CONFIG_TASK_WIFI_MQTT_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_WIFI_MQTT_PRIO,
        s_wifi_mqtt_stack, &s_wifi_mqtt_task_static,
        CONFIG_TASK_WIFI_MQTT_CORE);

    if(h == NULL)
    {
        ESP_LOGE(TAG, "Failed to create wifi_mqtt_task");
        return ESP_ERR_NO_MEM;
    }

    h = xTaskCreateStaticPinnedToCore(
        camera_task, "camera",
        CONFIG_TASK_CAMERA_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_CAMERA_PRIO,
        s_camera_stack, &s_camera_task_static,
        CONFIG_TASK_CAMERA_CORE);

    if(h == NULL)
    {
        ESP_LOGE(TAG, "Failed to create camera_task");
        return ESP_ERR_NO_MEM;
    }

    h = xTaskCreateStaticPinnedToCore(
        comm_task, "comm",
        CONFIG_TASK_COMM_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_COMM_PRIO,
        s_comm_stack, &s_comm_task_static,
        CONFIG_TASK_COMM_CORE);

    if(h == NULL)
    {
        ESP_LOGE(TAG, "Failed to create comm_task");
        return ESP_ERR_NO_MEM;
    }

    h = xTaskCreateStaticPinnedToCore(
        actuator_task, "actuator",
        CONFIG_TASK_ACTUATOR_STACK / sizeof(StackType_t),
        NULL, CONFIG_TASK_ACTUATOR_PRIO,
        s_actuator_stack, &s_actuator_task_static,
        CONFIG_TASK_ACTUATOR_CORE);

    if(h == NULL)
    {
        ESP_LOGE(TAG, "Failed to create actuator_task");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;

    ESP_LOGI(TAG, "All 4 tasks started");

    return ESP_OK;
}

esp_err_t tasks_trigger_capture(void)
{
    if(!s_started)
        return ESP_ERR_INVALID_STATE;

    comm_msg_t msg = { .type = COMM_MSG_TRIGGER_CAPTURE };

    return (xQueueSend(s_comm_msg_queue, &msg, 0) == pdTRUE)
           ? (ESP_OK)
           : (ESP_ERR_TIMEOUT);
}

void tasks_get_queue_stats(tasks_queue_stats_t *out)
{
    if(out == NULL)
        return;

    memset(out, 0, sizeof(*out));

    if(s_comm_msg_queue != NULL)
    {
        out->comm_msg_depth    = (uint32_t)uxQueueMessagesWaiting(s_comm_msg_queue);
        out->comm_msg_capacity = (uint32_t)TASKS_COMM_MSG_QUEUE_LEN;
    }

    if(s_camera_cmd_queue != NULL)
        out->camera_cmd_depth = (uint32_t)uxQueueMessagesWaiting(s_camera_cmd_queue);

    if(s_actuator_cmd_queue != NULL)
        out->actuator_cmd_depth = (uint32_t)uxQueueMessagesWaiting(s_actuator_cmd_queue);
}