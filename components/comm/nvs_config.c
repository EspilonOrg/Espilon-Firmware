/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * nvs_config.c - Read encrypted runtime config from NVS namespace "espilon-cfg"
 *
 * Values are stored as binary blobs encrypted with cfg_key
 * (derived from master_key via HKDF info="espilon-cfg-v1"):
 *
 *   nonce[12] || ChaCha20-Poly1305(cfg_key, value) || tag[16]
 *
 * Layout of the espilon-cfg namespace:
 *   wifi_ssid  - WiFi SSID string
 *   wifi_pass  - WiFi passphrase string
 *   c3po_server  - c3po server IP/hostname string
 *   c3po_port    - c3po server port (uint16 stored as string)
 */
#include "nvs_config.h"
#include "crypto.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "mbedtls/platform_util.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "nvs_cfg";
#define NVS_NS  "espilon-cfg"
#define MAX_ENC 256   /* max encrypted blob size */
#define MAX_VAL 200   /* max decrypted value size */

static nvs_config_t s_cfg = {0};
static bool s_loaded = false;

/* Read one encrypted blob from NVS and decrypt it into out[max]. */
static bool read_decrypt(nvs_handle_t h, const char *key,
                         char *out, size_t max)
{
    uint8_t enc[MAX_ENC];
    size_t  enc_len = sizeof(enc);

    esp_err_t err = nvs_get_blob(h, key, enc, &enc_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_get_blob '%s' failed: %s", key, esp_err_to_name(err));
        return false;
    }

    /* Name the real problem before blaming the cipher. crypto_decrypt_cfg
     * REFUSES a plaintext that does not fit (out_cap < ct_len -> -1); it never
     * truncates. So an over-long value is reported as "decrypt failed", which
     * sends the reader after the key or the blob, and read_decrypt returning
     * false makes nvs_config_load reject the WHOLE config and fall back to the
     * build-time values - the path that leaves a device with an empty SSID in
     * a reboot loop. The length is knowable from the ciphertext without
     * decrypting: the AEAD adds a 12-byte nonce and a 16-byte tag.
     *
     * Measured against MAX (the caller's field), not against the local plain[]
     * buffer (200 bytes): the callers pass 64 for the SSID, 64 for the
     * passphrase and 8 for the port, and a value between the field size and
     * the buffer size would otherwise decrypt, be cut by the strncpy below and
     * still be reported as loaded. */
    const size_t aead_overhead = 12 + 16;
    if (enc_len > aead_overhead && (enc_len - aead_overhead) > max - 1) {
        ESP_LOGE(TAG, "'%s' holds %u bytes and its field takes %u. "
                      "Re-provision with a shorter value.",
                 key, (unsigned)(enc_len - aead_overhead), (unsigned)(max - 1));
        return false;
    }

    /* plain[] holds the cleartext value (the WiFi passphrase among them).
     * One exit after the decrypt, so every path wipes it: a refused or
     * failed value must not stay on the stack either, crypto_decrypt_cfg may
     * have written into it before refusing. mbedtls_platform_zeroize, not
     * memset: a memset of a buffer that is dead afterwards may be elided. */
    uint8_t plain[MAX_VAL];
    bool ok = false;
    int n = crypto_decrypt_cfg(enc, enc_len, plain, sizeof(plain) - 1);
    if (n < 0) {
        ESP_LOGE(TAG, "decrypt '%s' failed", key);
    } else if ((size_t)n > max - 1) {
        /* The guard above should have caught this; refuse rather than
         * truncate if it ever does not. Silently keeping a prefix of a server
         * name or an SSID is worse than a loud failure: the device runs
         * forever on a value nobody configured, and the only symptom is that
         * nothing ever connects. */
        ESP_LOGE(TAG, "'%s' decrypted to %d bytes and its field takes %u - refusing "
                      "rather than keeping a prefix.", key, n, (unsigned)(max - 1));
    } else {
        memcpy(out, plain, (size_t)n);
        out[n] = '\0';
        ok = true;
    }
    mbedtls_platform_zeroize(plain, sizeof(plain));
    return ok;
}

bool nvs_config_load(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "namespace '%s' not found - using build-time CONFIG_* values", NVS_NS);
        return false;
    }

    bool ok = true;
    ok &= read_decrypt(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
    ok &= read_decrypt(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
    ok &= read_decrypt(h, "c3po_server", s_cfg.c3po_server, sizeof(s_cfg.c3po_server));

    /* c3po_port is optional (nvs_config.h). Present, it is held to the same
     * rule as the other keys: atoi() read "abc" as 0 and "70000" as 4464. */
    size_t port_len = 0;
    err = nvs_get_blob(h, "c3po_port", NULL, &port_len);
    if (err == ESP_OK) {
        char port_str[8] = {0};
        if (!read_decrypt(h, "c3po_port", port_str, sizeof(port_str))) {
            ok = false;
        } else if (!nvs_config_parse_port(port_str, &s_cfg.c3po_port)) {
            ESP_LOGE(TAG, "c3po_port '%s' is not a port (1-65535)", port_str);
            ok = false;
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_get_blob 'c3po_port' failed: %s", esp_err_to_name(err));
        ok = false;
    }

    nvs_close(h);

    if (!ok) {
        /* The whole config is rejected, so nothing reads s_cfg again; it may
         * still hold a passphrase that did decrypt before another key failed. */
        mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
    } else {
        s_loaded = true;
        ESP_LOGI(TAG, "config loaded - ssid=%.20s  server=%s:%u",
                 s_cfg.wifi_ssid, s_cfg.c3po_server, s_cfg.c3po_port);
    }
    return ok;
}

const nvs_config_t *nvs_config_get(void)
{
    return s_loaded ? &s_cfg : NULL;
}

void nvs_config_forget_wifi_pass(void)
{
    mbedtls_platform_zeroize(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
}
