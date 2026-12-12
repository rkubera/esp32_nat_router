#pragma once

#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TAB5_QR_PREVIEW_W 360
#define TAB5_QR_PREVIEW_H 640

/* PSRAM-backed RGB565 preview buffer (allocated on first call). */
uint16_t *tab5_qr_preview_buffer(void);

/* Start the camera/QR task. The task updates the canvas and status label,
 * decodes a WireGuard QR code and restarts the device after importing it. */
void tab5_qr_start(lv_obj_t *canvas, lv_obj_t *status);

/* Stop the task and detach the UI pointers (safe to call when already stopped). */
void tab5_qr_stop(void);

#ifdef __cplusplus
}
#endif
