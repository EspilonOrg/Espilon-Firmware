/* SPDX-License-Identifier: GPL-3.0-only */
#include "log_utils.h"
#include "com.h"
#include "wifi.h"
#include "gprs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "COM";

bool com_init(void)
{
#ifdef CONFIG_NETWORK_WIFI

    ESPILON_LOGI_PURPLE(TAG, "Init WiFi backend");
    /* wifi_init() registers the IP event handler which starts tcp_client_task
     * once an address is obtained - no manual task creation needed here. */
    return wifi_init();

#elif defined(CONFIG_NETWORK_GPRS)

    ESPILON_LOGI_PURPLE(TAG, "Init GPRS backend");
    /* gprs_init() registers the PPP IP event handler which starts tcp_client_task
     * once the PPP link is up - no manual task creation needed here. */
    return gprs_init();

#else
#error "No network backend selected"
#endif
}
