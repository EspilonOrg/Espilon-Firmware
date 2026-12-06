/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * gprs.c - Cellular transport using esp_modem + PPP
 *
 * Single generic binary for all GPRS boards (T-CALL, T-SIM7070G, etc.).
 * Pin configuration is read from the fctry NVS partition at runtime -
 * written by Copland at provisioning time with --board <board-name>.
 * Kconfig values serve as fallback defaults if NVS is absent.
 *
 * NVS keys (namespace CONFIG_CRYPTO_FCTRY_NS, "crypto" by default;
 * partition "fctry"):
 *   modem_tx    INT32  UART TX GPIO
 *   modem_rx    INT32  UART RX GPIO
 *   modem_pwrkey INT32 PWRKEY GPIO
 *   modem_pwr_en INT32 Power-enable GPIO (-1 = not used)
 *   modem_rst   INT32  Reset GPIO        (-1 = not used)
 *   gprs_apn    STR    APN string
 *   sim_pin     STR    SIM PIN, up to 8 digits (empty = no PIN)
 *
 * Flow:
 *   gprs_init()
 *     → read pin config from fctry NVS (fallback: Kconfig defaults)
 *     → power on modem (GPIO PWRKEY / RST sequence)
 *     → configure esp_modem DTE (UART) + DCE (APN)
 *     → esp_modem_set_mode(DATA) → PPP negotiation
 *     → IP_EVENT_PPP_GOT_IP  → start tcp_client_task (once)
 *     → IP_EVENT_PPP_LOST_IP → restart PPP automatically
 */

#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ppp.h"
#include "esp_netif_defaults.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"

#include "esp_modem_api.h"

#include "gprs.h"
#include "transport.h"
#include "comm_prio.h"
#include "log_utils.h"

#ifdef CONFIG_NETWORK_GPRS

static const char *TAG = "CORE_GPRS";

static esp_modem_dce_t *s_dce    = NULL;
static esp_netif_t     *s_ppp_if = NULL;
static bool             s_c3po_started = false;

esp_modem_dce_t *gprs_dce_get(void) { return s_dce; }

/* ── Pin config (resolved at gprs_init time) ─────────────────────────────── */

typedef struct {
    int  tx_pin;
    int  rx_pin;
    int  pwrkey;
    int  pwr_en;
    int  rst;
    char apn[64];
    char sim_pin[9];   /* max 8 digits + null - empty = no PIN */
} gprs_pins_t;

static gprs_pins_t s_pins;

static void load_pin_config(void)
{
    /* Kconfig defaults - used when NVS is absent or key not written */
    s_pins.tx_pin    = CONFIG_GPRS_TXD_PIN;
    s_pins.rx_pin    = CONFIG_GPRS_RXD_PIN;
    s_pins.pwrkey    = CONFIG_GPRS_PWR_KEY;
    s_pins.pwr_en    = CONFIG_GPRS_PWR_EN;
    s_pins.rst       = CONFIG_GPRS_RESET_PIN;
    s_pins.apn[0]    = '\0';
    s_pins.sim_pin[0]= '\0';
    if (CONFIG_GPRS_APN[0])
        strlcpy(s_pins.apn, CONFIG_GPRS_APN, sizeof(s_pins.apn));

    /* Override from fctry NVS if present */
    nvs_handle_t h;
    if (nvs_open_from_partition("fctry", CONFIG_CRYPTO_FCTRY_NS, NVS_READONLY, &h) != ESP_OK)
        return;

    int32_t v;
    if (nvs_get_i32(h, "modem_tx",     &v) == ESP_OK) s_pins.tx_pin = (int)v;
    if (nvs_get_i32(h, "modem_rx",     &v) == ESP_OK) s_pins.rx_pin = (int)v;
    if (nvs_get_i32(h, "modem_pwrkey", &v) == ESP_OK) s_pins.pwrkey = (int)v;
    if (nvs_get_i32(h, "modem_pwr_en", &v) == ESP_OK) s_pins.pwr_en = (int)v;
    if (nvs_get_i32(h, "modem_rst",    &v) == ESP_OK) s_pins.rst    = (int)v;

    size_t len = sizeof(s_pins.apn);
    nvs_get_str(h, "gprs_apn", s_pins.apn, &len);

    len = sizeof(s_pins.sim_pin);
    nvs_get_str(h, "sim_pin", s_pins.sim_pin, &len);

    nvs_close(h);

    ESP_LOGI(TAG, "Pin config: TX=%d RX=%d PWRKEY=%d PWR_EN=%d RST=%d APN=%s SIM_PIN=%s",
             s_pins.tx_pin, s_pins.rx_pin, s_pins.pwrkey,
             s_pins.pwr_en, s_pins.rst,
             s_pins.apn[0]     ? s_pins.apn     : "(default)",
             s_pins.sim_pin[0] ? "****"          : "(none)");
}

/* ── GPIO power sequence ─────────────────────────────────────────────────── */

static void modem_power_on(void)
{
    /* Power-cycle via PWR_EN to guarantee a known-OFF state before PWRKEY.
     * Without this, RST+PWRKEY would toggle the modem OFF when it was
     * already running (e.g. after ESP32 reboot without USB power cycle). */
    if (s_pins.pwr_en >= 0) {
        gpio_set_direction(s_pins.pwr_en, GPIO_MODE_OUTPUT);
        gpio_set_level(s_pins.pwr_en, 0);
        vTaskDelay(pdMS_TO_TICKS(500));   /* ensure modem fully loses power */
        gpio_set_level(s_pins.pwr_en, 1);
        vTaskDelay(pdMS_TO_TICKS(1000));  /* stabilise before PWRKEY */
    }

    /* PWRKEY pulse - >1s SIM800, >500ms SIM7070G.
     * Modem is guaranteed OFF (PWR_EN cycle above), so this always powers ON. */
    gpio_set_direction(s_pins.pwrkey, GPIO_MODE_OUTPUT);
    gpio_set_level(s_pins.pwrkey, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(s_pins.pwrkey, 0);
    vTaskDelay(pdMS_TO_TICKS(1200));
    gpio_set_level(s_pins.pwrkey, 1);
    vTaskDelay(pdMS_TO_TICKS(5000)); /* wait for boot + URC flush */

    ESP_LOGI(TAG, "Modem powered on");
}

/* ── PPP restart ─────────────────────────────────────────────────────────── */

/* One restart at a time: every LOST_IP event asks for one, and two
 * concurrent mode switches on the same DCE are not supported. */
static volatile bool s_ppp_restarting = false;

/* esp_modem refuses DATA -> DATA (esp_modem_dce.cpp, DCE_Mode::set_unsafe),
 * and after LOST_IP the DCE still records DATA mode: the restart goes
 * through COMMAND first, then back to DATA. */
static void ppp_restart(void *arg)
{
    (void)arg;
    if (s_dce) {
        ESP_LOGW(TAG, "PPP link lost - restarting data mode");
        esp_err_t err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_COMMAND);
        if (err != ESP_OK)
            ESP_LOGW(TAG, "PPP restart: command mode: %s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(1000));
        err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_DATA);
        if (err != ESP_OK)
            ESP_LOGE(TAG, "PPP restart failed: %s", esp_err_to_name(err));
    }
    __atomic_store_n(&s_ppp_restarting, false, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}

void gprs_force_reconnect(void)
{
    if (__atomic_exchange_n(&s_ppp_restarting, true, __ATOMIC_ACQ_REL)) return;
    if (xTaskCreate(ppp_restart, "ppp_restart", 3072, NULL, 4, NULL) != pdPASS) {
        __atomic_store_n(&s_ppp_restarting, false, __ATOMIC_RELEASE);
        ESP_LOGE(TAG, "PPP restart task not started");
    }
}

/* ── PPP IP event handler ────────────────────────────────────────────────── */

static void on_ppp_event(void *arg, esp_event_base_t base,
                         int32_t event_id, void *data)
{
    if (event_id == IP_EVENT_PPP_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "PPP got IP: " IPSTR, IP2STR(&evt->ip_info.ip));
        ESPILON_LOGI_PURPLE(TAG, "Cellular link up");

        if (!s_c3po_started) {
            s_c3po_started = true;
            xTaskCreatePinnedToCore(tcp_client_task, "c3po_task", 12288, NULL,
                                    COMM_DISPATCH_PRIO, NULL, 0);
        }
    }

    if (event_id == IP_EVENT_PPP_LOST_IP) {
        ESP_LOGW(TAG, "PPP lost IP - will reconnect");
        /* s_c3po_started stays true, as in wifi.c: c3po_task never returns and
         * reconnects by itself. Clearing it started a second c3po_task at the
         * next GOT_IP, sharing sock and the RX buffer with the first. */
        gprs_force_reconnect();
    }
}

/* ── SIM PIN unlock ──────────────────────────────────────────────────────── */

static void sim_unlock(void)
{
    if (!s_pins.sim_pin[0]) return;   /* no PIN configured - skip */

    char resp[CONFIG_ESP_MODEM_C_API_STR_MAX] = {0};

    /* Disable echo so responses are clean */
    esp_modem_at(s_dce, "ATE0", resp, 2000);

    /* Check if PIN is required */
    esp_err_t err = esp_modem_at(s_dce, "AT+CPIN?", resp, 3000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AT+CPIN? failed - skipping PIN unlock");
        return;
    }
    ESP_LOGI(TAG, "CPIN status: '%s'", resp);

    if (!strstr(resp, "SIM PIN")) {
        ESP_LOGI(TAG, "SIM not locked - no PIN needed");
        return;
    }

    /* Drain residual boot URCs from the buffer (multiple AT flushes) */
    vTaskDelay(pdMS_TO_TICKS(1000));
    for (int i = 0; i < 5; i++) {
        esp_modem_at(s_dce, "AT", resp, 500);
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    /* Send PIN */
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CPIN=%s", s_pins.sim_pin);
    err = esp_modem_at(s_dce, cmd, resp, 8000);
    if (err != ESP_OK) {
        /* The PIN itself is never logged. The status read below still runs:
         * after a timeout the modem may have taken the PIN all the same. */
        ESP_LOGE(TAG, "AT+CPIN=<pin> failed: %s", esp_err_to_name(err));
    }

    /* Verify PIN accepted by re-checking CPIN status */
    vTaskDelay(pdMS_TO_TICKS(1500));
    char verify[CONFIG_ESP_MODEM_C_API_STR_MAX] = {0};
    esp_modem_at(s_dce, "AT+CPIN?", verify, 3000);
    ESP_LOGI(TAG, "CPIN after PIN entry: '%s'", verify);

    if (strstr(verify, "READY")) {
        ESP_LOGI(TAG, "SIM PIN accepted - SIM READY");
        vTaskDelay(pdMS_TO_TICKS(2000));
    } else {
        ESP_LOGE(TAG, "SIM PIN rejected or SIM not READY - '%s'", verify);
    }
}

/* ── gprs_init ───────────────────────────────────────────────────────────── */

bool gprs_init(void)
{
    /* Resolve pin config: fctry NVS → Kconfig fallback */
    load_pin_config();

    /* esp_netif_init / esp_event_loop_create_default are safe to call
     * multiple times - ignore ESP_ERR_INVALID_STATE */
    esp_err_t err;
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);

    esp_netif_config_t ppp_cfg = ESP_NETIF_DEFAULT_PPP();
    s_ppp_if = esp_netif_new(&ppp_cfg);

    modem_power_on();

    esp_modem_dte_config_t dte_cfg = ESP_MODEM_DTE_DEFAULT_CONFIG();
    dte_cfg.uart_config.port_num   = UART_NUM_1;
    dte_cfg.uart_config.tx_io_num  = s_pins.tx_pin;
    dte_cfg.uart_config.rx_io_num  = s_pins.rx_pin;
    dte_cfg.uart_config.rts_io_num = -1;
    dte_cfg.uart_config.cts_io_num = -1;
    dte_cfg.uart_config.baud_rate  = 9600;

    const char *apn = s_pins.apn[0] ? s_pins.apn : "internet";
    esp_modem_dce_config_t dce_cfg = ESP_MODEM_DCE_DEFAULT_CONFIG(apn);

    /* SIM800 driver covers both SIM800 and SIM7070G (identical GPRS AT set) */
    s_dce = esp_modem_new_dev(ESP_MODEM_DCE_SIM800, &dte_cfg, &dce_cfg, s_ppp_if);
    if (!s_dce) {
        ESP_LOGE(TAG, "esp_modem_new_dev failed - check pins / modem power");
        return false;
    }

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP,
                                               on_ppp_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP,
                                               on_ppp_event, NULL));

    /* Wait for modem to accept AT commands - retry up to 20x1s.
     * Do NOT call esp_modem_set_mode(COMMAND) here: on a freshly booted modem
     * it blocks ~22s attempting a PPP escape that is never needed. */
    {
        char at_resp[CONFIG_ESP_MODEM_C_API_STR_MAX] = {0};
        bool synced = false;
        for (int i = 0; i < 20; i++) {
            if (esp_modem_at(s_dce, "AT", at_resp, 2000) == ESP_OK) {
                ESP_LOGI(TAG, "Modem AT sync OK after %d attempt(s)", i + 1);
                synced = true;
                break;
            }
            ESP_LOGW(TAG, "AT sync %d/20 - modem not ready yet", i + 1);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!synced) {
            ESP_LOGE(TAG, "Modem did not respond to AT after 20 attempts - check wiring/power");
        }
    }

    /* Unlock SIM if a PIN is configured - must happen before data mode */
    sim_unlock();

    /* Wait for GPRS network registration (CGREG).
     * SIM800L is 2G only - use AT+CREG / AT+CGREG, not AT+CEREG (LTE).
     * If not registered after 30s, trigger a full operator scan (AT+COPS=?)
     * which forces the modem to actively search. */
    {
        char reg[CONFIG_ESP_MODEM_C_API_STR_MAX] = {0};
        bool registered = false;
        ESP_LOGI(TAG, "Waiting for GPRS registration...");

        for (int i = 0; i < 15; i++) {
            esp_modem_at(s_dce, "AT+CGREG?", reg, 3000);
            if (strstr(reg, ",1") || strstr(reg, ",5")) {
                ESP_LOGI(TAG, "GPRS registered: %s", reg);
                registered = true;
                break;
            }
            esp_modem_at(s_dce, "AT+CREG?", reg, 3000);
            if (strstr(reg, ",1") || strstr(reg, ",5")) {
                ESP_LOGI(TAG, "GSM registered: %s", reg);
                registered = true;
                break;
            }
            ESP_LOGW(TAG, "Network not ready [%d/15]: %s", i + 1, reg);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }

        if (!registered) {
            /* Active scan forces the modem to find a cell - up to 60s */
            ESP_LOGI(TAG, "Triggering operator scan to force registration...");
            esp_modem_at(s_dce, "AT+COPS=?", reg, 65000);
            vTaskDelay(pdMS_TO_TICKS(3000));

            for (int i = 0; i < 15; i++) {
                esp_modem_at(s_dce, "AT+CGREG?", reg, 3000);
                if (strstr(reg, ",1") || strstr(reg, ",5")) {
                    ESP_LOGI(TAG, "GPRS registered after scan: %s", reg);
                    registered = true;
                    break;
                }
                ESP_LOGW(TAG, "Post-scan not ready [%d/15]: %s", i + 1, reg);
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
        }

        if (!registered)
            ESP_LOGE(TAG, "Failed to register on any network");
    }

    ESP_LOGI(TAG, "Starting PPP (APN=%s TX=%d RX=%d PWRKEY=%d)",
             apn, s_pins.tx_pin, s_pins.rx_pin, s_pins.pwrkey);

    err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_DATA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_modem_set_mode failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

#endif /* CONFIG_NETWORK_GPRS */
