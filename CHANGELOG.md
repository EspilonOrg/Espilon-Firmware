# Changelog

## 0.2.0 - 2026-12-06

First release from this repository, built with ESP-IDF v5.3.2 on ESPM 1.0.0 (module ABI 2). The per-chip v0.2.1 to v0.2.3 published earlier from a retired repository carry higher numbers but are older.

The firmware is a hollow shell: the image holds the crypto, the transport and the module loader, and nothing else. The server sends signed ELF modules, which are verified, relocated into IRAM (PSRAM on the ESP32-S3) and run in RAM. Bluetooth LE is started on demand by a module, never at boot.

### Boards and release format

- Seven release sets for four chips: `esp32-noble`, `esp32c3-ble`, `esp32c3-noble`, `esp32c6-ble`, `esp32c6-noble`, `esp32s3-ble`, `esp32s3-noble`. `-noble` is a build with Bluetooth compiled out; the classic ESP32 is published as `-noble` only.
- One tag builds the seven sets in CI and creates one draft release: the four images, a `flash_args.txt` and a `manifest.json` per set, the ESPM headers archive `espm-1.0.0-include.tar.gz`, and `SHA256SUMS`.
- No merged image. `flash_args.txt` names the published files, so `esptool write_flash @<prefix>-flash_args.txt` works from the folder the files were downloaded to. No file of a release reaches the `nvs`, `fctry` or `nvs_key` partitions, so flashing a release never erases a provisioning.
- `scripts/verify_release.sh` checks a whole set: the manifest, `flash_args.txt` against the partition table, that no write reaches those three partitions, the image headers and checksums, the version, and the BLE variant.
- `scripts/build_release.sh` builds the release matrix when no target is named, reports the real exit status of `idf.py build`, defaults `IDF_PATH` to `~/esp-idf-espilon`, and accepts `ESPILON_ABI_GUARD=publish-reference` to build without a C3PO checkout.
- The GPRS boards (`esp32-tcall-sim800l`, `esp32-sim7070g`) and `esp32s3-v0.2` can be built by name but are not in the release. `esp32s3-cam` does not build and is not supported.

### Module ABI

- ESPM 1.0.0, module ABI 2 (`ESPM_API_VERSION 2`): `espm_sys_t` holds 192 syscalls. The table was renumbered to 1 with its shape unchanged (189 syscalls); ABI 2 then appends the three tunnel syscalls `tun_begin`, `tun_seal` and `tun_open` at the end, and nothing before them moved. The loader refuses a module that requires a higher API than the firmware provides, so a module built against ABI 1 headers still loads, and prebuilt modules from the pre-release period must be rebuilt against the ESPM 1.0.0 headers.
- `tun_begin`, `tun_seal` and `tun_open` give a module an encrypted tunnel to the server whose keys and counters stay in the firmware (`components/comm/tun_hooks.c`). `tun_begin` derives the keys from the live v2 session and refuses with `-EPROTO` without one, or if that session is reset or replaced while it derives. On a firmware that does not provide them the three return `-ENOSYS`.
- `task_create` refuses what the module registry cannot follow. It returns -1 and creates no task when the calling task belongs to no loaded module, when its module is being stopped, and when 16 child tasks are already alive. The 16 are shared by all loaded modules, and a child gives its place back when it calls `task_exit`. A module that creates tasks has to check the return value.
- `task_create` lowers the priority a module asks for to a ceiling, 4 by default (`CONFIG_ESPM_MODULE_TASK_PRIO_MAX`), instead of refusing it, and the main task of a module is held to the same ceiling: `mod_load` asks for 5 and the module runs at 4. A negative priority is still refused.
- `modem_sms_send` (GPRS builds only) refuses, with -1 and before the modem is addressed, a number that is empty, longer than 20 characters or not an optional `+` followed by digits only, and a text of more than 160 bytes or that holds Ctrl-Z or ESC. A GPRS build stops with an error when `CONFIG_ESP_MODEM_C_API_STR_MAX` is above 256, because the modem syscalls keep a buffer of that size on the stack of the module's task.
- `mod_load <name> [core] [timeout_ms] [persist]` checks its arguments. `core` must be `-1` or a core of the chip; `timeout_ms` must be `0` (no watchdog) or from `100` to `42949672`. Anything else is refused with an error before anything is allocated. If the load task cannot start, that is reported and the module stays staged.

### Security

- Protocol v2 on the management channel. The identification the board sends carries an `"E2"` trailer inside its AEAD, so the announcement cannot be stripped, and a v1 server still reads the identification. The server's ACK is sealed under a key of its own and commits to SHA-256 of the exact identification bytes the board sent.
- One key per direction for the channel, plus a module key and a tunnel root, all derived with HKDF from the per-board key and both fresh handshake nonces, and all cleared before each handshake attempt. No frame is sealed or opened without a session: there is no fallback to the static per-board key.
- Every v2 frame carries a 64-bit counter, which is also its nonce and its AAD. A frame is accepted only with the previous counter plus 1; a repeated, reordered, dropped, injected or reflected frame, a line that is not valid base64 or a tag that does not verify closes the connection, and the board answers nothing.
- The send counter is reserved in the same critical section as the key copy, for the channel and for the tunnel: two tasks that seal at once never share a counter, a refusal consumes none, and a counter reserved before an AEAD failure is never handed out again (the tunnel is taken down at once). `net_send_sealed` seals and writes each message under the socket lock, so counters reach the wire in order.
- `crypto_seal`, `crypto_hs_seal` and `crypto_encrypt` (the module syscall) refuse a length so large that the frame size would overflow, before anything is written or any counter is reserved.
- A board refuses every v1 server by default: `CONFIG_ESPILON_PROTO_ALLOW_V1` (declared in `main/Kconfig`, used in `components/comm/transport.c`) defaults to `n`, release images are built without it, `scripts/verify_release.sh` refuses any image that contains the `v1 fallback` marker, and a v1 ACK fails the handshake. Set, it lets a board fall back to a v1 session when its server answers with a v1 ACK, which only a holder of the board's key can produce. A v1 session has one key for both directions, no frame counter and no tunnel, and the module syscalls use the channel key there. The option exists only for a board whose server is still v1: an image built without it cannot complete a handshake with such a server after an OTA update, so it is never marked valid: it keeps running offline, and the bootloader goes back to the previous image only at the next reset (power loss, crash, watchdog).
- Compatibility: the per-chip v0.2.1 to v0.2.3 images published earlier from a retired repository (numbered higher, but older) speak protocol v1 only. A 0.2.0 image speaks v2 and refuses a v1 server, so a board still running one of those pre-releases must be reflashed over serial ([docs/FLASHING.md](docs/FLASHING.md#3-flash)) and then needs a server that speaks v2: updated by OTA from its v1 server, the new image could never complete a handshake and would go back to the previous image at the next reset. C3PO, the server, is not public yet.
- Release images are built with `-Os`, a strong stack protector, silent asserts and one DNS address per cache entry. IPv6 is off in every image.
- OTA is `https://` only in release images, with the server certificate checked against the ESP-IDF certificate bundle, and the scheme is compared without regard to case. A redirect that leaves `https://` is refused before anything is written to flash. Plain HTTP exists only in the development profile `configs/profiles/dev-ota-http`, which the release build never composes.
- A new OTA image is marked valid only once it completes a handshake with the server. Until then its rollback stays armed, and the bootloader goes back to the previous image at the next reset (power loss, crash, watchdog); the board does not restart by itself after a failed handshake.
- Managed components are pinned to exact versions, and each chip has its own tracked `dependencies.lock.<chip>`.
- Flash encryption, NVS encryption and secure boot are not available in this release. The master key of a board can be read from a dump of its flash. See the Security Model in the README.
- The WiFi password is stored in clear: besides the encrypted copy in `espilon-cfg`, ESP-IDF keeps the WiFi SSID and password in the `nvs` partition unencrypted (`CONFIG_ESP_WIFI_NVS_ENABLED=y`). Anyone who can read the flash can read it.

### USB device platform (ESP32-S3)

- A module can make the board enumerate as a USB device: raw descriptors declared as data and applied by the firmware inside the TinyUSB task (no module callback runs there), mass storage with sparse block backing and demand-read streaming, HID with a module-supplied report descriptor, and a host liveness query.
- A vendor control request that matches a declaration is answered with the declared data, cut to `wLength`. Standard and class requests are never intercepted. In raw mode `usb_raw_poll_setup` reports the vendor SETUP packets from a queue of 32; when it is full the newest are dropped and the count is logged when the device stops.
- Declaring the same match again with `usb_raw_declare_control` replaces the response held for it: the last declaration wins. A match is the four fields `bmRequestType`, `bRequest`, `wValue` and `wIndex`; only a match that is not held yet takes one of the 256 entries, so a module that observes a request and declares a new answer in a loop no longer fills the table and no longer keeps serving its first answer.
- The reply to a vendor control request is fixed when its SETUP packet arrives. A declaration made after that, for example by a module woken by `usb_raw_poll_setup`, changes the next transfer and never the one in progress.
- A length announced to the host never exceeds the bytes the firmware holds. A configuration descriptor that announces more bytes than were supplied, or more than three strings, is refused with `USB_ERR_PARAM` and changes nothing.

### Fixes

- One socket lock per frame, so a reply and the output of a module handler cannot interleave on the wire. A stuck command worker is recycled only when it does not hold that lock: `c3po_task` takes the lock first, and when it cannot, nothing is deleted and the next command tries again.
- Each command ends with exactly one closing reply.
- `status` lists every command of every module; none is cut. A payload cut to the wire limit is logged.
- The stored server port, when present, must be 1 to 65535; otherwise the whole stored configuration is refused.
- `com_init` reports a network that did not start.
- The command channel runs above the modules. `c3po_task`, which reads and dispatches the frames, runs at priority 7 and the command worker `espm_cmdw` at 6. Both used to run at 1, under the module tasks, so a module that looped or flooded the link could starve the channel that stops it. Module tasks are held to priority 4 by default, the tasks that load a module (`mod_load`) and write an OTA image run at 5, and the build stops if a configuration breaks that order. The two channel tasks stay below ESPM's watchdog and `espm_reap` (8) and below lwIP's tcpip task.
- `c3po_task` is subscribed to the task watchdog (60 s, panic) and feeds it each time it comes back from a bounded wait, so a deadlock that leaves it blocked on a lock resets the board instead of leaving it silent. The cause of the previous reset is printed on the first lines of the boot log (`last reset: <cause> (<code>)`, for example `task watchdog`, `panic` or `brownout`), as a warning when the cause is abnormal.
- A stuck command worker is recycled through ESPM. A handler still running 15 s after it started is deleted by ESPM, in one hold of the registry's lock and of the module watchdog's, instead of by a `vTaskDelete` of the firmware: `espm_registry_recycle_borrower` for a handler of a module, `espm_registry_delete_host_task` for a handler built into the firmware or when the borrow has moved on. If the handler is inside a modem or NVS call, ESPM answers busy and the recycle waits for the next command. The module whose handler overran is then unloaded by the replacement worker, and that unload is asked again while ESPM answers busy.
- `mod_stop` and `mod_purge` report ESPM's busy answer (`stop '<name>' refused: busy, nothing done - retry`, `<n> modules purged, <m> busy and not stopped - retry`), and a refused stop keeps the commands of the module.

### GPRS (experimental)

- The GPRS transport is marked experimental. It is off by default and no release image enables it. The GPRS target builds, keeps one `c3po_task` across PPP reconnects, and logs a refused SIM PIN command without the PIN.

### Licence

- The source files of the firmware itself start with `SPDX-License-Identifier: GPL-3.0-only`: `main/`, `components/comm`, `components/crypto`, `components/espm_usb`, the scripts, the chip and board configurations, the CMake and Kconfig files and `partitions.csv`. ESPM keeps its own `MIT` identifier, and `components/nanopb` is not ours.

### Known limits

See [SECURITY.md](SECURITY.md#known-limits). In short: no flash encryption, NVS encryption or secure boot; the WiFi password is in clear in the `nvs` partition; a board built with `CONFIG_ESPILON_PROTO_ALLOW_V1=y` (off by default) accepts a v1 server, and a v1 session has no frame counter; there is no forward secrecy; GPRS is experimental, for a lab only, and has the limits listed there; the OTA image is not signed; an ESP32-S3 of revision v0.2 needs the `-noble` build.
