#include "comfort.h"
#include "esp_log.h"
#include <math.h>

#define TAG "COMFORT"

/* ------------------------------------------------------------------ */
/*  Heat Index (temperatura percepita)                                 */
/*  Sotto 27°C usiamo la formula di Steadman corretta:                 */
/*    HI = T + 0.33 * e - 0.70 * v - 4.00                            */
/*    dove e = pressione parziale vapore (hPa), v = vento (m/s) = 0  */
/*  Sopra 27°C usiamo la formula NOAA completa (Rothfusz).            */
/* ------------------------------------------------------------------ */

static float heat_index_calc(float t, float rh) {
    /* Pressione parziale vapore (hPa) con formula Magnus */
    float e = (rh / 100.0f) * 6.105f * expf(17.27f * t / (237.7f + t));

    if (t < 27.0f) {
        /* Steadman (1979) — vento = 0 m/s */
        return t + 0.33f * e - 4.0f;
    }

    /* Formula NOAA completa (Rothfusz) — lavora in Fahrenheit */
    float tf = t * 9.0f / 5.0f + 32.0f;
    float hi = -42.379f
               + 2.04901523f  * tf
               + 10.14333127f * rh
               - 0.22475541f  * tf * rh
               - 0.00683783f  * tf * tf
               - 0.05481717f  * rh * rh
               + 0.00122874f  * tf * tf * rh
               + 0.00085282f  * tf * rh * rh
               - 0.00000199f  * tf * tf * rh * rh;

    /* Correzioni per casi estremi */
    if (rh < 13.0f && tf >= 80.0f && tf <= 112.0f)
        hi -= ((13.0f - rh) / 4.0f) * sqrtf((17.0f - fabsf(tf - 95.0f)) / 17.0f);
    else if (rh > 85.0f && tf >= 80.0f && tf <= 87.0f)
        hi += ((rh - 85.0f) / 10.0f) * ((87.0f - tf) / 5.0f);

    return (hi - 32.0f) * 5.0f / 9.0f;
}

/* ------------------------------------------------------------------ */
/*  Dew Point — formula Magnus-Tetens (errore < 0.35°C per 0-60°C)    */
/* ------------------------------------------------------------------ */

static float dew_point_calc(float t, float rh) {
    const float a = 17.625f;
    const float b = 243.04f;
    float gamma = (a * t / (b + t)) + logf(rh / 100.0f);
    return (b * gamma) / (a - gamma);
}

/* ------------------------------------------------------------------ */
/*  Indice di Thom (IT = Discomfort Index)                             */
/*  IT = T - 0.55 * (1 - RH/100) * (T - 14.5)                        */
/*  Scala italiana (Ufficio Centrale di Ecologia Agraria):             */
/*    < 15    Nessun disagio                                           */
/*    15-20   Nessun disagio                                           */
/*    21-24   Meno del 50% avverte disagio                             */
/*    25-27   Oltre il 50% avverte disagio                             */
/*    28-29   La maggioranza avverte forte disagio                     */
/*    >= 30   Stato di emergenza                                       */
/* ------------------------------------------------------------------ */

static float thom_calc(float t, float rh) {
    return t - 0.55f * (1.0f - rh / 100.0f) * (t - 14.5f);
}

static const char *thom_str(float it) {
    if (it < 21.0f) return "Nessun disagio";
    if (it < 25.0f) return "Disagio lieve";
    if (it < 28.0f) return "Disagio moderato";
    if (it < 30.0f) return "Forte disagio";
    return "Emergenza";
}

static const char *thom_icon(float it) {
    switch ((int)(it / 1)) {  /* evita warning float switch */
        default: break;
    }
    if (it < 21.0f) return "\U0001F7E2";
    if (it < 25.0f) return "\U0001F7E1";
    if (it < 28.0f) return "\U0001F7E0";
    if (it < 30.0f) return "\U0001F534";
    return "\U000026AB";
}

/* ------------------------------------------------------------------ */
/*  Nota contestuale Thom — tiene conto della stagione                 */
/*  L'IT è calibrato per il caldo estivo: lo stesso valore ha         */
/*  significati diversi in inverno rispetto all'estate.               */
/* ------------------------------------------------------------------ */

static const char *thom_note(float it, int month) {
    /* Stagione: inverno=1, primavera=2, estate=3, autunno=4 */
    int season;
    if (month == 12 || month <= 2)      season = 1;  /* inverno  */
    else if (month <= 5)                season = 2;  /* primavera */
    else if (month <= 8)                season = 3;  /* estate   */
    else                                season = 4;  /* autunno  */

    if (season == 3) {
        /* Estate: la scala Thom è valida — nessuna nota aggiuntiva */
        if (it < 21.0f) return "Condizioni estive ottime";
        if (it < 25.0f) return "Normale per la stagione";
        if (it < 28.0f) return "Caldo umido, attenzione";
        if (it < 30.0f) return "Ondata di calore";
        return "Emergenza caldo";
    }

    if (season == 1) {
        /* Inverno: IT basso è normale, non indica disagio da caldo */
        if (it < 15.0f) return "Normale per l'inverno";
        if (it < 21.0f) return "Inverno mite";
        if (it < 25.0f) return "Caldo anomalo per l'inverno";
        return "Molto caldo per la stagione";
    }

    if (season == 2) {
        /* Primavera */
        if (it < 18.0f) return "Fresco primaverile";
        if (it < 22.0f) return "Confortevole per la primavera";
        if (it < 25.0f) return "Caldo primaverile";
        return "Caldo anticipato";
    }

    /* Autunno */
    if (it < 18.0f) return "Fresco autunnale";
    if (it < 22.0f) return "Mite per la stagione";
    if (it < 25.0f) return "Caldo anomalo per l'autunno";
    return "Molto caldo per la stagione";
}

/* ------------------------------------------------------------------ */
/*  Umidità assoluta (g/m³)                                            */
/*  AH = (RH/100) * 6.112 * exp(17.67*T/(T+243.5)) * 216.7 / (T+273.15) */
/*  216.7 = Mw*100/R = 18.016*100/8.314 (da Pa → g/m³)               */
/* ------------------------------------------------------------------ */

static float abs_humidity_calc(float t, float rh) {
    return (rh / 100.0f) * 6.112f *
           expf(17.67f * t / (t + 243.5f)) *
           216.7f / (t + 273.15f);
}

/* ------------------------------------------------------------------ */
/*  Livello di comfort (T + RH combinati)                              */
/*  Range ideale: 20-26°C, 40-60% RH                                  */
/* ------------------------------------------------------------------ */

static comfort_level_t comfort_level(float t, float rh) {
    bool t_ok  = (t  >= 20.0f && t  <= 26.0f);
    bool rh_ok = (rh >= 40.0f && rh <= 60.0f);

    if (t_ok  && rh_ok)  return COMFORT_EXCELLENT;

    bool t_near  = (t  >= 18.0f && t  <= 28.0f);
    bool rh_near = (rh >= 30.0f && rh <= 70.0f);

    if (t_near && rh_near) return COMFORT_GOOD;

    bool t_far  = (t  >= 15.0f && t  <= 32.0f);
    bool rh_far = (rh >= 20.0f && rh <= 80.0f);

    if (t_far && rh_far) return COMFORT_MODERATE;
    if (t  >= 10.0f && t  <= 38.0f &&
        rh >= 10.0f && rh <= 90.0f) return COMFORT_POOR;

    return COMFORT_BAD;
}

static const char *comfort_str(comfort_level_t l) {
    switch (l) {
        case COMFORT_EXCELLENT: return "Ideale";
        case COMFORT_GOOD:      return "Confortevole";
        case COMFORT_MODERATE:  return "Accettabile";
        case COMFORT_POOR:      return "Scomodo";
        case COMFORT_BAD:       return "Molto scomodo";
        default:                return "--";
    }
}

static const char *comfort_icon(comfort_level_t l) {
    switch (l) {
        case COMFORT_EXCELLENT: return "\U0001F604";   /* 😄 */
        case COMFORT_GOOD:      return "\U0001F642";   /* 🙂 */
        case COMFORT_MODERATE:  return "\U0001F610";   /* 😐 */
        case COMFORT_POOR:      return "\U0001F615";   /* 😕 */
        case COMFORT_BAD:       return "\U0001F975";   /* 🥵 / freddo */
        default:                return "--";
    }
}

static const char *comfort_color(comfort_level_t l) {
    switch (l) {
        case COMFORT_EXCELLENT: return "#3fb950";
        case COMFORT_GOOD:      return "#79c0ff";
        case COMFORT_MODERATE:  return "#d29922";
        case COMFORT_POOR:      return "#e3700a";
        case COMFORT_BAD:       return "#f85149";
        default:                return "#484f58";
    }
}

/* ------------------------------------------------------------------ */
/*  Rischio condensa                                                    */
/*  Confronta dew point con temperatura: più sono vicini, più         */
/*  è probabile la condensa sulle superfici fredde.                    */
/* ------------------------------------------------------------------ */

static condensa_risk_t condensa_risk(float t, float dp) {
    float diff = t - dp;
    if (diff > 5.0f)  return CONDENSA_NONE;
    if (diff > 2.0f)  return CONDENSA_LOW;
    if (diff > 0.5f)  return CONDENSA_MEDIUM;
    return CONDENSA_HIGH;
}

static const char *condensa_str(condensa_risk_t r) {
    switch (r) {
        case CONDENSA_NONE:   return "Nessun rischio";
        case CONDENSA_LOW:    return "Rischio basso";
        case CONDENSA_MEDIUM: return "Rischio medio";
        case CONDENSA_HIGH:   return "Rischio alto";
        default:              return "--";
    }
}

static const char *condensa_icon(condensa_risk_t r) {
    switch (r) {
        case CONDENSA_NONE:   return "\U0001F7E2";   /* 🟢 */
        case CONDENSA_LOW:    return "\U0001F7E1";   /* 🟡 */
        case CONDENSA_MEDIUM: return "\U0001F7E0";   /* 🟠 */
        case CONDENSA_HIGH:   return "\U0001F534";   /* 🔴 */
        default:              return "--";
    }
}

/* ------------------------------------------------------------------ */
/*  API pubblica                                                        */
/* ------------------------------------------------------------------ */

comfort_t comfort_compute(float temp_c, float hum_pct, int month) {
    comfort_t c = {0};

    float dp = dew_point_calc(temp_c, hum_pct);
    float hi = heat_index_calc(temp_c, hum_pct);
    float it = thom_calc(temp_c, hum_pct);
    float ah = abs_humidity_calc(temp_c, hum_pct);
    comfort_level_t cl = comfort_level(temp_c, hum_pct);
    condensa_risk_t cr = condensa_risk(temp_c, dp);

    c.heat_index    = hi;
    c.dew_point     = dp;
    c.thom_index    = it;
    c.thom_str      = thom_str(it);
    c.thom_icon     = thom_icon(it);
    c.thom_note     = thom_note(it, month);
    c.comfort       = cl;
    c.comfort_str   = comfort_str(cl);
    c.comfort_icon  = comfort_icon(cl);
    c.comfort_color = comfort_color(cl);
    c.condensa      = cr;
    c.condensa_str  = condensa_str(cr);
    c.condensa_icon = condensa_icon(cr);
    c.abs_humidity  = ah;

    return c;
}
