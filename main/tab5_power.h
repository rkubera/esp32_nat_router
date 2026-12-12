#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Power up the ESP32-C6 WiFi co-processor through the Tab5 IO expander.
 * No-op on non-P4 targets. Safe to call more than once. */
esp_err_t tab5_power_init(void);

#ifdef __cplusplus
}
#endif
