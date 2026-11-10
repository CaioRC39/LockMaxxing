/* =============================================================================
 * main/state_machine.c - State machine implementation
 * =============================================================================
 *
 * Pure function: takes an event, decides the next state, logs the transition.
 * Does NOT block, does NOT allocate, does NOT call hardware APIs.
 *
 * Who executes the actions is comm_task, which:
 *   1. Receives an event from the queue (or on timeout)
 *   2. Calls sm_process_event()
 *   3. Compares sm_get_state() to decide the next action
 *
 * Thread-safety: called only by comm_task. No locks by design.
 * If a second caller is added later, an external mutex will be needed -
 * do not add one inside this file.
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

/* Native dependencies */
#include <stddef.h>

/* ESP-IDF dependencies */
#include "esp_log.h"

/* Project dependencies */
#include "config.h"
#include "state_machine.h"

static const char *TAG = CONFIG_LOG_TAG_STATE;

/* -----------------------------------------------------------------------------
 * Current state
 * --------------------------------------------------------------------------
 *
 * Private static variable. Accessed only by functions in this file.
 * No other translation unit can read or write it directly - use
 * sm_get_state() and sm_process_event().
 * -------------------------------------------------------------------------- */

static sm_state_t s_current_state = SM_STATE_INIT;

/* -----------------------------------------------------------------------------
 * Name tables (for logging)
 * --------------------------------------------------------------------------
 *
 * Designated initializers guarantee that each name index matches the
 * corresponding enum value. If an enum is reordered in the header, the
 * compiler will NOT warn - therefore it is important to keep both files
 * (header and .c) in sync.
 *
 * Size inferred automatically by the compiler (largest index + 1).
 * -------------------------------------------------------------------------- */

static const char *const k_state_names[] = {
    [SM_STATE_INIT]      = "INIT",
    [SM_STATE_IDLE]      = "IDLE",
    [SM_STATE_CAPTURING] = "CAPTURING",
    [SM_STATE_SENDING]   = "SENDING",
    [SM_STATE_WAITING]   = "WAITING",
    [SM_STATE_APPLYING]  = "APPLYING",
    [SM_STATE_ERROR]     = "ERROR",
};

static const char *const k_event_names[] = {
    [SM_EVENT_NETWORK_READY]    = "NETWORK_READY",
    [SM_EVENT_NETWORK_DOWN]     = "NETWORK_DOWN",
    [SM_EVENT_TRIGGER_CAPTURE]  = "TRIGGER_CAPTURE",
    [SM_EVENT_CAPTURE_OK]       = "CAPTURE_OK",
    [SM_EVENT_CAPTURE_FAILED]   = "CAPTURE_FAILED",
    [SM_EVENT_CAPTURE_TIMEOUT]  = "CAPTURE_TIMEOUT",
    [SM_EVENT_SEND_OK]          = "SEND_OK",
    [SM_EVENT_SEND_FAILED]      = "SEND_FAILED",
    [SM_EVENT_RESULT_APPROVED]  = "RESULT_APPROVED",
    [SM_EVENT_RESULT_REJECTED]  = "RESULT_REJECTED",
    [SM_EVENT_RESULT_TIMEOUT]   = "RESULT_TIMEOUT",
    [SM_EVENT_RESULT_INVALID]   = "RESULT_INVALID",
    [SM_EVENT_APPLY_DONE]       = "APPLY_DONE",
    [SM_EVENT_RESET]            = "RESET",
    [SM_EVENT_ABORT]            = "ABORT",
    [SM_EVENT_CAPTURE_REJECTED] = "CAPTURE_REJECTED",
};

/* -----------------------------------------------------------------------------
 * Log names (helpers)
 * -------------------------------------------------------------------------- */

const char *sm_get_state_name(sm_state_t state)
{
    size_t n = sizeof(k_state_names) / sizeof(k_state_names[0]);

    if((size_t)state < n && k_state_names[state] != NULL)
        return k_state_names[state];

    return "UNKNOWN";
}

const char *sm_get_event_name(sm_event_t event)
{
    size_t n = sizeof(k_event_names) / sizeof(k_event_names[0]);

    if((size_t)event < n && k_event_names[event] != NULL)
        return k_event_names[event];

    return "UNKNOWN";
}

/* -----------------------------------------------------------------------------
 * Lifecycle and query
 * -------------------------------------------------------------------------- */

esp_err_t sm_init(void)
{
    s_current_state = SM_STATE_INIT;

    ESP_LOGI(TAG, "State machine initialized in %s",
             sm_get_state_name(s_current_state));

    return ESP_OK;
}

sm_state_t sm_get_state(void)
{
    return s_current_state;
}

esp_err_t sm_force_idle(void)
{
    sm_state_t old = s_current_state;
    s_current_state = SM_STATE_IDLE;

    if(old != SM_STATE_IDLE)
        ESP_LOGW(TAG, "FORCE IDLE: %s -> IDLE", sm_get_state_name(old));

    return ESP_OK;
}

/* -----------------------------------------------------------------------------
 * Event processing
 * --------------------------------------------------------------------------
 *
 * Structure:
 *   switch (current_state) {
 *       case STATE_X:
 *           switch (event) {
 *               case EVENT_Y: transition; break;
 *               default:       log warning, state unchanged;
 *           }
 *   }
 *
 * Each transition is explicit in the code - there is no precomputed matrix.
 * This keeps the "why" of each transition documented next to the code.
 * -------------------------------------------------------------------------- */

sm_state_t sm_process_event(sm_event_t event)
{
    sm_state_t old_state = s_current_state;
    sm_state_t new_state = old_state;

    switch(old_state)
    {
        /* =====================================================================
         * INIT - waiting for the network. Does not accept capture triggers.
         * ================================================================== */
        case SM_STATE_INIT:
            switch(event)
            {
                case SM_EVENT_NETWORK_READY:
                    new_state = SM_STATE_IDLE;
                    break;

                case SM_EVENT_NETWORK_DOWN:
                    /* Already waiting for the network - not news. */
                    ESP_LOGW(TAG, "Network down in INIT - continuing to wait");
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in INIT - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * IDLE - idle, waiting for a capture trigger.
         * ================================================================== */
        case SM_STATE_IDLE:
            switch(event)
            {
                case SM_EVENT_TRIGGER_CAPTURE:
                    new_state = SM_STATE_CAPTURING;
                    break;

                case SM_EVENT_NETWORK_DOWN:
                    /*
                     * IDLE without network: reconnection is handled by wifi.c
                     * in the background. Does not abort the cycle - only the
                     * next SENDING will fail if the network does not come
                     * back in time.
                     */
                    ESP_LOGW(TAG, "Network down in IDLE - auto-reconnect in progress");
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in IDLE - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * CAPTURING - camera_task was triggered, waiting for a frame.
         * ================================================================== */
        case SM_STATE_CAPTURING:
            switch(event)
            {
                case SM_EVENT_CAPTURE_OK:
                    new_state = SM_STATE_SENDING;
                    break;

                case SM_EVENT_CAPTURE_FAILED:
                    ESP_LOGW(TAG, "Capture failed - going to ERROR");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_CAPTURE_TIMEOUT:
                    ESP_LOGW(TAG, "Capture timeout - going to ERROR");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_CAPTURE_REJECTED:
                    ESP_LOGW(TAG, "Frame rejected by quality filter - "
                                  "returning to IDLE");
                    new_state = SM_STATE_IDLE;
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in CAPTURING - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * SENDING - comm_task is publishing the chunks to the broker.
         * ================================================================== */
        case SM_STATE_SENDING:
            switch(event)
            {
                case SM_EVENT_SEND_OK:
                    new_state = SM_STATE_WAITING;
                    break;

                case SM_EVENT_SEND_FAILED:
                    ESP_LOGW(TAG, "Send failed - going to ERROR");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_NETWORK_DOWN:
                    /*
                     * comm_task may send this event if it detects a drop
                     * before the publish fails. Since SENDING depends
                     * entirely on the network, abort immediately instead of
                     * waiting for serial failures.
                     */
                    ESP_LOGW(TAG, "Network down during send - aborting");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in SENDING - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * WAITING - send finished, waiting for a response on /result.
         * ================================================================== */
        case SM_STATE_WAITING:
            switch(event)
            {
                case SM_EVENT_RESULT_APPROVED:
                    ESP_LOGI(TAG, "Result: APPROVED");
                    new_state = SM_STATE_APPLYING;
                    break;

                case SM_EVENT_RESULT_REJECTED:
                    ESP_LOGI(TAG, "Result: REJECTED");
                    new_state = SM_STATE_APPLYING;
                    break;

                case SM_EVENT_RESULT_TIMEOUT:
                    ESP_LOGW(TAG, "Timeout waiting for result - going to ERROR");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_RESULT_INVALID:
                    ESP_LOGW(TAG, "Invalid response (id mismatch or bad JSON)"
                                  " - going to ERROR");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_NETWORK_DOWN:
                    /* Without network, the result will never arrive. */
                    ESP_LOGW(TAG, "Network down while waiting for result - "
                                  "aborting");
                    new_state = SM_STATE_ERROR;
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in WAITING - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * APPLYING - actuator_task is executing the sequence
         *            (LED/servo/buzzer).
         * ================================================================== */
        case SM_STATE_APPLYING:
            switch(event)
            {
                case SM_EVENT_APPLY_DONE:
                    new_state = SM_STATE_IDLE;
                    break;

                case SM_EVENT_ABORT:
                    new_state = SM_STATE_ERROR;
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in APPLYING - ignoring",
                             sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * ERROR - transient state; waits for RESET to go back to IDLE.
         * ================================================================== */
        case SM_STATE_ERROR:
            switch(event)
            {
                case SM_EVENT_RESET:
                    new_state = SM_STATE_IDLE;
                    break;

                case SM_EVENT_ABORT:
                    /* Already in ERROR - idempotent, just log. */
                    ESP_LOGW(TAG, "ABORT in ERROR - ignoring (already in ERROR)");
                    break;

                default:
                    ESP_LOGW(TAG, "Invalid event %s in ERROR - ignoring "
                                  "(needs RESET)", sm_get_event_name(event));
                    break;
            }
            break;

        /* =====================================================================
         * Corrupted state - should not happen; fail-safe.
         * ================================================================== */
        default:
            ESP_LOGE(TAG, "Internal state corrupted: %d - forcing ERROR",
                     (int)old_state);
            new_state = SM_STATE_ERROR;
            break;
    }

    /* -------------------------------------------------------------------------
     * Log and commit the transition
     * ---------------------------------------------------------------------- */

    if(new_state != old_state)
    {
        ESP_LOGI(TAG, "TRANSITION: %s --[%s]--> %s",
                 sm_get_state_name(old_state),
                 sm_get_event_name(event),
                 sm_get_state_name(new_state));

        s_current_state = new_state;
    }

    return s_current_state;
}