/*
 * Battery: is a pack fitted, its voltage and current, a charge estimate, and
 * a low / critical state. Part of tab5_core and always running (tab5.h
 * includes this header): the tour menu shows a battery indicator from it and
 * every demo, in the tour or standalone, gets the low-battery warnings.
 *
 * The Tab5 measures its removable NP-F550 pack (2 Li-ion cells in series,
 * 7.4 V nominal, about 8.2-8.4 V full) with an INA226 chip at I2C 0x41 in the
 * battery wire. tab5_core reads it once a second. Below about 6.0 V the pack
 * switches itself off (its own protection) and the tablet goes dark: there is
 * no automatic shutdown in this firmware, only the warnings.
 *
 * Tests without a battery: `tools/tab5.py battery inject VOLTS MA` (or
 * `power inject ...`) makes everything below use those numbers, `battery real`
 * goes back to the chip.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TAB5_BATTERY_NONE = 0,     /* no pack fitted (or the INA226 did not answer) */
    TAB5_BATTERY_OK,
    TAB5_BATTERY_LOW,          /* below CONFIG_TAB5_BATTERY_LOW_MV (default 6.8 V, ~15 %) */
    TAB5_BATTERY_CRITICAL,     /* below CONFIG_TAB5_BATTERY_CRITICAL_MV (default 6.4 V): switches off soon */
} tab5_battery_state_t;

typedef struct {
    bool sensor_ok;            /* the INA226 answers (or values are injected) */
    bool present;              /* a pack is fitted: voltage >= 5 V */
    float volts;               /* pack voltage, last reading */
    float ma;                  /* current: + = charging, - = running on the battery */
    bool charging;             /* ma above +20 mA */
    int percent;               /* 0..100, ESTIMATE from the smoothed voltage (see below); -1 = no pack */
    tab5_battery_state_t state;/* never LOW/CRITICAL while charging; changes need ~5 s of the new level */
    bool injected;             /* values come from `battery inject` / `power inject` */
} tab5_battery_t;

/* Latest once-a-second reading (cheap, no I2C, safe from any task and from
 * LVGL callbacks). Returns info->present. */
bool tab5_battery_get(tab5_battery_t *info);

/* Shortcuts for the same reading. */
bool tab5_battery_present(void);
float tab5_battery_volts(void);
float tab5_battery_ma(void);
bool tab5_battery_charging(void);
int tab5_battery_percent(void);             /* -1 without a pack */
tab5_battery_state_t tab5_battery_state(void);
const char *tab5_battery_state_name(tab5_battery_state_t st);   /* "none" "ok" "low" "critical" */

/* A fresh reading now, for faster sampling than once a second (demos/power_monitor
 * reads 4 times a second). Talks I2C: call from your own task, never inside LVGL
 * callbacks. Honours injection. ESP_ERR_NOT_FOUND if the INA226 does not answer. */
esp_err_t tab5_battery_sample(float *volts, float *ma);

/* Pretend the INA226 reads these values (tests without a battery), until
 * tab5_battery_inject_off(). The indicator and warnings follow within ~1 s
 * (state changes after ~5 s, like a real voltage). */
void tab5_battery_inject(float volts, float ma);
void tab5_battery_inject_off(void);
bool tab5_battery_injecting(void);

/* Percent estimate for a 2S pack voltage (no smoothing). Measured while the
 * tablet draws current, so it reads lower than a resting pack, and higher while
 * charging. Rough: good to about +-10 %. */
int tab5_battery_percent_from_volts(float volts);

#ifdef __cplusplus
}
#endif
