/* =============================================================================
 * tools/host_tests/mocks/sdkconfig.h - Empty sdkconfig.h mock for host tests
 * =============================================================================
 *
 * ESP-IDF generates sdkconfig.h from Kconfig during the build. Host tests
 * do not run Kconfig, so they need this stub to satisfy the
 * `#include "sdkconfig.h"` line inside main/config.h.
 *
 * main/config.h already provides #ifndef fallbacks for every CONFIG_* macro
 * it actually uses, so an empty stub is enough for test_state_machine.c to
 * compile. If a future host test starts using a macro that main/config.h
 * references without a fallback, add the corresponding #define here.
 *
 * Do NOT add ESP-IDF-specific symbols (esp_err_t, GPIO modes, driver
 * constants, ...) to this file. Those belong to the corresponding mocks
 * (mocks/esp_err.h, mocks/driver/gpio.h, ...). This file only stands in
 * for the Kconfig-generated sdkconfig.h.
 * ========================================================================== */

#ifndef SDKCONFIG_H_MOCK
#define SDKCONFIG_H_MOCK

/* Intentionally empty. See header comment. */

#endif /* SDKCONFIG_H_MOCK */