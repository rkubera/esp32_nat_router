#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Shared speaker beeper (initialised lazily on first use). */
void tab5_beep_init(void);
void tab5_beep(int ms, int freq_hz);

#ifdef __cplusplus
}
#endif
