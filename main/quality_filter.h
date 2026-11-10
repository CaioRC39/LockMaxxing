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