# Espilon-Firmware

![Release](https://img.shields.io/github/v/release/EspilonOrg/Espilon-Firmware?label=release&color=blue)
![License](https://img.shields.io/badge/license-GPLv3-green)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.3.2-orange)
![Platform](https://img.shields.io/badge/platform-ESP32%20%7C%20C3%20%7C%20C6%20%7C%20S3-lightgrey)

**ESP32 agent for the [Espilon](https://github.com/EspilonOrg) framework: it connects to a C3PO fleet controller (not public yet, see below) over WiFi, receives signed ELF modules, and executes them in RAM, without reflashing.**

- **What:** firmware for ESP32, ESP32-C3, ESP32-C6 and ESP32-S3 that loads signed modules (through [ESPM](https://github.com/EspilonOrg/ESPM)) sent by the operator.
- **Why:** no credentials compiled into the binary (they are written to flash at provisioning). No module in flash unless the operator asks for it (`persist`). Apart from that, a power cycle is a clean slate.
- **Isolation:** a fault inside a module stops that module, not the board.
- **What you get today without C3PO:** C3PO and its provisioning tool, Copland, are not public yet, and no public tool provisions a board; a manual recipe is in [docs/PROVISIONING.md](docs/PROVISIONING.md). You can download, verify and flash a release (steps 1 to 3 below), but a board flashed this way has no master key, no WiFi credentials and no server address. It logs `crypto init failed - no master key?` on the serial console and stops there, with no network connection and no reboot. Steps 1 to 3 are useful to check that your board and your cable work, not to get a working agent. See [Provision the board](docs/FLASHING.md#4-provision-the-board).
- A GPRS transport exists in the source tree but it is experimental and no release image contains it.

> **Read the [Security Model](#security-model) before you deploy.** In 0.2.0, flash encryption, NVS encryption and secure boot are all off. Anyone who can read the flash of a board can recover its master key, and with it the server address stored on that board. The WiFi password can be read without the key (see below).

---

## Scope and authorized use

This is research firmware for boards you own or are explicitly authorized to
test, the same posture as any wireless-security research toolkit (Aircrack-ng,
Bettercap, and similar prior art). It is not a ready-to-deploy attack kit
against systems you do not control, and using it against a network or device
without authorization is the operator's responsibility, not something this
project condones. Some modules transmit raw 802.11 / ARP traffic: use them on
authorized benches and hardware you own only. See [LICENSE](LICENSE) (GPLv3)
for the terms the code ships under, [SECURITY.md](SECURITY.md) to report a
vulnerability, and [docs.espilon.net](https://docs.espilon.net) for the
research background.

---

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/architecture-dark.svg">
  <img alt="Architecture: a module is compiled and signed, sent by C3PO over the encrypted session, verified and relocated by ESPM, and runs in IRAM or PSRAM calling the syscall table" src="docs/img/architecture.svg">
</picture>

Key hierarchy, boot sequence, handshake, module lifecycle and panic isolation: [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md).

---

## Supported boards

A release publishes seven sets of files, for four chips. Pick the set for your chip and use its name as the file prefix (`espilon-firmware-<version>-<set>-...`).

| Chip | Architecture | Release set | Bluetooth LE |
|------|--------------|-------------|:------------:|
| ESP32 | Xtensa LX6, dual core | `esp32-noble` | not built |
| ESP32-C3 | RISC-V, single core | `esp32c3-ble` / `esp32c3-noble` | yes / not built |
| ESP32-C6 | RISC-V, single core | `esp32c6-ble` / `esp32c6-noble` | yes / not built |
| ESP32-S3 | Xtensa LX7, dual core | `esp32s3-ble` / `esp32s3-noble` | yes / not built |

`-noble` is a build with Bluetooth compiled out. **ESP32-S3 revision v0.2** (2022-2023 batches): use `esp32s3-noble`, because of a Bluetooth controller silicon errata. The images are built for a 4 MB flash, except the two ESP32-S3 sets, whose image header says 16 MB (the partition table fits in 4 MB either way). Build targets, bootloader offsets and what is not in the release matrix (GPRS boards, `esp32s3-cam`, ESP32-S2, ESP32-H2): [docs/FLASHING.md](docs/FLASHING.md#supported-boards).

---

## Quick start

Everything here starts from the files of a [GitHub release](https://github.com/EspilonOrg/Espilon-Firmware/releases). Nothing needs a build.

1. **Download** the six files of your board, whose names start with `espilon-firmware-<version>-<set>-`, and `SHA256SUMS`, into one empty folder.
2. **Verify**, from that folder:

   ```bash
   sha256sum -c --ignore-missing SHA256SUMS
   ```

   Every file you downloaded must print `OK`. `SHA256SUMS` catches a corrupted or incomplete download; nothing signs it, so it does not catch a deliberate substitution.
3. **Flash**, with the board connected (change `--chip`, the port and the file name for your board):

   ```bash
   esptool --chip esp32c6 -p /dev/ttyACM0 -b 460800 \
       write_flash @espilon-firmware-0.2.0-esp32c6-ble-flash_args.txt
   ```

   `@file` makes esptool read its arguments from `flash_args.txt`: the flash settings, then one `offset file` pair per image. Do not retype the offsets.
4. **Provision** the board. A freshly flashed board has no master key, no WiFi credentials and no server address. Provisioning writes them into the flash (the `fctry` and `nvs` partitions); it is done by Copland, the provisioning tool of C3PO, which is not public yet, so **no public tool does it today**; the manual recipe is [docs/PROVISIONING.md](docs/PROVISIONING.md). Without a master key the firmware logs `crypto init failed - no master key?` and stops there: no network connection and no reboot.

> **Never** run `erase_flash` or `write_flash --erase-all` (`-e`): they wipe `nvs` and `fctry`, that is the board's master key and its configuration. Never write a `-app.bin` at `0x0`, and never type the offsets by hand. There is deliberately no merged image: one written at `0x0` would erase the master key of a board in service.

esptool 5 prints deprecation warnings before it writes; they are expected. All the flashing rules, the file table, the OTA update (`ota_update <url>` takes the `-app.bin` only, over `https://`) and the `esptool.py` versus `esptool` note: [docs/FLASHING.md](docs/FLASHING.md).

---

## Security Model

The short version, for 0.2.0:

- **Protected:** traffic to the server (ChaCha20-Poly1305, not TLS), server identity (mutual challenge-response), module integrity (HMAC-SHA256 checked before relocation), fault containment per module, OTA over `https://` only.
- **Not protected:** flash encryption is not available, NVS encryption is off, secure boot is off, and the master key is stored **in clear** in the `fctry` partition. One dump of the flash gives the key from which every other key of the board is derived, including the one that protects the stored WiFi credentials and server address. The WiFi password is also stored in clear by ESP-IDF in the `nvs` partition (namespace `nvs.net80211`), so it can be read without the key.
- A board that leaves your control has given up its master key. Treat it as compromised: revoke its key on the server and provision it again.

The full tables and the other limits of 0.2.0 (GPRS, OTA redirects, IPv6): [docs/SECURITY-MODEL.md](docs/SECURITY-MODEL.md) and [SECURITY.md](SECURITY.md#known-limits).

---

## Documentation

The files below are versioned with the code and are the reference. Background and hardware notes are also online at [docs.espilon.net](https://docs.espilon.net) ([Firmware](https://docs.espilon.net/firmware/), [Hardware](https://docs.espilon.net/hardware/)).

| Document | What is in it |
|----------|---------------|
| [docs/FLASHING.md](docs/FLASHING.md) | Boards in detail, release files, flashing rules, provisioning, OTA |
| [docs/PROVISIONING.md](docs/PROVISIONING.md) | Provision a board by hand: keys, images, flash |
| [docs/SECURITY-MODEL.md](docs/SECURITY-MODEL.md) | What 0.2.0 protects and what it does not |
| [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) | Key hierarchy, boot sequence, handshake, module lifecycle, panic isolation |
| [docs/COMMANDS.md](docs/COMMANDS.md) | Built-in commands: device, module management, OTA |
| [docs/USB.md](docs/USB.md) | USB device platform (ESP32-S3) |
| [docs/BUILDING.md](docs/BUILDING.md) | Building from source, release build, validation |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Components, tasks, flash layout, message flow |
| [docs/CRYPTO.md](docs/CRYPTO.md) | Key hierarchy, transport encryption, module signing |

Components: [ESPM](https://github.com/EspilonOrg/ESPM) (dynamic ELF loader and syscall table), `components/comm`, `components/crypto`, `components/espm_usb`, `components/nanopb`.

## Contributing

Contributions are welcome: [CONTRIBUTING.md](CONTRIBUTING.md) explains how to build, test and propose a change. Report vulnerabilities privately, as [SECURITY.md](SECURITY.md) says.

## License

GPLv3 - see [LICENSE](LICENSE). The ESPM submodule is MIT (permissive module
ABI); C3PO, the operator server, will be GPLv3 when published.
