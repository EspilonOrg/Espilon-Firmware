/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * wifi.c - WiFi transport layer
 *
 * Brings up the WiFi STA interface and starts tcp_client_task() once
 * an IP address is obtained. All server protocol logic lives in transport.c.
 */
#include <string.h>
#include <stdatomic.h>

#include "esp_log.h"
#include "mbedtls/platform_util.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "wifi.h"
#include "transport.h"
#include "comm_prio.h"
#include "nvs_config.h"
#include "log_utils.h"

#ifdef CONFIG_NETWORK_WIFI

static const char *TAG = "CORE_WIFI";

/* ── Reconnect with exponential backoff ──────────────────────────────────── */

#define WIFI_BACKOFF_INIT_MS  1000
#define WIFI_BACKOFF_MAX_MS   30000
#define WIFI_MAX_RETRIES      10

static int           wifi_retry_count = 0;
static uint32_t      wifi_backoff_ms  = WIFI_BACKOFF_INIT_MS;
static TimerHandle_t reconnect_timer  = NULL;

/* Set when an association failure has been explained, cleared on GOT_IP. File
 * scope rather than function-local static because the two branches that use it
 * are different blocks of the handler: the disconnect path sets it, the GOT_IP
 * path clears it. Both run in the default event loop's single task, so no
 * synchronisation is needed and none is implied. */
static bool          reason_explained = false;

static void wifi_reconnect_cb(TimerHandle_t t)
{
    ESP_LOGI(TAG, "Reconnect attempt %d (backoff %lums)",
             wifi_retry_count + 1, (unsigned long)wifi_backoff_ms);

    if (wifi_retry_count >= WIFI_MAX_RETRIES) {
        ESP_LOGW(TAG, "Max retries - full WiFi restart");
        esp_wifi_stop();
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_start();
        esp_wifi_connect();
        wifi_retry_count = 0;
        wifi_backoff_ms  = WIFI_BACKOFF_INIT_MS;
        return;
    }
    esp_wifi_connect();
}

/* ── WiFi event handler ──────────────────────────────────────────────────── */

/* The four codes the connect's own scan can end on. They share a cause - the
 * driver scanned and did not end up associating - and they do NOT share a
 * meaning, which is the whole point of decoding them separately below:
 *
 *   201 NO_AP_FOUND                        the SSID was not in the result
 *   210 NO_AP_FOUND_W_COMPATIBLE_SECURITY  it WAS, rejected on security
 *   211 NO_AP_FOUND_IN_AUTHMODE_THRESHOLD  it WAS, below the authmode threshold
 *   212 NO_AP_FOUND_IN_RSSI_THRESHOLD      it WAS, too weak
 *
 * wifi.rst is explicit for the last three: "an AP that fits identifying
 * criteria (e.g. ssid) is found but the connection is rejected due to ...".
 * Only 201 is an absence. */
static bool reason_is_selection_failure(uint8_t r)
{
    return r == WIFI_REASON_NO_AP_FOUND ||
           r == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY ||
           r == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD ||
           r == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD;
}

static const char *authmode_name(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN:              return "OPEN";
    case WIFI_AUTH_WEP:               return "WEP";
    case WIFI_AUTH_WPA_PSK:           return "WPA-PSK";
    case WIFI_AUTH_WPA2_PSK:          return "WPA2-PSK";
    case WIFI_AUTH_WPA_WPA2_PSK:      return "WPA/WPA2-PSK";
    case WIFI_AUTH_WPA3_PSK:          return "WPA3-SAE";
    case WIFI_AUTH_WPA2_WPA3_PSK:     return "WPA2/WPA3-PSK";
    case WIFI_AUTH_ENTERPRISE:        return "ENTERPRISE";
    default:                          return "other";
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *evt =
            (wifi_event_sta_disconnected_t *)event_data;


        ESP_LOGW(TAG, "WiFi disconnected (reason=%d), retry in %lums",
                 evt->reason, (unsigned long)wifi_backoff_ms);

        /* Say once what the number means. The driver has ALREADY scanned - a
         * connect starts with a scan, and these codes are that scan's verdict
         * (wifi.rst: "If the scan fails to find the target AP,
         * WIFI_EVENT_STA_DISCONNECTED will arise and the reason code could
         * either be WIFI_REASON_NO_AP_FOUND or ..."). So the answer is already
         * in the event; scanning again to rediscover it would cost a
         * disconnect, a couple of seconds of radio and a reconnect cycle to
         * learn nothing new.
         *
         * Once per episode, not once per boot and not every retry. The answer
         * does not change between attempts of the same outage, so repeating it
         * every backoff would bury the log - but nothing here reboots on a
         * prolonged failure, so a board can run for weeks after one incident
         * and stay silent through the next. The latch is cleared on GOT_IP, so
         * each new outage explains itself once. */
        if (!reason_explained && reason_is_selection_failure(evt->reason)) {
            reason_explained = true;
            if (evt->reason == WIFI_REASON_NO_AP_FOUND) {
                ESP_LOGW(TAG, "201 means the driver scanned and this SSID was not");
                ESP_LOGW(TAG, "in the result at all. That is a name or a band");
                ESP_LOGW(TAG, "question, not an authentication one. This radio is");
                /* True of every part this firmware targets today - esp32, c3,
                 * c6, s3 are all 2.4 GHz only. It stops being true the day a
                 * 5 GHz-capable part is added. */
                ESP_LOGW(TAG, "2.4 GHz only, so a 5 or 6 GHz SSID is invisible to");
                ESP_LOGW(TAG, "it - and 6 GHz is WPA3-only by spec, which is why a");
                ESP_LOGW(TAG, "band problem can look like a WPA3 fault. Check the");
                ESP_LOGW(TAG, "name, then the band.");
            } else if (evt->reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY) {
                ESP_LOGW(TAG, "210 means the SSID WAS found and the association");
                ESP_LOGW(TAG, "was refused on security, not on the name or the");
                ESP_LOGW(TAG, "band. The station and the AP could not agree - PMF");
                ESP_LOGW(TAG, "required on one side and not the other, SAE H2E");
                ESP_LOGW(TAG, "against HnP, a cipher or an enterprise setup that");
                ESP_LOGW(TAG, "does not match. Look at the security settings on");
                ESP_LOGW(TAG, "both ends; the network itself is there.");
            } else if (evt->reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD) {
                ESP_LOGW(TAG, "211 means the SSID WAS found but its authmode is");
                ESP_LOGW(TAG, "below the threshold this station was configured");
                ESP_LOGW(TAG, "with. The network is there and the refusal is ours.");
            } else {
                ESP_LOGW(TAG, "212 means the SSID WAS found but it is weaker than");
                ESP_LOGW(TAG, "the RSSI threshold this station was configured");
                ESP_LOGW(TAG, "with. That is a distance or antenna question.");
            }
        }

        wifi_retry_count++;
        if (reconnect_timer) {
            xTimerChangePeriod(reconnect_timer, pdMS_TO_TICKS(wifi_backoff_ms), 0);
            xTimerStart(reconnect_timer, 0);
        }
        wifi_backoff_ms *= 2;
        if (wifi_backoff_ms > WIFI_BACKOFF_MAX_MS)
            wifi_backoff_ms = WIFI_BACKOFF_MAX_MS;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        /* One line saying what the AP advertises, which is not quite the same
         * as what was negotiated: against a transition-mode AP this reads
         * "WPA2/WPA3-PSK" whichever of the two the station actually used. The
         * driver's own "security: ... pmf:1" line is the one that settles that.
         * It still earns its place - without it the only record is buried in
         * verbose WiFi output, and it is the first field anyone asks for.
         *
         * esp_wifi_sta_get_ap_info rather than the event payload, which already
         * carries ssid, channel and authmode: rssi is the one field it does not
         * carry, and rssi is what says whether a marginal link is the cause. */
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(TAG, "associated: ssid=%s ch=%u rssi=%d auth=%s",
                     (const char *)ap.ssid, ap.primary, ap.rssi,
                     authmode_name(ap.authmode));
        }
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&evt->ip_info.ip));

        wifi_retry_count = 0;
        wifi_backoff_ms  = WIFI_BACKOFF_INIT_MS;
        reason_explained = false;   /* the next outage gets its own explanation */
        if (reconnect_timer) xTimerStop(reconnect_timer, 0);

        /* Start tcp_client_task once - it loops and handles C3PO reconnects
         * internally, so we must not spawn a second instance on WiFi rejoin. */
        static bool c3po_started = false;
        if (!c3po_started) {
            c3po_started = true;
            xTaskCreatePinnedToCore(tcp_client_task, "c3po_task", 12288, NULL,
                                    COMM_DISPATCH_PRIO, NULL, 0);
        }
    }
}

/* ── WiFi init ───────────────────────────────────────────────────────────── */

bool wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    reconnect_timer = xTimerCreate("wifi_reconn", pdMS_TO_TICKS(1000),
                                    pdFALSE, NULL, wifi_reconnect_cb);

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                               &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED,
                                               &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &wifi_event_handler, NULL));

    const nvs_config_t *nvcfg = nvs_config_get();
    const char *ssid = nvcfg ? nvcfg->wifi_ssid : CONFIG_WIFI_SSID;
    const char *pass = nvcfg ? nvcfg->wifi_pass  : CONFIG_WIFI_PASS;
    const char *c3po_server = nvcfg && nvcfg->c3po_server[0] ? nvcfg->c3po_server : CONFIG_SERVER_IP;
    uint16_t c3po_port = nvcfg && nvcfg->c3po_port ? nvcfg->c3po_port : CONFIG_SERVER_PORT;

    /* Guard: if SSID is empty, device cannot connect. Do not attempt WiFi init
     * at all, as esp_wifi_set_config with empty SSID will fail with abort.
     * This can happen when NVS config is unreadable and no fallback SSID is
     * configured. The device is left serviceable for re-provisioning. */
    if (!ssid || ssid[0] == '\0') {
        ESP_LOGE(TAG, "WiFi SSID is empty - device cannot connect");
        ESP_LOGE(TAG, "device serviceable - waiting for re-provisioning via serial");
        return false;
    }

    ESP_LOGI(TAG, "Startup config: WiFi SSID=%s, c3po server=%s:%u",
             ssid, c3po_server, c3po_port);

    wifi_config_t wifi_config = {0};
    /* memcpy, not strncpy with sizeof-1. wifi_sta_config_t.ssid is
     * uint8_t[32] with NO ssid_len beside it - unlike the softAP config just
     * above it in the header - so IDF measures it with a bounded scan and a
     * full 32 octets is legal. Reserving a byte for a terminator silently
     * dropped the 32nd character of a 32-character SSID, which 802.11 permits,
     * and the station then hunted for a network nobody broadcasts.
     * The struct is zero-initialised, so a shorter name is still terminated. */
    memcpy(wifi_config.sta.ssid, ssid, strnlen(ssid, sizeof(wifi_config.sta.ssid)));
    /* Same shape as the SSID above, and the same reason: password is
     * uint8_t[64] with no length field beside it, so IDF measures it with a
     * bounded scan and a full 64 octets is legal - which is exactly a raw
     * WPA2 PSK, 64 hexadecimal characters, which copland's length guard
     * admits. Reserving a byte for a terminator would cut it to 63, and the
     * station would offer a key nobody shares. */
    memcpy(wifi_config.sta.password, pass,
           strnlen(pass, sizeof(wifi_config.sta.password)));

    /* WPA3 settings, as ESP-IDF v5.3.2 actually handles them:
     *
     *   pmf_cfg.capable is DEPRECATED and forced true internally
     *   (esp_wifi_types_generic.h: "Deprecated variable. Device will always
     *   connect in PMF mode if other device also advertises PMF capability",
     *   and wifi-security.rst: "set to ``true`` internally"). Setting it
     *   changes no behaviour. It is written here only to state the intent;
     *   esp_wifi_disable_pmf_config() exists precisely because the default is
     *   on. required=false keeps non-PMF WPA2 access points working.
     *
     *   sae_pwe_h2e reads as if it mattered: esp_wpa3.c:66 derives a
     *   hash-to-element password element only when it is HASH_TO_ELEMENT or
     *   BOTH, so at the zero-initialised UNSPECIFIED the station should offer
     *   hunt-and-peck only. Against a WPA3-SAE access point built from a
     *   second board, association behaves the same with and without the
     *   line, so it is kept for the same reason as capable above - it states
     *   what the station is meant to offer. Settling it needs a commercial
     *   WPA3 access point with transition disable.
     *
     * What IS established: SAE and PMF work on this station (WPA3-SAE with
     * pmf:1, and DHCP, against that access point). */
    wifi_config.sta.pmf_cfg.capable  = true;
    wifi_config.sta.pmf_cfg.required = false;
    wifi_config.sta.sae_pwe_h2e      = WPA3_SAE_PWE_BOTH;

    esp_err_t err;
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&wifi_config, sizeof(wifi_config));
        return false;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    /* The driver copied the config (it reconnects from its own copy, see
     * wifi_force_reconnect and wifi_reconnect_cb): wipe this stack copy on
     * both outcomes. Only on success is the passphrase in s_cfg dropped too;
     * after a failure the device is not connecting and keeps what it has. */
    mbedtls_platform_zeroize(&wifi_config, sizeof(wifi_config));
    if (err == ESP_OK) nvs_config_forget_wifi_pass();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Connecting to WiFi SSID=%s", ssid);
    return true;
}

void wifi_force_reconnect(void)
{
    ESP_LOGW(TAG, "Forcing WiFi disconnect+reconnect (still associated but unreachable)");
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_wifi_connect();
}

#endif /* CONFIG_NETWORK_WIFI */
