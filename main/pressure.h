#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ */
/*  Stato della pressione (combinazione QNH + trend 3h)               */
/* ------------------------------------------------------------------ */

typedef enum {
    PRES_STATE_UNKNOWN = 0,
    PRES_STATE_STORM,
    PRES_STATE_RAIN,
    PRES_STATE_VARIABLE,
    PRES_STATE_FAIR,
    PRES_STATE_SUNNY,
} pres_state_t;

typedef enum {
    PRES_TREND_UNKNOWN = 0,
    PRES_TREND_RISING_FAST,   /* > +3 hPa/3h  */
    PRES_TREND_RISING,        /* +1.5..+3      */
    PRES_TREND_STABLE,        /* -1.5..+1.5    */
    PRES_TREND_FALLING,       /* -3..-1.5      */
    PRES_TREND_FALLING_FAST,  /* < -3 hPa/3h   */
} pres_trend_t;

/* ------------------------------------------------------------------ */
/*  Zambretti (previsione barometrica a 12-24h)                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char        letter;        /* 'A'..'Z' oppure '?' se dati insufficienti */
    const char *forecast;      /* es. "Bello stabile"                        */
    const char *icon;          /* emoji                                      */
    int         reliability;   /* 0-100 % (stima stagionale)                 */
    bool        valid;         /* false finché il ring buffer non è pieno    */
} zambretti_t;

/* ------------------------------------------------------------------ */
/*  Info pressione completa                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    float        qnh;
    float        delta3h;
    pres_state_t state;
    pres_trend_t trend;
    const char  *state_str;
    const char  *trend_str;
    const char  *state_icon;
    const char  *trend_icon;
    zambretti_t  zambretti;
} pres_info_t;

void        pressure_init(void);
int         pressure_get_altitude(void);
bool        pressure_set_altitude(int meters);
void        pressure_update(float raw_hpa, int month);
pres_info_t pressure_get_info(void);
