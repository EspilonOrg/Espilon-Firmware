/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * wifi_raw_tx.c - override for wifi_80211_tx frame validation
 *
 * The ESP-IDF blob esp_wifi_80211_tx refuses to transmit management frames
 * that it will not originate itself (deauth, disassoc), by design. The
 * underlying ieee80211_raw_frame_sanity_check() in libnet80211 enforces this.
 * This module provides an override that allows all frame types through,
 * enabling research testing of frame injection techniques.
 *
 * The linker resolves our definition over the library's weak copy,
 * and since our override unconditionally approves, the library's own call
 * through the symbol then calls us instead of enforcing the check.
 *
 * See Espilon-Firmware/main/Kconfig for the CONFIG_ESPILON_RAW_80211_TX
 * option and the rationale.
 */

#include "sdkconfig.h"
#include <stddef.h>

#ifdef CONFIG_ESPILON_RAW_80211_TX

/* Override the WiFi library's frame sanity check. Return 0 to allow the frame.
 * The signature is always int ieee80211_raw_frame_sanity_check(const void *frame, ...).
 * Returning 0 means OK; non-zero would be an error. We always return OK.
 */
int __wrap_ieee80211_raw_frame_sanity_check(const void *frame, size_t len, int type) {
	(void)frame; (void)len; (void)type;
	return 0;  /* approve all frames */
}

#endif  /* CONFIG_ESPILON_RAW_80211_TX */
