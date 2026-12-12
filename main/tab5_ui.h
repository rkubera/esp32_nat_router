#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise the Tab5 display, touch and LVGL, and power the C6.
 * Must be called before router_wifi_init() on ESP32-P4. */
void tab5_ui_init(void);

/* Create the initial screen (after router/WiFi init). */
void tab5_ui_start(void);

#ifdef __cplusplus
}
#endif
