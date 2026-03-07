#pragma once
#include <stdint.h>
#include <stdbool.h>

/* Numero massimo di fasce orarie configurabili */
#define THERMOSTAT_MAX_SLOTS 12

/* Una fascia oraria: ora inizio (0-23), minuto inizio (0-59),
   temperatura desiderata in decimi di grado (es. 205 = 20.5°C)
   per evitare problemi di precisione float in NVS. */
typedef struct {
    uint8_t  hour;        /* 0-23 */
    uint8_t  minute;      /* 0-59 */
    int16_t  target_temp; /* °C * 10, es. 205 = 20.5°C */
    char     label[24];   /* nome fascia, es. "Notte" */
} thermo_slot_t;

/* Inizializza GPIO relay e carica le fasce da NVS.
   Chiamare una sola volta all'avvio, dopo nvs_flash_init(). */
void thermostat_init(void);

/* Ritorna il numero di fasce attualmente configurate. */
int  thermostat_get_slot_count(void);

/* Copia tutte le fasce nel buffer out (max THERMOSTAT_MAX_SLOTS elem.).
   Ritorna il numero di fasce copiate. */
int  thermostat_get_slots(thermo_slot_t *out, int max);

/* Sostituisce l'intera tabella con count fasce e la salva in NVS.
   Ritorna true se ok. */
bool thermostat_set_slots(const thermo_slot_t *slots, int count);

/* Dato l'orario attuale (hour, minute), ritorna l'indice della fascia
   attiva (-1 se nessuna fascia è configurata). */
int  thermostat_active_slot(uint8_t hour, uint8_t minute);

/* Aggiorna il relay in base alla temperatura misurata e all'orario.
   Da chiamare ogni volta che arriva una nuova lettura del sensore.
   Ritorna true se il riscaldamento è attivo (relay ON). */
bool thermostat_update(float measured_temp, uint8_t hour, uint8_t minute);

/* Ritorna la temperatura desiderata per la fascia attiva
   (NAN se nessuna fascia attiva). */
float thermostat_get_target(uint8_t hour, uint8_t minute);

/* Ritorna il nome della fascia attiva ("--" se nessuna). */
const char *thermostat_get_label(uint8_t hour, uint8_t minute);
