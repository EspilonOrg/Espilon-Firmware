/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdatomic.h>
#include <stdbool.h>

#ifdef CONFIG_NETWORK_WIFI
/* false: the station was not started (empty SSID, or a WiFi driver call
 * refused); the reason is logged. true: association is under way. */
bool wifi_init(void);
/* Force a disconnect+reconnect even though the STA is still associated -
 * for when C2 TCP connects keep failing (e.g. errno 113/EHOSTUNREACH)
 * without WIFI_EVENT_STA_DISCONNECTED ever firing, so the normal
 * backoff/restart logic in wifi_reconnect_cb() never gets a chance to run. */
void wifi_force_reconnect(void);
#endif

#ifdef __cplusplus
}
#endif
