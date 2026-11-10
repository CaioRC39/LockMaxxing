/* =============================================================================
 * tools/host_tests/mocks/esp_err.h - esp_err.h mock for host tests
 * =============================================================================
 *
 * Provides the subset of the ESP-IDF esp_err.h API used by the firmware
 * modules under test. Values match the real ESP-IDF (so that any test that
 * checks specific numeric values behaves correctly).
 *
 * IMPORTANT: this mock must NOT include the real esp_err.h. The two are
 * mutually exclusive by include guard. Do not add `#include "esp_err.h"`
 * anywhere inside this file - that was the bug that caused 200-deep
 * recursive include failures.
 * ========================================================================== */

#ifndef ESP_ERR_H_MOCK
#define ESP_ERR_H_MOCK

#ifdef __cplusplus
extern "C" {
#endif

typedef int esp_err_t;

#define ESP_OK                    0
#define ESP_FAIL                 -1

#define ESP_ERR_NO_MEM            0x101
#define ESP_ERR_INVALID_ARG       0x102
#define ESP_ERR_INVALID_STATE     0x103
#define ESP_ERR_INVALID_SIZE      0x104
#define ESP_ERR_NOT_FOUND         0x105
#define ESP_ERR_NOT_SUPPORTED     0x106
#define ESP_ERR_TIMEOUT           0x107
#define ESP_ERR_INVALID_RESPONSE  0x108
#define ESP_ERR_INVALID_CRC       0x109
#define ESP_ERR_INVALID_VERSION   0x10A
#define ESP_ERR_INVALID_MAC       0x10B
#define ESP_ERR_NOT_FINISHED      0x10C

const char *esp_err_to_name(esp_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* ESP_ERR_H_MOCK */