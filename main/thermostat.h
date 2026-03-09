#pragma once
#include <stdint.h>
#include <stdbool.h>

/* Numero massimo di fasce orarie configurabili */
#define THERMOSTAT_MAX_SLOTS 12

/* Modalità di funzionamento del termostato */
typedef enum {
    THERMO_MODE_AUTO   = 0,   /* gestione automatica con fasce orarie */
    THERMO_MODE_MANUAL = 1,   /* relay comandato manualmente via web   */
} thermo_mode_t;

/* Una fascia oraria */
typedef struct {
    uint8_t  hour;
    uint8_t  minute;
    int16_t  target_temp;
    char     label[24];
} thermo_slot_t;

void          thermostat_init(void);
int           thermostat_get_slot_count(void);
int           thermostat_get_slots(thermo_slot_t *out, int max);
bool          thermostat_set_slots(const thermo_slot_t *slots, int count);
int           thermostat_active_slot(uint8_t hour, uint8_t minute);
bool          thermostat_update(float measured_temp, uint8_t hour, uint8_t minute);
float         thermostat_get_target(uint8_t hour, uint8_t minute);
const char   *thermostat_get_label(uint8_t hour, uint8_t minute);

/* Modalità manuale / automatica */
thermo_mode_t thermostat_get_mode(void);
void          thermostat_set_mode(thermo_mode_t mode);
void          thermostat_set_manual_relay(bool on);
bool          thermostat_get_relay_state(void);
