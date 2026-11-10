/* =============================================================================
 * main/tasks.h - Creation and interface of the 4 FreeRTOS tasks
 * =============================================================================
 *
 * The 4 tasks and their responsibilities:
 *
 *   wifi_mqtt_task  (prio 5, core 0)
 *       Monitors the Wi-Fi and MQTT state. Emits NETWORK_READY when both
 *       are connected, and NETWORK_DOWN when either one drops. Does not
 *       capture, send, or actuate - it only notifies.
 *
 *   camera_task     (prio 4, core 1)
 *       Waits for a command on s_camera_cmd_queue. When one arrives, calls
 *       camera_capture() and sends the frame (or the failure) to
 *       s_comm_msg_queue. Never does network I/O.
 *
 *   comm_task       (prio 3, core 0)
 *       Orchestrator. Runs the state machine, sends images via
 *       mqtt_publish_chunk(), registers the MQTT result callback,
 *       controls timeouts, and enqueues commands for camera_task and
 *       actuator_task. It is the ONLY task that calls sm_process_event().
 *
 *   actuator_task   (prio 2, core 1)
 *       Waits for a command on s_actuator_cmd_queue. When one arrives,
 *       calls actuators_apply_result() (blocking for ~3 s) and sends
 *       APPLY_DONE back to s_comm_msg_queue.
 *
 * DISTRIBUTION PER CORE:
 *   Core 0: wifi_mqtt_task + comm_task (network + orchestration)
 *   Core 1: camera_task  + actuator_task (peripherals)
 *
 *   This separates network from peripherals at the silicon level,
 *   avoiding cache contention and keeping both the producer/consumer
 *   queues "hot" on distinct cores.
 *
 * FRAME OWNERSHIP (critical - read before modifying):
 *   - camera_task produces camera_frame_t* via camera_capture().
 *   - If it enqueues successfully to comm_task, the frame becomes the
 *     responsibility of comm_task.
 *   - If it fails (queue full), camera_task MUST call camera_release()
 *     before discarding.
 *   - comm_task MUST call camera_release() on all paths (success, error,
 *     timeout) before transitioning from SENDING/ERROR to another state
 *     that does not use the frame.
 *   - No other task touches camera_frame_t*.
 *
 * QUEUES (internal - not exposed in this header):
 *   s_camera_cmd_queue     -> comm_task  -> camera_task    (camera_cmd_t)
 *   s_comm_msg_queue       -> everyone   -> comm_task      (comm_msg_t)
 *   s_actuator_cmd_queue   -> comm_task  -> actuator_task  (actuator_cmd_t)
 *
 * PREREQUISITES:
 *   tasks_start_all() MUST be called AFTER:
 *     - nvs_flash_init()
 *     - ota_init()
 *     - actuators_init()
 *     - camera_init()
 *     - wifi_init()
 *     - mqtt_init()   (needed to register the result callback)
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef TASKS_H
#define TASKS_H

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>

/* ESP-IDF dependencies */
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Queue sizes
 * --------------------------------------------------------------------------
 *
 * Chosen to absorb short bursts without blocking the producer:
 *
 *   CAMERA_CMD_QUEUE_LEN = 2
 *     comm_task sends only ONE command per cycle, and only sends again
 *     when the frame arrives (or the capture fails). A buffer of 2 avoids
 *     stalling if a manual trigger arrives while the camera is still busy.
 *
 *   COMM_MSG_QUEUE_LEN = 10
 *     Heterogeneous producers (wifi, camera, actuator, MQTT callback,
 *     external trigger). 10 is generous, so the queue stays empty even
 *     with rapid events (e.g., NETWORK_DOWN during an in-progress send).
 *
 *   ACTUATOR_CMD_QUEUE_LEN = 2
 *     One command per cycle. A buffer of 2 absorbs an occasional
 *     reordering without blocking comm_task.
 *
 * If you drastically increase the rate of manual triggers (button pressed
 * several times per second), increase COMM_MSG_QUEUE_LEN.
 * -------------------------------------------------------------------------- */

#define TASKS_CAMERA_CMD_QUEUE_LEN      2
#define TASKS_COMM_MSG_QUEUE_LEN        10
#define TASKS_ACTUATOR_CMD_QUEUE_LEN    2

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Creates the queues, registers the MQTT callback, and starts the
 *        4 tasks.
 *
 * Called ONCE by app_main(), after all modules are initialized. Returns
 * as soon as the tasks were created; they live until reboot.
 *
 * Idempotent: calling it twice returns ESP_OK the second time and logs a
 * warning (the tasks are already running and are not recreated).
 *
 * Side effects:
 *   - Creates 3 FreeRTOS queues (static - see tasks.c)
 *   - Registers mqtt_set_result_callback() with the internal callback
 *   - Creates 4 tasks with priorities and cores from config.h
 *
 * @return ESP_OK on success.
 *         ESP_ERR_NO_MEM on queue or task creation failure.
 *         ESP_FAIL on MQTT callback registration failure.
 */
esp_err_t tasks_start_all(void);

/* -----------------------------------------------------------------------------
 * External trigger (physical button, MQTT command, test)
 * -------------------------------------------------------------------------- */

/**
 * @brief Enqueues an SM_EVENT_TRIGGER_CAPTURE for comm_task.
 *
 * Non-blocking: uses xQueueSend(..., 0). If the queue is full, returns
 * ESP_ERR_TIMEOUT immediately.
 *
 * Safe from any task or event handler. Do NOT call from an ISR - use
 * xTaskNotifyFromISR or similar to drive an intermediate task that calls
 * this function.
 *
 * The state machine only accepts TRIGGER in SM_STATE_IDLE. If it is in
 * another state (CAPTURING, SENDING, ...), the event is logged and
 * ignored. This is intentional - it avoids injecting cycles during an
 * in-progress send.
 *
 * @return ESP_OK if enqueued.
 *         ESP_ERR_INVALID_STATE if tasks_start_all() has not run yet.
 *         ESP_ERR_TIMEOUT if the queue is full.
 */
esp_err_t tasks_trigger_capture(void);

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

/**
 * @brief Queue statistics. Filled by tasks_get_queue_stats().
 */
typedef struct {
    /* Comm msg queue - the central "hub" */
    uint32_t comm_msg_depth;        /* items awaiting processing            */
    uint32_t comm_msg_capacity;     /* max size (TASKS_COMM_MSG_QUEUE_LEN)  */

    /* Command queues */
    uint32_t camera_cmd_depth;      /* commands pending for camera_task     */
    uint32_t actuator_cmd_depth;    /* commands pending for actuator_task   */
} tasks_queue_stats_t;

/**
 * @brief Copies the current queue state into *out.
 *
 * Useful in periodic logs or in an HTTP status endpoint. Non-blocking.
 * If tasks_start_all() has not run yet, fills *out with zeros and returns
 * (does not fail).
 *
 * @param out  Destination struct pointer (non-NULL).
 */
void tasks_get_queue_stats(tasks_queue_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* TASKS_H */