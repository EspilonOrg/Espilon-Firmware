/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>

/* Starts the network backend. false: it did not start (empty SSID, a WiFi
 * driver call refused, no modem, data mode refused) and the cause is logged.
 * app_main then returns: the device stays up without a network, serviceable
 * over serial for re-provisioning, and does not restart, since none of these
 * causes goes away on a reboot. */
bool com_init(void);
bool net_send(const void *buf, size_t len);
bool c3po_decode_and_exec(const char *frame);

#ifdef __cplusplus
}
#endif
