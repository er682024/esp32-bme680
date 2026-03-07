#include "thermostat.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <string.h>
#include <math.h>

#define TAG          "THERMO"
#define NVS_NS       "thermo_cfg"       /* namespace NVS */
#define NVS_KEY_CNT  "slot_count"
#define NVS_KEY_DATA "slots"

/* GPIO relay: HIGH = relay ON = riscaldamento acceso */
#define RELAY_GPIO   GPIO_NUM_26
#define RELAY_ON     1
#define RELAY_OFF    0

/* Isteresi: il relay si spegne solo quando la temperatura supera
   il target di HYST gradi, per evitare commutazioni rapide. */
#define HYST_DEG     0.5f

static thermo_slot_t s_slots[THERMOSTAT_MAX_SLOTS];
static int           s_count = 0;
static bool          s_relay_state = false;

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
    nvs_close(nvs);
    ESP_LOGI(TAG, "Caricate %d fasce orarie da NVS", s_count);
    return true;
}

static bool nvs_save(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) return false;

    bool ok = true;
    if (nvs_set_u8(nvs, NVS_KEY_CNT, (uint8_t)s_count) != ESP_OK)   ok = false;
    if (ok && nvs_set_blob(nvs, NVS_KEY_DATA, s_slots,
                           sizeof(thermo_slot_t) * s_count) != ESP_OK) ok = false;
    if (ok && nvs_commit(nvs) != ESP_OK) ok = false;

    nvs_close(nvs);
    if (ok) ESP_LOGI(TAG, "Fasce orarie salvate in NVS (%d)", s_count);
    else    ESP_LOGE(TAG, "Errore salvataggio fasce in NVS");
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Confronto fasce per qsort (ordine cronologico)                     */
/* ------------------------------------------------------------------ */

static int slot_cmp(const void *a, const void *b) {
    const thermo_slot_t *sa = (const thermo_slot_t *)a;
    const thermo_slot_t *sb = (const thermo_slot_t *)b;
    int ta = sa->hour * 60 + sa->minute;
    int tb = sb->hour * 60 + sb->minute;
    return ta - tb;
}

/* ------------------------------------------------------------------ */
/*  GPIO relay                                                          */
/* ------------------------------------------------------------------ */

static void relay_set(bool on) {
    if (s_relay_state == on) return;   /* evita log ridondanti */
    s_relay_state = on;
    gpio_set_level(RELAY_GPIO, on ? RELAY_ON : RELAY_OFF);
    ESP_LOGI(TAG, "Relay %s", on ? "ON (riscaldamento acceso)" : "OFF");
}

/* ------------------------------------------------------------------ */
/*  API pubblica                                                        */
/* ------------------------------------------------------------------ */

void thermostat_init(void) {
    /* Configura GPIO */
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << RELAY_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(RELAY_GPIO, RELAY_OFF);

    /* Carica fasce da NVS; se non esistono parte con tabella vuota */
    if (!nvs_load()) {
        ESP_LOGW(TAG, "Nessuna fascia oraria in NVS — tabella vuota");
        s_count = 0;
    }
}

int thermostat_get_slot_count(void) {
    return s_count;
}

int thermostat_get_slots(thermo_slot_t *out, int max) {
    int n = s_count < max ? s_count : max;
    memcpy(out, s_slots, sizeof(thermo_slot_t) * n);
    return n;
}

bool thermostat_set_slots(const thermo_slot_t *slots, int count) {
    if (count < 0 || count > THERMOSTAT_MAX_SLOTS) return false;
    memcpy(s_slots, slots, sizeof(thermo_slot_t) * count);
    s_count = count;
    /* Ordina per ora di inizio così active_slot() funziona correttamente */
    qsort(s_slots, s_count, sizeof(thermo_slot_t), slot_cmp);
    return nvs_save();
}

int thermostat_active_slot(uint8_t hour, uint8_t minute) {
    if (s_count == 0) return -1;

    int now_min = hour * 60 + minute;
    int best    = -1;

    /* La fascia attiva è l'ultima il cui orario di inizio è ≤ adesso.
       Poiché la tabella è ordinata, basta scorrere e tenere l'ultimo
       che soddisfa la condizione.
       Se nessuna fascia del giorno corrente è ancora iniziata,
       si usa l'ultima fascia (quella della notte precedente). */
    for (int i = 0; i < s_count; i++) {
        int slot_min = s_slots[i].hour * 60 + s_slots[i].minute;
        if (slot_min <= now_min) best = i;
    }

    /* Nessuna fascia iniziata oggi → usa l'ultima (notte) */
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
    float target = thermostat_get_target(hour, minute);

    if (isnan(target)) {
        /* Nessuna fascia configurata: relay off */
        relay_set(false);
        return false;
    }

    /* Logica con isteresi:
       - Accende  se temp < target
       - Spegne   se temp > target + HYST_DEG
       - Mantiene stato corrente nella banda [target, target+HYST] */
    if (measured_temp < target) {
        relay_set(true);
    } else if (measured_temp > target + HYST_DEG) {
        relay_set(false);
    }
    /* else: mantieni stato corrente */

    return s_relay_state;
}
