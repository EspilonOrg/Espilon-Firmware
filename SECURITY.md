# Security Policy

## Reporting a vulnerability

Report vulnerabilities **privately**, by email: **eun0us@espilon.net**

Do not open a public issue, pull request or discussion for a vulnerability, and do not post details anywhere public, until it is fixed.

Include:
- Description of the issue
- Steps to reproduce
- Impact assessment
- The firmware version and the chip, or the name of the release file you tested

We aim to respond within 7 days.

## Scope

This project is research firmware intended for authorized use only.
If you find a vulnerability in the firmware itself (crypto, loader, transport, OTA), please report it. ESPM, the module SDK included as the submodule `components/espm`, has its own policy; report ESPM issues the same way.

## Supported versions

Only 0.2.0 receives fixes. The v0.2.1 to v0.2.3 images published earlier from a retired repository are unsupported.

## Known limits

These limits are known and documented. They are not vulnerabilities to report, and a report that only restates one of them is not needed. Each one is true of the 0.2.0 images.

- **No flash encryption, NVS encryption or secure boot.** The master key of a board is stored in clear in its `fctry` partition, and the key that protects the stored server address is derived from it. Anyone who can read the flash can recover both. The WiFi password does not even need that key: see the next item. See the [Security Model](README.md#security-model).
- **The WiFi password is also stored in clear.** Besides the encrypted copy in the `espilon-cfg` namespace, ESP-IDF keeps its own copy of the station configuration in the `nvs` partition (namespace `nvs.net80211`, keys `sta.ssid` and `sta.pswd`), unencrypted: every image is built with `CONFIG_ESP_WIFI_NVS_ENABLED=y` (the ESP-IDF default, which no file under `configs/` changes), and the firmware does not call `esp_wifi_set_storage(WIFI_STORAGE_RAM)`. Anyone who can read the flash can read the WiFi SSID and password, without the master key.
- **GPRS is experimental.** It is off by default, none of the seven release sets enables it (only the board overlays in `configs/boards/` select it, and they are built by name only), and it is for a lab only. Its limits, true of the code in 0.2.0:
  - The SIM PIN, when one is set, is stored in clear in the `fctry` partition, next to the master key. A dump of the flash gives it away like the key. It also stays in RAM while the board runs: unlike the master key, it is not erased after use.
  - The firmware keeps no count of refused PINs and does not stop after one. Every boot, whatever its cause (power-up, crash, watchdog, update, `reboot`), sends the stored PIN again while the SIM asks for it, and a SIM blocks itself after a few wrong ones. Check the stored PIN before you power the board.
  - The device nonce of the handshake, the AEAD nonce of the identification message, the nonce of every frame of a v1 session and of every `crypto_encrypt` output come from `esp_fill_random`, and so does the randomness of the TLS connection that `ota_update` opens. (A frame of a v2 session uses its counter as nonce, not a random value.) ESP-IDF documents its output as true random while WiFi or Bluetooth is enabled and points to other prerequisites otherwise. A GPRS build does not start WiFi for its transport (it brings up the modem, not the radio), and the firmware does not call `bootloader_random_enable()`, so the quality of this randomness on a GPRS board is not guaranteed.
  - A module can send any AT command, and an SMS to any number, through the modem. Nothing restricts which commands or which numbers.
- **OTA is `https://` only** in release images (plain HTTP exists only in the development profile `configs/profiles/dev-ota-http`, which the release build never composes). The server certificate chain and host name are checked against the ESP-IDF certificate bundle; its validity dates are not, because the firmware sets no clock and the date check is not built in. The OTA image itself is not signed: its authenticity rests on the TLS connection to the host named in `ota_update`, and the board accepts any well-formed image from that host, including an older version.
- **An OTA redirect that leaves `https://` is refused, but not before requests go out.** The firmware refuses it before anything is written to flash. By then ESP-IDF 5.3.2 has already sent a plain-text `GET` (request line, `Host`, `User-Agent`) to the redirect target, and one more for each further redirect it follows; the firmware discards the answers. Do not put credentials or any secret in an OTA URL: the firmware prints the URL on its serial console, and ESP-IDF may reuse URL credentials on a redirect.
- **A build with `CONFIG_ESPILON_PROTO_ALLOW_V1=y` accepts a v1 server.** The option is declared in `main/Kconfig` and guards the v1 branch of the handshake in `components/comm/transport.c`. It defaults to `n`, release images are built without it, and `scripts/verify_release.sh` refuses any image that contains the `v1 fallback` marker, the log string that only that branch adds. Every release image therefore refuses every v1 server. Every frame of a v2 session is numbered, so a repeated, reordered, dropped or reflected frame closes the connection. But a board built with the option set, whose server answers the handshake with a v1 ACK, runs a v1 session instead: one key for both directions, no frame counter, no tunnel, and the module syscalls `crypto_encrypt` / `crypto_decrypt` on the channel key. Within such a connection someone who controls the path can repeat a frame they recorded, or send a board's frame back to it. Only a holder of the board's key can produce a v1 ACK, so an outsider cannot force the fallback, but whoever can redirect the board's connection can relay it to a reachable v1 server that holds the key. The option exists only for a board whose server is still v1: an image built without it cannot complete a handshake with such a server after an OTA update, so it is never marked valid. The board does not restart by itself after a failed handshake: the new image keeps running, offline, and the bootloader goes back to the previous image only at the next reset (power loss, crash, watchdog).
- **No forward secrecy.** The session keys are derived from the board's key and the two handshake nonces, with no ephemeral key exchange. Whoever obtains a board's master key can decrypt the sessions of that board they recorded earlier, tunnel included.
- **The transport is not TLS.** Frames are authenticated and encrypted, but their sizes and timing are visible on the path.
- **IPv6 is off** in every image. A module that opens an `AF_INET6` socket gets an IPv4 socket, and IPv6 addresses fail on it.
- **`mod_load` with a timeout of `0` loads a module without a watchdog.** It is accepted on purpose: such a module is never killed by the watchdog.
- **Modules are trusted code.** They run in the firmware's own address space, and the HMAC signature is the only barrier. The signing key is derived from the board's master key: anyone who holds that key can sign modules for the board, and a signed module stays valid on that board until its master key is replaced. A module can read everything the firmware can, including the keys held in RAM: the tunnel syscalls never hand a key to a module, but that is a property of the API, not a memory barrier. On ESP32-C3 and ESP32-C6 the hardware memory protection is turned off so that modules can run.
- **Raw 802.11 transmission** is enabled in every image; the WiFi library is patched at build time to allow it. It is a regulated activity: use authorized setups only.

## Legal

This firmware is for authorized security research only.
See the [Scope and authorized use](README.md#scope-and-authorized-use) section of the README for the full usage disclaimer.
