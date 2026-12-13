#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;
    float voltage;   /* battery bus voltage in V */
    float current;   /* A, positive = discharging, negative = charging */
    bool usb;        /* USB-C present / charging */
    bool charging;   /* current is flowing into the pack */
    int percent;     /* 0..100, from the pack voltage and battery type */
} tab5_power_state_t;

/* Set up the INA226 battery monitor (no-op if the bus is unavailable). */
void tab5_power_init(void);

/* Read voltage, current, USB presence and state of charge. */
void tab5_power_read(tab5_power_state_t *st);

#ifdef __cplusplus
}
#endif
