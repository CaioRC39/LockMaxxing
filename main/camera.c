/* =============================================================================
 * main/camera.c - OV5640 camera driver
 * =============================================================================
 *
 * Target sensor: OV5640 (5 MP) on the ESP32-S3 CAM N16R8.
 * The DVP pinout is the same used for the OV3660 (config.h, block 4).
 *
 * Wraps the esp32-camera component. The rest of the firmware does not need to
 * include esp_camera.h - only camera.h.
 *
 * Compatible with ESP-IDF 6.1.0 / target esp32s3.
 * ========================================================================== */

#include "esp_log.h"
#include "esp_err.h"
#include "esp_psram.h"
#include "esp_timer.h"

/*
 * IMPORTANT ORDER: esp_camera.h must come before config.h, because config.h
 * uses macros defined in that header (FRAMESIZE_*, PIXFORMAT_*, CAMERA_GRAB_*,
 * CAMERA_FB_IN_PSRAM). Inverting the order causes "macro not defined".
 */
#include "esp_camera.h"

#include "config.h"
#include "camera.h"

static const char *TAG = CONFIG_LOG_TAG_CAMERA;

/* -----------------------------------------------------------------------------
 * Internal state
 * -------------------------------------------------------------------------- */

static bool          g_initialized = false;
static uint16_t      g_sensor_pid  = 0;
static const char   *g_sensor_name = "unknown";

/* -----------------------------------------------------------------------------
 * Sensor detection
 * -------------------------------------------------------------------------- */

/*
 * Maps the PID read from the sensor to a human-readable name. The PIDs are
 * the Omnivision sensor "Product ID" values as they appear in the datasheet
 * and in the esp32-camera source.
 *
 * OV2640 is an exception: some module versions return PID 0x26, others return
 * 0x2640. Both are accepted.
 */
static void detect_sensor(sensor_t *s)
{
    g_sensor_pid = s->id.PID;

    switch(g_sensor_pid)
    {
        case 0x26:
        case 0x2640:
        case 0x2642:
            g_sensor_name = "OV2640";
            break;

        case 0x3660:
            g_sensor_name = "OV3660";
            break;

        case 0x5640:
            g_sensor_name = "OV5640";
            break;

        case 0x7670:
            g_sensor_name = "OV7670";
            break;

        case 0x7725:
            g_sensor_name = "OV7725";
            break;

        default:
            g_sensor_name = "unknown";
            break;
    }

    ESP_LOGI(TAG, "Detected sensor: %s (PID=0x%04X, VER=0x%04X)",
             g_sensor_name, g_sensor_pid, s->id.VER);
}

/* -----------------------------------------------------------------------------
 * Sensor-specific tuning
 * -------------------------------------------------------------------------- */

/*
 * Applied ONCE, right after esp_camera_init(). Non-blocking; it only calls
 * the sensor_t callbacks that write to the I2C registers.
 *
 * OV5640: on some N16R8 modules the sensor is mounted upside down, in which
 * case set_vflip(1) is needed. The current firmware uses vflip(0) (default
 * orientation); if the self-test image comes out upside down, change it to
 * 1. If the image comes out mirrored, also use set_hmirror(1).
 *
 * OV3660 and OV2640: usually do not need flip. If they do, add a case here.
 */
static void apply_sensor_specific_config(sensor_t *s)
{
    if(s == NULL) return;

    /* ── Configuration common to any sensor ── */
    s->set_special_effect(s, 0);   /* Normal effect */
    s->set_colorbar(s, 0);         /* Disable test bars */
    s->set_whitebal(s, 1);         /* Auto white balance */
    s->set_awb_gain(s, 1);
    s->set_wb_mode(s, 0);          /* Automatic mode */
    s->set_gain_ctrl(s, 1);        /* Auto gain */
    s->set_exposure_ctrl(s, 1);    /* Auto exposure */
    s->set_saturation(s, 0);       /* Neutral */
    s->set_brightness(s, 0);
    s->set_contrast(s, 0);

    if(g_sensor_pid == 0x5640)
    {
        /* ── Fix 1: Lens shading correction ──
         * Without LENC, the OV5640 outputs the raw horizontal gradient of
         * the sensor (left side brighter, right side darker). The correction
         * applies the compensation table stored in OTP. */
        s->set_lenc(s, 1);

        /* ── Fix 2: Reduce DVP pad drive from 4x to 1x ──
         * 0x302C[7:6] = pad drive. 0xC0 = 4x (default), 0x00 = 1x.
         * Lowering the output strength eliminates signal reflections on the
         * board traces, which without series termination cause per-column
         * bit errors (also a horizontal gradient). */
        if(s->set_reg != NULL)
        {
            int ret = s->set_reg(s, 0x302C, 0xC0, 0x00);

            if(ret != 0)
            {
                ESP_LOGW(TAG, "OV5640 pad drive adjustment failed: %d", ret);
            }
            else
            {
                ESP_LOGI(TAG, "OV5640: pad drive reduced (4x -> 1x)");
            }
        }

        /* ── Flip ──
         * vflip(0) assumes the normal orientation. Change to vflip(1) only
         * if the self-test image comes out upside down. Some N16R8 modules
         * mount the sensor in the normal orientation. */
        s->set_vflip(s, 0);
    }
}

/* -----------------------------------------------------------------------------
 * Init / deinit
 * -------------------------------------------------------------------------- */

esp_err_t camera_init(void)
{
    if(g_initialized)
    {
        ESP_LOGW(TAG, "camera_init() called again - ignoring");
        return ESP_OK;
    }

    /* PSRAM is mandatory. Without it, the camera framebuffers do not fit in
     * the internal heap (~320 KB) and init fails silently in a way that is
     * hard to debug. Fail early with an explicit message. */
    if(!esp_psram_is_initialized())
    {
        ESP_LOGE(TAG, "PSRAM not initialized - cannot allocate framebuffers");
        ESP_LOGE(TAG, "Check sdkconfig.defaults:");
        ESP_LOGE(TAG, "  CONFIG_SPIRAM=y");
        ESP_LOGE(TAG, "  CONFIG_SPIRAM_MODE_OCT=y   (N16R8 uses octal PSRAM)");
        return ESP_ERR_NO_MEM;
    }

    size_t psram_size = esp_psram_get_size();

    ESP_LOGI(TAG, "Initializing camera (PSRAM total: %zu bytes)", psram_size);

    /*
     * camera_config_t is defined in esp_camera.h. The fields below map
     * almost 1:1 to what is in config.h. The only local decision is the
     * LEDC channel (TIMER_0 / CHANNEL_0), which must be exclusive to the
     * camera driver - this is why the servo in config.h uses channel 1.
     */
    camera_config_t cfg = {
        .pin_pwdn       = CONFIG_CAM_PIN_PWDN,
        .pin_reset      = CONFIG_CAM_PIN_RESET,
        .pin_xclk       = CONFIG_CAM_PIN_XCLK,
        .pin_sccb_sda   = CONFIG_CAM_PIN_SIOD,
        .pin_sccb_scl   = CONFIG_CAM_PIN_SIOC,

        .pin_d7         = CONFIG_CAM_PIN_D7,
        .pin_d6         = CONFIG_CAM_PIN_D6,
        .pin_d5         = CONFIG_CAM_PIN_D5,
        .pin_d4         = CONFIG_CAM_PIN_D4,
        .pin_d3         = CONFIG_CAM_PIN_D3,
        .pin_d2         = CONFIG_CAM_PIN_D2,
        .pin_d1         = CONFIG_CAM_PIN_D1,
        .pin_d0         = CONFIG_CAM_PIN_D0,

        .pin_vsync      = CONFIG_CAM_PIN_VSYNC,
        .pin_href       = CONFIG_CAM_PIN_HREF,
        .pin_pclk       = CONFIG_CAM_PIN_PCLK,

        .xclk_freq_hz   = CONFIG_CAM_XCLK_FREQ_HZ,

        /* LEDC channel exclusive to the camera XCLK. The servo uses channel 1. */
        .ledc_timer     = LEDC_TIMER_0,
        .ledc_channel   = LEDC_CHANNEL_0,

        .pixel_format   = CONFIG_CAM_PIXEL_FORMAT,
        .frame_size     = CONFIG_CAM_FRAMESIZE,
        .jpeg_quality   = CONFIG_CAM_JPEG_QUALITY,
        .fb_count       = CONFIG_CAM_FB_COUNT,

        /* Framebuffers go to PSRAM. Without this, the driver would fail with
         * ESP_ERR_NO_MEM at SVGA. */
        .fb_location    = CAMERA_FB_IN_PSRAM,

        .grab_mode      = CONFIG_CAM_GRAB_MODE,

        /* -1 = create a new I2C/SCCB bus on the SIOD/SIOC pins. We do not
         * use I2C_NUM_0 because nothing else in the firmware drives it, and
         * passing 0 would make the driver try to reuse an uninitialized
         * bus. */
        .sccb_i2c_port  = -1,
    };

    esp_err_t err = esp_camera_init(&cfg);

    if(err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_camera_init() failed: %s", esp_err_to_name(err));

        if(err == ESP_ERR_NOT_FOUND)
        {
            ESP_LOGE(TAG, "No sensor responded. Check, in order:");
            ESP_LOGE(TAG, "  1. Flat cable firmly seated (contacts down)");
            ESP_LOGE(TAG, "  2. Stable power at 3.3 V and 5 V");
            ESP_LOGE(TAG, "  3. Pinout in config.h matches the real board");
            ESP_LOGE(TAG, "  4. PSRAM detected (\"PSRAM total\" log above)");
        }

        return err;
    }

    sensor_t *s = esp_camera_sensor_get();

    if(s == NULL)
    {
        ESP_LOGE(TAG, "esp_camera_sensor_get() returned NULL after init OK");
        esp_camera_deinit();
        return ESP_FAIL;
    }

    detect_sensor(s);
    apply_sensor_specific_config(s);

    g_initialized = true;

    ESP_LOGI(TAG, "Camera initialized: %s, frame size %d, quality %d",
             g_sensor_name,
             (int)cfg.frame_size,
             cfg.jpeg_quality);

    return ESP_OK;
}

esp_err_t camera_deinit(void)
{
    if(!g_initialized)
        return ESP_OK;

    esp_err_t err = esp_camera_deinit();

    if(err == ESP_OK)
    {
        g_initialized = false;
        ESP_LOGI(TAG, "Camera released");
    }
    else
    {
        ESP_LOGE(TAG, "esp_camera_deinit() failed: %s", esp_err_to_name(err));
    }

    return err;
}

/* -----------------------------------------------------------------------------
 * Capture
 * -------------------------------------------------------------------------- */

esp_err_t camera_capture(camera_frame_t **out_frame)
{
    if(out_frame == NULL)
        return ESP_ERR_INVALID_ARG;

    if(!g_initialized)
        return ESP_ERR_INVALID_STATE;

    *out_frame = NULL;

    /*
     * esp_camera_fb_get() blocks until a frame is available. The driver
     * offers no timeout parameter. We measure the elapsed time here for
     * diagnostic purposes (log only); we cannot interrupt the call.
     *
     * If something really hangs, the ESP-IDF Task Watchdog reboots the
     * board after 10 s (configured in sdkconfig.defaults).
     */
    int64_t start_us   = esp_timer_get_time();
    camera_fb_t *fb    = esp_camera_fb_get();
    int64_t elapsed_us = esp_timer_get_time() - start_us;
    int elapsed_ms     = (int)(elapsed_us / 1000);

    if(fb == NULL)
    {
        ESP_LOGE(TAG, "esp_camera_fb_get() returned NULL (after %d ms)",
                 elapsed_ms);
        return ESP_FAIL;
    }

    /* Sanity check: if the sensor has no JPEG engine, the driver would have
     * returned an RGB/YUV frame even with PIXFORMAT_JPEG configured. We do
     * not want to pass that along pretending it is JPEG. */
    if(fb->format != PIXFORMAT_JPEG)
    {
        ESP_LOGE(TAG, "Frame is not JPEG (format=%d). Sensor without JPEG engine?",
                 (int)fb->format);
        esp_camera_fb_return(fb);
        return ESP_ERR_INVALID_STATE;
    }

    if(elapsed_ms > CONFIG_CAMERA_CAPTURE_TIMEOUT_MS)
    {
        ESP_LOGW(TAG, "Capture took %d ms (expected < %d ms), frame OK: "
                      "%zux%zu, %zu bytes",
                 elapsed_ms, CONFIG_CAMERA_CAPTURE_TIMEOUT_MS,
                 fb->width, fb->height, fb->len);
    }
    else
    {
        ESP_LOGI(TAG, "Frame: %zux%zu, %zu bytes, %d ms",
                 fb->width, fb->height, fb->len, elapsed_ms);
    }

    *out_frame = (camera_frame_t *)fb;
    return ESP_OK;
}

void camera_release(camera_frame_t *frame)
{
    if(frame == NULL)
        return;

    esp_camera_fb_return((camera_fb_t *)frame);
}

/* -----------------------------------------------------------------------------
 * Diagnostics
 * -------------------------------------------------------------------------- */

uint16_t camera_get_sensor_pid(void)
{
    return g_sensor_pid;
}

const char *camera_get_sensor_name(void)
{
    return g_sensor_name;
}

void *camera_get_sensor(void)
{
    if(!g_initialized)
        return NULL;

    return (void *)esp_camera_sensor_get();
}