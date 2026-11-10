/* =============================================================================
 * main/camera.h - Public API of the camera module (OV5640)
 * =============================================================================
 *
 * Wraps the esp32-camera driver. The rest of the firmware does NOT include
 * "esp_camera.h" - only "camera.h".
 *
 * Target sensor: OV5640 (5 MP) on the ESP32-S3 CAM N16R8.
 * The DVP pinout used is the default CAMERA_MODEL_ESP32S3_EYE (same as the
 * OV3660), defined in config.h.
 *
 * Module responsibilities:
 *   - Initialize the sensor with the configuration from config.h
 *   - Apply OV5640-specific tuning (lens shading, pad drive, flip)
 *   - Capture a JPEG frame and return an opaque handle
 *   - Release the framebuffer (return it to PSRAM)
 *
 * The frame is NOT copied. camera_capture() returns a pointer to the driver's
 * internal buffer (in PSRAM). The caller must call camera_release() as soon as
 * it is done using the bytes.
 * ========================================================================== */

#ifndef CAMERA_H
#define CAMERA_H

#include <stdint.h>

#include "esp_err.h"
#include "esp_camera.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -----------------------------------------------------------------------------
 * Opaque handle for a captured frame
 * -------------------------------------------------------------------------- */

/*
 * The real type is camera_fb_t (defined in esp_camera.h). Here we use an
 * opaque typedef so that code including camera.h does not have to deal with
 * the driver type by name.
 *
 * Accessing the bytes:
 *   frame->buf   → pointer to the JPEG (uint8_t *)
 *   frame->len   → size in bytes (size_t)
 *   frame->width / frame->height → dimensions
 *
 * These fields are public in esp_camera.h; the typedef below only renames the
 * type. If the driver is ever swapped, the same fields can be kept and the
 * rest of the firmware does not change.
 */
typedef camera_fb_t camera_frame_t;

/* -----------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/**
 * @brief Initializes the camera and the OV5640 sensor.
 *
 * Reads the configuration from config.h (pins, resolution, JPEG quality),
 * calls esp_camera_init(), and then applies sensor-specific tuning.
 *
 * Should be called once, from app_main(). Subsequent calls are ignored and
 * return ESP_OK.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_NOT_FOUND if no sensor responded (loose flat cable, wrong
 *         pinout, or missing power).
 *         ESP_ERR_NO_MEM if PSRAM is not available.
 *         ESP_FAIL if the sensor handle is NULL after a successful init.
 */
esp_err_t camera_init(void);

/**
 * @brief Releases the camera driver.
 *
 * Normally not called (the firmware reboots the board). Useful in tests, or
 * if you want to switch between modes that need to free PSRAM.
 */
esp_err_t camera_deinit(void);

/* -----------------------------------------------------------------------------
 * Capture
 * -------------------------------------------------------------------------- */

/**
 * @brief Captures a JPEG frame.
 *
 * Blocks inside esp_camera_fb_get() until a frame is available. The driver
 * provides no timeout parameter, so the call cannot be interrupted from here.
 * If capture hangs, the ESP-IDF Task Watchdog will reboot the board (configured
 * in sdkconfig.defaults). CONFIG_CAMERA_CAPTURE_TIMEOUT_MS is used only as a
 * threshold for a warning log, not as a hard timeout.
 *
 * The returned frame points to memory in PSRAM managed by the driver. The
 * caller must NOT free() or modify it. Use camera_release() when done.
 *
 * @param out_frame  Receives the pointer to the frame. Must not be NULL.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if out_frame is NULL.
 *         ESP_ERR_INVALID_STATE if the camera is not initialized or the frame
 *         returned by the driver is not in JPEG format.
 *         ESP_FAIL if the driver returned a NULL frame.
 */
esp_err_t camera_capture(camera_frame_t **out_frame);

/**
 * @brief Returns the frame to the driver.
 *
 * Must be called exactly once for every frame returned by camera_capture().
 * After this call the pointer is invalid.
 *
 * @param frame  Frame to release. If NULL, does nothing.
 */
void camera_release(camera_frame_t *frame);

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

/**
 * @brief Returns the detected sensor ID (e.g. 0x5640 for the OV5640).
 *
 * Useful for logs and for deciding sensor-specific tuning without hardcoding.
 *
 * @return Sensor PID, or 0 if the camera has not been initialized.
 */
uint16_t camera_get_sensor_pid(void);

/**
 * @brief Returns a human-readable sensor model name.
 *
 * E.g. "OV5640", "OV3660", "OV2640". Returns "unknown" if the camera has not
 * been initialized.
 */
const char *camera_get_sensor_name(void);

/* -----------------------------------------------------------------------------
 * Post-init tuning (optional)
 * -------------------------------------------------------------------------- */

/**
 * @brief Exposes the sensor handle for fine-grained tuning.
 *
 * Returns the driver's `sensor_t *` (defined in esp_camera.h). Declared as
 * void* so that callers can perform tuning without naming the sensor_t type
 * in their own code.
 *
 * Use only if you know what you are doing. Examples:
 *
 *   sensor_t *s = (sensor_t *)camera_get_sensor();
 *   s->set_brightness(s, 1);
 *   s->set_contrast(s, 1);
 *   s->set_saturation(s, 0);
 *
 * @return Pointer to the sensor, or NULL if not initialized (or if the
 *         driver returned NULL).
 */
void *camera_get_sensor(void);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_H */