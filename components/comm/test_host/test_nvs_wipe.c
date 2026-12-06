/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * t_nvs_wipe - nvs_config.c leaves no cleartext config value behind.
 *
 * nvs_config.c is #included (NVS_CFG_C) to read its file-static s_cfg. NVS
 * and crypto_decrypt_cfg are faked: the fake decrypt writes a known
 * cleartext into the caller's buffer (read_decrypt's stack plain[]) and
 * records where. mbedtls_platform_zeroize records every wiped range
 * (stubs/zrec.h), so "was plain[] wiped" is answered by comparing addresses,
 * never by reading a dead stack frame.
 *
 * Checked:
 *  1. success: each of the four plain[] buffers is wiped after its decrypt.
 *  2. a decrypt that fails after writing: plain[] wiped.
 *  3. a value refused as too long after decryption: plain[] wiped.
 *  4. a rejected config: s_cfg all zero (the passphrase decrypted before
 *     the failing key is gone).
 *  5. nvs_config_forget_wifi_pass exists, zeroes wifi_pass with the
 *     non-elidable primitive, leaves the SSID.
 */
#include <stdio.h>
#include <string.h>
#include "zrec.h"

void nvs_config_forget_wifi_pass(void) __attribute__((weak));

#include NVS_CFG_C

static int failures;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

/* ---- fake NVS + decrypt ------------------------------------------------ */

typedef struct {
    const char *key;
    const char *clear;     /* what the fake decrypt writes */
    int         ret;       /* what it returns (-1 = auth failure) */
    size_t      enc_len;   /* blob length nvs_get_blob reports */
} fake_t;

static fake_t  s_fake[4];
static int     s_nfake;
static struct { uintptr_t p; size_t n; char key[16]; } s_dec[8];
static int     s_ndec;
static const char *s_cur_key;

const char *esp_err_to_name(esp_err_t c) { (void)c; return "ERR"; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h)
{ (void)ns; (void)m; *h = 1; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    for (int i = 0; i < s_nfake; i++) {
        if (strcmp(s_fake[i].key, key) != 0) continue;
        if (out) { if (*len < s_fake[i].enc_len) return ESP_FAIL;
                   memset(out, 0xEE, s_fake[i].enc_len); }
        *len = s_fake[i].enc_len;
        s_cur_key = s_fake[i].key;
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

int crypto_decrypt_cfg(const uint8_t *in, size_t in_len, uint8_t *out, size_t cap)
{
    (void)in; (void)in_len;
    for (int i = 0; i < s_nfake; i++) {
        if (strcmp(s_fake[i].key, s_cur_key) != 0) continue;
        size_t n = strlen(s_fake[i].clear);
        if (n > cap) n = cap;
        memcpy(out, s_fake[i].clear, n);
        if (s_ndec < 8) {
            s_dec[s_ndec].p = (uintptr_t)out; s_dec[s_ndec].n = n;
            snprintf(s_dec[s_ndec].key, sizeof(s_dec[0].key), "%s", s_cur_key);
            s_ndec++;
        }
        return s_fake[i].ret;
    }
    return -1;
}

static void setup(void)
{
    s_nfake = 0; s_ndec = 0; zrec_reset();
    memset(&s_cfg, 0, sizeof(s_cfg)); s_loaded = false;
}
static void add(const char *k, const char *clear, int ret)
{
    size_t n = strlen(clear);
    s_fake[s_nfake++] = (fake_t){ k, clear, ret, n + 28 };
}

static void check_plain_wiped(const char *what)
{
    for (int i = 0; i < s_ndec; i++)
        CHECK(zrec_covers((void *)s_dec[i].p, s_dec[i].n),
              "%s: plain[] of '%s' (%zu bytes) wiped", what, s_dec[i].key, s_dec[i].n);
}

static int all_zero(const void *p, size_t n)
{
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

int main(void)
{
    /* 1. success */
    setup();
    add("wifi_ssid", "lab-ssid", 8);
    add("wifi_pass", "S3cret-Passphrase", 17);
    add("c3po_server", "c3po.example", 12);
    add("c3po_port", "2626", 4);
    CHECK(nvs_config_load(), "success: config loads");
    CHECK(s_ndec == 4, "success: 4 decrypts seen (%d)", s_ndec);
    check_plain_wiped("success");

    /* 5. forget the passphrase (same loaded state) */
    void (*volatile forget)(void) = nvs_config_forget_wifi_pass;   /* weak: NULL if absent */
    CHECK(forget != NULL, "nvs_config_forget_wifi_pass exists");
    if (forget) {
        zrec_reset();
        forget();
        CHECK(all_zero(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass)), "forget: wifi_pass all zero");
        CHECK(zrec_covers(s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass)),
              "forget: wiped with mbedtls_platform_zeroize");
        CHECK(strcmp(s_cfg.wifi_ssid, "lab-ssid") == 0 && nvs_config_get() != NULL,
              "forget: SSID and loaded state kept");
    }

    /* 2. auth failure after a partial write, on the server key */
    setup();
    add("wifi_ssid", "lab-ssid", 8);
    add("wifi_pass", "S3cret-Passphrase", 17);
    add("c3po_server", "half-written", -1);
    add("c3po_port", "2626", 4);
    CHECK(!nvs_config_load(), "auth failure: config rejected");
    check_plain_wiped("auth failure");
    /* 4. rejected config: nothing left in s_cfg */
    CHECK(all_zero(&s_cfg, sizeof(s_cfg)), "auth failure: s_cfg all zero after rejection");
    CHECK(nvs_config_get() == NULL, "auth failure: nvs_config_get NULL");

    /* 3. decrypted value longer than its field (port field takes 7) while
     * the blob length looked fine: refused after decryption. */
    setup();
    add("wifi_ssid", "lab-ssid", 8);
    add("wifi_pass", "S3cret-Passphrase", 17);
    add("c3po_server", "c3po.example", 12);
    s_fake[s_nfake++] = (fake_t){ "c3po_port", "26262626262", 11, 2 + 28 };
    CHECK(!nvs_config_load(), "too long: config rejected");
    check_plain_wiped("too long");
    CHECK(all_zero(&s_cfg, sizeof(s_cfg)), "too long: s_cfg all zero after rejection");

    printf(failures ? "FAIL: %d failure(s)\n" : "PASS: 0 failure(s)\n", failures);
    return failures ? 1 : 0;
}
