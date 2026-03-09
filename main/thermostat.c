#include "thermostat.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <string.h>
#include <math.h>

#define TAG          "THERMO"
#define NVS_NS       "thermo_cfg"
#define NVS_KEY_CNT  "slot_count"
#define NVS_KEY_DATA "slots"
#define NVS_KEY_MODE "mode"

#define RELAY_GPIO   GPIO_NUM_26
#define RELAY_ON     1
#define RELAY_OFF    0
#define HYST_DEG     0.5f

static thermo_slot_t  s_slots[THERMOSTAT_MAX_SLOTS];
static int            s_count       = 0;
static bool           s_relay_state = false;
static thermo_mode_t  s_mode        = THERMO_MODE_AUTO;

/* ------------------------------------------------------------------ */
/*  NVS helpers                                                         */
/* ------------------------------------------------------------------ */

static bool nvs_load(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return false;

    uint8_t cnt = 0;
    nvs_get_u8(nvs, NVS_KEY_CNT, &cnt);
    if (cnt == 0 || cnt > THERMOSTAT_MAX_SLOTS) {
        nvs_close(nvs);
        return false;
    }

    size_t sz = sizeof(thermo_slot_t) * cnt;
    if (nvs_get_blob(nvs, NVS_KEY_DATA, s_slots, &sz) != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    s_count = cnt;

    /* Carica modalità — default AUTO se non salvata */
    uint8_t mode_val = 0;
    nvs_get_u8(nvs, NVS_KEY_MODE, &mode_val);
    s_mode = (mode_val == 1) ? THERMO_MODE_MANUAL : THERMO_MODE_AUTO;

    nvs_close(nvs);
    ESP_LOGI(TAG, "Caricate %d fasce, mode=%s", s_count,
             s_mode == THERMO_MODE_MANUAL ? "MANUAL" : "AUTO");
    return true;
}

static bool nvs_save(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return false;

    bool ok = true;
    if (nvs_set_u8(nvs, NVS_KEY_CNT, (uint8_t)s_count) != ESP_OK)          ok = false;
    if (ok && nvs_set_blob(nvs, NVS_KEY_DATA, s_slots,
                           sizeof(thermo_slot_t) * s_count) != ESP_OK)       ok = false;
    if (ok && nvs_commit(nvs) != ESP_OK)                                      ok = false;

    nvs_close(nvs);
    return ok;
}

static bool nvs_save_mode(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return false;
    bool ok = (nvs_set_u8(nvs, NVS_KEY_MODE, (uint8_t)s_mode) == ESP_OK &&
               nvs_commit(nvs) == ESP_OK);
    nvs_close(nvs);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  qsort comparator                                                    */
/* ------------------------------------------------------------------ */

static int slot_cmp(const void *a, const void *b) {
    const thermo_slot_t *sa = (const thermo_slot_t *)a;
    const thermo_slot_t *sb = (const thermo_slot_t *)b;
    return (sa->hour * 60 + sa->minute) - (sb->hour * 60 + sb->minute);
}

/* ------------------------------------------------------------------ */
/*  GPIO relay                                                          */
/* ------------------------------------------------------------------ */

static void relay_set(bool on) {
    if (s_relay_state == on) return;
    s_relay_state = on;
    gpio_set_level(RELAY_GPIO, on ? RELAY_ON : RELAY_OFF);
    ESP_LOGI(TAG, "Relay %s (%s)", on ? "ON" : "OFF",
             s_mode == THERMO_MODE_MANUAL ? "manuale" : "auto");
}

/* ------------------------------------------------------------------ */
/*  API pubblica                                                        */
/* ------------------------------------------------------------------ */

void thermostat_init(void) {
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << RELAY_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(RELAY_GPIO, RELAY_OFF);

    if (!nvs_load()) {
        ESP_LOGW(TAG, "Nessuna fascia in NVS — tabella vuota, modalità AUTO");
        s_count = 0;
        s_mode  = THERMO_MODE_AUTO;
    }
}

int thermostat_get_slot_count(void) { return s_count; }

int thermostat_get_slots(thermo_slot_t *out, int max) {
    int n = s_count < max ? s_count : max;
    memcpy(out, s_slots, sizeof(thermo_slot_t) * n);
    return n;
}

bool thermostat_set_slots(const thermo_slot_t *slots, int count) {
    if (count < 0 || count > THERMOSTAT_MAX_SLOTS) return false;
    memcpy(s_slots, slots, sizeof(thermo_slot_t) * count);
    s_count = count;
    qsort(s_slots, s_count, sizeof(thermo_slot_t), slot_cmp);
    return nvs_save();
}

int thermostat_active_slot(uint8_t hour, uint8_t minute) {
    if (s_count == 0) return -1;
    int now_min = hour * 60 + minute;
    int best    = -1;
    for (int i = 0; i < s_count; i++) {
        if (s_slots[i].hour * 60 + s_slots[i].minute <= now_min) best = i;
    }
    if (best < 0) best = s_count - 1;
    return best;
}

float thermostat_get_target(uint8_t hour, uint8_t minute) {
    int idx = thermostat_active_slot(hour, minute);
    if (idx < 0) return NAN;
    return s_slots[idx].target_temp / 10.0f;
}

const char *thermostat_get_label(uint8_t hour, uint8_t minute) {
    int idx = thermostat_active_slot(hour, minute);
    if (idx < 0) return "--";
    return s_slots[idx].label;
}

bool thermostat_update(float measured_temp, uint8_t hour, uint8_t minute) {
    /* In modalità manuale non tocchiamo il relay — lo gestisce l'utente */
    if (s_mode == THERMO_MODE_MANUAL) return s_relay_state;

    float target = thermostat_get_target(hour, minute);
    if (isnan(target)) {
        relay_set(false);
        return false;
    }

    if (measured_temp < target - HYST_DEG) {
        relay_set(true);
    } else if (measured_temp > target + HYST_DEG) {
        relay_set(false);
    }
    return s_relay_state;
}

/* --- Modalità manuale / automatica --- */

thermo_mode_t thermostat_get_mode(void) { return s_mode; }

void thermostat_set_mode(thermo_mode_t mode) {
    if (s_mode == mode) return;
    s_mode = mode;
    ESP_LOGI(TAG, "Modalità: %s", mode == THERMO_MODE_MANUAL ? "MANUAL" : "AUTO");
    /* Passando in AUTO spegniamo il relay — sarà thermostat_update a riaccenderlo */
    if (mode == THERMO_MODE_AUTO) relay_set(false);
    nvs_save_mode();
}

void thermostat_set_manual_relay(bool on) {
    if (s_mode != THERMO_MODE_MANUAL) {
        ESP_LOGW(TAG, "thermostat_set_manual_relay ignorato — non in modalità MANUAL");
        return;
    }
    relay_set(on);
}

bool thermostat_get_relay_state(void) { return s_relay_state; }
