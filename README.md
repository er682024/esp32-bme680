# ESP32 BME680 Smart Sensor Station

Firmware per ESP32 con sensore BME680 che espone una dashboard web, API REST e integrazione con Home Assistant. Misura temperatura, umidità, pressione e qualità dell'aria con elaborazione locale di indici di comfort, previsione barometrica Zambretti e controllo termostato con fasce orarie.

---

## Funzionalità

### Sensore
- Temperatura, umidità relativa, pressione, resistenza gas (BME680 via I²C)
- Lettura ogni 2 secondi, sincronizzazione NTP (fuso CET/CEST)

### Qualità dell'aria
- Indice IAQ 0–500 con burn-in adattivo (~5 min)
- Baseline EMA aggiornata automaticamente
- Livelli: Ottima / Buona / Discreta / Scarsa / Cattiva / Pessima

### Comfort termico
- **Heat Index** (temperatura percepita) — formula Steadman / NOAA Rothfusz
- **Punto di rugiada** — formula Magnus-Tetens
- **Umidità assoluta** (g/m³)
- **Indice di Thom** con nota contestuale stagionale
- **Rischio condensa** basato su differenza T − dew point

### Pressione e meteo
- Correzione QNH per altitudine configurabile
- Trend su finestra mobile 3 ore (ring buffer 18 campioni × 10 min)
- Classificazione stato meteo combinando pressione + trend
- **Previsione Zambretti** (algoritmo Negretti & Zambra 1906) con affidabilità scalata sul numero di campioni disponibili (~75% a buffer pieno)

### Termostato
- Relay su GPIO26 con logica a isteresi (±0.5 °C)
- Fasce orarie configurabili (max 12), persistite in NVS
- Modalità **Auto** / **Manuale** con comando relay via web
- Watchdog: reboot dopo 5 minuti offline

### Connettività
- WiFi STA con retry loop; AP fallback (`ESP32-BME680` / `12345678`)
- Credenziali WiFi salvate in NVS, configurabili via captive portal
- Monitoraggio RSSI, canale, BSSID

### Interfaccia web
- Dashboard dark theme con aggiornamento ogni 2 secondi
- Pannelli: sensore, termostato, pressione, IAQ, comfort, Zambretti, WiFi
- Pagine configurazione fasce orarie, altitudine QNH, OTA firmware

### API
| Endpoint | Metodo | Descrizione |
|---|---|---|
| `/data` | GET | JSON completo di tutti i sensori |
| `/monitor` | GET | Dashboard HTML |
| `/schedule` | GET/POST | Fasce orarie termostato |
| `/config` | GET/POST | Altitudine QNH |
| `/api/thermo/mode` | POST | `{"mode":"auto"\|"manual"}` |
| `/api/thermo/relay` | POST | `{"relay":true\|false}` |
| `/update` | GET | Upload OTA firmware |
| `/air` | GET | JSON solo qualità aria |

Autenticazione Basic Auth su tutti gli endpoint (`admin` / configurabile).

---

## Hardware

### Componenti
| Componente | Note |
|---|---|
| ESP32 (qualsiasi variante con 4 MB flash) | |
| BME680 breakout board | Indirizzo I²C 0x76 o 0x77 |
| Modulo relay 5V con optoisolatore | es. SRD-05VDC-SL-C su PCB |
| Alimentatore ≥ 1A | Picchi 300 mA durante TX WiFi |

### Schema di collegamento

```
ESP32          BME680
─────          ──────
GPIO21  ──────  SDA
GPIO22  ──────  SCL
3.3V    ──────  VCC
GND     ──────  GND

ESP32          Modulo Relay
─────          ────────────
GPIO26  ──────  IN
5V      ──────  VCC
GND     ──────  GND
```

> ⚠️ Il componente relay nudo (SRD-05VDC-SL-C senza PCB) richiede un transistor NPN driver (es. BC547) e un diodo di flyback (1N4007). Usare preferibilmente un modulo relay con optoisolatore integrato.

> ⚠️ Il codice assume logica **active-HIGH** sul relay. Per moduli active-LOW invertire `RELAY_ON`/`RELAY_OFF` in `thermostat.c`.

---

## Struttura del progetto

```
esp32_bme680/
├── components/
│   └── bme680/              # Driver Bosch BME68x (locale)
│       ├── bme68x.c / .h
│       ├── bme680_wrapper.c / .h
│       └── bme68x_defs.h
├── main/
│   ├── main.c               # Entry point, sensor_task, NTP, watchdog
│   ├── wifi.c / .h          # STA + AP fallback, NVS credentials
│   ├── http_server.c / .h   # Dashboard, API REST, OTA
│   ├── thermostat.c / .h    # Relay, fasce orarie, auto/manual
│   ├── pressure.c / .h      # QNH, trend, Zambretti
│   ├── air_quality.c / .h   # IAQ, baseline adattiva
│   └── comfort.c / .h       # Heat index, dew point, Thom, condensa
├── partition_table.csv
└── sdkconfig
```

---

## Build e flash

### Prerequisiti
- Docker
- ESP-IDF v5.3.2 (via immagine Docker `espressif/idf:v5.3.2`)

### Costruire l'immagine Docker

```bash
# Nella directory del progetto (dove si trova il Dockerfile)
docker build -t mio-idf .
```

### Build

```bash
docker compose run --rm idf bash
cd esp32_bme680
idf.py build
```

### Flash e monitor

```bash
idf.py -p /dev/ttyUSB0 flash monitor
```

### OTA (over the air)

1. Aprire `http://<IP-ESP32>/update`
2. Caricare il file `build/esp32_bme680.bin`

---

## Configurazione iniziale

1. Al primo avvio (o senza credenziali WiFi in NVS) l'ESP32 avvia un AP con SSID `ESP32-BME680`
2. Connettersi all'AP e aprire `http://192.168.4.1`
3. Inserire SSID e password della rete domestica e salvare
4. L'ESP32 si riavvia e si connette alla rete
5. Trovare l'IP assegnato dal router e aprire `http://<IP>/monitor`
6. Configurare l'altitudine per la correzione QNH in `/config`

---

## Integrazione Home Assistant

Vedere [`esp32_bme680_ha.yaml`](esp32_bme680_ha.yaml) per la configurazione REST sensor completa (27 entità).

```yaml
# configuration.yaml
rest: !include esp32_bme680_ha.yaml
```

Sostituire IP e password nel file YAML prima di importare.

---

## Integrazione Django

La cartella [`sensor_logger/`](sensor_logger/) contiene un progetto Django per il logging storico dei campioni con:
- Modello `SensorReading` che mappa tutti i campi del JSON
- Endpoint `POST /api/ingest/` per push o polling
- Management command `poll_esp32` per polling periodico
- Admin Django con fieldset organizzati

```bash
cd sensor_logger
pip install -r requirements.txt
python manage.py migrate
python manage.py createsuperuser
python manage.py runserver 0.0.0.0:8000

# Polling ogni 60 secondi
python manage.py poll_esp32 --host <IP-ESP32> --interval 60
```

---

## Sicurezza

> ⚠️ Prima di esporre il dispositivo su reti pubbliche:

- Cambiare la password admin in `http_server.c` (`#define ADMIN_PASS`)
- Cambiare la password AP in `wifi.c`
- Considerare di spostare le credenziali in NVS

---

## Licenza

MIT — vedere [LICENSE](LICENSE)
