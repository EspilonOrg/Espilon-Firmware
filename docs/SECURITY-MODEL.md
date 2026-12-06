# Security Model

What the 0.2.0 images protect and what they do not. The last column names the file that settles each line. The short version is in the [README](../README.md#security-model).

## Protected

| Property | How | Where |
|----------|-----|-------|
| Traffic to the server | Protocol v2: ChaCha20-Poly1305 (AEAD) with one key per direction, both new at each connection, frames sent as base64 lines over TCP. This is not TLS. With no session open the board seals and opens no frame: there is no fallback to a static key | `crypto_seal()` and `crypto_open()` in `components/crypto/crypto.c`, [docs/CRYPTO.md](CRYPTO.md#main-channel-v2) |
| Replay, reordering, dropping and reflection inside a connection | Every v2 frame carries a 64-bit counter that is its nonce and its AAD, and a frame is accepted only with the previous counter plus 1. A repeated, reordered, dropped or injected frame, or a frame sent back to its sender, closes the connection, and the board answers nothing | `crypto_open()`, `c3po_decode_and_exec()` in `components/comm/dispatch.c` |
| No nonce reuse when several tasks reply | The send counter is reserved in the same critical section as the key copy, a refusal consumes nothing, and `net_send_sealed()` seals and writes each message under the socket lock, so counters are unique and reach the wire in order | `crypto_seal()`, `net_send_sealed()` in `components/comm/transport.c`, [send counters](CRYPTO.md#send-counters) |
| Server identity (key possession) | Challenge-response on connect: each side contributes a fresh 32-byte nonce and every session key is derived from both, so a recorded session does not decrypt in a new one. The v2 ACK commits to the exact identification bytes the board sent, and the v2 announcement inside them is authenticated, so it cannot be stripped | `server_verify()` in `components/comm/transport.c`, `crypto_session_ack_verify_v2()`, [docs/CRYPTO.md](CRYPTO.md#handshake) |
| Module tunnel traffic | The `tun_begin`, `tun_seal` and `tun_open` syscalls seal a module's tunnel with keys derived from the live v2 session and fresh nonces, one key and one counter per direction. No tunnel key is returned to the module, a tunnel does not outlive the session it came from, and any failure takes it down | `crypto_tun_begin()`, `crypto_tun_seal()`, `crypto_tun_open()`, `components/comm/tun_hooks.c`, [tunnel](CRYPTO.md#tunnel) |
| Module integrity | HMAC-SHA256 of the module, checked before it is relocated; a module that fails the check is not run | `CONFIG_ESPM_VERIFY_ENABLE=y` in `configs/base` |
| Key hygiene in RAM | The master key is read once at boot, three keys are derived from it with HKDF, and it is zeroed from RAM straight after | `crypto_init()` in `crypto.c` |
| OTA transport | `https://` only, with the server certificate chain and host name checked against the ESP-IDF certificate bundle (validity dates are not checked, see [SECURITY.md](../SECURITY.md#known-limits)). A new image is marked valid only once it completes a handshake with the server. Until then its rollback stays armed: the board does not restart by itself, and the bootloader goes back to the previous image only at the next reset (power loss, crash, watchdog) | `components/comm/ota_url.h`, `ota.c`, `transport.c` |
| Fault containment | A fault inside a module stops that module, not the board (see [Panic Isolation](HOW-IT-WORKS.md#panic-isolation)); each module has a watchdog unless it is loaded with a timeout of `0` | ESPM |
| Build options | `-Os`, strong stack protector, silent asserts, IPv6 off | `configs/base` |

## Not protected in 0.2.0

| What | State in 0.2.0 | Consequence |
|------|----------------|-------------|
| Flash encryption | **Not available.** No shipped configuration enables it | Whoever has the board can read its flash in clear |
| NVS encryption (ESP-IDF) | **Off.** The `nvs_key` partition is reserved, and nothing uses it | Same |
| Secure boot | **Off** | Any firmware can be flashed to the board |
| Master key | Stored **in clear** in the `fctry` partition (offset `0x14000`), as a plain NVS entry | One dump of the flash gives the key from which every other key of the board is derived |
| Server identity | The handshake proves that the peer holds the board's key, nothing more: there is no separate server key or certificate | Whoever holds a board's master key can pose as the server to that board, and as that board to the server. Because the session keys are derived from that key and two nonces, with no ephemeral exchange, the same holder can also decrypt past recorded sessions: there is no forward secrecy |
| v1 servers | **Refused** by default and in every release image (`CONFIG_ESPILON_PROTO_ALLOW_V1=n`). A build with the option set accepts them: a board whose server answers with a v1 ACK runs a v1 session. Only a holder of the board's key can produce that ACK, so an outsider cannot force it, but whoever can redirect the connection can relay it to a v1 server that holds the key | With the option set, that session has one key for both directions and no frame counter, so within the connection a frame can be repeated or sent back to its sender; it has no tunnel; and the module syscalls `crypto_encrypt` / `crypto_decrypt` use the channel key. Without it, an image cannot complete a handshake with a v1 server after an OTA update, so it is never marked valid: it keeps running offline, and the bootloader goes back to the previous image only at the next reset (power loss, crash, watchdog) |
| WiFi credentials and server address | Stored in `nvs` as ChaCha20-Poly1305 blobs, under a key derived from the master key that sits in the same flash. **Known limitation:** ESP-IDF also keeps its own copy of the WiFi SSID and password in `nvs` (namespace `nvs.net80211`), in clear, because every image is built with `CONFIG_ESP_WIFI_NVS_ENABLED=y` | The blobs hide the server address from a casual look, and do not protect it from anyone who holds the flash: the dump contains the key too. The WiFi password is not protected at all: anyone who can read the flash can read it, without the key |
| Debug interfaces | This firmware burns no eFuse, so JTAG and the ROM download mode stay as the chip ships | Physical access is full access |
| OTA image | Not signed. Its authenticity rests on the TLS connection to the host named in `ota_update` | A wrong or compromised host serves an image the board will run |
| Modules | Native code relocated into the firmware's own address space and run as FreeRTOS tasks. Isolation is a watchdog and a fault handler, not memory protection (and on ESP32-C3 and ESP32-C6 the hardware memory protection is turned off so modules can execute) | A signed module is trusted code. The signature is a MAC under a per-board key: whoever holds a board's master key can sign modules for it |
| Raw 802.11 transmission | Enabled in every image (`CONFIG_ESPILON_RAW_80211_TX`); the build patches the ESP-IDF WiFi library to allow it | Regulated activity: authorized setups only |

What this means in practice:

- A board that leaves your control has given up its master key. Treat it as
  compromised: revoke its key on the server, and provision it again before it
  comes back into use.
- Use WiFi credentials you can revoke, on a network that can afford to lose them.
- Closing the gap takes flash encryption and NVS encryption together. 0.2.0 does
  not ship them; they are planned, with no date.

Other limits of 0.2.0 (the full list is in [SECURITY.md](../SECURITY.md#known-limits)):

- **GPRS** is experimental. No release image contains it, and it has known
  weaknesses that 0.2.0 does not fix. Treat it as a lab feature.
- **OTA redirects.** A redirect that leaves `https://` is refused before anything is
  written to flash, but ESP-IDF 5.3.2 has already sent a plain-text `GET` (request
  line, `Host`, `User-Agent`) to the redirect target by then, and one more for each
  further redirect it follows. Keep credentials out of OTA URLs.
- **IPv6** is off in every image. A module should not expect to reach a peer over IPv6;
  this has not been tested on a board.
