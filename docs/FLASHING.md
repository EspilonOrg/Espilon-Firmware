# Flashing a release

The detail behind the [Quick start](../README.md#quick-start) of the README: which files to download, what each does, the exact flashing rules, and how to update a board in service. Everything here starts from the files of a [GitHub release](https://github.com/EspilonOrg/Espilon-Firmware/releases); nothing needs a build.

## Supported Boards

A release publishes seven sets of files, for four chips. Find your chip, pick
the set, and use its name as the file prefix (`espilon-firmware-<version>-<set>-...`).


| Chip | Architecture | Release set | Build target | Bluetooth LE | Bootloader at |
|------|--------------|-------------|--------------|:------------:|:-------------:|
| ESP32 | Xtensa LX6, dual core | `esp32-noble` | `esp32` | not built | `0x1000` |
| ESP32-C3 | RISC-V, single core | `esp32c3-ble` / `esp32c3-noble` | `esp32c3` / `esp32c3-noble` | yes / not built | `0x0` |
| ESP32-C6 | RISC-V, single core | `esp32c6-ble` / `esp32c6-noble` | `esp32c6` / `esp32c6-noble` | yes / not built | `0x0` |
| ESP32-S3 | Xtensa LX7, dual core | `esp32s3-ble` / `esp32s3-noble` | `esp32s3` / `esp32s3-noble` | yes / not built | `0x0` |

- `-noble` is a build with Bluetooth compiled out; `-ble` keeps it. The classic
  ESP32 silicon has Bluetooth, but 0.2.0 publishes it as `-noble` only.
- **ESP32-S3 revision v0.2** (2022-2023 batches): use `esp32s3-noble`. The
  Bluetooth controller ROM of that revision has a silicon errata (async abort), so
  BLE is only trustworthy on S3 v0.3 and later. esptool prints the revision when it
  connects (for example `Chip is ESP32-S3 (revision v0.2)`); `esptool -p /dev/ttyACM0 chip_id`
  is enough to see it.
- **ESP32-C3 and ESP32-C6**: the hardware memory protection (W^X) is turned off in
  their images, because modules could not execute otherwise.
- The images are built for a **4 MB** flash (ESP32, ESP32-C3, ESP32-C6), except the
  two ESP32-S3 sets (`esp32s3-ble`, `esp32s3-noble`), whose image header says
  **16 MB**. All use the partition table of [`partitions.csv`](../partitions.csv),
  which ends at `0x3E0000` and so fits in 4 MB. What an S3 with less than 16 MB of
  flash does with these images has not been tested.

Not in the release matrix:

- **GPRS boards** (`esp32-tcall-sim800l`, `esp32-sim7070g`; overlays in
  [`configs/boards/`](../configs/boards/)). The GPRS transport is experimental, it has
  known weaknesses that 0.2.0 does not fix, and no
  release image enables it. You can still build it by naming the target.
- **`esp32s3-cam`**: not supported in 0.2.0, its configuration does not build.
- **ESP32-S2, ESP32-H2** and any chip not listed above: no configuration in this
  repository.
- `esp32s3-v0.2` is an older profile, still buildable by name. Use `esp32s3-noble`
  on an S3 revision v0.2.

---

## 1. Download

Put these in one empty folder:

- the six files of your board, whose names start with
  `espilon-firmware-<version>-<set>-` (the set is in [Supported Boards](FLASHING.md#supported-boards)), and
- `SHA256SUMS`.

| File | Written at | What it is |
|---|---|---|
| `...-bootloader.bin` | `0x0` (`0x1000` on the classic ESP32) | second-stage bootloader |
| `...-partition-table.bin` | `0x8000` | partition table |
| `...-ota-data.bin` | `0x11000` | which OTA slot boots |
| `...-app.bin` | `0x20000` | the firmware |
| `...-flash_args.txt` | n/a | flash mode, frequency, size, and the offset of each file above: the authority on offsets |
| `...-manifest.json` | n/a | role, offset, size and sha256 of each image |

A release has 44 assets: seven sets of six files, `espm-<version>-include.tar.gz`
(the ESPM headers this firmware was built with, needed only to compile modules)
and `SHA256SUMS`, which lists the other 43.

## 2. Verify

From that folder:

```bash
sha256sum -c --ignore-missing SHA256SUMS
```

Every file you downloaded must print `OK`. `--ignore-missing` skips the files of the
release you did not download; without it `sha256sum` reports each of them as
missing and exits 1. If you downloaded all 44 assets, drop the option.

`SHA256SUMS` catches a corrupted or incomplete download. It is published next to
the files it lists and nothing signs it, so it does not catch a deliberate
substitution: nothing in a 0.2.0 release is signed.

## 3. Flash

Still in that folder, with the board connected:

```bash
esptool --chip esp32c6 -p /dev/ttyACM0 -b 460800 \
    write_flash @espilon-firmware-0.2.0-esp32c6-ble-flash_args.txt
```

Change `--chip`, the port and the file name for your board (`esp32`, `esp32c3`,
`esp32c6` or `esp32s3`, and the set from [Supported Boards](FLASHING.md#supported-boards), for
example `esp32s3-noble`). `@file` makes esptool read its arguments from
`flash_args.txt`: the flash settings, then one `offset file` pair per image. Do not
retype the offsets: `flash_args.txt` is the authority on them.

esptool 5 prints four deprecation warnings before it starts to write, and they are
expected. One is about the command you typed. The other three are about the options
inside `flash_args.txt`, which esptool reads from the file:

```text
Warning: Deprecated: Option '--flash_mode' is deprecated. Use '--flash-mode' instead.
Warning: Deprecated: Option '--flash_freq' is deprecated. Use '--flash-freq' instead.
Warning: Deprecated: Option '--flash_size' is deprecated. Use '--flash-size' instead.
Warning: Deprecated: Command 'write_flash' is deprecated. Use 'write-flash' instead.
```

Newer 5.x releases print `WARNING:` in capitals instead of `Warning:`; the rest of
each line is the same. `flash_args.txt` keeps the underscore spellings so that
esptool 4 can read it as well, and esptool 5 still accepts them. The warnings change
nothing about what is written: leave the file as it is.

`write_flash` erases only the sectors it writes. No file of a release reaches `nvs`
(`0x9000`), `fctry` (`0x14000`) or `nvs_key` (`0x1a000`), so flashing a release over
a provisioned board keeps its provisioning. There is deliberately **no merged
image**: one written at `0x0` would span about 1.6 MB and erase the master key of a
board in service.

**Never** do any of these:

- `erase_flash`, or `write_flash --erase-all` (`-e`). They wipe `nvs` and `fctry`,
  that is the board's master key and its configuration, and the board has to be
  provisioned again.
- Write a `-app.bin` at `0x0`. It is an application, not a bootloader: the board
  will not boot.
- Type the offsets by hand instead of reading them from `flash_args.txt`.

> **`esptool.py` or `esptool`?** ESP-IDF v5.3 installs `esptool.py` (v4.11).
> `pip install esptool` gives `esptool` (v5.x) plus a deprecated `esptool.py`
> alias that prints a warning. The commands on this page work with either, so
> use whichever your `PATH` has. Keep the underscore spellings (`write_flash`,
> `chip_id`): v4.11 rejects `write-flash` ("invalid choice"), while v5 accepts both
> and prints a harmless deprecation warning for each underscore spelling it meets,
> the options inside `flash_args.txt` included (described above).

## 4. Provision the board

A freshly flashed board has no master key, no WiFi credentials and no server
address. Provisioning writes the master key and the device identity to the `fctry`
partition and the encrypted WiFi and server settings to `nvs`. Copland, the
provisioning tool of C3PO, does it, and C3PO is not public yet. Until it is,
**there is no public tool to provision a board**, but the format is documented and
you can do it by hand: follow [Provisioning a board by hand](PROVISIONING.md). Its
rules come first: never `erase_flash`, read the offsets from the partition table of
the board, leave `nvs_key` alone, know that the master key sits in clear in the flash
([Security model](SECURITY-MODEL.md#not-protected-in-020)), and register the same key
with your server.

What a board without a master key does: it boots, logs
`crypto init failed - no master key?` on the serial console and stops there: no
network connection and no reboot. Provisioning writes the flash.

## 5. Update a board already in service (OTA)

`ota_update <url>` takes the **`-app.bin`** file only, and writes it to the inactive
OTA slot. Any other file of the release starts with a bootloader or a partition
table and is rejected by image validation. In release images the URL must start with
`https://`; anything else is refused with `only https:// URLs are accepted - plain
HTTP needs a dev build`. After a successful write the board reboots into the new
image, which is marked valid only once it completes a handshake with the server.
Until then its rollback stays armed: the board does not restart by itself after a
failed handshake, so the new image keeps running offline, and the bootloader goes
back to the previous image only at the next reset (power loss, crash, watchdog).

A board still running one of the v0.2.1 to v0.2.3 images published earlier from a retired repository (numbered higher, but older)
speaks protocol v1 only. This 0.2.0 image speaks v2 only, so it cannot be reached by OTA
from a v1 server: reflash it over serial as in [section 3](#3-flash). It will then need a
server that speaks v2; C3PO is not public yet. See [CRYPTO.md](CRYPTO.md#v1-fallback).
