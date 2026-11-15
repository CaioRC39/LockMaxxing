/* =============================================================================
 * main/config.h - Centralized firmware configuration
 * =============================================================================
 *
 * No other file should contain magic numbers or credentials.
 * Everything tunable lives here.
 *
 * Layout:
 *   1. Credentials and MQTT broker (EDIT BEFORE COMPILING)
 *   2. MQTT topics
 *   3. Actuator pinout
 *   4. OV5640 camera pinout (ESP32-S3 CAM N16R8)
 *   5. Camera parameters
 *   6. Actuator parameters (servo, buzzer)
 *   7. MQTT fragmentation protocol
 *   8. Timeouts and network parameters
 *   9. Task stacks and priorities
 *  10. Diagnostic constants
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#ifndef CONFIG_H
#define CONFIG_H

/* ESP-IDF dependencies */
#include "sdkconfig.h"   /* ensures the CONFIG_* macros are visible */

/* =============================================================================
 * 1. CREDENTIALS AND MQTT BROKER - EDIT THESE VALUES BEFORE COMPILING
 * =============================================================================
 *
 * The values below are PLACEHOLDERS. Replace them with your network
 * values. If you forget to change them, the build still succeeds but the
 * device will not connect - check the runtime logs.
 *
 * In production, prefer Kconfig (menuconfig): see the README, section
 * "Future improvements".
 * ========================================================================== */

/* The credentials come from Kconfig (menuconfig).
 * The fallbacks below are only used if the option does not exist (extra
 * protection). */
/* --- Wi-Fi --- */
#ifndef CONFIG_LOCKMAXXING_WIFI_SSID
#define CONFIG_LOCKMAXXING_WIFI_SSID       "myssid"
#endif

#ifndef CONFIG_LOCKMAXXING_WIFI_PASSWORD
#define CONFIG_LOCKMAXXING_WIFI_PASSWORD   "mypassword"
#endif

#define CONFIG_WIFI_MAX_RETRY       10
#define CONFIG_WIFI_RETRY_DELAY_MS  3000


/* --- MQTT broker --- */
#ifndef CONFIG_LOCKMAXXING_MQTT_BROKER_URI
#define CONFIG_LOCKMAXXING_MQTT_BROKER_URI "mqtt://192.168.1.100:1883"
#endif

#ifndef CONFIG_LOCKMAXXING_MQTT_USERNAME
#define CONFIG_LOCKMAXXING_MQTT_USERNAME ""
#endif

#ifndef CONFIG_LOCKMAXXING_MQTT_PASSWORD
#define CONFIG_LOCKMAXXING_MQTT_PASSWORD ""
#endif

#ifndef CONFIG_LOCKMAXXING_MQTT_CLIENT_ID
#define CONFIG_LOCKMAXXING_MQTT_CLIENT_ID "esp32-camera-01"
#endif


/* --- Critical-failure policy (see Kconfig: LOCKMAXXING_CRITICAL_FAILURE_POLICY) ---
 * Used by main.c to decide what to do when a critical hardware self-test
 * fails on a non-OTA boot:
 *   0 = reboot loop (15 s)
 *   1 = recovery mode (Wi-Fi + OTA server + idle loop)
 *   2 = halt (red LED + buzzer)
 * Fallback applies only if the Kconfig entry is missing (e.g., host build
 * without sdkconfig, or a build done before 'idf.py reconfigure'). */
#ifndef CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY
#define CONFIG_LOCKMAXXING_CRITICAL_FAILURE_POLICY 1
#endif


/* =============================================================================
 * 2. MQTT TOPICS
 * =============================================================================
 *
 * Three-topic protocol:
 *
 *   <base>/image    - ESP32 publishes each image chunk (binary + header)
 *   <base>/result   - server publishes the result in JSON
 *   <base>/request  - ESP32 publishes "I am about to send" (metadata
 *                     before the chunks)
 *
 * The "request" suffix carries JSON with {id, total_chunks, sha256_prefix}.
 * The server uses these fields to allocate a buffer and check integrity.
 * ========================================================================== */

#define CONFIG_MQTT_TOPIC_BASE      "lockmaxxing/camera"
#define CONFIG_MQTT_TOPIC_IMAGE     CONFIG_MQTT_TOPIC_BASE "/image"
#define CONFIG_MQTT_TOPIC_RESULT    CONFIG_MQTT_TOPIC_BASE "/result"
#define CONFIG_MQTT_TOPIC_REQUEST   CONFIG_MQTT_TOPIC_BASE "/request"

/* Chosen QoS: 1 (at-least-once). Each chunk is small; losing one means
 * redoing the entire image. QoS 1 guarantees delivery, and the server
 * detects duplicates via the chunk index. */
#define CONFIG_MQTT_QOS             1

/* MQTT keep-alive. 60 s is the esp-mqtt default and covers NAT timeout. */
#define CONFIG_MQTT_KEEPALIVE_S     60

/* esp-mqtt automatic reconnect when the connection drops. */
#define CONFIG_MQTT_RECONNECT_MS    5000

/* Timeout for waiting for the server response after the image is sent.
 * On expiry, the cycle returns to IDLE without triggering the actuators. */
#define CONFIG_MQTT_RESULT_TIMEOUT_MS  30000

/* =============================================================================
 * Status LED - onboard WS2812 (GPIO 48)
 * =============================================================================
 *
 * A single addressable RGB LED on GPIO 48, driven by RMT.
 * WS2812 color order: GRB (not RGB).
 *
 * The maximum brightness is limited by CONFIG_LOCKMAXXING_LED_BRIGHTNESS
 * (Kconfig) because the onboard LED at full brightness is blinding and
 * unnecessary for status.
 * ========================================================================== */

#define CONFIG_LED_WS2812_GPIO      48
#define CONFIG_LED_WS2812_COUNT     1

/* Base colors (brightness 0-255, multiplied by the global factor) */
#define CONFIG_LED_COLOR_OFF        {0,   0,   0}
#define CONFIG_LED_COLOR_GREEN      {0,   180, 0}    /* IDLE / APPLYING approved */
#define CONFIG_LED_COLOR_BLUE       {0,   0,   180}  /* INIT / CAPTURING */
#define CONFIG_LED_COLOR_YELLOW     {180, 180, 0}    /* SENDING */
#define CONFIG_LED_COLOR_CYAN       {0,   180, 180}  /* WAITING */
#define CONFIG_LED_COLOR_RED        {180, 0,   0}    /* ERROR / APPLYING rejected */
#define CONFIG_LED_COLOR_PURPLE     {120, 0,   180}  /* OTA active */
#define CONFIG_LED_COLOR_WHITE      {180, 180, 180}  /* diagnostics */

/* =============================================================================
 * 3. ACTUATOR PINOUT
 * =============================================================================
 *
 * Chosen for the ESP32-S3 CAM N16R8. Criteria:
 *   - Avoid strapping GPIOs (0, 45, 46)
 *   - Avoid USB GPIOs (19, 20)
 *   - Avoid octal PSRAM GPIOs (33-37) and camera GPIOs
 *   - Avoid flash GPIOs (26-32)
 *
 * Chosen pins: 1, 2, 3, 21 - all free on the N16R8.
 * ========================================================================== */

/* Buzzer (active - simple on/off) */
#define CONFIG_GPIO_BUZZER          3

/* Servo motor (via LEDC - PWM on a dedicated channel) */
#define CONFIG_GPIO_SERVO           21

/* Logic level that TURNS ON each component (the board may invert). */
#define CONFIG_LEVEL_BUZZER_ON      1

/* =============================================================================
 * 4. OV5640 CAMERA PINOUT (ESP32-S3 CAM N16R8)
 * =============================================================================
 *
 * The N16R8 uses the standard CAMERA_MODEL_ESP32S3_EYE DVP bus, compatible
 * with the OV5640 and OV3660. The pinout below is the same for both
 * sensors.
 * ========================================================================== */

#define CONFIG_CAM_PIN_PWDN         -1
#define CONFIG_CAM_PIN_RESET        -1
#define CONFIG_CAM_PIN_XCLK         15
#define CONFIG_CAM_PIN_SIOD         4
#define CONFIG_CAM_PIN_SIOC         5

#define CONFIG_CAM_PIN_D7           16
#define CONFIG_CAM_PIN_D6           17
#define CONFIG_CAM_PIN_D5           18
#define CONFIG_CAM_PIN_D4           12
#define CONFIG_CAM_PIN_D3           10
#define CONFIG_CAM_PIN_D2           8
#define CONFIG_CAM_PIN_D1           9
#define CONFIG_CAM_PIN_D0           11

#define CONFIG_CAM_PIN_VSYNC        6
#define CONFIG_CAM_PIN_HREF         7
#define CONFIG_CAM_PIN_PCLK         13

/* =============================================================================
 * 5. CAMERA PARAMETERS (OV5640)
 * =============================================================================
 *
 * The OV5640 supports up to QSXGA (2560x1920), but for MQTT transmission
 * VGA (640x480) is used as the default.
 * ========================================================================== */

#define CONFIG_CAM_XCLK_FREQ_HZ     10000000
/* VGA (640x480) instead of SVGA. Fewer columns = less per-row accumulated
 * error. If the image quality improves dramatically, we know the problem
 * includes timing accumulation on the bus. Can go back to SVGA after
 * validating. */
#define CONFIG_CAM_FRAMESIZE        FRAMESIZE_VGA
#define CONFIG_CAM_JPEG_QUALITY     12
/* 2 framebuffers + LATEST: the driver keeps the most recent frame ready.
 * Latency of capture is lower (~0-50 ms), but memory use is higher and
 * heating is slightly worse than WHEN_EMPTY. Revisit if heat becomes an
 * issue with 30 s cycles. */
#define CONFIG_CAM_FB_COUNT         2
#define CONFIG_CAM_GRAB_MODE        CAMERA_GRAB_LATEST
#define CONFIG_CAM_PIXEL_FORMAT     PIXFORMAT_JPEG

/* =============================================================================
 * 6. ACTUATOR PARAMETERS
 * ========================================================================== */

/* --- Servo (SG90) --- */
/* The SG90 accepts pulses between 500 us (0 deg) and 2400 us (180 deg),
 * with a period of 20 ms (50 Hz). The S3 LEDC generates this with 13-bit
 * resolution at 50 Hz.
 *
 *   duty = (pulse_us / period_us) * (2^13 - 1)
 *        = (pulse_us / 20000)    * 8191
 *
 * 500  us -> duty ~205
 * 1500 us -> duty ~614  (center)
 * 2400 us -> duty ~983  (180 deg)
 */
#define CONFIG_SERVO_FREQ_HZ        50
#define CONFIG_SERVO_TIMER_RES      13          /* resolution in bits */
#define CONFIG_SERVO_TIMER          1           /* LEDC timer */
#define CONFIG_SERVO_CHANNEL        1           /* LEDC channel */
#define CONFIG_SERVO_DUTY_MIN       205         /* 0 deg   */
#define CONFIG_SERVO_DUTY_MAX       983         /* 180 deg */
/* Rest position and approval position - they must be DIFFERENT so the
 * motion is visible. */
#define CONFIG_SERVO_DUTY_HOME       CONFIG_SERVO_DUTY_MIN     /* ~0 deg, rest  */
#define CONFIG_SERVO_DUTY_APPROVED   CONFIG_SERVO_DUTY_MAX     /* ~180 deg, OK */
#define CONFIG_SERVO_HOLD_MS        1500        /* time held at the position */
#define CONFIG_SERVO_RETURN_MS      800         /* smooth return time */

/* --- Buzzer --- */
/* Active buzzer (has an internal oscillator): just needs to toggle the
 * GPIO on/off. If yours is passive, change the module to generate the
 * tone via LEDC. */
#define CONFIG_BUZZER_DURATION_MS   3000        /* 3 s continuous on "rejected" */

/* --- LEDs --- */
/* These constants are legacy from the era of dedicated GPIO LEDs. The
 * visual feedback is now provided by the WS2812 (see led_status.h). Kept
 * for documentation; not referenced by the current code. */
#define CONFIG_LED_APPROVED_MS      2000        /* LED on after approval */
#define CONFIG_LED_REJECTED_MS      3000        /* red LED blinking */

/* =============================================================================
 * 7. MQTT FRAGMENTATION PROTOCOL
 * =============================================================================
 *
 * Format of each chunk published on CONFIG_MQTT_TOPIC_IMAGE:
 *
 *   [0..3]  image_id      uint32 big-endian   (identifies this capture)
 *   [4..5]  chunk_index   uint16 big-endian   (0..total_chunks-1)
 *   [6..7]  total_chunks  uint16 big-endian
 *   [8..N]  payload       JPEG bytes
 *
 * Total message size: 8 + CONFIG_MQTT_CHUNK_SIZE.
 *
 * Why 2048 bytes per chunk: fits comfortably in CONFIG_MQTT_BUFFER_SIZE
 * (4096) defined in sdkconfig.defaults, with room for the topic and
 * overhead.
 * ========================================================================== */

#define CONFIG_MQTT_CHUNK_SIZE          2048
#define CONFIG_MQTT_CHUNK_HEADER_SIZE   8

/* Image ID is generated from esp_timer_get_time() (truncated). */
#define CONFIG_IMAGE_MAX_SIZE           (200 * 1024)    /* 200 KB hard limit */

/* =============================================================================
 * 8. TIMEOUTS AND NETWORK PARAMETERS
 * ========================================================================== */

#define CONFIG_WIFI_CONNECT_TIMEOUT_MS  20000
#define CONFIG_MQTT_CONNECT_TIMEOUT_MS  15000
#define CONFIG_CAMERA_CAPTURE_TIMEOUT_MS 5000

/* Interval between automatic captures while in IDLE. If you want to
 * trigger manually (button, MQTT), set it to 0 and implement the trigger. */
#ifndef CONFIG_LOCKMAXXING_CAPTURE_INTERVAL_MS
#define CONFIG_LOCKMAXXING_CAPTURE_INTERVAL_MS 30000
#endif

/* =============================================================================
 * 9. TASK STACKS AND PRIORITIES
 * =============================================================================
 *
 * Priority order (higher = more urgent):
 *   5: wifi_mqtt_task    - keep the network alive at all times
 *   4: camera_task       - capture is latency-sensitive
 *   3: comm_task         - MQTT send/receive
 *   2: actuator_task     - peripheral control
 *   1: FreeRTOS idle     - reserved by the system
 *
 * Stacks in bytes. 6 KB for camera_task because the esp_camera driver
 * uses a lot of stack (sensor configuration, JPEG encode).
 * ========================================================================== */

#define CONFIG_TASK_WIFI_MQTT_PRIO      5
#define CONFIG_TASK_WIFI_MQTT_STACK     4096

#define CONFIG_TASK_CAMERA_PRIO         4
#define CONFIG_TASK_CAMERA_STACK        6144

#define CONFIG_TASK_COMM_PRIO           3
#define CONFIG_TASK_COMM_STACK          6144

#define CONFIG_TASK_ACTUATOR_PRIO       2
#define CONFIG_TASK_ACTUATOR_STACK      3072

/* Cores (the S3 is dual-core). We distribute so they do not compete for
 * cache: network on Core 0 (together with the TCP/IP stack), peripherals
 * on Core 1. */
#define CONFIG_TASK_WIFI_MQTT_CORE      0
#define CONFIG_TASK_COMM_CORE           0
#define CONFIG_TASK_CAMERA_CORE         1
#define CONFIG_TASK_ACTUATOR_CORE       1

/* =============================================================================
 * 10. DIAGNOSTIC CONSTANTS
 * ========================================================================== */

/* Log tags per module. Centralized here for easy filtering in the monitor. */
#define CONFIG_LOG_TAG_MAIN             "APP"
#define CONFIG_LOG_TAG_CAMERA           "CAMERA"
#define CONFIG_LOG_TAG_WIFI             "WIFI"
#define CONFIG_LOG_TAG_MQTT             "MQTT"
#define CONFIG_LOG_TAG_ACTUATOR         "ACTUATOR"
#define CONFIG_LOG_TAG_STATE            "STATE"
#define CONFIG_LOG_TAG_TASKS            "TASKS"

#endif /* CONFIG_H */