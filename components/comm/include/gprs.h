/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_NETWORK_GPRS

#include <stdbool.h>
#include "esp_modem_api.h"

/* false: no modem device, or data mode refused; the reason is logged.
 * true: PPP negotiation is under way. */
bool gprs_init(void);

/* Leave and re-enter PPP data mode; one restart at a time. */
void gprs_force_reconnect(void);

/* Returns the active DCE handle, or NULL if GPRS is not initialised.
 * Used by espm_syscall.c to implement modem_at / modem_signal / modem_sms_send. */
esp_modem_dce_t *gprs_dce_get(void);

#endif /* CONFIG_NETWORK_GPRS */

#ifdef __cplusplus
}
#endif
