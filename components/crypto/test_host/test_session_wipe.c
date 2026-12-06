/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_session_wipe.c - the two session installers, crypto_session_begin_v2
 * and crypto_derive_session_key, called with no crypto_session_reset first.
 * Host only, against the real crypto.c and the real mbedtls sources.
 *
 * crypto.c is #included (CRYPTO_C, set by run.sh to CRYPTO_SRC) rather than
 * linked, so the key buffers and counters, all file-static, can be read. No
 * public call can see them: every read is gated by the session mode.
 *
 * Each installer must zero the other mode's keys and counters and any tunnel
 * in the same critical section that installs its own keys:
 *   v2 + tunnel, then derive_session_key: no v2 key, counter or tunnel field;
 *   v1, then begin_v2: no v1 session_key, both counters at 0;
 *   v2 + tunnel, then begin_v2: no tunnel key or counter of the old tunnel.
 * And an installer that fails (HKDF failure injected through --wrap) leaves
 * the previous session untouched: it fails before taking the lock.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include CRYPTO_C

/* ---- HKDF failure injection (one call each) ------------------------- */
static int g_fail_extract, g_fail_hkdf;

int __real_mbedtls_hkdf_extract(const mbedtls_md_info_t *md, const unsigned char *salt,
                                size_t salt_len, const unsigned char *ikm, size_t ikm_len,
                                unsigned char *prk);
int __wrap_mbedtls_hkdf_extract(const mbedtls_md_info_t *md, const unsigned char *salt,
                                size_t salt_len, const unsigned char *ikm, size_t ikm_len,
                                unsigned char *prk)
{
    if (g_fail_extract) { g_fail_extract = 0; return MBEDTLS_ERR_HKDF_BAD_INPUT_DATA; }
    return __real_mbedtls_hkdf_extract(md, salt, salt_len, ikm, ikm_len, prk);
}

int __real_mbedtls_hkdf(const mbedtls_md_info_t *md, const unsigned char *salt, size_t salt_len,
                        const unsigned char *ikm, size_t ikm_len, const unsigned char *info,
                        size_t info_len, unsigned char *okm, size_t okm_len);
int __wrap_mbedtls_hkdf(const mbedtls_md_info_t *md, const unsigned char *salt, size_t salt_len,
                        const unsigned char *ikm, size_t ikm_len, const unsigned char *info,
                        size_t info_len, unsigned char *okm, size_t okm_len)
{
    if (g_fail_hkdf) { g_fail_hkdf = 0; return MBEDTLS_ERR_HKDF_BAD_INPUT_DATA; }
    return __real_mbedtls_hkdf(md, salt, salt_len, ikm, ikm_len, info, info_len, okm, okm_len);
}

/* ---- helpers --------------------------------------------------------- */
static int g_failures;
#define CHECK(cond, ...) do { if (cond) { printf("  ok   "); } else { printf("  FAIL "); g_failures++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static bool zero(const uint8_t k[KEY_LEN])
{
    for (int i = 0; i < KEY_LEN; i++) if (k[i]) return false;
    return true;
}

static bool v2_keys_zero(void)
{
    return zero(k_ack) && zero(k_c2s) && zero(k_s2c) && zero(k_tun_root) && zero(k_module)
        && s_tx_ctr == 0 && s_rx_ctr == 0;
}

static bool v2_keys_set(void)
{
    return !zero(k_ack) && !zero(k_c2s) && !zero(k_s2c) && !zero(k_tun_root) && !zero(k_module);
}

static bool tunnel_zero(void)
{
    return !s_tun_active && zero(k_tun_c2s) && zero(k_tun_s2c) && s_tun_tx == 0 && s_tun_rx == 0;
}

/* A live v2 session with a live tunnel, every counter moved off 0. */
static void v2_with_tunnel(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t p[4] = "abc", f[64];
    crypto_session_reset();
    if (!crypto_session_begin_v2(a, b) || crypto_tun_begin(a, b) != 0) {
        printf("  FAIL setup: no v2 session with a tunnel\n"); g_failures++; return;
    }
    crypto_seal(p, 3, f, sizeof f);
    crypto_tun_seal(p, 3, f, sizeof f);
    s_rx_ctr = 5; s_tun_rx = 7;    /* as if frames had been received */
    if (s_tx_ctr == 0 || s_tun_tx == 0 || !s_tun_active) {
        printf("  FAIL setup: counters or tunnel not live\n"); g_failures++;
    }
}

int main(void)
{
    if (!crypto_init()) { printf("FAIL: crypto_init\n"); return 2; }

    uint8_t a[32], b[32];
    esp_fill_random(a, sizeof a);
    esp_fill_random(b, sizeof b);

    printf("[1] v2 + tunnel, then derive_session_key with no reset\n");
    v2_with_tunnel(a, b);
    uint64_t gen = s_sess_gen;
    bool ok = crypto_derive_session_key(a, b);
    CHECK(ok && s_mode == CRYPTO_SESSION_V1 && !zero(session_key) && s_sess_gen == gen + 1,
          "v1 session installed, generation bumped");
    CHECK(v2_keys_zero(), "no v2 key or counter left (ack/c2s/s2c/tun_root/module, tx/rx)");
    CHECK(tunnel_zero(), "no tunnel key, counter or flag left");

    printf("[2] v1, then begin_v2 with no reset\n");
    crypto_session_reset();
    crypto_derive_session_key(a, b);
    gen = s_sess_gen;
    ok = crypto_session_begin_v2(a, b);
    CHECK(ok && s_mode == CRYPTO_SESSION_V2 && v2_keys_set() && s_sess_gen == gen + 1,
          "v2 session installed, generation bumped");
    CHECK(zero(session_key), "v1 session_key is zero");
    CHECK(s_tx_ctr == 0 && s_rx_ctr == 0, "both channel counters at 0");

    printf("[3] v2 + tunnel, then begin_v2 again with no reset\n");
    v2_with_tunnel(a, b);
    ok = crypto_session_begin_v2(b, a);
    CHECK(ok && s_mode == CRYPTO_SESSION_V2 && v2_keys_set() && s_tx_ctr == 0 && s_rx_ctr == 0,
          "new v2 session installed, counters at 0");
    CHECK(tunnel_zero(), "old tunnel keys, counters and flag are zero");

    printf("[4] a failing installer leaves the previous session as it was\n");
    v2_with_tunnel(a, b);
    uint8_t c2s[KEY_LEN], tun[KEY_LEN];
    memcpy(c2s, k_c2s, KEY_LEN); memcpy(tun, k_tun_c2s, KEY_LEN);
    uint64_t tx = s_tx_ctr, ttx = s_tun_tx;
    gen = s_sess_gen;
    g_fail_hkdf = 1;
    ok = crypto_derive_session_key(b, a);
    CHECK(!ok && g_fail_hkdf == 0 && s_mode == CRYPTO_SESSION_V2 && s_sess_gen == gen
          && memcmp(c2s, k_c2s, KEY_LEN) == 0 && memcmp(tun, k_tun_c2s, KEY_LEN) == 0
          && s_tx_ctr == tx && s_tun_tx == ttx && s_tun_active && zero(session_key),
          "derive_session_key with HKDF failing: v2 session and tunnel unchanged");
    g_fail_extract = 1;
    ok = crypto_session_begin_v2(b, a);
    CHECK(!ok && g_fail_extract == 0 && s_mode == CRYPTO_SESSION_V2 && s_sess_gen == gen
          && memcmp(c2s, k_c2s, KEY_LEN) == 0 && memcmp(tun, k_tun_c2s, KEY_LEN) == 0
          && s_tx_ctr == tx && s_tun_tx == ttx && s_tun_active,
          "begin_v2 with HKDF-Extract failing: v2 session and tunnel unchanged");

    crypto_session_reset();
    printf("== %s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
           g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
