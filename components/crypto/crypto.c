/* SPDX-License-Identifier: GPL-3.0-only */
// crypto.c - ChaCha20-Poly1305 AEAD with HKDF key derivation
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "nvs_flash.h"
#include "nvs.h"

#include <errno.h>

#include "mbedtls/chachapoly.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"

#include "crypto.h"
#include "espm_verify.h"
#ifdef CONFIG_ESPM_STORE_ENABLE
#include "espm_certs.h"
#endif

static const char *TAG = "CRYPTO";

/* Device ID resolved at crypto_init() time (fctry NVS or CONFIG_DEVICE_ID fallback).
 * Used as HKDF salt AND in the HELLO handshake so C3PO can look up the key. */
static char s_device_id[64] = {0};

const char *crypto_device_id(void)
{
    return s_device_id[0] ? s_device_id : CONFIG_DEVICE_ID;
}

#define NONCE_LEN   12
#define TAG_LEN     16
#define KEY_LEN     32
#define CTR_LEN     8
#define OVERHEAD    (NONCE_LEN + TAG_LEN)   /* 28 bytes, random-nonce (v1) layout */
#define V2_OVERHEAD (CTR_LEN + TAG_LEN)     /* 24 bytes, counter (v2) layout      */

static uint8_t derived_key[KEY_LEN];  /* C2 transport root - static per-device, set once at boot, NEVER mutated after */
static uint8_t cfg_key[KEY_LEN];      /* NVS config key    */
static bool    crypto_ready = false;

/* Session state, selected by the handshake. All of it is written by c3po_task
 * (reset and derive around a handshake) and read by every task that seals or
 * opens a frame. Everything below is touched only under s_key_mux, and the
 * seal/open paths work on a private copy of the selected key, so a frame is
 * sealed under one whole key, never a half-cleared one.
 *
 * derived_key only bootstraps the handshake (message 2 and, on the v1 path, the
 * ACK). It is never a fallback for the channel: with no session, seal/open
 * refuse. */
static crypto_session_mode_t s_mode = CRYPTO_SESSION_NONE;

static uint8_t session_key[KEY_LEN];  /* v1: both directions, module too */

static uint8_t k_ack[KEY_LEN];        /* v2: handshake ACK                       */
static uint8_t k_c2s[KEY_LEN];        /* v2: main channel, device -> server      */
static uint8_t k_s2c[KEY_LEN];        /* v2: main channel, server -> device      */
static uint8_t k_tun_root[KEY_LEN];   /* v2: tunnel key root, never seen by a module */
static uint8_t k_module[KEY_LEN];     /* v2: crypto_encrypt/decrypt syscalls     */
static uint64_t s_tx_ctr;             /* v2: next c2s send counter               */
static uint64_t s_rx_ctr;             /* v2: next expected s2c receive counter   */

static bool     s_tun_active;         /* a tunnel session is derived and live    */
static uint8_t  k_tun_c2s[KEY_LEN];   /* tunnel: device -> server                */
static uint8_t  k_tun_s2c[KEY_LEN];   /* tunnel: server -> device                */
static uint64_t s_tun_tx;             /* tunnel: next send counter               */
static uint64_t s_tun_rx;             /* tunnel: next expected receive counter   */

/* Main session generation: bumped by every write of s_mode (reset, v2 begin,
 * v1 derive). crypto_tun_begin derives outside the lock from a copy of
 * k_tun_root and installs its keys only if the generation it read is still
 * the current one, so a tunnel never outlives the session it came from. */
static uint64_t s_sess_gen;

static portMUX_TYPE s_key_mux = portMUX_INITIALIZER_UNLOCKED;

crypto_session_mode_t crypto_session_mode(void)
{
    portENTER_CRITICAL(&s_key_mux);
    crypto_session_mode_t m = s_mode;
    portEXIT_CRITICAL(&s_key_mux);
    return m;
}

/* Big-endian helpers for the 8-byte frame counter. */
static void put_be64(uint8_t out[8], uint64_t v)
{
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(v >> (56 - 8 * i));
}

static uint64_t get_be64(const uint8_t in[8])
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | in[i];
    return v;
}

/* HKDF-Expand one 32-byte key from a pseudo-random key, with an ASCII info. */
static int hkdf_expand_key(const uint8_t prk[KEY_LEN], const char *info, uint8_t out[KEY_LEN])
{
    return mbedtls_hkdf_expand(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                               prk, KEY_LEN,
                               (const uint8_t *)info, strlen(info),
                               out, KEY_LEN);
}

/* One AEAD seal: nonce[NONCE_LEN] || ct || tag written to out, caller sized. */
static int aead_seal(const uint8_t key[KEY_LEN], const uint8_t nonce[NONCE_LEN],
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *plain, size_t plain_len,
                     uint8_t *ct, uint8_t *tag)
{
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    mbedtls_chachapoly_setkey(&ctx, key);
    int ret = mbedtls_chachapoly_encrypt_and_tag(&ctx, plain_len, nonce,
                                                 aad, aad_len, plain, ct, tag);
    mbedtls_chachapoly_free(&ctx);
    return ret;
}

static int aead_open(const uint8_t key[KEY_LEN], const uint8_t nonce[NONCE_LEN],
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *ct, size_t ct_len,
                     const uint8_t *tag, uint8_t *out)
{
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    mbedtls_chachapoly_setkey(&ctx, key);
    int ret = mbedtls_chachapoly_auth_decrypt(&ctx, ct_len, nonce,
                                              aad, aad_len, tag, ct, out);
    mbedtls_chachapoly_free(&ctx);
    return ret;
}

/* ============================================================
 * crypto_init - read master key from factory NVS, derive via HKDF
 * ============================================================ */
bool crypto_init(void)
{
    esp_err_t err;

    /* 1) Init the factory NVS partition */
    err = nvs_flash_init_partition("fctry");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init_partition(fctry) failed: %s",
                 esp_err_to_name(err));
        return false;
    }

    /* 2) Open the crypto namespace (read-only) */
    nvs_handle_t handle;
    err = nvs_open_from_partition(
        "fctry",
        CONFIG_CRYPTO_FCTRY_NS,
        NVS_READONLY,
        &handle
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open_from_partition(fctry/%s) failed: %s",
                 CONFIG_CRYPTO_FCTRY_NS, esp_err_to_name(err));
        return false;
    }

    /* 3) Read master key + device_id from fctry before closing the handle */
    uint8_t master_key[KEY_LEN];
    size_t  mk_len = sizeof(master_key);

    err = nvs_get_blob(handle, CONFIG_CRYPTO_FCTRY_KEY, master_key, &mk_len);
    if (err != ESP_OK || mk_len != KEY_LEN) {
        ESP_LOGE(TAG, "nvs_get_blob(%s) failed: %s (len=%u) - provision with copland!",
                 CONFIG_CRYPTO_FCTRY_KEY, esp_err_to_name(err),
                 (unsigned)mk_len);
        nvs_close(handle);
        mbedtls_platform_zeroize(master_key, sizeof(master_key));
        return false;
    }

    /* Read device_id written by Copland at provisioning time.
     * Used as HKDF salt so cfg_key derivation is independent of the
     * compiled-in CONFIG_DEVICE_ID - universal release binaries work
     * with any device_id assigned at provisioning time. */
    size_t did_len = sizeof(s_device_id);
    err = nvs_get_str(handle, "device_id", s_device_id, &did_len);
    nvs_close(handle);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        /* A device_id is provisioned but unreadable (too long for the
         * buffer, or corrupt): deriving with the CONFIG_DEVICE_ID salt
         * would give keys the server does not have. Refuse instead. */
        ESP_LOGE(TAG, "fctry device_id unreadable: %s (max %u chars) - re-provision",
                 esp_err_to_name(err), (unsigned)(sizeof(s_device_id) - 1));
        s_device_id[0] = '\0';
        mbedtls_platform_zeroize(master_key, sizeof(master_key));
        return false;
    }
    if (err != ESP_OK) s_device_id[0] = '\0';

    const char *salt = crypto_device_id();

    if (s_device_id[0] != '\0') {
        ESP_LOGI(TAG, "HKDF salt: fctry device_id = %s", salt);
    } else {
        ESP_LOGW(TAG, "HKDF salt: fallback to CONFIG_DEVICE_ID = '%s'", salt);
    }

    /* 4) HKDF-SHA256: derive keys */
    const char *info = "espilon-c2-v1";

    int ret = mbedtls_hkdf(
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
        (const uint8_t *)salt, strlen(salt),
        master_key, KEY_LEN,
        (const uint8_t *)info, strlen(info),
        derived_key, KEY_LEN
    );

    /* Derive NVS config key (wifi/server params) before wiping master key */
    const char *cfg_info = "espilon-cfg-v1";
    int cfg_ret = mbedtls_hkdf(
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
        (const uint8_t *)salt, strlen(salt),
        master_key, KEY_LEN,
        (const uint8_t *)cfg_info, strlen(cfg_info),
        cfg_key, KEY_LEN
    );

    /* Derive the espm signing key before wiping the master key. Without it,
     * espm_verify_blob() refuses every blob it is asked to check: the boot
     * reload of persisted modules always asks, and mod_load asks when
     * CONFIG_ESPM_VERIFY_ENABLE is set, as in every release build. */
    if (espm_verify_init(master_key, KEY_LEN) != ESPM_OK) {
#ifdef CONFIG_ESPM_VERIFY_ENABLE
        ESP_LOGW(TAG, "espm_verify_init failed - every module load will be refused");
#else
        ESP_LOGW(TAG, "espm_verify_init failed - persisted modules will be refused at boot");
#endif
    }

#ifdef CONFIG_ESPM_STORE_ENABLE
    /* Wrapping key of the certificate store. On failure the store keeps no
     * key, and espm_certs_write_key / espm_certs_read_key refuse every call:
     * private keys are never stored unwrapped. */
    if (espm_certs_init(master_key, KEY_LEN) != ESPM_OK)
        ESP_LOGW(TAG, "espm_certs_init failed - private key storage refused");
#endif

    /* Wipe master key from RAM immediately */
    mbedtls_platform_zeroize(master_key, sizeof(master_key));

    if (ret != 0 || cfg_ret != 0) {
        ESP_LOGE(TAG, "HKDF failed (transport %d, cfg %d)", ret, cfg_ret);
        mbedtls_platform_zeroize(derived_key, sizeof(derived_key));
        mbedtls_platform_zeroize(cfg_key, sizeof(cfg_key));
        return false;
    }

    crypto_ready = true;
    ESP_LOGI(TAG, "Crypto ready (ChaCha20-Poly1305 + HKDF)");
    return true;
}

/* ============================================================
 * Session lifecycle
 * ============================================================ */
/* Zero every key and counter of both modes and of the tunnel, and mark no
 * session. Caller holds s_key_mux. The reset and both installers run it, so a
 * v1 session never starts with v2 or tunnel keys left in RAM, a v2 session
 * never starts with the v1 session_key or an old tunnel, whatever the caller
 * did before. The caller bumps s_sess_gen. */
static void session_wipe_locked(void)
{
    s_mode = CRYPTO_SESSION_NONE;
    memset(session_key, 0, sizeof(session_key));
    memset(k_ack, 0, sizeof(k_ack));
    memset(k_c2s, 0, sizeof(k_c2s));
    memset(k_s2c, 0, sizeof(k_s2c));
    memset(k_tun_root, 0, sizeof(k_tun_root));
    memset(k_module, 0, sizeof(k_module));
    s_tx_ctr = 0;
    s_rx_ctr = 0;
    s_tun_active = false;
    memset(k_tun_c2s, 0, sizeof(k_tun_c2s));
    memset(k_tun_s2c, 0, sizeof(k_tun_s2c));
    s_tun_tx = 0;
    s_tun_rx = 0;
}

void crypto_session_reset(void)
{
    portENTER_CRITICAL(&s_key_mux);
    session_wipe_locked();
    s_sess_gen++;
    portEXIT_CRITICAL(&s_key_mux);
}

bool crypto_session_begin_v2(const uint8_t *device_nonce, const uint8_t *server_nonce)
{
    if (!crypto_ready || !device_nonce || !server_nonce) return false;

    uint8_t salt[64];  /* device_nonce[32] || server_nonce[32] */
    memcpy(salt, device_nonce, 32);
    memcpy(salt + 32, server_nonce, 32);

    uint8_t prk[KEY_LEN];
    int ret = mbedtls_hkdf_extract(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                                   salt, sizeof(salt),
                                   derived_key, KEY_LEN, prk);
    mbedtls_platform_zeroize(salt, sizeof(salt));
    if (ret != 0) {
        mbedtls_platform_zeroize(prk, sizeof(prk));
        ESP_LOGE(TAG, "v2 session extract failed (%d)", ret);
        return false;
    }

    uint8_t ka[KEY_LEN], kc[KEY_LEN], ks[KEY_LEN], kt[KEY_LEN], km[KEY_LEN];
    ret  = hkdf_expand_key(prk, "espilon-v2/ack",      ka);
    ret |= hkdf_expand_key(prk, "espilon-v2/c2s",      kc);
    ret |= hkdf_expand_key(prk, "espilon-v2/s2c",      ks);
    ret |= hkdf_expand_key(prk, "espilon-v2/tun-root", kt);
    ret |= hkdf_expand_key(prk, "espilon-v2/module",   km);
    mbedtls_platform_zeroize(prk, sizeof(prk));
    if (ret != 0) {
        mbedtls_platform_zeroize(ka, sizeof(ka)); mbedtls_platform_zeroize(kc, sizeof(kc));
        mbedtls_platform_zeroize(ks, sizeof(ks)); mbedtls_platform_zeroize(kt, sizeof(kt));
        mbedtls_platform_zeroize(km, sizeof(km));
        ESP_LOGE(TAG, "v2 session expand failed");
        return false;
    }

    portENTER_CRITICAL(&s_key_mux);
    session_wipe_locked();  /* v1 session_key, old tunnel, both counters: 0 */
    memcpy(k_ack, ka, KEY_LEN);
    memcpy(k_c2s, kc, KEY_LEN);
    memcpy(k_s2c, ks, KEY_LEN);
    memcpy(k_tun_root, kt, KEY_LEN);
    memcpy(k_module, km, KEY_LEN);
    s_mode = CRYPTO_SESSION_V2;
    s_sess_gen++;           /* a tunnel still deriving in tun_begin installs nothing */
    portEXIT_CRITICAL(&s_key_mux);

    mbedtls_platform_zeroize(ka, sizeof(ka)); mbedtls_platform_zeroize(kc, sizeof(kc));
    mbedtls_platform_zeroize(ks, sizeof(ks)); mbedtls_platform_zeroize(kt, sizeof(kt));
    mbedtls_platform_zeroize(km, sizeof(km));
    ESP_LOGI(TAG, "v2 session keys established");
    return true;
}

bool crypto_session_ack_verify_v2(const uint8_t *ack_in, size_t ack_len,
                                  const uint8_t *id_blob, size_t id_blob_len)
{
    if (!crypto_ready || !ack_in || !id_blob) return false;
    /* plaintext is exactly "OK2" (3) || SHA256 (32) */
    if (ack_len != (size_t)(3 + 32 + TAG_LEN)) return false;

    uint8_t key[KEY_LEN];
    portENTER_CRITICAL(&s_key_mux);
    bool v2 = (s_mode == CRYPTO_SESSION_V2);
    if (v2) memcpy(key, k_ack, KEY_LEN);
    portEXIT_CRITICAL(&s_key_mux);
    if (!v2) return false;

    const uint8_t nonce[NONCE_LEN] = {0};
    const uint8_t *ct  = ack_in;
    size_t         ct_len = 3 + 32;
    const uint8_t *tag = ack_in + ct_len;
    uint8_t pt[3 + 32];

    int ret = aead_open(key, nonce, NULL, 0, ct, ct_len, tag, pt);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) {
        mbedtls_platform_zeroize(pt, sizeof(pt));
        return false;
    }

    uint8_t h[32];
    mbedtls_sha256(id_blob, id_blob_len, h, 0);
    bool ok = (memcmp(pt, "OK2", 3) == 0) && (memcmp(pt + 3, h, 32) == 0);
    mbedtls_platform_zeroize(pt, sizeof(pt));
    mbedtls_platform_zeroize(h, sizeof(h));
    return ok;
}

bool crypto_derive_session_key(const uint8_t *device_nonce, const uint8_t *server_nonce)
{
    if (!crypto_ready || !device_nonce || !server_nonce) return false;

    uint8_t salt[64];  /* device_nonce[32] || server_nonce[32] */
    memcpy(salt, device_nonce, 32);
    memcpy(salt + 32, server_nonce, 32);

    const char *info = "espilon-session-v1";
    uint8_t fresh[KEY_LEN];
    int ret = mbedtls_hkdf(
        mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
        salt, sizeof(salt),
        derived_key, KEY_LEN,             /* IKM: immutable per-device key */
        (const uint8_t *)info, strlen(info),
        fresh, KEY_LEN
    );
    mbedtls_platform_zeroize(salt, sizeof(salt));

    if (ret != 0) {
        mbedtls_platform_zeroize(fresh, sizeof(fresh));
        ESP_LOGE(TAG, "session key derivation failed (%d)", ret);
        return false;
    }

    portENTER_CRITICAL(&s_key_mux);
    session_wipe_locked();  /* every v2 key, counter and tunnel field: 0 */
    memcpy(session_key, fresh, KEY_LEN);
    s_mode = CRYPTO_SESSION_V1;
    s_sess_gen++;
    portEXIT_CRITICAL(&s_key_mux);
    mbedtls_platform_zeroize(fresh, sizeof(fresh));
    ESP_LOGI(TAG, "v1 session key established");
    return true;
}

/* ============================================================
 * Handshake sealing with the static per-device key (derived_key)
 * ============================================================ */
int crypto_hs_seal(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !plain || plain_len == 0 || !out) return -1;
    /* Past this bound plain_len + OVERHEAD wraps to a small value, passes the
     * out_cap check, and the AEAD runs off both buffers. */
    if (plain_len > SIZE_MAX - OVERHEAD) return -1;
    size_t needed = plain_len + OVERHEAD;
    if (out_cap < needed) return -1;

    esp_fill_random(out, NONCE_LEN);
    int ret = aead_seal(derived_key, out, NULL, 0, plain, plain_len,
                        out + NONCE_LEN, out + NONCE_LEN + plain_len);
    if (ret != 0) {
        ESP_LOGE(TAG, "handshake seal failed (%d)", ret);
        return -1;
    }
    return (int)needed;
}

int crypto_hs_open_v1(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !in || in_len < OVERHEAD || !out) return -1;
    size_t ct_len = in_len - OVERHEAD;
    if (out_cap < ct_len) return -1;

    int ret = aead_open(derived_key, in, NULL, 0,
                        in + NONCE_LEN, ct_len, in + NONCE_LEN + ct_len, out);
    if (ret != 0) return -1;
    return (int)ct_len;
}

/* ============================================================
 * Send counters (v2 main channel and tunnel)
 *
 * A counter is the nonce tail under a fixed per-session key, so a value must
 * never be sealed twice. The send path therefore reads AND advances its
 * counter in the same s_key_mux section as the key copy (reservation), and
 * only then seals, outside the lock, with the value it reserved. Two
 * concurrent sealers always get two different counters.
 *
 * Every refusal that can be decided before sealing (no session, output too
 * small, frame too big) is decided before the reservation and consumes
 * nothing. A reserved counter is consumed whatever the AEAD then returns: it
 * is never handed out again, because a seal that failed half way may already
 * have produced keystream under it. Neither receiver accepts a gap (strict
 * last + 1), so after such a failure the peer closes on the next frame (main
 * channel), or the tunnel is invalidated right away (crypto_tun_seal).
 *
 * Wire ORDER is still the caller's job: the receiver also refuses a counter
 * that arrives early, so seal-then-write must be serialised (net_send_sealed
 * holds sock_mutex; mod_network seals from its single tunnel task).
 * ============================================================ */

/* ============================================================
 * Main C2 channel: crypto_seal / crypto_open
 * ============================================================ */
int crypto_seal(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !plain || plain_len == 0 || !out) return -1;
    /* OVERHEAD >= V2_OVERHEAD: past this bound either sum below would wrap
     * to a small value and pass the out_cap check. */
    if (plain_len > SIZE_MAX - OVERHEAD) return -1;

    const size_t v2_needed = CTR_LEN + plain_len + TAG_LEN;
    const size_t v1_needed = plain_len + OVERHEAD;

    crypto_session_mode_t mode;
    bool     fits = false;
    uint8_t  key[KEY_LEN];
    uint64_t ctr = 0;
    portENTER_CRITICAL(&s_key_mux);
    mode = s_mode;
    if (mode == CRYPTO_SESSION_V2) {
        fits = (out_cap >= v2_needed);
        if (fits) { memcpy(key, k_c2s, KEY_LEN); ctr = s_tx_ctr++; }   /* reserve */
    } else if (mode == CRYPTO_SESSION_V1) {
        fits = (out_cap >= v1_needed);
        if (fits) memcpy(key, session_key, KEY_LEN);
    }
    portEXIT_CRITICAL(&s_key_mux);

    if (mode == CRYPTO_SESSION_NONE || !fits) return -1;   /* nothing reserved */

    if (mode == CRYPTO_SESSION_V2) {
        put_be64(out, ctr);                 /* ctr[8] = AAD and nonce tail */
        uint8_t nonce[NONCE_LEN] = {0};
        memcpy(nonce + 4, out, CTR_LEN);    /* 0x00000000 || ctr */

        int ret = aead_seal(key, nonce, out, CTR_LEN, plain, plain_len,
                            out + CTR_LEN, out + CTR_LEN + plain_len);
        mbedtls_platform_zeroize(key, sizeof(key));
        /* On failure ctr stays consumed (see "Send counters" above). */
        if (ret != 0) { ESP_LOGE(TAG, "seal failed (%d)", ret); return -1; }
        return (int)v2_needed;
    }

    /* v1 */
    esp_fill_random(out, NONCE_LEN);
    int ret = aead_seal(key, out, NULL, 0, plain, plain_len,
                        out + NONCE_LEN, out + NONCE_LEN + plain_len);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) { ESP_LOGE(TAG, "v1 seal failed (%d)", ret); return -1; }
    return (int)v1_needed;
}

int crypto_open(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !in || !out) return -1;

    crypto_session_mode_t mode;
    uint8_t  key[KEY_LEN];
    uint64_t expected = 0;
    portENTER_CRITICAL(&s_key_mux);
    mode = s_mode;
    if (mode == CRYPTO_SESSION_V2) { memcpy(key, k_s2c, KEY_LEN); expected = s_rx_ctr; }
    else if (mode == CRYPTO_SESSION_V1) { memcpy(key, session_key, KEY_LEN); }
    portEXIT_CRITICAL(&s_key_mux);

    if (mode == CRYPTO_SESSION_NONE) return -1;

    if (mode == CRYPTO_SESSION_V2) {
        if (in_len < (size_t)V2_OVERHEAD) { mbedtls_platform_zeroize(key, sizeof(key)); return -1; }
        size_t ct_len = in_len - V2_OVERHEAD;
        if (out_cap < ct_len) { mbedtls_platform_zeroize(key, sizeof(key)); return -1; }

        uint64_t ctr = get_be64(in);
        if (ctr != expected) { mbedtls_platform_zeroize(key, sizeof(key)); return -1; }

        uint8_t nonce[NONCE_LEN] = {0};
        memcpy(nonce + 4, in, CTR_LEN);
        int ret = aead_open(key, nonce, in, CTR_LEN,
                            in + CTR_LEN, ct_len, in + CTR_LEN + ct_len, out);
        mbedtls_platform_zeroize(key, sizeof(key));
        if (ret != 0) return -1;

        portENTER_CRITICAL(&s_key_mux);
        if (s_mode == CRYPTO_SESSION_V2 && s_rx_ctr == ctr) s_rx_ctr = ctr + 1;
        portEXIT_CRITICAL(&s_key_mux);
        return (int)ct_len;
    }

    /* v1 */
    if (in_len < (size_t)OVERHEAD) { mbedtls_platform_zeroize(key, sizeof(key)); return -1; }
    size_t ct_len = in_len - OVERHEAD;
    if (out_cap < ct_len) { mbedtls_platform_zeroize(key, sizeof(key)); return -1; }
    int ret = aead_open(key, in, NULL, 0,
                        in + NONCE_LEN, ct_len, in + NONCE_LEN + ct_len, out);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) return -1;
    return (int)ct_len;
}

/* ============================================================
 * Module-facing syscalls (ESPM crypto_encrypt / crypto_decrypt)
 *
 * v2 uses the dedicated module key; v1 uses session_key. No session: refuse.
 * These never touch the main channel counters.
 * Layout: nonce[12] || ciphertext || tag[16].
 * ============================================================ */
static bool module_key_copy(uint8_t out[KEY_LEN])
{
    bool ok = false;
    portENTER_CRITICAL(&s_key_mux);
    if (s_mode == CRYPTO_SESSION_V2)      { memcpy(out, k_module, KEY_LEN); ok = true; }
    else if (s_mode == CRYPTO_SESSION_V1) { memcpy(out, session_key, KEY_LEN); ok = true; }
    portEXIT_CRITICAL(&s_key_mux);
    return ok;
}

int crypto_encrypt(const uint8_t *plain, size_t plain_len,
                   uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !plain || plain_len == 0 || !out) return -1;
    /* A module chooses plain_len: past this bound the sum below wraps, passes
     * the out_cap check, and the AEAD runs off both buffers. */
    if (plain_len > SIZE_MAX - OVERHEAD) return -1;
    size_t needed = plain_len + OVERHEAD;
    if (out_cap < needed) return -1;

    uint8_t key[KEY_LEN];
    if (!module_key_copy(key)) return -1;   /* no session: no fallback to derived_key */

    esp_fill_random(out, NONCE_LEN);
    int ret = aead_seal(key, out, NULL, 0, plain, plain_len,
                        out + NONCE_LEN, out + NONCE_LEN + plain_len);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) { ESP_LOGE(TAG, "module encrypt failed (%d)", ret); return -1; }
    return (int)needed;
}

int crypto_decrypt(const uint8_t *in, size_t in_len,
                   uint8_t *out, size_t out_cap)
{
    if (!crypto_ready || !in || in_len < (size_t)OVERHEAD || !out) return -1;
    size_t ct_len = in_len - OVERHEAD;
    if (out_cap < ct_len) return -1;

    uint8_t key[KEY_LEN];
    if (!module_key_copy(key)) return -1;

    int ret = aead_open(key, in, NULL, 0,
                        in + NONCE_LEN, ct_len, in + NONCE_LEN + ct_len, out);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) { ESP_LOGE(TAG, "module decrypt/auth failed (%d)", ret); return -1; }
    return (int)ct_len;
}

/* ============================================================
 * Encrypted tunnel (data keys derived from tun-root)
 * ============================================================ */
static void tun_invalidate(void)
{
    portENTER_CRITICAL(&s_key_mux);
    s_tun_active = false;
    portEXIT_CRITICAL(&s_key_mux);
}

int crypto_tun_begin(const uint8_t *dev_nonce, const uint8_t *srv_nonce)
{
    if (!crypto_ready || !dev_nonce || !srv_nonce) return -EINVAL;

    uint8_t  root[KEY_LEN];
    uint64_t gen;
    portENTER_CRITICAL(&s_key_mux);
    bool v2 = (s_mode == CRYPTO_SESSION_V2);
    gen = s_sess_gen;
    if (v2) memcpy(root, k_tun_root, KEY_LEN);
    portEXIT_CRITICAL(&s_key_mux);
    if (!v2) return -EPROTO;   /* no live v2 session: no tunnel */

    uint8_t salt[32];  /* dev_nonce[16] || srv_nonce[16] */
    memcpy(salt, dev_nonce, 16);
    memcpy(salt + 16, srv_nonce, 16);

    uint8_t prk[KEY_LEN];
    int ret = mbedtls_hkdf_extract(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                                   salt, sizeof(salt), root, KEY_LEN, prk);
    mbedtls_platform_zeroize(salt, sizeof(salt));
    mbedtls_platform_zeroize(root, sizeof(root));
    if (ret != 0) { mbedtls_platform_zeroize(prk, sizeof(prk)); return -EIO; }

    uint8_t kc[KEY_LEN], ks[KEY_LEN];
    ret  = hkdf_expand_key(prk, "espilon-v2/tun/c2s", kc);
    ret |= hkdf_expand_key(prk, "espilon-v2/tun/s2c", ks);
    mbedtls_platform_zeroize(prk, sizeof(prk));
    if (ret != 0) {
        mbedtls_platform_zeroize(kc, sizeof(kc));
        mbedtls_platform_zeroize(ks, sizeof(ks));
        return -EIO;
    }

    /* Install only into the session root came from. If it was reset or
     * replaced while we derived, kc/ks belong to a dead session: refuse, and
     * leave the tunnel down as that reset or new session set it. */
    portENTER_CRITICAL(&s_key_mux);
    bool same = (s_sess_gen == gen && s_mode == CRYPTO_SESSION_V2);
    if (same) {
        memcpy(k_tun_c2s, kc, KEY_LEN);
        memcpy(k_tun_s2c, ks, KEY_LEN);
        s_tun_tx = 0;
        s_tun_rx = 0;
        s_tun_active = true;
    }
    portEXIT_CRITICAL(&s_key_mux);

    mbedtls_platform_zeroize(kc, sizeof(kc));
    mbedtls_platform_zeroize(ks, sizeof(ks));
    return same ? 0 : -EPROTO;
}

int crypto_tun_seal(const void *plain, size_t plain_len, void *out, size_t out_cap)
{
    if (!plain || !out || plain_len == 0) return -EINVAL;

    /* body = what the len prefix covers. Compared on plain_len so a huge
     * plain_len cannot wrap body below the limit. */
    const bool   oversize = plain_len > (size_t)(0xFFFF - CTR_LEN - TAG_LEN);
    const size_t body     = CTR_LEN + plain_len + TAG_LEN;
    const size_t total    = 2 + body;

    uint8_t  key[KEY_LEN];
    uint64_t ctr = 0;
    portENTER_CRITICAL(&s_key_mux);
    bool act = s_tun_active;
    if (act && !oversize && out_cap >= total) {
        memcpy(key, k_tun_c2s, KEY_LEN);
        ctr = s_tun_tx++;                           /* reserve (see "Send counters") */
    }
    portEXIT_CRITICAL(&s_key_mux);
    /* Same refusal order as before; none of them reserved a counter. */
    if (!act) return -EPROTO;
    if (oversize) return -EMSGSIZE;
    if (out_cap < total) return -ENOSPC;

    uint8_t *o = (uint8_t *)out;
    o[0] = (uint8_t)(body >> 8);
    o[1] = (uint8_t)(body & 0xFF);
    put_be64(o + 2, ctr);

    uint8_t nonce[NONCE_LEN] = {0};
    memcpy(nonce + 4, o + 2, CTR_LEN);

    /* AAD = len[2] || ctr[8], exactly the first 10 output bytes. */
    int ret = aead_seal(key, nonce, o, 2 + CTR_LEN,
                        (const uint8_t *)plain, plain_len,
                        o + 2 + CTR_LEN, o + 2 + CTR_LEN + plain_len);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) {
        /* ctr is consumed and the server would see a gap: take the tunnel
         * down now, like a tun_open failure. The module must close. */
        tun_invalidate();
        return -EIO;
    }
    return (int)total;
}

int crypto_tun_open(const void *in, size_t in_len, void *out, size_t out_cap)
{
    if (!in || !out) return -EINVAL;

    uint8_t  key[KEY_LEN];
    uint64_t expected = 0;
    portENTER_CRITICAL(&s_key_mux);
    bool act = s_tun_active;
    if (act) { memcpy(key, k_tun_s2c, KEY_LEN); expected = s_tun_rx; }
    portEXIT_CRITICAL(&s_key_mux);
    if (!act) return -EPROTO;

    if (in_len < (size_t)V2_OVERHEAD || in_len > 0xFFFF) {
        mbedtls_platform_zeroize(key, sizeof(key)); tun_invalidate(); return -EINVAL;
    }
    size_t ct_len = in_len - V2_OVERHEAD;
    if (out_cap < ct_len) {
        mbedtls_platform_zeroize(key, sizeof(key)); tun_invalidate(); return -ENOSPC;
    }

    const uint8_t *p = (const uint8_t *)in;
    uint64_t ctr = get_be64(p);
    if (ctr != expected) {
        mbedtls_platform_zeroize(key, sizeof(key)); tun_invalidate(); return -EBADMSG;
    }

    /* AAD = len[2] || ctr[8]; len is in_len (the stripped prefix value). */
    uint8_t aad[2 + CTR_LEN];
    aad[0] = (uint8_t)(in_len >> 8);
    aad[1] = (uint8_t)(in_len & 0xFF);
    memcpy(aad + 2, p, CTR_LEN);

    uint8_t nonce[NONCE_LEN] = {0};
    memcpy(nonce + 4, p, CTR_LEN);

    int ret = aead_open(key, nonce, aad, sizeof(aad),
                        p + CTR_LEN, ct_len, p + CTR_LEN + ct_len, out);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) { tun_invalidate(); return -EBADMSG; }

    portENTER_CRITICAL(&s_key_mux);
    if (s_tun_active && s_tun_rx == ctr) s_tun_rx = ctr + 1;
    portEXIT_CRITICAL(&s_key_mux);
    return (int)ct_len;
}

/* ============================================================
 * Base64 encode
 * ============================================================ */
char *base64_encode(const unsigned char *input, size_t input_len)
{
    if (!input || input_len == 0) {
        ESP_LOGE(TAG, "Invalid input to base64_encode");
        return NULL;
    }

    size_t out_len = 4 * ((input_len + 2) / 3);
    char *out = (char *)malloc(out_len + 1);
    if (!out) {
        ESP_LOGE(TAG, "malloc failed in base64_encode");
        return NULL;
    }

    size_t written = 0;
    int ret = mbedtls_base64_encode(
        (unsigned char *)out,
        out_len + 1,
        &written,
        input,
        input_len
    );

    if (ret != 0) {
        ESP_LOGE(TAG, "base64 encode failed (%d)", ret);
        free(out);
        return NULL;
    }

    out[written] = '\0';
    return out;
}

/* ============================================================
 * Base64 decode
 * ============================================================ */
char *base64_decode(const char *input, size_t *output_len)
{
    if (!input || !output_len) {
        ESP_LOGE(TAG, "Invalid input to base64_decode");
        return NULL;
    }

    size_t in_len = strlen(input);
    size_t est_len = (in_len * 3) / 4;

    unsigned char *out = (unsigned char *)malloc(est_len + 1);
    if (!out) {
        ESP_LOGE(TAG, "malloc failed in base64_decode");
        return NULL;
    }

    int ret = mbedtls_base64_decode(
        out,
        est_len + 1,
        output_len,
        (const unsigned char *)input,
        in_len
    );

    if (ret != 0) {
        ESP_LOGE(TAG, "base64 decode failed (%d)", ret);
        free(out);
        return NULL;
    }

    out[*output_len] = '\0';
    return (char *)out;
}


/* ============================================================
 * crypto_decrypt_cfg - decrypt a config value stored in NVS
 *
 * Input layout (same as crypto_decrypt):
 *   nonce[12] || ciphertext[plain_len] || tag[16]
 *
 * Uses cfg_key (derived from master_key with info="espilon-cfg-v1")
 * instead of derived_key (the C2 transport key).
 * ============================================================ */
int crypto_decrypt_cfg(const uint8_t *in, size_t in_len,
                       uint8_t *out, size_t out_cap)
{
    if (!crypto_ready) return -1;
    if (!in || !out || in_len < (size_t)OVERHEAD) return -1;

    size_t ct_len = in_len - OVERHEAD;
    if (out_cap < ct_len) return -1;

    const uint8_t *nonce = in;
    const uint8_t *ct    = in + NONCE_LEN;
    const uint8_t *tag   = in + NONCE_LEN + ct_len;

    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    mbedtls_chachapoly_setkey(&ctx, cfg_key);

    int ret = mbedtls_chachapoly_auth_decrypt(
        &ctx, ct_len, nonce,
        NULL, 0,
        tag, ct, out);

    mbedtls_chachapoly_free(&ctx);

    if (ret != 0) {
        ESP_LOGE(TAG, "cfg decrypt failed (%d)", ret);
        return -1;
    }
    return (int)ct_len;
}

/* crypto_encrypt_cfg - encrypt a config value (used by tests/tools only)
 * Same layout as crypto_encrypt but with cfg_key. */
int crypto_encrypt_cfg(const uint8_t *plain, size_t plain_len,
                       uint8_t *out, size_t out_cap)
{
    if (!crypto_ready) return -1;
    if (!plain || plain_len == 0 || !out) return -1;

    size_t needed = plain_len + OVERHEAD;
    if (out_cap < needed) return -1;

    esp_fill_random(out, NONCE_LEN);

    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    mbedtls_chachapoly_setkey(&ctx, cfg_key);

    int ret = mbedtls_chachapoly_encrypt_and_tag(
        &ctx, plain_len, out,
        NULL, 0,
        plain,
        out + NONCE_LEN,
        out + NONCE_LEN + plain_len);

    mbedtls_chachapoly_free(&ctx);

    if (ret != 0) {
        ESP_LOGE(TAG, "cfg encrypt failed (%d)", ret);
        return -1;
    }
    return (int)needed;
}
