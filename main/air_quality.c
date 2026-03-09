#include "air_quality.h"
#include "esp_log.h"
#include <math.h>
#include <string.h>

#define TAG "AIR"

/* ------------------------------------------------------------------ */
/*  Parametri calibrazione                                              */
/* ------------------------------------------------------------------ */

/* Numero di campioni richiesti per completare il burn-in iniziale.
   Il sensore gas del BME680 richiede un periodo di riscaldamento
   prima di dare letture stabili (tipicamente 5-30 minuti di esercizio).
   Con letture ogni 2 secondi, 150 campioni ≈ 5 minuti. */
#define BURNIN_SAMPLES     150

/* Numero di campioni usati per aggiornare la baseline (media mobile).
   Una baseline troppo reattiva segue il rumore; troppo lenta non
   si adatta ai cambiamenti ambientali permanenti. */
#define BASELINE_ALPHA     0.002f   /* EMA: α piccolo = aggiornamento lento */

/* Soglia umidità di riferimento per la compensazione.
   Il sensore gas è sensibile all'umidità: alta umidità abbassa
   la resistenza indipendentemente dai VOC. Normalizziamo rispetto
   a un'umidità di riferimento del 40%. */
#define HUM_REF            40.0f

/* Peso del contributo dell'umidità nel calcolo IAQ (0.0 – 1.0).
   0.25 = 25% umidità, 75% resistenza gas. */
#define HUM_WEIGHT         0.25f

/* ------------------------------------------------------------------ */
/*  Stato interno                                                       */
/* ------------------------------------------------------------------ */

static float          s_baseline    = 0.0f;
static int            s_sample_cnt  = 0;
static air_quality_t  s_info        = { .level = IAQ_UNKNOWN, .warmup_pct = 0 };

/* ------------------------------------------------------------------ */
/*  Mappatura IAQ → metadati UI                                        */
/* ------------------------------------------------------------------ */

static const char *level_str(iaq_level_t l) {
    switch (l) {
        case IAQ_EXCELLENT:  return "Ottima";
        case IAQ_GOOD:       return "Buona";
        case IAQ_MODERATE:   return "Discreta";
        case IAQ_POOR:       return "Scarsa";
        case IAQ_BAD:        return "Cattiva";
        case IAQ_HAZARDOUS:  return "Pessima";
        default:             return "Calibrazione...";
    }
}

static const char *level_icon(iaq_level_t l) {
    switch (l) {
        case IAQ_EXCELLENT:  return "\U0001F7E2";   /* 🟢 */
        case IAQ_GOOD:       return "\U0001F7E1";   /* 🟡 */
        case IAQ_MODERATE:   return "\U0001F7E0";   /* 🟠 */
        case IAQ_POOR:       return "\U0001F534";   /* 🔴 */
        case IAQ_BAD:        return "\U0001F7E3";   /* 🟣 */
        case IAQ_HAZARDOUS:  return "\U000026AB";   /* ⚫ */
        default:             return "\u23F3";        /* ⏳ */
    }
}

static const char *level_color(iaq_level_t l) {
    switch (l) {
        case IAQ_EXCELLENT:  return "#3fb950";   /* verde  */
        case IAQ_GOOD:       return "#d29922";   /* giallo */
        case IAQ_MODERATE:   return "#e3700a";   /* arancio */
        case IAQ_POOR:       return "#f85149";   /* rosso  */
        case IAQ_BAD:        return "#bc8cff";   /* viola  */
        case IAQ_HAZARDOUS:  return "#8b949e";   /* grigio */
        default:             return "#484f58";
    }
}

static iaq_level_t iaq_to_level(float iaq) {
    if (iaq <=  50.0f) return IAQ_EXCELLENT;
    if (iaq <= 100.0f) return IAQ_GOOD;
    if (iaq <= 150.0f) return IAQ_MODERATE;
    if (iaq <= 200.0f) return IAQ_POOR;
    if (iaq <= 300.0f) return IAQ_BAD;
    return IAQ_HAZARDOUS;
}

/* ------------------------------------------------------------------ */
/*  Calcolo IAQ                                                         */
/*                                                                      */
/*  Algoritmo empirico ispirato a Bosch BSEC:                         */
/*                                                                      */
/*  1. Compensazione umidità:                                           */
/*     gas_comp = gas_raw * exp(HUM_WEIGHT * (hum - HUM_REF) / 100)   */
/*     Correzione esponenziale: alta umidità → compensiamo in su       */
/*                                                                      */
/*  2. Score gas normalizzato rispetto alla baseline:                  */
/*     gas_score = (gas_comp / baseline) clamped a [0, 1]             */
/*     1.0 = aria molto pulita, 0.0 = aria molto inquinata            */
/*                                                                      */
/*  3. Score umidità (range ideale 40±5%):                            */
/*     hum_score: 1.0 a 40%, decresce fuori dal range                 */
/*                                                                      */
/*  4. IAQ combinato (invertito: 0=pulita, 500=inquinata):            */
/*     combined = HUM_WEIGHT * hum_score + (1-HUM_WEIGHT) * gas_score */
/*     iaq = (1 - combined) * 500                                      */
/* ------------------------------------------------------------------ */

static float compute_iaq(float gas_ohm, float hum_pct, float baseline) {
    if (baseline <= 0.0f) return 400.0f;   /* baseline non pronta */

    /* 1. Compensa l'effetto dell'umidità sulla resistenza gas */
    float gas_comp = gas_ohm * expf(HUM_WEIGHT * (hum_pct - HUM_REF) / 100.0f);

    /* 2. Score gas: quanto la resistenza si avvicina alla baseline "buona" */
    float gas_score = gas_comp / baseline;
    if (gas_score > 1.0f) gas_score = 1.0f;
    if (gas_score < 0.0f) gas_score = 0.0f;

    /* 3. Score umidità: penalizza quando fuori dal range confortevole */
    float hum_score;
    float hum_dev = fabsf(hum_pct - HUM_REF);
    if (hum_dev <= 5.0f)       hum_score = 1.0f;
    else if (hum_dev <= 30.0f) hum_score = 1.0f - ((hum_dev - 5.0f) / 25.0f) * 0.6f;
    else                       hum_score = 0.4f;

    /* 4. Combina e scala a 0–500 */
    float combined = HUM_WEIGHT * hum_score + (1.0f - HUM_WEIGHT) * gas_score;
    float iaq = (1.0f - combined) * 500.0f;

    if (iaq < 0.0f)   iaq = 0.0f;
    if (iaq > 500.0f) iaq = 500.0f;

    return iaq;
}

/* ------------------------------------------------------------------ */
/*  API pubblica                                                        */
/* ------------------------------------------------------------------ */

void air_quality_init(void) {
    memset(&s_info, 0, sizeof(s_info));
    s_info.level      = IAQ_UNKNOWN;
    s_info.level_str  = level_str(IAQ_UNKNOWN);
    s_info.level_icon = level_icon(IAQ_UNKNOWN);
    s_info.color_hex  = level_color(IAQ_UNKNOWN);
    s_info.calibrated = false;
    s_info.warmup_pct = 0;
    s_baseline        = 0.0f;
    s_sample_cnt      = 0;
    ESP_LOGI(TAG, "Modulo qualità aria inizializzato — burn-in in corso...");
}

void air_quality_update(float gas_ohm, float hum_pct) {
    if (gas_ohm <= 0.0f) return;   /* lettura non valida */

    s_sample_cnt++;
    s_info.gas_raw = gas_ohm;

    /* --- Fase burn-in: costruiamo la baseline con media semplice --- */
    if (s_sample_cnt <= BURNIN_SAMPLES) {
        if (s_baseline <= 0.0f) {
            s_baseline = gas_ohm;
        } else {
            /* Media cumulativa durante il burn-in */
            s_baseline += (gas_ohm - s_baseline) / (float)s_sample_cnt;
        }

        s_info.calibrated    = false;
        s_info.warmup_pct    = (s_sample_cnt * 100) / BURNIN_SAMPLES;
        s_info.gas_baseline  = s_baseline;
        s_info.level         = IAQ_UNKNOWN;
        s_info.level_str     = level_str(IAQ_UNKNOWN);
        s_info.level_icon    = level_icon(IAQ_UNKNOWN);
        s_info.color_hex     = level_color(IAQ_UNKNOWN);
        s_info.iaq           = 0.0f;

        if (s_sample_cnt == BURNIN_SAMPLES) {
            ESP_LOGI(TAG, "Burn-in completato — baseline: %.0f ohm", s_baseline);
        }
        return;
    }

    /* --- Fase operativa: aggiorna baseline con EMA e calcola IAQ --- */

    /* La baseline segue lentamente i cambiamenti ambientali permanenti.
       Aggiorniamo solo quando la resistenza è alta (aria pulita) per
       evitare che la baseline si abbassi in presenza di inquinanti. */
    if (gas_ohm > s_baseline * 0.9f) {
        s_baseline = s_baseline * (1.0f - BASELINE_ALPHA) + gas_ohm * BASELINE_ALPHA;
    }

    float iaq          = compute_iaq(gas_ohm, hum_pct, s_baseline);
    iaq_level_t level  = iaq_to_level(iaq);

    s_info.iaq          = iaq;
    s_info.level        = level;
    s_info.level_str    = level_str(level);
    s_info.level_icon   = level_icon(level);
    s_info.color_hex    = level_color(level);
    s_info.gas_baseline = s_baseline;
    s_info.calibrated   = true;
    s_info.warmup_pct   = 100;

    ESP_LOGD(TAG, "IAQ=%.1f (%s) gas=%.0f ohm baseline=%.0f ohm hum=%.1f%%",
             iaq, s_info.level_str, gas_ohm, s_baseline, hum_pct);
}

air_quality_t air_quality_get(void) {
    return s_info;
}
