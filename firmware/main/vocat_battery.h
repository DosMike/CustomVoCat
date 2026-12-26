#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     available;          /* true if BQ27220 responded on I2C (or debug override active) */
    bool     battery_present;    /* true if a Li-Ion cell is detected */
    bool     charging;           /* true while charging (positive current / !DSG) */
    bool     full;               /* true if full-charge flag set or >=99% while plugged in */
    uint8_t  percent;            /* 0..100 integer StateOfCharge */
    uint16_t voltage_mv;         /* Cell voltage in mV (e.g. 3980) */
    int16_t  current_ma;         /* Average current in mA (+ charging, - discharging) */
    uint16_t remaining_mah;      /* Remaining capacity in mAh */
    uint16_t full_mah;           /* Full charge capacity in mAh */
    int32_t  time_to_empty_min;  /* Remaining runtime in minutes, or -1 if N/A */
    int32_t  time_to_full_min;   /* Minutes until full while charging, or -1 if N/A */
    int16_t  temp_decidegc;      /* Battery temperature in 0.1 deg C (e.g. 265 = 26.5 C) */
} vocat_battery_status_t;

esp_err_t vocat_battery_init(void);
void      vocat_battery_get_status(vocat_battery_status_t *out);

/* Optional QEMU / diagnostic override (pass available=false to clear override) */
void      vocat_battery_debug_set(const vocat_battery_status_t *override_status);

#ifdef __cplusplus
}
#endif
