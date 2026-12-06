/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    char     wifi_ssid[64];
    /* 65, not 64. read_decrypt refuses a value that does not fit WITH its
     * terminator - its guard is (len > max - 1) - and refusing one value makes
     * nvs_config_load reject the whole config, which falls back to build-time
     * values that are empty in every release image and aborts in
     * esp_wifi_set_config. A 64-byte field would turn a legal 64-character raw
     * WPA2 PSK, which copland and wifi.c both accept, into a reboot loop. */
    char     wifi_pass[65];
    /* A DNS name, not just a dotted quad, since the server may be given by
     * name. 64 bytes was ample for an IPv4 literal and is not for an FQDN,
     * where a single label may be 63 characters and the whole name 253.
     * Sized to MAX_VAL in nvs_config.c, which is what the decryption of a
     * single value caps at anyway. */
    char     c3po_server[200];
    uint16_t c3po_port;
} nvs_config_t;

/* Load and decrypt runtime config from NVS.
 * Returns true on success, false if namespace not found or any key fails.
 * wifi_ssid, wifi_pass and c3po_server must be present and decrypt.
 * c3po_port is optional: absent, c3po_port stays 0 and the callers use
 * CONFIG_SERVER_PORT; present, it must decrypt to a port in 1..65535.
 * When false, nvs_config_get() returns NULL and the caller
 * should check for empty fallback CONFIG_* values before attempting
 * network init, to avoid a reboot loop on unprovisioned devices. */
bool nvs_config_load(void);

/* A stored port: decimal digits only, 1..65535. */
static inline bool nvs_config_parse_port(const char *s, uint16_t *port)
{
    if (!s || !*s) return false;
    uint32_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 65535u) return false;
    }
    if (v == 0) return false;
    *port = (uint16_t)v;
    return true;
}

/* Return pointer to loaded config, or NULL if not loaded.
 * Callers must treat NULL as an indication that config is unavailable
 * and use fallback values, checking them for validity before proceeding. */
const nvs_config_t *nvs_config_get(void);

/* Wipe the WiFi passphrase from the loaded config (mbedtls_platform_zeroize).
 * Called by wifi_init() once esp_wifi_set_config() has accepted it: the WiFi
 * driver keeps its own copy and every later (re)connection uses that one, so
 * the cleartext copy here has no reader left. nvs_config_get()->wifi_pass is
 * an empty string afterwards; the other fields are untouched. */
void nvs_config_forget_wifi_pass(void);
