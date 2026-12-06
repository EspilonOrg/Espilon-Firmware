/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host stubs for crypto.c: a factory NVS holding a fixed test master key and
 * no device_id (crypto_init falls back to CONFIG_DEVICE_ID), espm_verify_init
 * accepting, esp_fill_random from getrandom(2).
 */
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

#include "esp_random.h"
#include "espm_verify.h"
#include "nvs_flash.h"

static const uint8_t TEST_MASTER_KEY[32] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
};

const char *esp_err_to_name(esp_err_t code) { return code == ESP_OK ? "ESP_OK" : "ESP_ERR"; }

esp_err_t nvs_flash_init_partition(const char *label) { (void)label; return ESP_OK; }

esp_err_t nvs_open_from_partition(const char *part, const char *ns,
                                  nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)part; (void)ns; (void)mode;
    *out = 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h; (void)key;
    if (*len < sizeof(TEST_MASTER_KEY)) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(out, TEST_MASTER_KEY, sizeof(TEST_MASTER_KEY));
    *len = sizeof(TEST_MASTER_KEY);
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    (void)h; (void)key; (void)out; (void)len;
    return ESP_ERR_NVS_NOT_FOUND;
}

void nvs_close(nvs_handle_t h) { (void)h; }

espm_err_t espm_verify_init(const uint8_t *master_key, size_t key_len)
{
    (void)master_key; (void)key_len;
    return ESPM_OK;
}

void esp_fill_random(void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = getrandom(p, len, 0);
        if (n <= 0) abort();
        p   += n;
        len -= (size_t)n;
    }
}
