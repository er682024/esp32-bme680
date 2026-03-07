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
static int            s_head       = 0;
static int            s_count      = 0;
static uint32_t       s_last_ts    = 0;
static uint32_t       s_uptime     = 0;
static int            s_altitude   = 0;
static pres_info_t    s_info       = {0};

/* ---- QNH ---- */
static float to_qnh(float raw, int alt) {
    if (alt <= 0) return raw;
    double T0 = 288.15, L = 0.0065, h = alt;
    return (float)(raw * pow(1.0 - (L * h) / T0, -5.25588));
}

/* ---- Stato ---- */
static pres_state_t state_from_qnh(float q) {
    if (q <  980.0f) return PRES_STATE_STORM;
    if (q < 1000.0f) return PRES_STATE_RAIN;
    if (q < 1013.0f) return PRES_STATE_VARIABLE;
    if (q < 1023.0f) return PRES_STATE_FAIR;
    return PRES_STATE_SUNNY;
}
static const char *state_str(pres_state_t s) {
    switch(s) {
        case PRES_STATE_STORM:    return "Tempesta";
        case PRES_STATE_RAIN:     return "Perturbato";
        case PRES_STATE_VARIABLE: return "Variabile";
        case PRES_STATE_FAIR:     return "Bello";
        case PRES_STATE_SUNNY:    return "Sereno";
        default:                  return "--";
    }
}
static const char *state_icon(pres_state_t s) {
    switch(s) {
        case PRES_STATE_STORM:    return "\u26A1";
        case PRES_STATE_RAIN:     return "\U0001F327";
        case PRES_STATE_VARIABLE: return "\u26C5";
        case PRES_STATE_FAIR:     return "\U0001F324";
        case PRES_STATE_SUNNY:    return "\u2600\uFE0F";
        default:                  return "?";
    }
}

/* ---- Trend ---- */
static pres_trend_t trend_from_delta(float d) {
    if (d >  3.0f) return PRES_TREND_RISING_FAST;
    if (d >  1.5f) return PRES_TREND_RISING;
    if (d > -1.5f) return PRES_TREND_STABLE;
    if (d > -3.0f) return PRES_TREND_FALLING;
    return PRES_TREND_FALLING_FAST;
}
static const char *trend_str(pres_trend_t t) {
    switch(t) {
        case PRES_TREND_RISING_FAST:  return "In rapida salita";
        case PRES_TREND_RISING:       return "In salita";
        case PRES_TREND_STABLE:       return "Stabile";
        case PRES_TREND_FALLING:      return "In calo";
        case PRES_TREND_FALLING_FAST: return "In rapido calo";
        default:                      return "--";
    }
}
static const char *trend_icon(pres_trend_t t) {
    switch(t) {
        case PRES_TREND_RISING_FAST:  return "\u2B06\uFE0F\u2B06\uFE0F";
        case PRES_TREND_RISING:       return "\u2197\uFE0F";
        case PRES_TREND_STABLE:       return "\u27A1\uFE0F";
        case PRES_TREND_FALLING:      return "\u2198\uFE0F";
        case PRES_TREND_FALLING_FAST: return "\u2B07\uFE0F\u2B07\uFE0F";
        default:                      return "?";
    }
}

/* ---- Ring buffer ---- */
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

/* ---- NVS ---- */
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

/* ---- API pubblica ---- */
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

void pressure_update(float raw_hpa) {
    s_uptime += 2;   /* chiamata ogni ~2s da sensor_task */
    float qnh = to_qnh(raw_hpa, s_altitude);

    if (s_count == 0 || s_uptime - s_last_ts >= TREND_INTERVAL_S) {
        ring_push(qnh);
        s_last_ts = s_uptime;
    }

    pres_state_t st = state_from_qnh(qnh);
    pres_trend_t tr = PRES_TREND_UNKNOWN;
    float delta = 0.0f;
    trend_sample_t *oldest = ring_oldest();
    if (oldest && s_count >= 2) {
        delta = qnh - oldest->qnh;
        tr = trend_from_delta(delta);
    }

    s_info.qnh        = qnh;
    s_info.delta3h    = delta;
    s_info.state      = st;
    s_info.trend      = tr;
    s_info.state_str  = state_str(st);
    s_info.trend_str  = trend_str(tr);
    s_info.state_icon = state_icon(st);
    s_info.trend_icon = trend_icon(tr);
}

pres_info_t pressure_get_info(void) { return s_info; }
