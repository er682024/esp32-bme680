#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ */
/*  Stato della pressione (combinazione QNH + trend 3h)               */
/* ------------------------------------------------------------------ */

typedef enum {
    PRES_STATE_UNKNOWN = 0,
    PRES_STATE_STORM,        /* < 980 hPa             */
    PRES_STATE_RAIN,         /* 980–999 hPa           */
    PRES_STATE_VARIABLE,     /* 1000–1012 hPa         */
    PRES_STATE_FAIR,         /* 1013–1022 hPa         */
    PRES_STATE_SUNNY,        /* > 1022 hPa            */
} pres_state_t;

typedef enum {
    PRES_TREND_UNKNOWN = 0,
    PRES_TREND_RISING_FAST,  /* > +3 hPa/3h  */
    PRES_TREND_RISING,       /* +1.5..+3     */
    PRES_TREND_STABLE,       /* -1.5..+1.5   */
    PRES_TREND_FALLING,      /* -3..-1.5     */
    PRES_TREND_FALLING_FAST, /* < -3 hPa/3h  */
} pres_trend_t;

typedef struct {
    float        qnh;
    float        delta3h;    /* variazione QNH nelle ultime 3h (hPa) */
    pres_state_t state;
    pres_trend_t trend;
    const char  *state_str;
    const char  *trend_str;
    const char  *state_icon;
    const char  *trend_icon;
} pres_info_t;

void        pressure_init(void);
int         pressure_get_altitude(void);
bool        pressure_set_altitude(int meters);
void        pressure_update(float raw_hpa);
pres_info_t pressure_get_info(void);
