/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool        crypto_init(void);
const char *crypto_device_id(void);   /* device_id used as HKDF salt (from fctry or CONFIG_DEVICE_ID) */

/* Session state selected by the handshake. Both the main channel and the
 * module-facing syscalls read it to pick their key. */
typedef enum {
    CRYPTO_SESSION_NONE = 0,  /* no handshake completed: seal/open refuse */
    CRYPTO_SESSION_V1,        /* legacy: single session_key, random nonce, no counter */
    CRYPTO_SESSION_V2,        /* per-direction keys, explicit 8-byte counter, strict order */
} crypto_session_mode_t;

crypto_session_mode_t crypto_session_mode(void);

/* Clears every session key and counter. Call before each handshake attempt so
 * a stale session never bootstraps the next one. The static per-device key
 * (derived_key) and cfg_key are never touched by this. */
void  crypto_session_reset(void);

/* Handshake message 2: seal with the static per-device key (derived_key).
 * Output layout nonce[12] || ciphertext || tag[16]. Used for the identification
 * blob only; the main channel never uses derived_key. Returns plain_len + 28, or
 * -1. A refusal (not ready, out too small, a plain_len so large the frame length
 * would overflow) writes nothing to out. */
int   crypto_hs_seal(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap);

/* v1 ACK path: open a frame with the static per-device key (derived_key).
 * Input layout nonce[12] || ciphertext || tag[16]. */
int   crypto_hs_open_v1(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap);

/* v2 session: from the 32-byte handshake nonces derive the ack / c2s / s2c /
 * tun-root / module keys (HKDF-Extract salt = device_nonce||server_nonce over
 * derived_key, then one Expand per usage), reset both frame counters to 0 and
 * mark the session v2. Keys stay inside this component. On success, in the
 * same critical section, it first zeroes everything crypto_session_reset
 * zeroes (the v1 session_key, any tunnel). On failure the previous session is
 * left as it was. */
bool  crypto_session_begin_v2(const uint8_t *device_nonce, const uint8_t *server_nonce);

/* v2 ACK verify: AEAD(k_ack, nonce = 12 zero bytes, no AAD) over the frame must
 * open to "OK2" || SHA256(id_blob). id_blob is the base64-decoded message 2
 * (nonce||ciphertext||tag) the device sent. Requires an active v2 session. */
bool  crypto_session_ack_verify_v2(const uint8_t *ack_in, size_t ack_len,
                                   const uint8_t *id_blob, size_t id_blob_len);

/* v1 session (legacy): derive session_key (info "espilon-session-v1") from both
 * nonces over derived_key and mark the session v1. On success, in the same
 * critical section, it first zeroes everything crypto_session_reset zeroes
 * (every v2 key and counter, any tunnel). On failure the previous session is
 * left as it was. */
bool  crypto_derive_session_key(const uint8_t *device_nonce, const uint8_t *server_nonce);

/* Main C2 channel. v2: out/in = ctr[8, BE] || ciphertext || tag[16], nonce =
 * 0x00000000 || ctr, AAD = ctr, receive counter must be exactly last + 1
 * (crypto_open returns < 0 otherwise, the caller must close the connection).
 * v1: random-nonce layout nonce[12] || ciphertext || tag[16]. Both return < 0
 * with no session. The send counter is reserved (read and advanced in one
 * critical section) inside crypto_seal, so concurrent callers never share a
 * counter. A refusal (no session, out too small, a plain_len so large the frame
 * length would overflow) consumes nothing; a reserved counter stays consumed
 * even if the AEAD then fails, and the peer closes on the gap. The caller MUST
 * still serialise seal-then-write so the counter order
 * matches the wire order (net_send_sealed holds sock_mutex). */
int   crypto_seal(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap);
int   crypto_open(const uint8_t *in,    size_t in_len,    uint8_t *out, size_t out_cap);

/* Module-facing syscalls (exposed to ESPM). v2: key "espilon-v2/module",
 * random nonce, layout nonce[12] || ciphertext || tag[16] (v1 format kept).
 * v1: session_key. No session: refuse. These never touch the channel counters.
 * crypto_encrypt returns plain_len + 28, or -1. A refusal (no session, out too
 * small, a plain_len so large the frame length would overflow) writes nothing. */
int   crypto_encrypt(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap);
int   crypto_decrypt(const uint8_t *in,    size_t in_len,    uint8_t *out, size_t out_cap);

/* Encrypted tunnel. Keys derive from tun-root (so only a live v2 session can
 * open a tunnel) with salt = dev_nonce[16]||srv_nonce[16], info
 * "espilon-v2/tun/c2s" (device send) and "espilon-v2/tun/s2c" (device receive).
 * crypto_tun_begin resets both counters to 0 and returns 0, or < 0 with no v2
 * session; it returns -EPROTO and installs nothing if the main session was
 * reset or replaced while it derived (the keys would be the old session's).
 * crypto_tun_seal writes len[2,BE]||ctr[8]||ciphertext||tag[16] (AAD =
 * len||ctr), returns plain_len+26. Its send counter is reserved like
 * crypto_seal's: a refusal (-EINVAL, -EPROTO, -EMSGSIZE, -ENOSPC) consumes
 * nothing, an AEAD failure (-EIO) consumes the counter and invalidates the
 * tunnel, so a module that serialises seal-then-write sees gapless counters.
 * crypto_tun_open takes the bytes AFTER the len prefix (ctr[8]||ct||tag),
 * rebuilds AAD = in_len||ctr, enforces counter == last + 1; any failure
 * invalidates the tunnel so the module closes and sends nothing. */
int   crypto_tun_begin(const uint8_t *dev_nonce, const uint8_t *srv_nonce);
int   crypto_tun_seal(const void *plain, size_t plain_len, void *out, size_t out_cap);
int   crypto_tun_open(const void *in,    size_t in_len,    void *out, size_t out_cap);

/* NVS config key variants (use cfg_key derived from master_key) */
int   crypto_encrypt_cfg(const uint8_t *plain, size_t plain_len, uint8_t *out, size_t out_cap);
int   crypto_decrypt_cfg(const uint8_t *in,    size_t in_len,    uint8_t *out, size_t out_cap);
char *base64_decode(const char *input, size_t *output_len);
char *base64_encode(const unsigned char *input, size_t input_len);

#ifdef __cplusplus
}
#endif
