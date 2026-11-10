/* =============================================================================
 * main/state_machine.h - Overall flow state machine
 * =============================================================================
 *
 * Passive automaton that tracks where the system is in the cycle:
 *
 *   (boot) -> INIT -> IDLE -> CAPTURING -> SENDING -> WAITING
 *                           |                                     |
 *                        ERROR <- (failures) <- APPLYING <- (result) -+
 *                           |
 *                         IDLE (after reset)
 *
 * DESIGN CHARACTERISTICS:
 *
 *   - PURE function: takes an event, returns a state. Does not block, does
 *     not allocate, does not call hardware APIs, does not touch MQTT.
 *
 *   - No internal timeout: time is controlled by comm_task, using
 *     xQueueReceive(timeout). On expiry, comm_task synthesizes the timeout
 *     event and passes it to sm_process_event().
 *
 *   - No concurrency: should only be called from comm_task. If a second
 *     caller is added in the future, an external mutex will be needed -
 *     the state machine does not take locks.
 *
 *   - No actions: ACTIONS (capture, send, trigger actuator) are executed
 *     by comm_task, comparing sm_get_state() with what it just received.
 *     The state machine only decides the state.
 *
 * USAGE PROTOCOL (in comm_task):
 *
 *   sm_init();
 *
 *   while (1) {
 *       sm_event_t evt;
 *       if (xQueueReceive(evt_queue, &evt, portMAX_DELAY) == pdTRUE) {
 *           sm_process_event(evt);
 *       }
 *
 *       switch (sm_get_state()) {
 *           case SM_STATE_CAPTURING:
 *               // enqueue a command for camera_task
 *               break;
 *           case SM_STATE_SENDING:
 *               // call comm_send_image()
 *               break;
 *           ...
 *       }
 *   }
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef STATE_MACHINE_H
#define STATE_MACHINE_H

/* ESP-IDF dependencies */
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * States
 * --------------------------------------------------------------------------
 *
 * SM_STATE_INIT     : before the network is ready; main.c has just
 *                     initialized the modules.
 * SM_STATE_IDLE     : idle, waiting for a capture trigger.
 * SM_STATE_CAPTURING: requested an image from camera_task, waiting for frame.
 * SM_STATE_SENDING  : sending chunks to the broker (via comm_task).
 * SM_STATE_WAITING  : sent everything, waiting for a response on /result.
 * SM_STATE_APPLYING : result received; waiting for actuator_task to finish
 *                     the sequence (LED/servo/buzzer).
 * SM_STATE_ERROR    : recoverable error; waiting for reset back to IDLE.
 *
 * Why there is no APPROVED/REJECTED state:
 *   Approval and rejection are EVENTS (SM_EVENT_RESULT_APPROVED /
 *   SM_EVENT_RESULT_REJECTED), not states. After the result, the system
 *   enters SM_STATE_APPLYING to run the corresponding sequence, and only
 *   afterwards returns to IDLE. This avoids "terminal" states and keeps
 *   the automaton with 7 values instead of 9.
 * -------------------------------------------------------------------------- */

typedef enum {
    SM_STATE_INIT      = 0,
    SM_STATE_IDLE      = 1,
    SM_STATE_CAPTURING = 2,
    SM_STATE_SENDING   = 3,
    SM_STATE_WAITING   = 4,
    SM_STATE_APPLYING  = 5,
    SM_STATE_ERROR     = 6,
} sm_state_t;

/* -----------------------------------------------------------------------------
 * Events
 * --------------------------------------------------------------------------
 *
 * Each transition is triggered by an event. Invalid events for the current
 * state are logged and ignored (the state machine does NOT "consume" the
 * event in a way that causes an unintended transition).
 * -------------------------------------------------------------------------- */

typedef enum {
    /* ---- INIT -> IDLE ---- */
    SM_EVENT_NETWORK_READY    = 0,   /* Wi-Fi + MQTT connected */
    SM_EVENT_NETWORK_DOWN     = 1,   /* network loss during idle or wait */

    /* ---- IDLE -> CAPTURING ---- */
    SM_EVENT_TRIGGER_CAPTURE  = 2,   /* timer expired or manual request */

    /* ---- CAPTURING -> SENDING | ERROR ---- */
    SM_EVENT_CAPTURE_OK       = 3,   /* camera_task delivered a frame */
    SM_EVENT_CAPTURE_FAILED   = 4,   /* camera_task failed */
    SM_EVENT_CAPTURE_TIMEOUT  = 5,   /* timeout waiting for a frame */

    /* ---- SENDING -> WAITING | ERROR ---- */
    SM_EVENT_SEND_OK          = 6,   /* all chunks published */
    SM_EVENT_SEND_FAILED      = 7,   /* publish failure (disconnect, etc.) */

    /* ---- WAITING -> APPLYING | ERROR ---- */
    SM_EVENT_RESULT_APPROVED  = 8,   /* server responded "aprovado" */
    SM_EVENT_RESULT_REJECTED  = 9,   /* server responded "reprovado" */
    SM_EVENT_RESULT_TIMEOUT   = 10,  /* no response within the deadline */
    SM_EVENT_RESULT_INVALID   = 11,  /* response with a different image_id
                                      * or JSON rejected by mqtt.c */

    /* ---- APPLYING -> IDLE ---- */
    SM_EVENT_APPLY_DONE       = 12,  /* actuator_task finished the sequence */

    /* ---- ERROR -> IDLE (after a delay) ---- */
    SM_EVENT_RESET            = 13,  /* comm_task decided it can return */

    /* ---- Out-of-band ---- */
    SM_EVENT_ABORT            = 14,  /* shutdown or reboot imminent */

    /* ---- Quality filter ---- */
    SM_EVENT_CAPTURE_REJECTED = 15,  /* frame did not pass the criteria */
} sm_event_t;

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the state machine in SM_STATE_INIT.
 *
 * Should be called ONCE, at the start of app_main() or on the first run
 * of comm_task - before any sm_process_event().
 *
 * Idempotent: calling it again resets to SM_STATE_INIT.
 *
 * @return ESP_OK.
 */
esp_err_t sm_init(void);

/* -----------------------------------------------------------------------------
 * Event processing
 * -------------------------------------------------------------------------- */

/**
 * @brief Processes an event and returns the (possibly new) state.
 *
 * If the event is not valid for the current state, logs a warning and
 * returns the current state unchanged. Never returns an error to the
 * caller for an invalid event - the caller cannot react usefully to that,
 * and the log is enough for diagnosis.
 *
 * @param event  Received event (see sm_event_t).
 *
 * @return The state AFTER processing. It may be the same as before (if
 *         the event was ignored) or different (if there was a transition).
 */
sm_state_t sm_process_event(sm_event_t event);

/* -----------------------------------------------------------------------------
 * State query
 * -------------------------------------------------------------------------- */

/**
 * @brief Returns the current state. Non-blocking.
 */
sm_state_t sm_get_state(void);

/**
 * @brief Human-readable state name (for logging).
 *
 * E.g. "IDLE", "CAPTURING". Returns "UNKNOWN" for invalid values.
 */
const char *sm_get_state_name(sm_state_t state);

/**
 * @brief Human-readable event name (for logging).
 *
 * E.g. "TRIGGER_CAPTURE". Returns "UNKNOWN" for invalid values.
 */
const char *sm_get_event_name(sm_event_t event);

/* -----------------------------------------------------------------------------
 * Forced reset
 * -------------------------------------------------------------------------- */

/**
 * @brief Forces the state to SM_STATE_IDLE.
 *
 * Used in two scenarios:
 *   - At the end of error handling (after the recovery delay)
 *   - In controlled aborts (e.g., a "stop everything" command via MQTT)
 *
 * Logs the transition, because forcing a reset should be rare.
 *
 * @return ESP_OK.
 */
esp_err_t sm_force_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* STATE_MACHINE_H */