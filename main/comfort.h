#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ */
/*  Indici di comfort termico calcolati da temperatura e umidità       */
/* ------------------------------------------------------------------ */

typedef enum {
    COMFORT_EXCELLENT = 0,  /* condizioni ideali                    */
    COMFORT_GOOD,           /* buone condizioni                     */
    COMFORT_MODERATE,       /* leggermente fuori range              */
    COMFORT_POOR,           /* condizioni scomode                   */
    COMFORT_BAD,            /* condizioni cattive                   */
} comfort_level_t;

typedef enum {
    CONDENSA_NONE = 0,      /* nessun rischio                       */
    CONDENSA_LOW,           /* rischio basso (DP vicino a T-5°C)    */
    CONDENSA_MEDIUM,        /* rischio medio (DP vicino a T-2°C)    */
    CONDENSA_HIGH,          /* rischio alto  (DP vicino a T)        */
} condensa_risk_t;

typedef struct {
    /* Heat Index (temperatura percepita) */
    float       heat_index;       /* °C                             */

    /* Dew Point (punto di rugiada) */
    float       dew_point;        /* °C                             */

    /* Indice di disagio di Thom (IT) */
    float       thom_index;       /* adimensionale                  */
    const char *thom_str;         /* es. "Nessun disagio"           */
    const char *thom_icon;        /* emoji                          */
    const char *thom_note;        /* nota contestuale stagionale    */

    /* Livello di comfort generale */
    comfort_level_t comfort;
    const char     *comfort_str;
    const char     *comfort_icon;
    const char     *comfort_color;

    /* Rischio condensa */
    condensa_risk_t condensa;
    const char     *condensa_str;
    const char     *condensa_icon;

    /* Umidità assoluta (g/m³) */
    float abs_humidity;
} comfort_t;

/* Calcola tutti gli indici.
   month: mese corrente 1-12 (usato per nota contestuale Thom) */
comfort_t comfort_compute(float temp_c, float hum_pct, int month);
