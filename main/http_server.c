#include "esp_app_format.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "http_server.h"
#include "thermostat.h"
#include "pressure.h"
#include "esp_timer.h"
#include "air_quality.h"
#include "comfort.h"
#include <sys/time.h>
#include "nvs.h"
#include "nvs_flash.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <time.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#define TAG         "HTTP"
#define ADMIN_USER  "admin"
#define ADMIN_PASS  "esp32admin"   // ← cambia questa password

static httpd_handle_t server = NULL;

/* ------------------------------------------------------------------ */
/*  Dati condivisi — protetti da mutex contro race condition           */
/*  (sensor_task scrive, HTTP handler legge da task diversi)          */
/* ------------------------------------------------------------------ */

static SemaphoreHandle_t s_data_mutex = NULL;

static float    s_temp = 0, s_hum = 0, s_pres = 0;
static bool     s_data_valid = false;   /* true dopo la prima lettura sensore */
static uint32_t s_gas  = 0;
static char     s_time[32] = "--:--:--";

void http_server_update_data(float temp, float hum, float pres,
                              uint32_t gas, const char *time_str) {
    if (!s_data_mutex) return;
    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_temp = temp;
        s_hum  = hum;
        s_pres = pres;
        s_gas  = gas;
        strncpy(s_time, time_str, sizeof(s_time) - 1);
        s_time[sizeof(s_time) - 1] = '\0';
        s_data_valid = true;   /* prima lettura ricevuta */
        xSemaphoreGive(s_data_mutex);
    }
}

/* ------------------------------------------------------------------ */
/*  URL percent-decode in-place                                        */
/*  Gestisce sia %XX sia + → spazio (application/x-www-form-urlencoded)*/
/* ------------------------------------------------------------------ */

static void url_decode(char *s) {
    char *src = s, *dst = s;
    while (*src) {
        if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], '\0' };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
}

/* ------------------------------------------------------------------ */
/*  Basic Auth                                                          */
/* ------------------------------------------------------------------ */

static bool check_auth(httpd_req_t *req) {
    char auth[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32\"");
        httpd_resp_send(req, "Non autorizzato", -1);
        return false;
    }

    if (strncmp(auth, "Basic ", 6) != 0) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32\"");
        httpd_resp_send(req, "Non autorizzato", -1);
        return false;
    }

    char *encoded = auth + 6;
    /* Buffer abbastanza grande da contenere la decodifica + '\0'
       senza rischio di overflow di 1 byte. */
    unsigned char decoded[65] = {0};
    size_t decoded_len = 0;

    mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &decoded_len,
                          (unsigned char *)encoded, strlen(encoded));
    decoded[decoded_len] = '\0';

    char expected[64];
    snprintf(expected, sizeof(expected), "%s:%s", ADMIN_USER, ADMIN_PASS);

    if (strcmp((char *)decoded, expected) != 0) {
        /* Non loggare le credenziali ricevute — potrebbero contenere
           la password vera dell'utente o dati sensibili. */
        ESP_LOGW(TAG, "Auth fallita per una richiesta a %s", req->uri);
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32\"");
        httpd_resp_send(req, "Credenziali errate", -1);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/*  Favicon                                                             */
/* ------------------------------------------------------------------ */

static esp_err_t favicon_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /data  (JSON)                                                   */
/* ------------------------------------------------------------------ */

static esp_err_t data_handler(httpd_req_t *req) {
    char json[1950];

    float    t, h, p;
    uint32_t g;
    char     ts[32];

    if (s_data_mutex && xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        t = s_temp; h = s_hum; p = s_pres; g = s_gas;
        strncpy(ts, s_time, sizeof(ts));
        xSemaphoreGive(s_data_mutex);
    } else {
        t = 0; h = 0; p = 0; g = 0;
        strncpy(ts, "--:--:--", sizeof(ts));
    }

    /* Termostato */
    time_t now_t = time(NULL);
    struct tm ti;
    localtime_r(&now_t, &ti);
    uint8_t cur_h = (uint8_t)ti.tm_hour;
    uint8_t cur_m = (uint8_t)ti.tm_min;

    float       target  = thermostat_get_target(cur_h, cur_m);
    const char *tlabel  = thermostat_get_label(cur_h, cur_m);
    bool        heating = s_data_valid ? thermostat_update(t, cur_h, cur_m)
                                       : thermostat_get_relay_state();
    const char *stato   = heating ? "FREDDO" : "CALDO";
    thermo_mode_t mode  = thermostat_get_mode();

    char target_str[16];
    if (isnan(target)) snprintf(target_str, sizeof(target_str), "null");
    else               snprintf(target_str, sizeof(target_str), "%.1f", target);

    /* Pressione — pressure_update() viene chiamato in sensor_task;
       qui leggiamo solo l'ultimo stato calcolato. */
    pres_info_t pi = pressure_get_info();

    /* Qualità aria */
    air_quality_t aq = air_quality_get();

    /* Comfort termico */
    comfort_t co = comfort_compute(t, h, (int)ti.tm_mon + 1);

    /* WiFi RSSI e canale */
    wifi_ap_record_t ap_info = {0};
    int8_t  rssi    = 0;
    uint8_t channel = 0;
    char    bssid_str[18] = "--";
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi    = ap_info.rssi;
        channel = ap_info.primary;
        snprintf(bssid_str, sizeof(bssid_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 ap_info.bssid[0], ap_info.bssid[1], ap_info.bssid[2],
                 ap_info.bssid[3], ap_info.bssid[4], ap_info.bssid[5]);
    }

    /* Qualità segnale da RSSI */
    const char *rssi_label;
    const char *rssi_icon;
    if      (rssi >= -50) { rssi_label = "Ottimo";   rssi_icon = "\U0001F4F6"; }
    else if (rssi >= -65) { rssi_label = "Buono";    rssi_icon = "\U0001F4F6"; }
    else if (rssi >= -75) { rssi_label = "Discreto"; rssi_icon = "\U0001F4F5"; }
    else if (rssi >= -85) { rssi_label = "Scarso";   rssi_icon = "\U0001F4F5"; }
    else                  { rssi_label = "Pessimo";  rssi_icon = "⚠️"; }

    snprintf(json, sizeof(json),
        "{"
        "\"time\":\"%s\","
        "\"uptime_s\":%lld,"
        "\"temperature\":%.2f,"
        "\"humidity\":%.2f,"
        "\"pressure\":%.2f,"
        "\"gas\":%u,"
        "\"thermo\":{"
          "\"label\":\"%s\","
          "\"target\":%s,"
          "\"stato\":\"%s\","
          "\"heating\":%s,"
          "\"mode\":\"%s\"},"
        "\"pressure_info\":{"
          "\"qnh\":%.2f,"
          "\"delta3h\":%.2f,"
          "\"state\":\"%s\","
          "\"state_icon\":\"%s\","
          "\"trend\":\"%s\","
          "\"trend_icon\":\"%s\","
          "\"altitude\":%d,"
          "\"zambretti\":{"
            "\"letter\":\"%c\","
            "\"forecast\":\"%s\","
            "\"icon\":\"%s\","
            "\"reliability\":%d,"
            "\"valid\":%s}},"
        "\"air_quality\":{"
          "\"iaq\":%.1f,"
          "\"level\":\"%s\","
          "\"level_icon\":\"%s\","
          "\"color\":\"%s\","
          "\"gas_raw\":%.0f,"
          "\"baseline\":%.0f,"
          "\"calibrated\":%s,"
          "\"warmup_pct\":%d},"
        "\"comfort\":{"
          "\"heat_index\":%.1f,"
          "\"dew_point\":%.1f,"
          "\"abs_humidity\":%.1f,"
          "\"thom\":%.1f,"
          "\"thom_str\":\"%s\","
          "\"thom_icon\":\"%s\","
          "\"thom_note\":\"%s\","
          "\"level\":\"%s\","
          "\"level_icon\":\"%s\","
          "\"color\":\"%s\","
          "\"condensa_str\":\"%s\","
          "\"condensa_icon\":\"%s\"},"
        "\"wifi\":{"
          "\"rssi\":%d,"
          "\"channel\":%d,"
          "\"bssid\":\"%s\","
          "\"label\":\"%s\","
          "\"icon\":\"%s\"}"
        "}",
        ts, (long long)(esp_timer_get_time() / 1000000LL), t, h, p, (unsigned)g,
        tlabel, target_str, stato, heating ? "true" : "false",
        mode == THERMO_MODE_MANUAL ? "manual" : "auto",
        pi.qnh,
        pi.delta3h,
        pi.state_str  ? pi.state_str  : "--",
        pi.state_icon ? pi.state_icon : "",
        pi.trend_str  ? pi.trend_str  : "--",
        pi.trend_icon ? pi.trend_icon : "",
        pressure_get_altitude(),
        pi.zambretti.valid ? pi.zambretti.letter : '?',
        pi.zambretti.valid ? pi.zambretti.forecast : "In attesa dati...",
        pi.zambretti.valid ? pi.zambretti.icon : "",
        pi.zambretti.reliability,
        pi.zambretti.valid ? "true" : "false",
        aq.iaq,
        aq.level_str  ? aq.level_str  : "--",
        aq.level_icon ? aq.level_icon : "",
        aq.color_hex  ? aq.color_hex  : "#484f58",
        aq.gas_raw,
        aq.gas_baseline,
        aq.calibrated ? "true" : "false",
        aq.warmup_pct,
        co.heat_index, co.dew_point, co.abs_humidity,
        co.thom_index, co.thom_str, co.thom_icon, co.thom_note,
        co.comfort_str, co.comfort_icon, co.comfort_color,
        co.condensa_str, co.condensa_icon,
        rssi, channel, bssid_str, rssi_label, rssi_icon);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, json, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /monitor  (HTML dashboard)                                      */
/* ------------------------------------------------------------------ */

static const char *HTML_MONITOR =
"<!DOCTYPE html><html lang='it'><head>"
"<meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32 BME680 Monitor</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:'Segoe UI',sans-serif;background:#0d1117;color:#e6edf3;min-height:100vh;"
"display:flex;flex-direction:column;align-items:center;padding:2rem}"
"h1{font-size:1.4rem;color:#58a6ff;margin-bottom:0.3rem;letter-spacing:2px;text-transform:uppercase}"
"#clock{font-size:2.2rem;font-weight:bold;color:#f0f6fc;margin-bottom:0.4rem;letter-spacing:3px}"
"#uptime{font-size:0.75rem;color:#484f58;margin-bottom:1.6rem;letter-spacing:1px}"
".grid{display:grid;grid-template-columns:repeat(2,1fr);gap:1.2rem;width:100%;max-width:480px}"
".card{background:#161b22;border:1px solid #30363d;border-radius:14px;padding:1.4rem;"
"display:flex;flex-direction:column;align-items:center;gap:0.4rem;transition:border-color .3s}"
".card:hover{border-color:#58a6ff}"
".icon{font-size:2.2rem}"
".label{font-size:0.75rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
".value{font-size:2rem;font-weight:bold;color:#f0f6fc}"
".unit{font-size:0.85rem;color:#8b949e}"
".sublabel{font-size:0.7rem;color:#8b949e;text-align:center}"
"#temp .value{color:#ff7b72}"
"#hum  .value{color:#79c0ff}"
"#pres .value{color:#a5d6ff}"
"#gas  .value{color:#7ee787}"
".status{margin-top:1.5rem;font-size:0.75rem;color:#484f58}"
"nav{display:flex;gap:0.6rem;margin-bottom:1.5rem;flex-wrap:wrap;justify-content:center}"
"nav a{display:flex;align-items:center;gap:0.4rem;padding:0.4rem 0.9rem;"
"background:#161b22;border:1px solid #30363d;border-radius:8px;"
"color:#8b949e;text-decoration:none;font-size:0.8rem;transition:all .2s}"
"nav a:hover{border-color:#58a6ff;color:#58a6ff}"
"nav a.active{border-color:#58a6ff;color:#58a6ff;background:#1a2233}"
"#thermo-panel{width:100%;max-width:480px;margin-top:1.2rem;"
"background:#161b22;border:1px solid #30363d;border-radius:14px;"
"padding:1.2rem 1.4rem;display:flex;align-items:center;justify-content:space-between;gap:1rem}"
"#thermo-panel .tp-left{display:flex;flex-direction:column;gap:0.2rem}"
"#thermo-panel .tp-fascia{font-size:0.7rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
"#thermo-panel .tp-target{font-size:1rem;color:#e6edf3}"
"#thermo-panel .tp-stato{font-size:1.6rem;font-weight:bold;display:flex;align-items:center;gap:0.4rem}"
"#thermo-panel .tp-stato.caldo{color:#ff7b72}"
"#thermo-panel .tp-stato.freddo{color:#79c0ff}"
"#thermo-panel .tp-relay{font-size:0.7rem;padding:0.2rem 0.6rem;border-radius:6px;"
"font-weight:bold;text-transform:uppercase}"
"#thermo-panel .tp-relay.on{background:#1a3a1a;color:#3fb950;border:1px solid #3fb950}"
"#thermo-panel .tp-relay.off{background:#2d2d2d;color:#484f58;border:1px solid #30363d}"
"#thermo-panel .tp-btns{display:flex;flex-direction:column;align-items:flex-end;gap:0.4rem}"
".btn-mode{font-size:0.72rem;padding:0.25rem 0.7rem;border-radius:6px;cursor:pointer;"
"font-weight:bold;text-transform:uppercase;border:1px solid #58a6ff;background:#1a2233;color:#58a6ff}"
".btn-mode:hover{background:#58a6ff;color:#0d1117}"
".btn-mode.manual{border-color:#d29922;background:#2a2010;color:#d29922}"
".btn-mode.manual:hover{background:#d29922;color:#0d1117}"
".btn-relay-on{font-size:0.72rem;padding:0.25rem 0.7rem;border-radius:6px;cursor:pointer;"
"font-weight:bold;border:1px solid #3fb950;background:#1a3a1a;color:#3fb950}"
".btn-relay-on:hover{background:#3fb950;color:#0d1117}"
".btn-relay-off{font-size:0.72rem;padding:0.25rem 0.7rem;border-radius:6px;cursor:pointer;"
"font-weight:bold;border:1px solid #f85149;background:#3a1a1a;color:#f85149}"
".btn-relay-off:hover{background:#f85149;color:#fff}"
"#iaq-panel{width:100%;max-width:480px;margin-top:1.2rem;"
"background:#161b22;border:1px solid #30363d;border-radius:14px;padding:1.2rem 1.4rem}"
"#iaq-panel .iaq-header{display:flex;align-items:center;justify-content:space-between;margin-bottom:0.6rem}"
"#iaq-panel .iaq-title{font-size:0.75rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
"#iaq-panel .iaq-badge{font-size:0.75rem;font-weight:bold;padding:0.2rem 0.7rem;border-radius:20px;border:1px solid currentColor}"
"#iaq-panel .iaq-value{font-size:3rem;font-weight:bold;text-align:center;line-height:1.1}"
"#iaq-panel .iaq-level{text-align:center;font-size:1rem;margin-bottom:0.6rem}"
"#iaq-panel .iaq-bar-wrap{background:#21262d;border-radius:6px;height:8px;margin:0.4rem 0}"
"#iaq-panel .iaq-bar{height:8px;border-radius:6px;transition:width .8s,background .8s}"
"#iaq-panel .iaq-labels{display:flex;justify-content:space-between;font-size:0.62rem;color:#484f58}"
"#iaq-panel .iaq-detail{display:flex;justify-content:space-between;flex-wrap:wrap;gap:0.4rem;"
"margin-top:0.8rem;padding-top:0.8rem;border-top:1px solid #21262d;font-size:0.78rem;color:#8b949e}"
"#iaq-panel .iaq-detail .d-item{display:flex;flex-direction:column;align-items:center;gap:0.1rem}"
"#iaq-panel .iaq-detail .d-val{font-size:0.95rem;font-weight:bold;color:#e6edf3}"
"#iaq-panel .iaq-detail .d-lbl{font-size:0.65rem;text-transform:uppercase;letter-spacing:0.5px}"
"#iaq-warmup{text-align:center;font-size:0.78rem;color:#8b949e;margin-top:0.5rem}"
"#wifi-panel{width:100%;max-width:480px;margin-top:1.2rem;"
"background:#161b22;border:1px solid #30363d;border-radius:14px;padding:1.2rem 1.4rem}"
"#wifi-panel .wifi-header{display:flex;align-items:center;justify-content:space-between;margin-bottom:0.8rem}"
"#wifi-panel .wifi-title{font-size:0.75rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
"#wifi-panel .wifi-badge{font-size:0.75rem;font-weight:bold;padding:0.2rem 0.7rem;border-radius:20px;border:1px solid currentColor}"
"#wifi-panel .wifi-rssi{font-size:2.8rem;font-weight:bold;text-align:center;color:#58a6ff}"
"#wifi-panel .wifi-unit{text-align:center;font-size:0.8rem;color:#8b949e;margin-bottom:0.4rem}"
"#wifi-panel .wifi-bar-wrap{background:#21262d;border-radius:6px;height:8px;margin:0.4rem 0}"
"#wifi-panel .wifi-bar{height:8px;border-radius:6px;transition:width .8s,background .8s}"
"#wifi-panel .wifi-detail{display:flex;justify-content:space-between;flex-wrap:wrap;gap:0.4rem;"
"margin-top:0.8rem;padding-top:0.8rem;border-top:1px solid #21262d}"
"#wifi-panel .wifi-detail .d-item{display:flex;flex-direction:column;align-items:center;gap:0.1rem}"
"#wifi-panel .wifi-detail .d-val{font-size:0.9rem;font-weight:bold;color:#e6edf3}"
"#wifi-panel .wifi-detail .d-lbl{font-size:0.65rem;color:#8b949e;text-transform:uppercase;letter-spacing:0.5px}"
"#comfort-panel{width:100%;max-width:480px;margin-top:1.2rem;"
"background:#161b22;border:1px solid #30363d;border-radius:14px;padding:1.2rem 1.4rem}"
"#comfort-panel .cp-title{font-size:0.75rem;color:#8b949e;text-transform:uppercase;"
"letter-spacing:1px;margin-bottom:0.8rem}"
"#comfort-panel .cp-grid{display:grid;grid-template-columns:1fr 1fr;gap:0.8rem}"
"#comfort-panel .cp-item{background:#0d1117;border-radius:10px;padding:0.7rem 0.9rem;"
"display:flex;flex-direction:column;gap:0.2rem}"
"#comfort-panel .cp-lbl{font-size:0.65rem;color:#8b949e;text-transform:uppercase;letter-spacing:0.5px}"
"#comfort-panel .cp-val{font-size:1.1rem;font-weight:bold;color:#e6edf3}"
"#comfort-panel .cp-sub{font-size:0.75rem;color:#8b949e}"
"#zambretti-panel{width:100%;max-width:480px;margin-top:1.2rem;"
"background:#161b22;border:1px solid #30363d;border-radius:14px;padding:1.2rem 1.4rem}"
"#zambretti-panel .zp-header{display:flex;justify-content:space-between;align-items:center;"
"margin-bottom:0.6rem}"
"#zambretti-panel .zp-title{font-size:0.75rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
"#zambretti-panel .zp-letter{font-size:2rem;font-weight:bold;color:#79c0ff;"
"width:2.4rem;height:2.4rem;display:flex;align-items:center;justify-content:center;"
"background:#1a2233;border-radius:8px;border:1px solid #58a6ff}"
"#zambretti-panel .zp-forecast{font-size:1.1rem;font-weight:600;color:#e6edf3;margin-bottom:0.6rem}"
"#zambretti-panel .zp-footer{display:flex;justify-content:space-between;align-items:center}"
"#zambretti-panel .zp-rel{font-size:0.75rem;color:#8b949e}"
"#zambretti-panel .zp-note{font-size:0.68rem;color:#484f58;font-style:italic}"
"</style></head><body>"
"<h1>&#x1F4E1; BME680 Monitor</h1>"
"<nav>"
"  <a href='/monitor' class='active'>&#x1F4CA; Monitor</a>"
"  <a href='/schedule'>&#x1F552; Fasce</a>"
"  <a href='/config'>&#x1F3D4;&#xFE0F; Config</a>"
"  <a href='/update'>&#x1F504; OTA</a>"
"</nav>"
"<div id='clock'>--:--:--</div>"
"<div id='uptime'>uptime: --</div>"
"<div class='grid'>"
"  <div class='card' id='temp'>"
"    <span class='icon'>&#x1F321;</span>"
"    <span class='label'>Temperatura</span>"
"    <span class='value' id='v-temp'>--.-</span>"
"    <span class='unit'>&deg;C</span>"
"    <span class='sublabel' id='v-heat-index' style='color:#ff7b72'></span>"
"    <span class='sublabel' id='v-comfort-temp'></span>"
"  </div>"
"  <div class='card' id='hum'>"
"    <span class='icon'>&#x1F4A7;</span>"
"    <span class='label'>Umidità</span>"
"    <span class='value' id='v-hum'>--.-</span>"
"    <span class='unit'>%</span>"
"    <span class='sublabel' id='v-dew-point'></span>"
"    <span class='sublabel' id='v-abs-hum'></span>"
"  </div>"
"  <div class='card' id='pres'>"
"    <span class='icon' id='p-icon'>&#x1F30D;</span>"
"    <span class='label'>Pressione</span>"
"    <span class='value' id='v-pres'>----</span>"
"    <span class='unit'>hPa &nbsp;<span id='p-trend-icon'></span></span>"
"    <span class='sublabel' id='p-state'>--</span>"
"    <span class='sublabel' id='p-trend'>--</span>"
"    <span class='sublabel' id='p-qnh' style='color:#484f58'></span>"
"    <span class='sublabel' id='p-zambretti' style='color:#79c0ff'></span>"
"  </div>"
"  <div class='card' id='gas'>"
"    <span class='icon'>&#x1F32C;</span>"
"    <span class='label'>Gas</span>"
"    <span class='value' id='v-gas'>----</span>"
"    <span class='unit'>&Omega;</span>"
"  </div>"
"</div>"
"<div id='thermo-panel'>"
"  <div class='tp-left'>"
"    <span class='tp-fascia' id='tp-fascia'>--</span>"
"    <span class='tp-target' id='tp-target'>Target: --.- &deg;C</span>"
"  </div>"
"  <span class='tp-stato' id='tp-stato'>--</span>"
"  <div class='tp-btns'>"
"    <span class='tp-relay off' id='tp-relay'>relay off</span>"
"    <button class='btn-mode' id='btn-mode' onclick='toggleMode()'>Manuale</button>"
"    <button class='btn-relay-on' id='btn-relay-on' style='display:none' onclick='setRelay(true)'>&#x1F525; Accendi</button>"
"    <button class='btn-relay-off' id='btn-relay-off' style='display:none' onclick='setRelay(false)'>&#x2744; Spegni</button>"
"  </div>"
"</div>"
"<div id='iaq-panel'>"
"  <div class='iaq-header'>"
"    <span class='iaq-title'>&#x1F32C;&#xFE0F; Qualit&agrave; Aria (IAQ)</span>"
"    <span class='iaq-badge' id='iaq-badge' style='color:#484f58'>--</span>"
"  </div>"
"  <div class='iaq-value' id='iaq-value' style='color:#484f58'>---</div>"
"  <div class='iaq-level' id='iaq-level'>Calibrazione in corso...</div>"
"  <div class='iaq-bar-wrap'><div class='iaq-bar' id='iaq-bar' style='width:0%;background:#484f58'></div></div>"
"  <div class='iaq-labels'><span>Ottima</span><span>Buona</span><span>Discreta</span><span>Scarsa</span><span>Pessima</span></div>"
"  <div class='iaq-detail'>"
"    <div class='d-item'><span class='d-val' id='iaq-gas-raw'>---</span><span class='d-lbl'>Gas (&Omega;)</span></div>"
"    <div class='d-item'><span class='d-val' id='iaq-baseline'>---</span><span class='d-lbl'>Baseline (&Omega;)</span></div>"
"    <div class='d-item'><span class='d-val' id='iaq-calibrated'>--</span><span class='d-lbl'>Stato</span></div>"
"  </div>"
"  <div id='iaq-warmup'></div>"
"</div>"
"<div id='wifi-panel'>"
"  <div class='wifi-header'>"
"    <span class='wifi-title'>&#x1F4F6; Segnale WiFi</span>"
"    <span class='wifi-badge' id='wifi-badge' style='color:#58a6ff'>--</span>"
"  </div>"
"  <div class='wifi-rssi' id='wifi-rssi'>---</div>"
"  <div class='wifi-unit'>dBm</div>"
"  <div class='wifi-bar-wrap'><div class='wifi-bar' id='wifi-bar' style='width:0%;background:#484f58'></div></div>"
"  <div class='wifi-detail'>"
"    <div class='d-item'><span class='d-val' id='wifi-ch'>--</span><span class='d-lbl'>Canale</span></div>"
"    <div class='d-item'><span class='d-val' id='wifi-bssid'>--</span><span class='d-lbl'>BSSID</span></div>"
"  </div>"
"</div>"
"<div id='comfort-panel'>"
"  <div class='cp-title'>&#x1F9EC; Comfort Termico</div>"
"  <div class='cp-grid'>"
"    <div class='cp-item'>"
"      <span class='cp-lbl'>Temp. percepita</span>"
"      <span class='cp-val' id='cp-hi'>--.-&deg;C</span>"
"      <span class='cp-sub'>Heat Index</span>"
"    </div>"
"    <div class='cp-item'>"
"      <span class='cp-lbl'>Punto di rugiada</span>"
"      <span class='cp-val' id='cp-dp'>--.-&deg;C</span>"
"      <span class='cp-sub' id='cp-condensa'>--</span>"
"    </div>"
"    <div class='cp-item'>"
"      <span class='cp-lbl'>Indice Thom</span>"
"      <span class='cp-val' id='cp-thom'>--.-</span>"
"      <span class='cp-sub' id='cp-thom-str'>--</span>"
"    </div>"
"    <div class='cp-item'>"
"      <span class='cp-lbl'>Umidit&agrave; assoluta</span>"
"      <span class='cp-val' id='cp-ah'>-- g/m&sup3;</span>"
"      <span class='cp-sub' id='cp-comfort'>--</span>"
"    </div>"
"  </div>"
"</div>"
"<div id='zambretti-panel'>"
"  <div class='zp-header'>"
"    <span class='zp-title'>&#x1F52E; Previsione Zambretti</span>"
"    <span class='zp-letter' id='zp-letter'>?</span>"
"  </div>"
"  <div class='zp-forecast' id='zp-forecast'>In attesa dati...</div>"
"  <div class='zp-footer'>"
"    <span class='zp-rel' id='zp-rel'></span>"
"    <span class='zp-note'>previsione ~12h</span>"
"  </div>"
"</div>"
"<div class='status' id='status'>Connessione...</div>"
"<script>"
"async function fetchData(){"
"  try{"
"    const r=await fetch('/data');"
"    if(!r.ok){document.getElementById('status').textContent='Errore auth';return;}"
"    const d=await r.json();"
"    document.getElementById('clock').textContent  =d.time;"
"    if(d.uptime_s!==undefined){"
"      const u=d.uptime_s;"
"      const dd=Math.floor(u/86400);"
"      const hh=Math.floor((u%86400)/3600);"
"      const mm=Math.floor((u%3600)/60);"
"      const ss=u%60;"
"      const parts=[];"
"      if(dd>0)parts.push(dd+'g');"
"      parts.push(String(hh).padStart(2,'0')+'h');"
"      parts.push(String(mm).padStart(2,'0')+'m');"
"      parts.push(String(ss).padStart(2,'0')+'s');"
"      document.getElementById('uptime').textContent='uptime: '+parts.join(' ');"
"    }"
"    document.getElementById('v-temp').textContent =d.temperature.toFixed(1);"
"    document.getElementById('v-hum').textContent  =d.humidity.toFixed(1);"
"    if(d.comfort){"
"      const co=d.comfort;"
"      document.getElementById('v-heat-index').textContent='Percepita: '+co.heat_index.toFixed(1)+'\u00B0C';"
"      document.getElementById('v-comfort-temp').textContent=co.level_icon+' '+co.level;"
"      document.getElementById('v-dew-point').textContent='Rugiada: '+co.dew_point.toFixed(1)+'\u00B0C';"
"      document.getElementById('v-abs-hum').textContent=co.abs_humidity.toFixed(1)+' g/m\u00B3';"
"      document.getElementById('cp-hi').innerHTML=co.heat_index.toFixed(1)+'&deg;C';"
"      document.getElementById('cp-dp').innerHTML=co.dew_point.toFixed(1)+'&deg;C';"
"      document.getElementById('cp-condensa').textContent=co.condensa_icon+' '+co.condensa_str;"
"      document.getElementById('cp-thom').textContent=co.thom.toFixed(1);"
"      document.getElementById('cp-thom-str').textContent=co.thom_icon+' '+co.thom_str+(co.thom_note?' \u2014 '+co.thom_note:'');"
"      document.getElementById('cp-ah').textContent=co.abs_humidity.toFixed(1)+' g/m\u00B3';"
"      document.getElementById('cp-comfort').textContent=co.level_icon+' '+co.level;"
"      document.getElementById('cp-hi').style.color=co.color;"
"      document.getElementById('cp-thom').style.color=co.color;"
"    }"
"    document.getElementById('v-pres').textContent =d.pressure.toFixed(1);"
"    document.getElementById('v-gas').textContent  =d.gas;"
"    document.getElementById('status').textContent ='Aggiornato: '+new Date().toLocaleTimeString();"
/* pressione */
"    if(d.pressure_info){"
"      const pe=d.pressure_info;"
"      document.getElementById('p-icon').textContent      =pe.state_icon||'🌍';"
"      document.getElementById('p-state').textContent     =pe.state;"
"      document.getElementById('p-trend').textContent     =pe.trend+(pe.delta3h!==0?' ('+(pe.delta3h>0?'+':'')+pe.delta3h.toFixed(1)+' hPa/3h)':'');"
"      document.getElementById('p-trend-icon').textContent=pe.trend_icon||'';"
"      document.getElementById('p-qnh').textContent       =pe.altitude>0?'QNH '+pe.qnh.toFixed(1)+' hPa':'';"
"      if(pe.zambretti&&pe.zambretti.valid){"
"        const z=pe.zambretti;"
"        const relCol=z.reliability>=60?'#3fb950':z.reliability>=35?'#d29922':'#f85149';"
"        document.getElementById('p-zambretti').textContent=z.icon+' '+z.forecast;"
"        document.getElementById('zp-letter').textContent  =z.letter;"
"        document.getElementById('zp-forecast').textContent=z.icon+' '+z.forecast;"
"        document.getElementById('zp-rel').innerHTML="
"          'Affidabilit\u00E0: <span style=\"color:'+relCol+';font-weight:bold\">'+z.reliability+'%</span>';"
"      } else {"
"        document.getElementById('p-zambretti').textContent='\u23F3 Attendere dati...';"
"        document.getElementById('zp-forecast').textContent='\u23F3 In attesa del primo campione...';"
"        document.getElementById('zp-rel').textContent='';"
"      }"
"    }"
/* termostato */
"    const th=d.thermo;"
"    document.getElementById('tp-fascia').textContent=th.label;"
"    document.getElementById('tp-target').innerHTML="
"      th.target!==null?'Target: '+th.target.toFixed(1)+' \u00B0C':'Target: --';"
"    const sEl=document.getElementById('tp-stato');"
"    if(th.stato==='FREDDO'){sEl.textContent='\u2744 FREDDO';sEl.className='tp-stato freddo';}"
"    else{sEl.textContent='🔥 CALDO';sEl.className='tp-stato caldo';}"
"    const rEl=document.getElementById('tp-relay');"
"    rEl.textContent=th.heating?'relay on':'relay off';"
"    rEl.className='tp-relay '+(th.heating?'on':'off');"
"    const isManual=th.mode==='manual';"
"    const btnMode=document.getElementById('btn-mode');"
"    btnMode.textContent=isManual?'\u2699\uFE0F Automatico':'\u270F\uFE0F Manuale';"
"    btnMode.className='btn-mode'+(isManual?' manual':'');"
"    document.getElementById('btn-relay-on').style.display =isManual?'':'none';"
"    document.getElementById('btn-relay-off').style.display=isManual?'':'none';"
/* IAQ */
"    if(d.air_quality){"
"      const aq=d.air_quality;"
"      const col=aq.color||'#484f58';"
"      document.getElementById('iaq-value').textContent =aq.calibrated?aq.iaq.toFixed(0):'---';"
"      document.getElementById('iaq-value').style.color =col;"
"      document.getElementById('iaq-badge').textContent =aq.level_icon+' '+aq.level;"
"      document.getElementById('iaq-badge').style.color =col;"
"      document.getElementById('iaq-level').textContent =aq.calibrated?aq.level:'Calibrazione...';"
"      document.getElementById('iaq-bar').style.width   =(aq.iaq/500*100).toFixed(1)+'%';"
"      document.getElementById('iaq-bar').style.background=col;"
"      document.getElementById('iaq-gas-raw').textContent =aq.gas_raw>0?(aq.gas_raw/1000).toFixed(1)+'k':'--';"
"      document.getElementById('iaq-baseline').textContent=aq.baseline>0?(aq.baseline/1000).toFixed(1)+'k':'--';"
"      document.getElementById('iaq-calibrated').textContent=aq.calibrated?'\u2705 Calibrato':'\u23F3 Warm-up';"
"      document.getElementById('iaq-warmup').textContent=aq.calibrated?'':('Burn-in: '+aq.warmup_pct+'%');"
"    }"
/* WiFi */
"    if(d.wifi){"
"      const wf=d.wifi;"
"      const rssiPct=Math.min(100,Math.max(0,(wf.rssi+100)*2));"
"      const col=wf.rssi>=-65?'#3fb950':wf.rssi>=-75?'#d29922':wf.rssi>=-85?'#e3700a':'#f85149';"
"      document.getElementById('wifi-rssi').textContent=wf.rssi;"
"      document.getElementById('wifi-rssi').style.color=col;"
"      document.getElementById('wifi-badge').textContent=wf.icon+' '+wf.label;"
"      document.getElementById('wifi-badge').style.color=col;"
"      document.getElementById('wifi-bar').style.width=rssiPct+'%';"
"      document.getElementById('wifi-bar').style.background=col;"
"      document.getElementById('wifi-ch').textContent=wf.channel;"
"      document.getElementById('wifi-bssid').textContent=wf.bssid;"
"    }"
"  }catch(e){"
"    document.getElementById('status').textContent='Errore connessione';"
"  }"
"}"
"fetchData();"
"setInterval(fetchData,2000);"
"async function toggleMode(){"
"  const cur=document.getElementById('btn-mode').classList.contains('manual');"
"  await fetch('/api/thermo/mode',{method:'POST',"
"    headers:{'Content-Type':'application/json'},"
"    body:JSON.stringify({mode:cur?'auto':'manual'})});"
"  fetchData();"
"}"
"async function setRelay(on){"
"  await fetch('/api/thermo/relay',{method:'POST',"
"    headers:{'Content-Type':'application/json'},"
"    body:JSON.stringify({relay:on})});"
"  fetchData();"
"}"
"</script>"
"</body></html>";

static esp_err_t monitor_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_MONITOR, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  NVS — salvataggio credenziali con gestione errori                  */
/* ------------------------------------------------------------------ */

static bool save_wifi_credentials(const char *ssid, const char *password) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi_cfg", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open fallito: %s", esp_err_to_name(err));
        return false;
    }

    bool ok = true;
    if (nvs_set_str(nvs, "ssid", ssid) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_str(ssid) fallito");
        ok = false;
    }
    if (ok && nvs_set_str(nvs, "password", password) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_str(password) fallito");
        ok = false;
    }
    if (ok && nvs_commit(nvs) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_commit fallito");
        ok = false;
    }

    nvs_close(nvs);
    if (ok) ESP_LOGI(TAG, "Credenziali salvate: SSID='%s'", ssid);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Task di reboot — delegato fuori dall'HTTP handler                  */
/* ------------------------------------------------------------------ */

static void reboot_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

/* ------------------------------------------------------------------ */
/*  Pagine HTML configurazione WiFi                                     */
/* ------------------------------------------------------------------ */

static const char *HTML_PAGE =
    "<!DOCTYPE html><html><head>"
    "<meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 WiFi Config</title>"
    "<style>"
    "body{font-family:sans-serif;background:#1a1a2e;color:#eee;display:flex;"
    "justify-content:center;align-items:center;height:100vh;margin:0}"
    ".box{background:#16213e;padding:2rem;border-radius:12px;width:300px;"
    "box-shadow:0 4px 20px rgba(0,0,0,0.5)}"
    "h2{text-align:center;margin-bottom:1.5rem;color:#e94560}"
    "input{width:100%;padding:10px;margin:8px 0;border:none;border-radius:6px;"
    "background:#0f3460;color:#eee;box-sizing:border-box;font-size:14px}"
    "button{width:100%;padding:12px;background:#e94560;color:#fff;border:none;"
    "border-radius:6px;cursor:pointer;font-size:16px;margin-top:1rem}"
    "button:hover{background:#c73652}"
    ".msg{text-align:center;margin-top:1rem;color:#4ecca3}"
    "</style></head><body>"
    "<div class='box'>"
    "<h2>&#x1F4F6; WiFi Config</h2>"
    "<form method='POST' action='/save'>"
    "<input type='text'     name='ssid'     placeholder='Nome rete (SSID)' required><br>"
    "<input type='password' name='password' placeholder='Password WiFi'   required><br>"
    "<button type='submit'>Salva e Riavvia</button>"
    "</form>"
    "</div></body></html>";

static const char *HTML_OK =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Salvato</title>"
    "<style>body{font-family:sans-serif;background:#1a1a2e;color:#eee;"
    "display:flex;justify-content:center;align-items:center;height:100vh}"
    ".box{background:#16213e;padding:2rem;border-radius:12px;text-align:center}"
    "h2{color:#4ecca3}p{color:#aaa}</style></head><body>"
    "<div class='box'><h2>&#x2705; Salvato!</h2>"
    "<p>L'ESP32 si riavvierà e tenterà la connessione.</p></div>"
    "</body></html>";

static const char *HTML_ERR =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>Errore</title>"
    "<style>body{font-family:sans-serif;background:#1a1a2e;color:#eee;"
    "display:flex;justify-content:center;align-items:center;height:100vh}"
    ".box{background:#16213e;padding:2rem;border-radius:12px;text-align:center}"
    "h2{color:#e94560}p{color:#aaa}</style></head><body>"
    "<div class='box'><h2>&#x274C; Errore</h2>"
    "<p>Impossibile salvare le credenziali. Riprova.</p></div>"
    "</body></html>";

/* ------------------------------------------------------------------ */
/*  GET /                                                               */
/* ------------------------------------------------------------------ */

static esp_err_t get_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_PAGE, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  POST /save                                                          */
/* ------------------------------------------------------------------ */

static esp_err_t post_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    char body[256] = {0};
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    body[len] = '\0';

    char ssid[64] = {0}, password[64] = {0};
    char *p;

    p = strstr(body, "ssid=");
    if (p) {
        p += 5;
        char *end = strchr(p, '&');
        if (end) *end = '\0';
        strncpy(ssid, p, sizeof(ssid) - 1);
        if (end) *end = '&';
    }

    p = strstr(body, "password=");
    if (p) {
        p += 9;
        char *end = strchr(p, '&');
        if (end) *end = '\0';
        strncpy(password, p, sizeof(password) - 1);
        /* end non viene ripristinato — password è l'ultimo campo */
    }

    /* Decodifica completa %XX e + → spazio */
    url_decode(ssid);
    url_decode(password);

    ESP_LOGI(TAG, "Ricevuto SSID='%s'", ssid);

    if (!save_wifi_credentials(ssid, password)) {
        /* Salvataggio fallito: informa l'utente senza riavviare */
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req, HTML_ERR, -1);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_OK, -1);

    /* Reboot delegato a un task separato — l'handler ritorna subito
       e il server può completare l'invio della risposta al browser. */
    xTaskCreate(reboot_task, "reboot", 1024, NULL, 5, NULL);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /update  (pagina upload OTA)                                   */
/* ------------------------------------------------------------------ */

static const char *HTML_OTA =
"<!DOCTYPE html><html lang='it'><head>"
"<meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32 OTA Update</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:'Segoe UI',sans-serif;background:#0d1117;color:#e6edf3;"
"display:flex;justify-content:center;align-items:center;min-height:100vh}"
".box{background:#161b22;border:1px solid #30363d;border-radius:14px;"
"padding:2rem;width:100%;max-width:420px}"
"h2{color:#58a6ff;margin-bottom:1.5rem;text-align:center}"
".drop{border:2px dashed #30363d;border-radius:10px;padding:2rem;"
"text-align:center;cursor:pointer;transition:border-color .3s;margin-bottom:1rem}"
".drop:hover,.drop.over{border-color:#58a6ff}"
".drop input{display:none}"
".drop p{color:#8b949e;font-size:0.9rem;margin-top:0.5rem}"
"#filename{color:#58a6ff;font-size:0.85rem;margin-top:0.5rem}"
"button{width:100%;padding:12px;background:#238636;color:#fff;border:none;"
"border-radius:6px;cursor:pointer;font-size:1rem;margin-top:0.5rem}"
"button:disabled{background:#2d333b;color:#484f58;cursor:not-allowed}"
"button:hover:not(:disabled){background:#2ea043}"
"#progress-wrap{background:#21262d;border-radius:6px;height:8px;margin-top:1rem;display:none}"
"#progress-bar{height:8px;background:#58a6ff;border-radius:6px;width:0;transition:width .3s}"
"#status{text-align:center;margin-top:1rem;font-size:0.85rem;color:#8b949e}"
"</style></head><body>"
"<div class='box'>"
"<h2>&#x1F504; OTA Firmware Update</h2>"
"<div class='drop' id='drop' onclick='document.getElementById(\"file\").click()'>"
"  <span style='font-size:2rem'>&#x1F4BE;</span>"
"  <p>Clicca o trascina il file <strong>.bin</strong></p>"
"  <div id='filename'>Nessun file selezionato</div>"
"  <input type='file' id='file' accept='.bin'>"
"</div>"
"<button id='btn' disabled onclick='startUpload()'>Carica Firmware</button>"
"<div id='progress-wrap'><div id='progress-bar'></div></div>"
"<div id='status'></div>"
"</div>"
"<script>"
"const drop = document.getElementById('drop');"
"const fileInput = document.getElementById('file');"
"const btn = document.getElementById('btn');"
"let selectedFile = null;"
"fileInput.addEventListener('change', () => {"
"  selectedFile = fileInput.files[0];"
"  document.getElementById('filename').textContent = selectedFile ? selectedFile.name : 'Nessun file';"
"  btn.disabled = !selectedFile;"
"});"
"drop.addEventListener('dragover', e => { e.preventDefault(); drop.classList.add('over'); });"
"drop.addEventListener('dragleave', () => drop.classList.remove('over'));"
"drop.addEventListener('drop', e => {"
"  e.preventDefault(); drop.classList.remove('over');"
"  selectedFile = e.dataTransfer.files[0];"
"  document.getElementById('filename').textContent = selectedFile.name;"
"  btn.disabled = false;"
"});"
"function startUpload() {"
"  if (!selectedFile) return;"
"  btn.disabled = true;"
"  document.getElementById('progress-wrap').style.display = 'block';"
"  const status = document.getElementById('status');"
"  const bar    = document.getElementById('progress-bar');"
"  status.textContent = 'Upload in corso...';"
"  const xhr = new XMLHttpRequest();"
"  xhr.open('POST', '/ota');"
"  xhr.setRequestHeader('Content-Type', 'application/octet-stream');"
"  xhr.upload.onprogress = e => {"
"    if (e.lengthComputable) {"
"      const pct = Math.round(e.loaded / e.total * 100);"
"      bar.style.width = pct + '%';"
"      status.textContent = 'Upload: ' + pct + '%';"
"    }"
"  };"
"  xhr.onload = () => {"
"    if (xhr.status === 200) {"
"      bar.style.width = '100%';"
"      bar.style.background = '#3fb950';"
"      status.textContent = '\u2705 Completato! Riavvio in corso...';"
"    } else {"
"      bar.style.background = '#f85149';"
"      status.textContent = '\u274C Errore: ' + xhr.responseText;"
"      btn.disabled = false;"
"    }"
"  };"
"  xhr.onerror = () => {"
"    status.textContent = '\u274C Errore di connessione';"
"    btn.disabled = false;"
"  };"
"  xhr.send(selectedFile);"
"}"
"</script>"
"</body></html>";

static esp_err_t ota_page_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_OTA, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  POST /ota  (riceve il .bin e flasha)                               */
/* ------------------------------------------------------------------ */

static esp_err_t ota_upload_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    esp_ota_handle_t ota_handle = 0;
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);

    if (!update_partition) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Partizione OTA non trovata");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA: scrittura su partizione '%s'", update_partition->label);

    esp_err_t err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin fallito");
        return ESP_FAIL;
    }

    char buf[1024];
    int received  = 0;
    int remaining = req->content_len;

    while (remaining > 0) {
        int len = httpd_req_recv(req, buf, MIN(remaining, (int)sizeof(buf)));
        if (len < 0) {
            if (len == HTTPD_SOCK_ERR_TIMEOUT) continue;
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Errore ricezione");
            return ESP_FAIL;
        }
        err = esp_ota_write(ota_handle, buf, len);
        if (err != ESP_OK) {
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Errore scrittura flash");
            return ESP_FAIL;
        }
        remaining -= len;
        received  += len;
        ESP_LOGI(TAG, "OTA: ricevuto %d / %d bytes", received, req->content_len);
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA end fallito");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Set boot partition fallito");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA completato! Riavvio...");
    httpd_resp_sendstr(req, "OK");

    /* Anche qui deleghiamo il reboot a un task separato. */
    xTaskCreate(reboot_task, "reboot_ota", 1024, NULL, 5, NULL);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /settings  (pagina impostazioni generali: altitudine, ecc.)   */
/* ------------------------------------------------------------------ */

static const char *HTML_CONFIG =
"<!DOCTYPE html><html lang='it'><head>"
"<meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Impostazioni</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:'Segoe UI',sans-serif;background:#0d1117;color:#e6edf3;"
"min-height:100vh;display:flex;flex-direction:column;align-items:center;padding:2rem}"
"h1{font-size:1.4rem;color:#58a6ff;margin-bottom:0.3rem;letter-spacing:2px;text-transform:uppercase}"
"nav{display:flex;gap:0.6rem;margin-bottom:1.5rem;flex-wrap:wrap;justify-content:center}"
"nav a{display:flex;align-items:center;gap:0.4rem;padding:0.4rem 0.9rem;"
"background:#161b22;border:1px solid #30363d;border-radius:8px;"
"color:#8b949e;text-decoration:none;font-size:0.8rem;transition:all .2s}"
"nav a:hover{border-color:#58a6ff;color:#58a6ff}"
"nav a.active{border-color:#58a6ff;color:#58a6ff;background:#1a2233}"
".box{width:100%;max-width:480px;background:#161b22;border:1px solid #30363d;"
"border-radius:14px;padding:1.6rem;margin-bottom:1rem}"
"h2{font-size:1rem;color:#e6edf3;margin-bottom:1.2rem;font-weight:600}"
".field{display:flex;flex-direction:column;gap:0.4rem;margin-bottom:1.2rem}"
".field label{font-size:0.75rem;color:#8b949e;text-transform:uppercase;letter-spacing:1px}"
".field input{background:#0d1117;color:#e6edf3;border:1px solid #30363d;border-radius:8px;"
"padding:0.5rem 0.8rem;font-size:1rem;width:100%}"
".field input:focus{outline:none;border-color:#58a6ff}"
".field .hint{font-size:0.72rem;color:#484f58}"
".btn-save{width:100%;padding:0.7rem;background:#1a3a5c;color:#58a6ff;"
"border:1px solid #58a6ff;border-radius:8px;cursor:pointer;font-size:0.95rem;font-weight:bold}"
".btn-save:hover{background:#58a6ff;color:#0d1117}"
"#msg{text-align:center;margin-top:0.8rem;font-size:0.85rem;min-height:1.2rem}"
"#msg.ok{color:#3fb950}#msg.err{color:#f85149}"
".pres-preview{margin-top:1rem;padding:0.8rem;background:#0d1117;border-radius:8px;"
"font-size:0.85rem;color:#8b949e;line-height:1.6}"
"</style></head><body>"
"<h1>&#x2699;&#xFE0F; Impostazioni</h1>"
"<nav>"
"  <a href='/monitor'>&#x1F4CA; Monitor</a>"
"  <a href='/schedule'>&#x1F552; Fasce</a>"
"  <a href='/config' class='active'>&#x2699;&#xFE0F; Impostazioni</a>"
"  <a href='/update'>&#x1F504; OTA</a>"
"</nav>"
"<div class='box'>"
"  <h2>&#x1F30D; Correzione pressione (QNH)</h2>"
"  <div class='field'>"
"    <label>Altitudine stazione (metri slm)</label>"
"    <input type='number' id='alt' min='0' max='5000' step='1' value='0'>"
"    <span class='hint'>Inserisci l'altitudine del luogo dove si trova il sensore.<br>"
"    La pressione verrà corretta al livello del mare (QNH).</span>"
"  </div>"
"  <div class='pres-preview' id='preview'>"
"    Caricamento dati pressione attuale..."
"  </div>"
"  <br>"
"  <button class='btn-save' onclick='save()'>&#x1F4BE; Salva</button>"
"  <div id='msg'></div>"
"</div>"
"<script>"
"async function load(){"
"  try{"
"    const r=await fetch('/data');"
"    const d=await r.json();"
"    const pe=d.pressure_info;"
"    document.getElementById('alt').value=pe?pe.altitude:0;"
"    if(pe) document.getElementById('preview').innerHTML="
"      '<b>Pressione grezza:</b> '+d.pressure.toFixed(1)+' hPa<br>'"
"      +'<b>QNH (corretta):</b> '+pe.qnh.toFixed(1)+' hPa<br>'"
"      +'<b>Stato:</b> '+pe.state_emoji+' '+pe.state+'<br>'"
"      +'<b>Trend 3h:</b> '+pe.trend_emoji+' '+pe.trend+(pe.delta3h!==0?' ('+( pe.delta3h>0?'+':'')+pe.delta3h.toFixed(1)+' hPa/3h)':'')+'<br>'"
"      +'<b>Altitudine:</b> '+pe.altitude+' m s.l.m.';"
"  }catch(e){document.getElementById('preview').textContent='Errore caricamento dati';}"
"}"
"async function save(){"
"  const alt=parseInt(document.getElementById('alt').value);"
"  if(isNaN(alt)||alt<0||alt>5000){showMsg('Altitudine non valida (0-5000m)','err');return;}"
"  try{"
"    const r=await fetch('/api/config',{method:'POST',"
"      headers:{'Content-Type':'application/json'},"
"      body:JSON.stringify({altitude:alt})});"
"    if(r.ok){showMsg('Salvato! Il trend si azzera con la nuova altitudine.','ok');load();}"
"    else showMsg('Errore salvataggio','err');"
"  }catch(e){showMsg('Errore connessione alt','err');}"
"}"
"function showMsg(t,c){const m=document.getElementById('msg');m.textContent=t;m.className=c;"
"  setTimeout(()=>{m.textContent='';m.className=''},4000);}"
"load();"
"</script></body></html>";

static esp_err_t config_page_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_CONFIG, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  POST /api/settings  (salva altitudine)                            */
/* ------------------------------------------------------------------ */

static esp_err_t api_config_post_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    char body[64] = {0};
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[len] = '\0';

    /* Parsing minimale: cerca "altitude": N */
    int alt = -1;
    char *p = strstr(body, "\"altitude\"");
    if (p) {
        p = strchr(p, ':');
        if (p) sscanf(p + 1, "%d", &alt);
    }

    if (alt < 0 || alt > 5000) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Altitudine non valida");
        return ESP_FAIL;
    }

    if (!pressure_set_altitude(alt)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Errore salvataggio NVS");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /schedule  (pagina gestione fasce orarie)                      */
/* ------------------------------------------------------------------ */

static const char *HTML_SCHEDULE_HEAD =
"<!DOCTYPE html><html lang='it'><head>"
"<meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Fasce Orarie</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:'Segoe UI',sans-serif;background:#0d1117;color:#e6edf3;"
"min-height:100vh;display:flex;flex-direction:column;align-items:center;padding:2rem}"
"h1{font-size:1.4rem;color:#58a6ff;margin-bottom:0.3rem;letter-spacing:2px;text-transform:uppercase}"
"nav{display:flex;gap:0.6rem;margin-bottom:1.5rem;flex-wrap:wrap;justify-content:center}"
"nav a{display:flex;align-items:center;gap:0.4rem;padding:0.4rem 0.9rem;"
"background:#161b22;border:1px solid #30363d;border-radius:8px;"
"color:#8b949e;text-decoration:none;font-size:0.8rem;transition:all .2s}"
"nav a:hover{border-color:#58a6ff;color:#58a6ff}"
"nav a.active{border-color:#58a6ff;color:#58a6ff;background:#1a2233}"
".box{width:100%;max-width:560px;background:#161b22;border:1px solid #30363d;"
"border-radius:14px;padding:1.4rem;margin-bottom:1rem}"
"table{width:100%;border-collapse:collapse;font-size:0.9rem}"
"th{color:#8b949e;font-weight:normal;text-transform:uppercase;font-size:0.7rem;"
"letter-spacing:1px;padding:0.4rem 0.5rem;border-bottom:1px solid #30363d;text-align:left}"
"td{padding:0.5rem;border-bottom:1px solid #21262d;vertical-align:middle}"
"tr:last-child td{border-bottom:none}"
"input[type=text],input[type=number],input[type=time]{"
"background:#0d1117;color:#e6edf3;border:1px solid #30363d;border-radius:6px;"
"padding:0.3rem 0.5rem;font-size:0.9rem;width:100%}"
"input:focus{outline:none;border-color:#58a6ff}"
".btn{padding:0.35rem 0.8rem;border:none;border-radius:6px;cursor:pointer;"
"font-size:0.85rem;font-weight:bold}"
".btn-add{background:#238636;color:#fff;margin-top:0.8rem}"
".btn-add:hover{background:#2ea043}"
".btn-del{background:#3a1a1a;color:#f85149;border:1px solid #f85149}"
".btn-del:hover{background:#f85149;color:#fff}"
".btn-save{background:#1a3a5c;color:#58a6ff;border:1px solid #58a6ff;width:100%;margin-top:1rem;padding:0.6rem}"
".btn-save:hover{background:#58a6ff;color:#0d1117}"
"#msg{text-align:center;margin-top:0.8rem;font-size:0.85rem;min-height:1.2rem}"
"#msg.ok{color:#3fb950}#msg.err{color:#f85149}"
"</style></head><body>"
"<h1>&#x1F552; Fasce Orarie</h1>"
"<nav>"
"  <a href='/monitor'>&#x1F4CA; Monitor</a>"
"  <a href='/schedule' class='active'>&#x1F552; Fasce</a>"
"  <a href='/'>&#x2699;&#xFE0F; WiFi</a>"
"  <a href='/update'>&#x1F504; OTA</a>"
"</nav>"
"<div class='box'>"
"<table id='tbl'>"
"<thead><tr><th>Ora inizio</th><th>Nome fascia</th><th>Target (&deg;C)</th><th></th></tr></thead>"
"<tbody id='tbody'></tbody>"
"</table>"
"<button class='btn btn-add' onclick='addRow()'>+ Aggiungi fascia</button>"
"<button class='btn btn-save' onclick='saveAll()'>&#x1F4BE; Salva</button>"
"<div id='msg'></div>"
"</div>"
"<script>"
"let slots=[];"
"async function loadSlots(){"
"  try{"
"    const r=await fetch('/api/schedule');"
"    slots=await r.json();"
"    renderTable();"
"  }catch(e){showMsg('Errore caricamento','err');}"
"}"
"function renderTable(){"
"  const tb=document.getElementById('tbody');"
"  tb.innerHTML='';"
"  slots.forEach((s,i)=>{"
"    const tr=document.createElement('tr');"
"    tr.innerHTML="
"      `<td><input type='time' value='${pad(s.hour)}:${pad(s.minute)}' onchange='slots[${i}].time=this.value'></td>`"
"      +`<td><input type='text' value='${s.label}' maxlength='23' onchange='slots[${i}].label=this.value'></td>`"
"      +`<td><input type='number' value='${(s.target_temp/10).toFixed(1)}' step='0.5' min='5' max='35' style='width:80px' onchange='slots[${i}].target_temp=Math.round(this.value*10)'></td>`"
"      +`<td><button class='btn btn-del' onclick='delRow(${i})'>&#x1F5D1;</button></td>`;"
"    tb.appendChild(tr);"
"  });"
"}"
"function pad(n){return String(n).padStart(2,'0');}"
"function addRow(){"
"  slots.push({hour:8,minute:0,target_temp:200,label:'Nuova fascia'});"
"  renderTable();"
"}"
"function delRow(i){slots.splice(i,1);renderTable();}"
"async function saveAll(){"
"  const tb=document.getElementById('tbody');"
"  const rows=tb.querySelectorAll('tr');"
"  const out=[];"
"  rows.forEach((tr,i)=>{"
"    const inputs=tr.querySelectorAll('input');"
"    const [hh,mm]=inputs[0].value.split(':').map(Number);"
"    out.push({hour:hh,minute:mm,label:inputs[1].value,"
"              target_temp:Math.round(parseFloat(inputs[2].value)*10)});"
"  });"
"  try{"
"    const r=await fetch('/api/schedule',{method:'POST',"
"      headers:{'Content-Type':'application/json'},"
"      body:JSON.stringify(out)});"
"    if(r.ok)showMsg('Salvato!','ok');"
"    else showMsg('Errore salvataggio','err');"
"  }catch(e){showMsg('Errore connessione sched','err');}"
"}"
"function showMsg(t,c){const m=document.getElementById('msg');m.textContent=t;m.className=c;"
"  setTimeout(()=>{m.textContent='';m.className=''},3000);}"
"loadSlots();"
"</script></body></html>";

static esp_err_t schedule_page_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_SCHEDULE_HEAD, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /api/schedule  (JSON array fasce)                              */
/* ------------------------------------------------------------------ */

static esp_err_t api_schedule_get_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    thermo_slot_t slots[THERMOSTAT_MAX_SLOTS];
    int count = thermostat_get_slots(slots, THERMOSTAT_MAX_SLOTS);

    /* Buffer: ogni slot occupa circa 80 char JSON, più parentesi */
    char *buf = malloc(128 + count * 90);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }

    int pos = 0;
    pos += sprintf(buf + pos, "[");
    for (int i = 0; i < count; i++) {
        pos += sprintf(buf + pos,
            "%s{\"hour\":%d,\"minute\":%d,\"target_temp\":%d,\"label\":\"%s\"}",
            i ? "," : "",
            slots[i].hour, slots[i].minute,
            slots[i].target_temp, slots[i].label);
    }
    pos += sprintf(buf + pos, "]");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, buf, pos);
    free(buf);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  POST /api/schedule  (salva nuova tabella fasce)                    */
/* ------------------------------------------------------------------ */

static esp_err_t api_schedule_post_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    /* Leggi body JSON (max ~2KB per THERMOSTAT_MAX_SLOTS fasce) */
    int total = req->content_len;
    if (total <= 0 || total > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body non valido");
        return ESP_FAIL;
    }

    char *body = malloc(total + 1);
    if (!body) { httpd_resp_send_500(req); return ESP_FAIL; }

    int received = 0, remaining = total;
    while (remaining > 0) {
        int len = httpd_req_recv(req, body + received, remaining);
        if (len < 0) {
            if (len == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(body);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Errore ricezione");
            return ESP_FAIL;
        }
        received  += len;
        remaining -= len;
    }
    body[received] = '\0';

    /* Parsing JSON minimale senza libreria esterna.
       Formato atteso: [{hour,minute,target_temp,label}, ...]
       Cerca ogni oggetto { } e ne estrae i campi con sscanf. */
    thermo_slot_t slots[THERMOSTAT_MAX_SLOTS];
    int count = 0;
    char *p = body;

    while (count < THERMOSTAT_MAX_SLOTS && (p = strchr(p, '{')) != NULL) {
        int h = 0, m = 0, tt = 0;
        char lbl[24] = {0};

        /* Estrai i 4 campi — ordine fisso come li invia il JS */
        char *hour_p   = strstr(p, "\"hour\":");
        char *min_p    = strstr(p, "\"minute\":");
        char *tt_p     = strstr(p, "\"target_temp\":");
        char *lbl_p    = strstr(p, "\"label\":\"");
        char *end_p    = strchr(p, '}');

        if (!hour_p || !min_p || !tt_p || !lbl_p || !end_p ||
            hour_p > end_p || min_p > end_p || tt_p > end_p || lbl_p > end_p) {
            p++;
            continue;
        }

        sscanf(hour_p,  "\"hour\":%d",        &h);
        sscanf(min_p,   "\"minute\":%d",       &m);
        sscanf(tt_p,    "\"target_temp\":%d",  &tt);

        /* Estrai stringa label tra virgolette */
        char *ls = lbl_p + 9;            /* salta "label":" */
        char *le = strchr(ls, '"');
        if (le && le < end_p) {
            int llen = (int)(le - ls);
            if (llen > 23) llen = 23;
            strncpy(lbl, ls, llen);
            lbl[llen] = '\0';
        }

        /* Validazione base */
        if (h < 0 || h > 23) h = 0;
        if (m < 0 || m > 59) m = 0;
        if (tt < 50 || tt > 350) tt = 200;  /* 5.0 – 35.0 °C */

        slots[count].hour        = (uint8_t)h;
        slots[count].minute      = (uint8_t)m;
        slots[count].target_temp = (int16_t)tt;
        strncpy(slots[count].label, lbl, sizeof(slots[count].label) - 1);
        slots[count].label[sizeof(slots[count].label) - 1] = '\0';
        count++;
        p = end_p + 1;
    }

    free(body);

    if (!thermostat_set_slots(slots, count)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Errore salvataggio NVS");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  GET /air  (JSON qualità aria dedicato)                             */
/* ------------------------------------------------------------------ */

static esp_err_t air_handler(httpd_req_t *req) {
    air_quality_t aq = air_quality_get();

    char json[256];
    snprintf(json, sizeof(json),
        "{"
        "\"iaq\":%.1f,"
        "\"level\":\"%s\","
        "\"level_icon\":\"%s\","
        "\"color\":\"%s\","
        "\"gas_raw\":%.0f,"
        "\"baseline\":%.0f,"
        "\"calibrated\":%s,"
        "\"warmup_pct\":%d"
        "}",
        aq.iaq,
        aq.level_str  ? aq.level_str  : "--",
        aq.level_icon ? aq.level_icon : "",
        aq.color_hex  ? aq.color_hex  : "#484f58",
        aq.gas_raw,
        aq.gas_baseline,
        aq.calibrated ? "true" : "false",
        aq.warmup_pct);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, json, -1);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  POST /api/thermo/mode   {"mode":"auto"|"manual"}                   */
/*  POST /api/thermo/relay  {"relay":true|false}                       */
/* ------------------------------------------------------------------ */

static esp_err_t api_thermo_mode_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    char body[32] = {0};
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[len] = '\0';

    if (strstr(body, "\"manual\"")) {
        thermostat_set_mode(THERMO_MODE_MANUAL);
    } else if (strstr(body, "\"auto\"")) {
        thermostat_set_mode(THERMO_MODE_AUTO);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "mode non valido");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t api_thermo_relay_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    if (thermostat_get_mode() != THERMO_MODE_MANUAL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "non in modalita manuale");
        return ESP_FAIL;
    }

    char body[24] = {0};
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) { httpd_resp_send_500(req); return ESP_FAIL; }
    body[len] = '\0';

    if (strstr(body, "\"relay\":true") || strstr(body, "\"relay\": true")) {
        thermostat_set_manual_relay(true);
    } else if (strstr(body, "\"relay\":false") || strstr(body, "\"relay\": false")) {
        thermostat_set_manual_relay(false);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "relay non valido");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  http_server_start / stop                                            */
/* ------------------------------------------------------------------ */

void http_server_start(void) {
    /* Crea il mutex la prima volta — idempotente se chiamato due volte. */
    if (!s_data_mutex) {
        s_data_mutex = xSemaphoreCreateMutex();
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable  = true;
    config.max_uri_handlers  = 15;
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    config.stack_size        = 8192;   /* default 4096 — aumentato per HTML grande */

    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Errore avvio server");
        return;
    }

    httpd_uri_t uris[] = {
        { .uri="/",              .method=HTTP_GET,  .handler=get_handler              },
        { .uri="/save",          .method=HTTP_POST, .handler=post_handler             },
        { .uri="/monitor",       .method=HTTP_GET,  .handler=monitor_handler          },
        { .uri="/data",          .method=HTTP_GET,  .handler=data_handler             },
        { .uri="/favicon.ico",   .method=HTTP_GET,  .handler=favicon_handler          },
        { .uri="/update",        .method=HTTP_GET,  .handler=ota_page_handler         },
        { .uri="/ota",           .method=HTTP_POST, .handler=ota_upload_handler       },
        { .uri="/schedule",      .method=HTTP_GET,  .handler=schedule_page_handler    },
        { .uri="/api/schedule",  .method=HTTP_GET,  .handler=api_schedule_get_handler },
        { .uri="/api/schedule",  .method=HTTP_POST, .handler=api_schedule_post_handler},
        { .uri="/config",        .method=HTTP_GET,  .handler=config_page_handler      },
        { .uri="/api/config",        .method=HTTP_POST, .handler=api_config_post_handler  },
        { .uri="/air",               .method=HTTP_GET,  .handler=air_handler              },
        { .uri="/api/thermo/mode",   .method=HTTP_POST, .handler=api_thermo_mode_handler  },
        { .uri="/api/thermo/relay",  .method=HTTP_POST, .handler=api_thermo_relay_handler },
    };
    for (int i = 0; i < 15; i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }

    ESP_LOGI(TAG, "Server HTTP avviato — /monitor  /data  /air  /schedule  /config  /update");
}

void http_server_stop(void) {
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
}
