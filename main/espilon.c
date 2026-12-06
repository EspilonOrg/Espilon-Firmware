/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * espilon.c - espilon-firmware entry point (hollow shell)
 *
 * Flash contains only: crypto + C2 transport + ESPM loader.
 * Zero modules baked-in - everything is injected at runtime via C2.
 */
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "crypto.h"
#include "nvs_config.h"
#include "com.h"
#include "process.h"
#include "espm_registry.h"
#include "espm_persist.h"
#include "espm_syscall.h"


static const char *TAG = "ESPILON";

/*
 * Why the previous run ended, named on the first lines of the boot log. The
 * ROM line ("rst:0xc") says only that software reset the CPU, for a panic and
 * an esp_restart() alike. "task watchdog" here is c3po_task stuck for
 * CONFIG_ESP_TASK_WDT_TIMEOUT_S (transport.c): a deadlock that reset the board
 * instead of leaving it silent.
 */
static void log_reset_reason(void)
{
    static const char *const names[] = {
        [ESP_RST_UNKNOWN]    = "unknown",
        [ESP_RST_POWERON]    = "power-on",
        [ESP_RST_EXT]        = "external pin",
        [ESP_RST_SW]         = "esp_restart",
        [ESP_RST_PANIC]      = "panic",
        [ESP_RST_INT_WDT]    = "interrupt watchdog",
        [ESP_RST_TASK_WDT]   = "task watchdog",
        [ESP_RST_WDT]        = "other watchdog",
        [ESP_RST_DEEPSLEEP]  = "deep sleep wake",
        [ESP_RST_BROWNOUT]   = "brownout",
        [ESP_RST_SDIO]       = "SDIO",
        [ESP_RST_USB]        = "USB peripheral",
        [ESP_RST_JTAG]       = "JTAG",
        [ESP_RST_EFUSE]      = "efuse error",
        [ESP_RST_PWR_GLITCH] = "power glitch",
        [ESP_RST_CPU_LOCKUP] = "CPU lockup",
    };
    const esp_reset_reason_t r = esp_reset_reason();
    const char *name = ((unsigned)r < sizeof(names) / sizeof(names[0]) && names[r])
                       ? names[r] : "unknown";

    switch (r) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:
    case ESP_RST_CPU_LOCKUP:
        ESP_LOGW(TAG, "last reset: %s (%d)", name, (int)r);
        break;
    default:
        ESP_LOGI(TAG, "last reset: %s (%d)", name, (int)r);
        break;
    }
}

static void init_nvs(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "espilon booting - hollow shell");
    log_reset_reason();

    init_nvs();

    if (!crypto_init()) {
        ESP_LOGE(TAG, "crypto init failed - no master key?");
        ESP_LOGE(TAG, "device unusable - waiting for re-provisioning via serial");
        /* Halt gracefully: do not restart. The device is serviceable over serial
         * (copland can re-provision), but cannot proceed with network init. */
        while (1) {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }

    /* Load the encrypted WiFi/server config from NVS. If one key fails, the
     * whole config is rejected (with a warning) and the CONFIG_* build values
     * are used instead. */
    bool config_loaded = nvs_config_load();

    if (espm_registry_init() != ESPM_OK) {
        ESP_LOGE(TAG, "espm registry init failed");
        esp_restart();
    }

    espilon_cmd_registry_init();

    espm_persist_init();
    espm_persist_autoload();

    vTaskDelay(pdMS_TO_TICKS(1200));

    /* BLE preinit disabled: the high-priority NimBLE host task (prio ~21)
     * races with mod_stop/purge and prevents proper command unregistration.
     * BLE is initialized on-demand when ble_controller_init() is called. */

    /* Only initialize network if config is valid. If config loading failed
     * and no valid default SSID is available, skip network init and remain
     * serviceable for re-provisioning. */
    if (!config_loaded) {
#ifdef CONFIG_NETWORK_WIFI
        /* WiFi only: a GPRS build has no SSID, and no CONFIG_WIFI_SSID. */
        if (CONFIG_WIFI_SSID[0] == '\0') {
            ESP_LOGE(TAG, "config load failed and no fallback SSID available");
            ESP_LOGE(TAG, "device serviceable - waiting for re-provisioning via serial");
            while (1) {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
        }
#endif
        ESP_LOGI(TAG, "config load failed, using fallback CONFIG_* values");
    }

    if (!com_init()) {
        ESP_LOGE(TAG, "network init failed");
        return;
    }

    ESP_LOGI(TAG, "espilon ready - waiting for modules from C2");
}
