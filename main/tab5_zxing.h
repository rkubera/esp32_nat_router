#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Decode a QR code from 8-bit luminance. Returns payload length, 0 if none. */
int tab5_zxing_decode(const uint8_t *lum, int width, int height, char *out, size_t out_len);
#ifdef __cplusplus
}
#endif
