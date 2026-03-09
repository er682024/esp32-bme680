#include "pressure.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include <math.h>
#include <string.h>

#define TAG          "PRESSURE"
#define NVS_NS       "pres_cfg"
#define NVS_KEY_ALT  "altitude"

/* Ring buffer: un campione ogni 10 minuti, finestra 3 ore = 18 slot */
#define TREND_SLOTS      18
#define TREND_INTERVAL_S 600

typedef struct {
    float    qnh;
    uint32_t ts;
    bool     valid;
} trend_sample_t;

static trend_sample_t s_ring[TREND_SLOTS];
static int            s_head     = 0;
static int            s_count    = 0;
static uint32_t       s_last_ts  = 0;
static uint32_t       s_uptime   = 0;
static int            s_altitude = 0;
static pres_info_t    s_info     = {0};

/* ------------------------------------------------------------------ */
/*  QNH                                                                 */
/* ------------------------------------------------------------------ */

static float to_qnh(float raw, int alt) {
    if (alt <= 0) return raw;
    double T0 = 288.15, L = 0.0065, h = alt;
    return (float)(raw * pow(1.0 - (L * h) / T0, -5.25588));
}

/* ------------------------------------------------------------------ */
/*  Stato (pressione + trend)                                           */
/* ------------------------------------------------------------------ */

static pres_state_t state_from_qnh_trend(float q, pres_trend_t tr) {
    bool falling_fast = (tr == PRES_TREND_FALLING_FAST);
    bool falling      = (tr == PRES_TREND_FALLING || falling_fast);
    bool rising       = (tr == PRES_TREND_RISING || tr == PRES_TREND_RISING_FAST);

    if (q >= 1023.0f) {
        if (falling_fast) return PRES_STATE_VARIABLE;
        if (falling)      return PRES_STATE_FAIR;
        return PRES_STATE_SUNNY;
    }
    if (q >= 1013.0f) {
        if (falling_fast) return PRES_STATE_RAIN;
        if (falling)      return PRES_STATE_VARIABLE;
        if (rising)       return PRES_STATE_FAIR;
        return PRES_STATE_FAIR;
    }
    if (q >= 1000.0f) {
        if (falling_fast) return PRES_STATE_STORM;
        if (falling)      return PRES_STATE_RAIN;
        if (rising)       return PRES_STATE_VARIABLE;
        return PRES_STATE_RAIN;
    }
    if (q >= 980.0f) return PRES_STATE_RAIN;
    return PRES_STATE_STORM;
}

static pres_state_t state_from_qnh(float q) {
    if (q <  980.0f) return PRES_STATE_STORM;
    if (q < 1000.0f) return PRES_STATE_RAIN;
    if (q < 1013.0f) return PRES_STATE_VARIABLE;
    if (q < 1023.0f) return PRES_STATE_FAIR;
    return PRES_STATE_SUNNY;
}

static const char *state_str(pres_state_t s) {
    switch (s) {
        case PRES_STATE_STORM:    return "Tempesta";
        case PRES_STATE_RAIN:     return "Perturbato";
        case PRES_STATE_VARIABLE: return "Variabile";
        case PRES_STATE_FAIR:     return "Bello";
        case PRES_STATE_SUNNY:    return "Sereno";
        default:                  return "--";
    }
}

static const char *state_icon(pres_state_t s) {
    switch (s) {
        case PRES_STATE_STORM:    return "\u26A1";
        case PRES_STATE_RAIN:     return "\U0001F327";
        case PRES_STATE_VARIABLE: return "\u26C5";
        case PRES_STATE_FAIR:     return "\U0001F324";
        case PRES_STATE_SUNNY:    return "\u2600\uFE0F";
        default:                  return "?";
    }
}

/* ------------------------------------------------------------------ */
/*  Trend                                                               */
/* ------------------------------------------------------------------ */

static pres_trend_t trend_from_delta(float d) {
    if (d >  3.0f) return PRES_TREND_RISING_FAST;
    if (d >  1.5f) return PRES_TREND_RISING;
    if (d > -1.5f) return PRES_TREND_STABLE;
    if (d > -3.0f) return PRES_TREND_FALLING;
    return PRES_TREND_FALLING_FAST;
}

static const char *trend_str(pres_trend_t t) {
    switch (t) {
        case PRES_TREND_RISING_FAST:  return "In rapida salita";
        case PRES_TREND_RISING:       return "In salita";
        case PRES_TREND_STABLE:       return "Stabile";
        case PRES_TREND_FALLING:      return "In calo";
        case PRES_TREND_FALLING_FAST: return "In rapido calo";
        default:                      return "--";
    }
}

static const char *trend_icon(pres_trend_t t) {
    switch (t) {
        case PRES_TREND_RISING_FAST:  return "\u2B06\uFE0F\u2B06\uFE0F";
        case PRES_TREND_RISING:       return "\u2197\uFE0F";
        case PRES_TREND_STABLE:       return "\u27A1\uFE0F";
        case PRES_TREND_FALLING:      return "\u2198\uFE0F";
        case PRES_TREND_FALLING_FAST: return "\u2B07\uFE0F\u2B07\uFE0F";
        default:                      return "?";
    }
}

/* ------------------------------------------------------------------ */
/*  ZAMBRETTI                                                           */
/*                                                                      */
/*  Algoritmo originale di Negretti & Zambra (1906), adattamento       */
/*  di A. Watts (1942). Usa: QNH, trend (R/S/F), stagione.            */
/*                                                                      */
/*  Range valido: 947–1050 hPa (normalizzato 0-22 in 26 lettere).     */
/*  Affidabilità dichiarata: ~75% su 12-24h per latitudini temperate.  */
/*                                                                      */
/*  Tavola lettera → previsione (26 voci, A=1 ... Z=26):               */
/*  A Bello stabile                    N Perturbato, miglioramento     */
/*  B Bello, poco nuvoloso             O Perturbato, vento             */
/*  C Bello, peggioramento lento       P Perturbato                    */
/*  D Bello instabile                  Q Perturbato, temporale         */
/*  E Bello, poi pioggia               R Pioggia, tempesta             */
/*  F Bello, poi pioggia o vento       S Pioggia o neve, tempesta      */
/*  G Bello, variabile                 T Tempesta                      */
/*  H Bello ma instabile               U Variabile, miglioramento      */
/*  I Variabile, miglioramento poss.   V Variabile, pioggia possibile  */
/*  J Poco nuvoloso                    W Variabile                     */
/*  K Nuvoloso, possibile pioggia      X Variabile, peggiora           */
/*  L Nuvoloso, pioggia probabile      Y Variabile, vento e pioggia    */
/*  M Nuvoloso, pioggia o temporale    Z Tempesta                      */
/* ------------------------------------------------------------------ */

/* Range QNH per la normalizzazione (hPa) */
#define Z_QNH_MAX  1050.0f
#define Z_QNH_MIN   947.0f

/* Normalizza QNH → indice 0-21 (22 passi, come Watts) */
static int zambretti_norm(float qnh) {
    if (qnh > Z_QNH_MAX) qnh = Z_QNH_MAX;
    if (qnh < Z_QNH_MIN) qnh = Z_QNH_MIN;
    return (int)((Z_QNH_MAX - qnh) / (Z_QNH_MAX - Z_QNH_MIN) * 22.0f + 0.5f);
}

/*
 * Tavola originale Zambretti (A=0 ... Z=25 → lettera 'A'+idx)
 *
 * Trend Rising (pressione in salita) — estate e inverno uguale:
 *   idx 0..21 → lettere
 *
 * Trend Steady (stabile):
 *
 * Trend Falling (in calo):
 *
 * Il mapping qui sotto è dalla tabella di Negretti-Zambra / Watts,
 * nella versione più diffusa (C-source di P. Gallacher, 2012).
 */

/* Rising: normalizzato 0 (alta) → 21 (bassa) */
static const uint8_t z_rising[22] = {
    'A'-'A', 'A'-'A', 'B'-'A', 'C'-'A', 'F'-'A', 'G'-'A',
    'I'-'A', 'J'-'A', 'L'-'A', 'M'-'A', 'M'-'A', 'Q'-'A',
    'T'-'A', 'Y'-'A', 'Y'-'A', 'X'-'A', 'X'-'A', 'Z'-'A',
    'Z'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A'
};

/* Steady */
static const uint8_t z_steady[22] = {
    'A'-'A', 'B'-'A', 'B'-'A', 'C'-'A', 'F'-'A', 'H'-'A',
    'I'-'A', 'J'-'A', 'K'-'A', 'L'-'A', 'N'-'A', 'O'-'A',
    'P'-'A', 'P'-'A', 'P'-'A', 'Q'-'A', 'Q'-'A', 'T'-'A',
    'T'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A'
};

/* Falling */
static const uint8_t z_falling[22] = {
    'A'-'A', 'B'-'A', 'D'-'A', 'H'-'A', 'O'-'A', 'R'-'A',
    'U'-'A', 'V'-'A', 'X'-'A', 'X'-'A', 'Z'-'A', 'Z'-'A',
    'Z'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A',
    'Z'-'A', 'Z'-'A', 'Z'-'A', 'Z'-'A'
};

/* Correzione stagionale: estate alza di 1, inverno abbassa di 1 */
/* month: 1-12 */
static int zambretti_season_offset(int month) {
    if (month >= 4 && month <= 9) return +1;   /* estate */
    if (month <= 3 || month >= 10) return -1;  /* inverno */
    return 0;
}

static const char *zambretti_forecast(char letter) {
    switch (letter) {
        case 'A': return "Bello stabile";
        case 'B': return "Bello, poco nuvoloso";
        case 'C': return "Bello, peggioramento lento";
        case 'D': return "Bello instabile";
        case 'E': return "Bello, poi pioggia";
        case 'F': return "Bello, poi pioggia o vento";
        case 'G': return "Bello, variabile";
        case 'H': return "Bello ma instabile";
        case 'I': return "Variabile, miglioramento possibile";
        case 'J': return "Poco nuvoloso";
        case 'K': return "Nuvoloso, pioggia possibile";
        case 'L': return "Nuvoloso, pioggia probabile";
        case 'M': return "Nuvoloso, pioggia o temporale";
        case 'N': return "Perturbato, miglioramento";
        case 'O': return "Perturbato, vento";
        case 'P': return "Perturbato";
        case 'Q': return "Perturbato, temporale";
        case 'R': return "Pioggia, tempesta";
        case 'S': return "Pioggia o neve, tempesta";
        case 'T': return "Tempesta";
        case 'U': return "Variabile, miglioramento";
        case 'V': return "Variabile, pioggia possibile";
        case 'W': return "Variabile";
        case 'X': return "Variabile, tende a peggiorare";
        case 'Y': return "Variabile, vento e pioggia";
        case 'Z': return "Tempesta";
        default:  return "--";
    }
}

static const char *zambretti_icon(char letter) {
    /* Raggruppa per macro-categoria */
    if (letter <= 'B')                          return "\u2600\uFE0F";   /* ☀️  Bello stabile    */
    if (letter <= 'H')                          return "\U0001F324";     /* 🌤  Bello/variabile  */
    if (letter == 'I' || letter == 'J')         return "\u26C5";         /* ⛅  Poco nuvoloso    */
    if (letter <= 'M')                          return "\U0001F326";     /* 🌦  Nuvoloso/pioggia */
    if (letter == 'N' || letter == 'U')         return "\U0001F326";     /* 🌦  Miglioramento    */
    if (letter <= 'Q' || letter == 'V' ||
        letter == 'W' || letter == 'X' ||
        letter == 'Y')                          return "\U0001F327";     /* 🌧  Perturbato       */
    return "\u26A1";                                                      /* ⚡  Tempesta         */
}

/* Affidabilità: dipende dalla stagione e dal trend
   (estate ~75%, inverno ~65%, transizioni ~60%) */
/* Affidabilità massima stagionale (buffer pieno, 18 campioni = 3h) */
static int zambretti_max_reliability(int month, pres_trend_t tr) {
    bool stable = (tr == PRES_TREND_STABLE);
    if (month >= 4 && month <= 9) return stable ? 75 : 70;
    return stable ? 68 : 62;
}

/* Affidabilità scalata sul numero di campioni raccolti.
   Con 1 campione parte dal 10% e sale linearmente fino al massimo
   stagionale quando il buffer è pieno (TREND_SLOTS campioni).
   Formula: rel = 10 + (max-10) * (count-1) / (TREND_SLOTS-1)        */
static int zambretti_reliability_scaled(int month, pres_trend_t tr, int count) {
    if (count <= 0) return 0;
    int max_rel = zambretti_max_reliability(month, tr);
    if (count >= TREND_SLOTS) return max_rel;
    int rel = 10 + (max_rel - 10) * (count - 1) / (TREND_SLOTS - 1);
    return rel;
}

static zambretti_t zambretti_calc(float qnh, pres_trend_t tr,
                                  int month, int count) {
    zambretti_t z = { .letter = '?', .forecast = "--",
                      .icon = "?", .reliability = 0, .valid = false };

    /* Serve almeno 1 campione e un trend noto */
    if (count < 1 || tr == PRES_TREND_UNKNOWN) return z;

    int norm = zambretti_norm(qnh);
    int idx;

    if (tr == PRES_TREND_RISING || tr == PRES_TREND_RISING_FAST) {
        idx = z_rising[norm];
    } else if (tr == PRES_TREND_FALLING || tr == PRES_TREND_FALLING_FAST) {
        idx = z_falling[norm];
    } else {
        idx = z_steady[norm];
    }

    /* Correzione stagionale */
    idx += zambretti_season_offset(month);
    if (idx < 0)  idx = 0;
    if (idx > 25) idx = 25;

    char letter = (char)('A' + idx);

    z.letter      = letter;
    z.forecast    = zambretti_forecast(letter);
    z.icon        = zambretti_icon(letter);
    z.reliability = zambretti_reliability_scaled(month, tr, count);
    z.valid       = true;
    return z;
}

/* ------------------------------------------------------------------ */
/*  Ring buffer                                                         */
/* ------------------------------------------------------------------ */

static void ring_push(float qnh) {
    s_ring[s_head] = (trend_sample_t){ .qnh = qnh, .ts = s_uptime, .valid = true };
    s_head = (s_head + 1) % TREND_SLOTS;
    if (s_count < TREND_SLOTS) s_count++;
}

static trend_sample_t *ring_oldest(void) {
    if (s_count == 0) return NULL;
    uint32_t window = 3 * 3600u;
    trend_sample_t *oldest = NULL;
    for (int i = 0; i < TREND_SLOTS; i++) {
        if (!s_ring[i].valid) continue;
        if (s_uptime - s_ring[i].ts > window) continue;
        if (!oldest || s_ring[i].ts < oldest->ts) oldest = &s_ring[i];
    }
    return oldest;
}

/* ------------------------------------------------------------------ */
/*  NVS                                                                 */
/* ------------------------------------------------------------------ */

static void nvs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    int16_t alt = 0;
    if (nvs_get_i16(h, NVS_KEY_ALT, &alt) == ESP_OK) s_altitude = alt;
    nvs_close(h);
    ESP_LOGI(TAG, "Altitudine: %d m", s_altitude);
}

static bool nvs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = (nvs_set_i16(h, NVS_KEY_ALT, (int16_t)s_altitude) == ESP_OK &&
               nvs_commit(h) == ESP_OK);
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  API pubblica                                                        */
/* ------------------------------------------------------------------ */

void pressure_init(void) {
    memset(s_ring, 0, sizeof(s_ring));
    nvs_load();
}

int pressure_get_altitude(void) { return s_altitude; }

bool pressure_set_altitude(int meters) {
    if (meters < 0 || meters > 5000) return false;
    s_altitude = meters;
    memset(s_ring, 0, sizeof(s_ring));
    s_head = 0; s_count = 0;
    return nvs_save();
}

void pressure_update(float raw_hpa, int month) {
    s_uptime += 2;
    float qnh = to_qnh(raw_hpa, s_altitude);

    if (s_count == 0 || s_uptime - s_last_ts >= TREND_INTERVAL_S) {
        ring_push(qnh);
        s_last_ts = s_uptime;
    }

    pres_state_t st;
    pres_trend_t tr    = PRES_TREND_UNKNOWN;
    float        delta = 0.0f;

    trend_sample_t *oldest = ring_oldest();
    if (oldest && s_count >= 2) {
        delta = qnh - oldest->qnh;
        tr    = trend_from_delta(delta);
        st    = state_from_qnh_trend(qnh, tr);
    } else {
        st = state_from_qnh(qnh);
    }

    s_info.qnh        = qnh;
    s_info.delta3h    = delta;
    s_info.state      = st;
    s_info.trend      = tr;
    s_info.state_str  = state_str(st);
    s_info.trend_str  = trend_str(tr);
    s_info.state_icon = state_icon(st);
    s_info.trend_icon = trend_icon(tr);
    s_info.zambretti  = zambretti_calc(qnh, tr, month, s_count);
}

pres_info_t pressure_get_info(void) { return s_info; }
