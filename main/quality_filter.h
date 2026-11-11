/* =============================================================================
 * main/quality_filter.h - JPEG quality analysis
 * =============================================================================
 *
 * Public API to classify a JPEG frame by brightness and sharpness. Decodes
 * the JPEG into QQVGA RGB565 internally (no camera mode change needed).
 * ========================================================================== */

#ifndef QUALITY_FILTER_H
#define QUALITY_FILTER_H

/* Native dependencies */
#include <stddef.h>
#include <stdint.h>

typedef enum {
    QUALITY_OK = 0,
    QUALITY_TOO_DARK,
    QUALITY_TOO_BRIGHT,
    QUALITY_TOO_BLURRY,
    QUALITY_ERROR,
} quality_result_t;

typedef struct {
    float brightness;
    float sharpness;
    quality_result_t result;
} quality_metrics_t;

/* -----------------------------------------------------------------------------
 * Float-to-string helper for logging (nano printf compatibility)
 * -------------------------------------------------------------------------- */

/*
 * CONFIG_NEWLIB_NANO_FORMAT=y omits %f from newlib's printf family. To log
 * brightness/sharpness values with one decimal place without pulling the
 * full float printf implementation into the binary, split the value into
 * integer and fractional parts, then print with "%d.%d".
 *
 * Values are truncated (not rounded) to one decimal place. For diagnostic
 * logs, the difference from %.1f is at most 0.099 and only affects the last
 * digit.
 *
 * For negative inputs, `whole` is truncated toward zero (e.g., -0.5 yields
 * whole=0, frac=5). All current call sites pass non-negative values.
 *
 * Usage:
 *   f1_parts_t b = f1_parts(metrics.brightness);
 *   ESP_LOGI(TAG, "brightness=%d.%d", b.whole, b.frac);
 */
typedef struct {
    int whole;
    int frac;
} f1_parts_t;

static inline f1_parts_t f1_parts(float v)
{
    int w = (int)v;
    int f = (int)((v - (float)w) * 10.0f);
    if(f < 0) f = -f;
    if(f > 9) f = 9;
    return (f1_parts_t){ w, f };
}

/**
 * @brief Analyzes a JPEG frame directly.
 *
 * Decodes the JPEG into QQVGA RGB565 (via esp_jpeg), then computes:
 *   - brightness = mean of the Y channel (0-255)
 *   - sharpness  = variance of the Laplacian operator
 *
 * Applies the thresholds from Kconfig.
 *
 * @param jpeg_data  JPEG buffer (non-NULL, jpeg_len > 0).
 * @param jpeg_len   Size in bytes.
 * @param out        Output struct (non-NULL).
 *
 * @return The classification result.
 */
quality_result_t quality_analyze_jpeg(const uint8_t *jpeg_data,
                                      size_t jpeg_len,
                                      quality_metrics_t *out);

const char *quality_result_name(quality_result_t result);

#endif