# Crypto & Key Management

This page is the reference for the key hierarchy, the handshake and the frame protection; the other pages summarise it and link here. Everything below is implemented in `components/crypto/crypto.c` (keys, sealing, counters) and `components/comm/transport.c` (handshake, sending); the declarations and their contracts are in `components/crypto/include/crypto.h`.

## Key hierarchy

```
master_key  (32 bytes, random, generated once at provisioning)
     |
     +-- HKDF-SHA256(salt=device_id, info="espilon-c2-v1")
     |        +-->  derived_key   (static per-board key: handshake only, never a channel key)
     |                  |
     |                  |  protocol v2, at each handshake:
     |                  +-- HKDF-Extract(salt=device_nonce||server_nonce, IKM=derived_key)
     |                  |        +-- Expand "espilon-v2/ack"       --> ACK key      (verifies the server's ACK)
     |                  |        +-- Expand "espilon-v2/c2s"       --> send key     (device -> server frames)
     |                  |        +-- Expand "espilon-v2/s2c"       --> receive key  (server -> device frames)
     |                  |        +-- Expand "espilon-v2/module"    --> module key   (crypto_encrypt/crypto_decrypt syscalls)
     |                  |        +-- Expand "espilon-v2/tun-root"  --> tunnel root  (never leaves the crypto component)
     |                  |                 |
     |                  |                 |  at each tunnel opening (tun_begin):
     |                  |                 +-- HKDF-Extract(salt=dev_nonce||srv_nonce, IKM=tunnel root)
     |                  |                          +-- Expand "espilon-v2/tun/c2s" --> tunnel send key
     |                  |                          +-- Expand "espilon-v2/tun/s2c" --> tunnel receive key
     |                  |
     |                  |  protocol v1 fallback (CONFIG_ESPILON_PROTO_ALLOW_V1=y only, off by default):
     |                  +-- HKDF-SHA256(salt=device_nonce||server_nonce, info="espilon-session-v1")
     |                           +-->  session_key   (one key, both directions and the module syscalls)
     |
     +-- HKDF-SHA256(salt=none, info="espm-sign")
     |        +-->  signing_key   (HMAC-SHA256 module verification)
     |
     +-- HKDF-SHA256(salt=device_id, info="espilon-cfg-v1")
     |        +-->  config_key    (ChaCha20-Poly1305 decryption of the espilon-cfg values)
     |
     +-- CONFIG_ESPM_STORE_ENABLE=y only (off by default, set by no release config):
              HKDF-SHA256(salt=none, info="espm-certs-enc") --> store wrapping key
              HKDF-SHA256(salt=none, info="espm-certs-mac") --> store MAC key
```

The `master_key` is zeroed from RAM immediately after the derivations from it in `crypto_init()`: `derived_key`, `config_key`, `signing_key` (in `espm_verify_init()`), and the two keys of the certificate store (in `espm_certs_init()`) on a build with `CONFIG_ESPM_STORE_ENABLE=y`. It never appears in the derived keys and is never transmitted.

The session keys are derived later, at each connection, from `derived_key` and the two fresh handshake nonces (`crypto_session_begin_v2()`, or `crypto_derive_session_key()` on the v1 fallback). `crypto_session_reset()` clears all of them, and both frame counters, before every handshake attempt and when an ACK fails, so a previous session never bootstraps the next one. The two installers do not rely on that call: `crypto_session_begin_v2()` and `crypto_derive_session_key()` zero every key and counter of both modes and of the tunnel (`session_wipe_locked()`) inside the same critical section where they install the new keys. A v1 session therefore never starts with a v2 or tunnel key left in RAM, and a v2 session never starts with the v1 `session_key` or an old tunnel, whatever the caller did before. An installer whose HKDF fails returns before that section and leaves the previous session as it was. Every write of the session mode (reset or either installer) also bumps a session generation, which `crypto_tun_begin()` checks before arming a tunnel (see [Tunnel](#tunnel)). On a v2 session each usage has its own key: a frame sealed for one direction, for the module syscalls or for the tunnel does not open under any other key.

`derived_key` only bootstraps the handshake: it seals the identification (message 2) and, on the v1 fallback only, opens the v1 ACK. It is never used for the channel. With no session open, `crypto_seal()` and `crypto_open()` refuse every frame, and the module syscalls `crypto_encrypt` / `crypto_decrypt` refuse too.

The names `espilon-c2-v1` and `CONFIG_C2_VERIFY_SERVER` are historical: they date from before the server was called C3PO. Only the first is fixed: `espilon-c2-v1` is the HKDF `info` string (in `crypto_init()`), and changing it would change every derived key. `CONFIG_C2_VERIFY_SERVER` is only a build option (`config C2_VERIFY_SERVER` in `main/Kconfig`, default `y`) that compiles the handshake in (`server_verify()` and its call when a connection opens, `components/comm/transport.c`); it is not part of the wire protocol. Without it no session is ever opened, so the board can seal and open no frame at all.

---

## Protocol versions

Two protocol versions exist on the wire, and the version is read from the handshake itself, never from a configuration value or a protobuf field:

- **v2**, what this firmware speaks: one key per direction, every frame numbered, the server's ACK bound to the exact identification bytes the board sent. A v2 board always announces v2.
- **v1**, the protocol of earlier boards and servers: one session key for both directions, random nonces, no frame numbers, no tunnel. This firmware falls back to it only when the server answers with a v1 ACK and it was built with `CONFIG_ESPILON_PROTO_ALLOW_V1=y`, which is off by default and in every release image (see [v1 fallback](#v1-fallback)).

Neither version changes the protobuf messages: the counter lives in the AEAD envelope, outside the message.

---

## Handshake

Built when `CONFIG_C2_VERIFY_SERVER=y` (the default). Both sides contribute a fresh 32-byte nonce, so the handshake of one connection cannot be replayed against another:

```
Device                                   Server
  |                                        |
  | <-- base64(server_nonce, 32 bytes) --- |
  |                                        |
  | device_nonce = 32 random bytes         |
  | payload = device_id \0 || server_nonce || device_nonce || "E2" || caps[1]
  | blob    = AEAD(derived_key, payload)   (nonce[12] || ciphertext || tag[16])
  | ----------- base64(blob) ------------> |
  |                                        | try each keystore key until decrypt ok
  |                                        | -> identifies the device, sees "E2"
  |                                        | derives the v2 session keys
  | <-- base64(AEAD(ack key, "OK2" || SHA256(blob))) --
  |                                        |
  | derive the v2 session keys             |
  | open the ACK under the ACK key and     |
  | compare its hash with SHA256(blob)     |
  | ---- all later frames: v2 channel ---> |
```

What each step guarantees:

- **The version cannot be stripped.** The `"E2"` trailer and its capability byte are inside the AEAD of message 2, so a party on the path cannot remove them without failing the tag. A v1 server reads only the 64 bytes after the NUL and ignores the trailer, so a v2 board still identifies itself to a v1 server.
- **The ACK proves the server is live and holds the board's key.** The ACK key is derived from `derived_key` and both fresh nonces, and the ACK commits to SHA-256 of the identification blob as sent, after base64 decoding: its random AEAD nonce, its ciphertext and its tag. It therefore accepts only this message on this connection, not an older one and not the same plaintext sealed again. `crypto_session_ack_verify_v2()` checks it; the ACK has a fixed size and is sealed with a zero nonce, which is safe because the ACK key is used for this one frame of this one handshake.
- **No plaintext identity.** The device ID travels only inside the encrypted payload (and inside the encrypted protobuf messages afterwards). An eavesdropper without `derived_key` cannot tell which device is connecting.
- **A failed ACK ends the attempt.** If the ACK is missing, malformed or does not verify, the board clears the session keys and closes the connection; only a build with `CONFIG_ESPILON_PROTO_ALLOW_V1=y` (off by default) first tries the frame as a v1 ACK (below). The connection is opened to frames only after the handshake has succeeded: until then the identification line is the only thing the board sends.

There is no forward secrecy: the session keys come only from `derived_key` and the two nonces, with no ephemeral exchange, so whoever holds the master key can decrypt past recorded sessions.

---

## Main channel (v2)

Algorithm: **ChaCha20-Poly1305** (AEAD). Each frame is one line:

```
base64( ctr[8, big-endian] || ciphertext[N] || tag[16] ) "\n"
```

- **Key:** the send key for frames from the board, the receive key for frames to it. A frame the board sent does not open as a frame to the board, so a frame cannot be reflected back.
- **Nonce:** `0x00000000 || ctr`. The counter starts at 0 in each direction at each handshake, under keys that are new at each handshake, so no (key, nonce) pair is ever used twice.
- **AAD:** the 8 counter bytes, so the counter cannot be changed without failing the tag.
- **Receive rule:** the counter of a received frame must be exactly the previous one plus 1. TCP is ordered and reliable, so a gap, a repeat or a step back means a frame was dropped, replayed or injected.
- **Any failure closes the connection**: a line that is not valid base64, a tag that does not verify, a wrong counter, a bad length. The board sends nothing back, logs one generic line, and reconnects with fresh keys and counters. There is no fallback to a static key.
- **Size:** 24 bytes of overhead per frame. A received line is capped at the longest legal one, derived from `c3po.options` in `components/comm/include/frame_limits.h` (`C3PO_LINE_MAX`, 4394 bytes today: a 3266-byte Command, 28 bytes of seal, base64, CR LF); a longer one is dropped and reported as an error. The socket stays open, but on a v2 session only until the next frame: the dropped frame consumed a server send counter the device never checked, so the next frame fails the counter check and the connection closes. The shipped server never sends a Command over the limit.

### Send counters

A counter value is a nonce under a fixed session key, so it must never be sealed twice. The contract, the same for the main channel (`crypto_seal()`) and the tunnel (`crypto_tun_seal()`):

- **Reservation.** The counter is read and advanced in the same critical section as the copy of the key, then the frame is sealed outside the lock with the value reserved. Two tasks that seal at once always get two different counters, and a session replaced in the middle never pairs its new key with a counter the old one already used.
- **A refusal consumes nothing.** Every reason to refuse that can be decided before sealing (no session, output too small, frame too large, a length so large the frame size would overflow) is decided before the reservation, and the next frame carries the next counter.
- **A reserved counter is consumed whatever happens next.** If the AEAD then fails, the counter is never handed out again, since a seal that failed half way may already have produced keystream under it. Neither receiver accepts a gap, so on the main channel the server closes on the next frame, and on the tunnel `crypto_tun_seal()` takes the tunnel down at once.
- **Wire order is the caller's job.** The receiver also refuses a counter that arrives early, so sealing and writing must happen as one step. `net_send_sealed()` (`components/comm/transport.c`) seals and writes each message under the socket lock; every outgoing message of the firmware goes through it, and if no session is open it seals nothing and the counter does not move.

### v1 fallback

`CONFIG_ESPILON_PROTO_ALLOW_V1` (`main/Kconfig`, default `n`) makes the board able to talk to a server that still speaks v1. It is off in every release image. v1 is the protocol of the per-chip v0.2.1 to v0.2.3 images published earlier from a retired repository (numbered higher, but older), which speak v1 only: a 0.2.0 image refuses a server that speaks only v1, and a board still running one of those pre-releases must be reflashed over serial ([FLASHING.md](FLASHING.md#3-flash)). C3PO, the server, is not public yet. When it is set and the ACK is not a valid v2 ACK, the board tries it as a v1 ACK: `AEAD(derived_key, "OK:" || server_nonce || device_nonce)` with a random nonce, opened by `crypto_hs_open_v1()`. If it echoes both nonces, the board derives the v1 `session_key` and logs `handshake: OK - server authenticated (v1 fallback)`. A v1 frame is `base64( nonce[12] || ciphertext[N] || tag[16] )`, with a fresh random nonce from `esp_fill_random` and no AAD.

What it protects and what it does not: a v1 ACK can only be produced by a holder of the board's key, and it covers both fresh nonces, so a party without the key can neither forge one nor replay an old one, and a v2 ACK does not open under the v1 key either. An outsider therefore cannot force the fallback by itself. But anyone who can redirect the board's TCP connection can relay it to any reachable server that still speaks v1 and holds the board's key, and the board then runs a v1 session. A build with `CONFIG_ESPILON_PROTO_ALLOW_V1=n`, the default, has no v1 handshake at all: a v1 ACK fails verification and the connection is closed. The cost is on OTA: a new image is marked valid only after a handshake succeeds, and until then its rollback stays armed. An image built with `n` cannot complete a handshake with a v1 server, so on a board whose server is still v1 it keeps running, offline and retrying: the board does not restart by itself after a failed handshake, and the bootloader goes back to the previous image only at the next reset (power loss, crash, watchdog). Set the option only for such a board, and only until its server enforces v2.

What it costs, for as long as it is set and a v1 server answers:

- **No frame numbers.** Within one v1 connection, someone who controls the path can repeat a frame they recorded. A new connection derives a new key, so a recording is useless in a later one.
- **One key for both directions.** A frame the board sent also opens as a frame to the board.
- **No tunnel.** `tun_begin` refuses on a v1 session, so a module cannot open an encrypted tunnel.
- **The module syscalls share the channel key.** On a v1 session `crypto_encrypt` / `crypto_decrypt` use `session_key` in the same layout as the channel, so a module can produce and read channel frames. On v2 they have their own key.
- **Random nonces from `esp_fill_random`** for every frame, with the caveat in [SECURITY.md](../SECURITY.md#known-limits) on boards that run neither WiFi nor Bluetooth.

Leave the option cleared, as it is by default, and the board refuses every v1 server: once the servers a board talks to enforce v2, nothing else needs it.

What "compiled out" covers: with the option cleared, the whole v1 branch of `server_verify()` (`components/comm/transport.c`) is left out by the preprocessor, so the board never opens a v1 ACK and never calls `crypto_derive_session_key()`. The v1 code of the crypto component itself (`crypto_hs_open_v1()`, `crypto_derive_session_key()` and the v1 branches of `crypto_seal()`, `crypto_open()`, `crypto_encrypt()` and `crypto_decrypt()`) is still linked, but nothing reaches it: the session mode can become v1 only through `crypto_derive_session_key()`.

The only string the option adds to an image is the log line `handshake: OK - server authenticated (v1 fallback)`. `scripts/verify_release.sh` refuses a release whose application contains `v1 fallback`. That catches an image built from a tree with a stale `sdkconfig` that still sets the option, and images built before the option existed, where the fallback was unconditional. The check relies on that log line: rewording it, or a log level that strips warnings, makes it blind.

---

## Module crypto syscalls

`crypto_encrypt` and `crypto_decrypt` (ESPM syscalls, backed directly by the functions of the same names in `crypto.c`) seal and open data for a module, in the layout `nonce[12] || ciphertext || tag[16]` with a random nonce. On a v2 session they use the module key, distinct from every channel and tunnel key, so a module cannot forge or read a channel frame with them. They never touch the frame counters. With no session they refuse, and so does a length whose output size would overflow, before anything is written.

---

## Tunnel

The ESPM syscalls `tun_begin`, `tun_seal` and `tun_open` (module ABI 2) let a module carry an encrypted tunnel to the server while the keys and the counters stay in the firmware. The firmware side is `components/comm/tun_hooks.c`, which forwards them to `crypto_tun_begin()`, `crypto_tun_seal()` and `crypto_tun_open()`; on a firmware that does not provide the hooks the syscalls return `-ENOSYS`. The frame format and the tunnel handshake are the module's and the server's, and the syscall contract is stated in `components/espm/include/espm_module.h`.

- **Keys come from the live session.** `tun_begin` derives the tunnel keys from the tunnel root of the current v2 session and two 16-byte nonces, one from each side, so each tunnel opening has fresh keys. With no v2 session (none at all, or a v1 one) it refuses with `-EPROTO`. If the main session is reset or replaced while it derives, it installs nothing and returns `-EPROTO`: a tunnel never outlives the session it came from, and a new handshake takes the tunnel down.
- **No key reaches the module through the API.** The module passes plaintext in and gets frames out; the tunnel root and the tunnel keys are never returned. Modules are trusted code in the firmware's address space, though, so this is a separation of the API, not a memory barrier (see [SECURITY.md](../SECURITY.md#known-limits)).
- **One key and one counter per direction**, both counters reset to 0 by `tun_begin`. The counter is the nonce and is in the AAD with the frame length; `tun_open` accepts only the previous counter plus 1. `tun_seal` follows the [send counter contract](#send-counters).
- **Any failure of `tun_open` invalidates the tunnel**, as does an AEAD failure in `tun_seal`: every later call returns `-EPROTO` until the next `tun_begin`. The module must close the connection and send nothing back.
- **One tunnel at a time**, and a frame is at most 65535 bytes after its length prefix.

---

## Module signing

Algorithm: **HMAC-SHA256**

Before relocation, ESPM verifies:

```
HMAC-SHA256(signing_key, module_elf_bytes) == signature_in_header
```

The signature is prepended by C3PO during the signing step. Any modification to the ELF binary after signing causes verification failure and the module is rejected with no execution.

---

## Config encryption

WiFi credentials and the server address live in the `espilon-cfg` namespace
of the default `nvs` partition (offset `0x009000`). Each value is an individual
blob encrypted by the application with `config_key`:

```
nonce[12] || ChaCha20-Poly1305(config_key, value) || tag[16]
```

This is NOT the ESP-IDF NVS encryption layer (no AES-XTS, no `nvs_key`
partition involved). At boot, `nvs_config_load()` decrypts and reads:
- `wifi_ssid` / `wifi_pass`
- `c3po_server` / `c3po_port`

A value that does not fit its field (SSID 63 characters, passphrase 64, server 199, port 7 characters) is
refused, and the whole config is rejected, rather than truncated.

The `device_id` is not part of this namespace: it is read from `fctry`.

**What this does and does not protect.** `config_key` is derived from `master_key`, and `master_key` is stored in clear in the `fctry` partition of the same flash (see [Factory provisioning](#factory-provisioning)). Flash encryption and NVS encryption are both off in 0.2.0. These blobs therefore hide the values from a casual look at the partition, but they do not protect them from anyone who can read the flash: the dump contains the key too.

**The WiFi password is also in clear.** When the firmware calls `esp_wifi_set_config()`, ESP-IDF stores the station configuration in its own namespace of the same `nvs` partition (`nvs.net80211`, keys `sta.ssid` and `sta.pswd`), unencrypted. Every image is built with `CONFIG_ESP_WIFI_NVS_ENABLED=y` (the ESP-IDF default; no file under `configs/` changes it), and the firmware does not call `esp_wifi_set_storage(WIFI_STORAGE_RAM)`. So for the WiFi SSID and password, the blobs above add nothing against a flash dump: anyone who can read the flash can read them, without the master key.

---

## Factory provisioning

The `master_key` and `device_id` are stored in the `fctry` NVS partition (offset `0x014000`, 24 KB):

```
Partition : fctry
Namespace : crypto    (CONFIG_CRYPTO_FCTRY_NS, default "crypto")
Keys      : master_key (blob, 32 bytes; CONFIG_CRYPTO_FCTRY_KEY)
            device_id  (string)
```

The `fctry` partition is outside the OTA update regions. A firmware update never touches it.

It is a plain NVS partition: `master_key` is stored in clear, because flash encryption and NVS encryption are both off in 0.2.0. One dump of the flash yields the master key, and with it `derived_key`, `signing_key` and `config_key` (see [Config encryption](#config-encryption)), and every session key of a recorded connection.

Provisioning is handled by **Copland**, the provisioning tool of C3PO (not public yet):

1. Generates a cryptographically random 256-bit `master_key`
2. Writes `master_key` + `device_id` to `fctry` NVS partition (offset `0x014000`)
3. Derives `config_key` and writes encrypted WiFi/server config to `espilon-cfg` (offset `0x009000`)
4. Stores the `master_key` in the C3PO keystore (`keys.json`) for the server side

---

## Key and memory hygiene

| Measure | Where |
|---------|-------|
| `master_key` zeroed after HKDF | `crypto.c::crypto_init()` via `mbedtls_platform_zeroize()` |
| Session keys and counters cleared before each handshake and on a failed ACK | `crypto_session_reset()`, called by `server_verify()` in `transport.c` |
| Keys of the other mode and of the tunnel cleared when a session is installed | `session_wipe_locked()`, run by `crypto_session_begin_v2()` and `crypto_derive_session_key()` under `s_key_mux`. It zeroes the file-static key arrays with `memset`, not `mbedtls_platform_zeroize()`; `components/crypto/test_host` (`t_session_wipe`) reads them back and checks they are zero |
| Intermediate keys, nonces and local key copies zeroed after use | `mbedtls_platform_zeroize()` in the derivation, seal and open functions of `crypto.c` |
| Session keys touched only under one lock, and sealed from a private copy | `s_key_mux` in `crypto.c`: a frame is never sealed under a half-cleared key |
| Module IRAM zeroed on unload | `espm_loader.c::espm_unload()` |
| Staging buffer zeroed before it is freed | `memset` before `free` in `components/comm/loader.c` (`stage_free()` and the `mod_load` path) |
| Modules not stored in flash by default | Live only in IRAM/PSRAM during execution; `persist` (espm_persist, NVS namespace `espm`) is the opt-in exception and does write the signed module to flash |
| Config credentials obscured in flash | ChaCha20-Poly1305 with `config_key`, derived from the master key. Not a defence against a flash dump: the master key is in clear in `fctry`, and ESP-IDF keeps a clear copy of the WiFi SSID and password in `nvs` (`nvs.net80211`) |

---

## mbedTLS configuration

Required Kconfig symbols (set in `configs/base`):

```
CONFIG_MBEDTLS_CHACHA20_C=y
CONFIG_MBEDTLS_POLY1305_C=y
CONFIG_MBEDTLS_CHACHAPOLY_C=y
CONFIG_MBEDTLS_HKDF_C=y
```
