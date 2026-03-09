#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ */
/*  Indice qualità dell'aria (IAQ) stimato dal sensore BME680          */
/*                                                                      */
/*  Il BME680 espone la resistenza del sensore gas (in ohm).           */
/*  La libreria Bosch BSEC (non open source) calcola un IAQ ufficiale; */
/*  qui usiamo una stima empirica basata su:                           */
/*    - resistenza gas normalizzata rispetto alla baseline di burn-in  */
/*    - compensazione dell'umidità (l'umidità abbassa la resistenza)   */
/*                                                                      */
/*  Scala IAQ (compatibile con BSEC):                                  */
/*    0  – 50   Ottima        (aria pulita)                            */
/*    51 – 100  Buona                                                   */
/*    101– 150  Discreta      (leggera presenza VOC)                   */
/*    151– 200  Scarsa                                                  */
/*    201– 300  Cattiva       (VOC elevati)                            */
/*    301– 500  Pessima       (aria molto inquinata)                   */
/* ------------------------------------------------------------------ */

typedef enum {
    IAQ_EXCELLENT = 0,   /*   0 –  50  */
    IAQ_GOOD,            /*  51 – 100  */
    IAQ_MODERATE,        /* 101 – 150  */
    IAQ_POOR,            /* 151 – 200  */
    IAQ_BAD,             /* 201 – 300  */
    IAQ_HAZARDOUS,       /* 301 – 500  */
    IAQ_UNKNOWN,         /* dati insufficienti (warm-up) */
} iaq_level_t;

typedef struct {
    float       iaq;           /* valore stimato 0–500          */
    iaq_level_t level;         /* enum livello                  */
    const char *level_str;     /* es. "Buona"                   */
    const char *level_icon;    /* emoji                         */
    const char *color_hex;     /* es. "#3fb950" per la UI       */
    float       gas_raw;       /* resistenza grezza (ohm)       */
    float       gas_baseline;  /* baseline di riferimento (ohm) */
    bool        calibrated;    /* true dopo burn-in iniziale    */
    int         warmup_pct;    /* percentuale burn-in 0-100     */
} air_quality_t;

/* Inizializza il modulo (chiama una volta in app_main) */
void air_quality_init(void);

/* Aggiorna con nuova lettura dal sensore (chiama da sensor_task) */
void air_quality_update(float gas_resistance_ohm, float humidity_pct);

/* Leggi ultimo stato calcolato */
air_quality_t air_quality_get(void);
