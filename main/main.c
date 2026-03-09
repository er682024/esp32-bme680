#include "driver/i2c.h"
#include "bme680_wrapper.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "time.h"
#include "wifi.h"
#include "http_server.h"
#include "thermostat.h"
#include "pressure.h"
#include "air_quality.h"

extern bool wifi_connected;

#define SDA_PIN 21
#define SCL_PIN 22

static const char *TAG = "MAIN";

// Prototipi
void time_sync_init(void);
void get_time_str(char *buf, size_t len);
void i2c_scan(void);
static void sensor_task(void *arg);

void app_main(void)
{
    wifi_init();
    thermostat_init();
    pressure_init();
    air_quality_init();

    char ssid[64]     = {0};
    char password[64] = {0};

    if (wifi_load_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
        ESP_LOGI(TAG, "Credenziali trovate: SSID='%s'", ssid);
        wifi_connect(ssid, password);  // loop interno — ritorna solo se connesso
    } else {
        ESP_LOGW(TAG, "Nessuna credenziale salvata");
    }

    if (wifi_connected) {
        time_sync_init();
        http_server_start();
    } else {
        /* Nessuna credenziale o connessione impossibile:
           avvia l'AP di configurazione e resta in attesa.
           Il reboot avverrà dopo il salvataggio delle credenziali
           dall'HTTP handler. Il sensore non viene letto in questa
           modalità (non c'è dove inviare i dati). */
        wifi_start_ap();
        http_server_start();
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    /* --- Da qui in poi siamo sicuramente connessi in modalità STA --- */

    i2c_config_t conf = {
        .mode          = I2C_MODE_MASTER,
        .sda_io_num    = SDA_PIN,
        .scl_io_num    = SCL_PIN,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    i2c_param_config(I2C_NUM_0, &conf);
    i2c_driver_install(I2C_NUM_0, conf.mode, 0, 0, 0);
    // i2c_scan();

    /* Avvia la lettura del sensore in un task dedicato così app_main
       può tornare senza problemi (IDF lo supporta e lo raccomanda). */
    xTaskCreate(sensor_task, "sensor", 4096, NULL, 5, NULL);
}

/* ------------------------------------------------------------------ */
/*  Task lettura BME680                                                 */
/* ------------------------------------------------------------------ */

static void sensor_task(void *arg) {
    struct bme68x_dev  dev;
    struct bme68x_data data;
    bme680_init_sensor(&dev);

    while (1) {
        if (bme680_read_data(&dev, &data)) {
            char time_str[32];
            get_time_str(time_str, sizeof(time_str));

            float pres_hpa = (float)(data.pressure / 100.0f);

            /* Recupera il mese corrente per Zambretti e comfort */
            time_t now_t = 0;
            struct tm ti_sensor = {0};
            time(&now_t);
            localtime_r(&now_t, &ti_sensor);
            int cur_month = ti_sensor.tm_mon + 1;   /* 1-12 */

            pressure_update(pres_hpa, cur_month);
            air_quality_update((float)data.gas_resistance, (float)data.humidity);

            http_server_update_data(
                (float)data.temperature,
                (float)data.humidity,
                (float)(data.pressure / 100.0f),
                (uint32_t)data.gas_resistance,
                time_str);

            ESP_LOGI(TAG,
                "[%s] T=%.2f°C  H=%.2f%%  P=%.2f hPa  Gas=%u ohm",
                time_str,
                (float)data.temperature,
                (float)data.humidity,
                (float)(data.pressure / 100.0f),
                (unsigned)data.gas_resistance);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

/* ------------------------------------------------------------------ */
/*  Utility                                                             */
/* ------------------------------------------------------------------ */

void i2c_scan(void) {
    for (uint8_t addr = 1; addr < 127; addr++) {
        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_stop(cmd);
        esp_err_t ret = i2c_master_cmd_begin(I2C_NUM_0, cmd, pdMS_TO_TICKS(10));
        i2c_cmd_link_delete(cmd);
        if (ret == ESP_OK) {
            ESP_LOGI("I2C_SCAN", "Device trovato a 0x%02X", addr);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void time_sync_init(void) {
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_setservername(2, "time.google.com");
    esp_sntp_init();

    /* Attesa sincronizzazione: max 60 tentativi × 1s = 60s.
       Se scade, ri-inizializza SNTP e riprova indefinitamente
       ogni 30s — l'ora verrà sincronizzata non appena il DNS
       sarà raggiungibile.                                      */
    int retry = 0;
    const int MAX_RETRY = 60;
    while (sntp_get_sync_status() == SNTP_SYNC_STATUS_RESET) {
        ESP_LOGI("NTP", "Attesa sincronizzazione... (%d/%d)", ++retry, MAX_RETRY);
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (retry >= MAX_RETRY) {
            ESP_LOGW("NTP", "Timeout — ri-inizializzo SNTP e riprovo tra 30s");
            esp_sntp_stop();
            vTaskDelay(pdMS_TO_TICKS(30000));
            esp_sntp_init();
            retry = 0;
        }
    }
    ESP_LOGI("NTP", "Ora sincronizzata");
}

void get_time_str(char *buf, size_t len) {
    time_t    now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    strftime(buf, len, "%d/%m/%Y %H:%M:%S", &timeinfo);
}
