#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Log the reset reason, persist abnormal-boot counters and start a periodic
 * heap monitor. Call as early as possible in app_main(). */
void tab5_diag_init(void);

#ifdef __cplusplus
}
#endif
