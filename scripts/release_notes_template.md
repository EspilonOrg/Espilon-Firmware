<!--
DRAFT release body, rendered by .github/workflows/release.yml (job publish).
Filled by the job: VERSION, FW_COMMIT_SHORT, ESPM_VERSION, ESPM_COMMIT_SHORT,
ESPM_API, IDF_VERSION, RUN_URL.
Written by hand in the draft, after the bench pass on THESE artifacts and
before publishing: every field still in braces below. Remove these comments.
-->
# Espilon Firmware {VERSION}

Research firmware for ESP32-family boards: it boots as an empty shell, connects to a C3PO operator server over an
encrypted channel, and runs ESPM modules loaded at runtime, without reflashing. For authorized research on hardware
you own or are explicitly allowed to test. See [Scope and authorized use](https://github.com/EspilonOrg/Espilon-Firmware#scope-and-authorized-use).

| | |
|---|---|
| Firmware | {VERSION} (`{FW_COMMIT_SHORT}`) |
| ESPM | {ESPM_VERSION} (`{ESPM_COMMIT_SHORT}`), module ABI `ESPM_API_VERSION {ESPM_API}` |
| Built with | ESP-IDF {IDF_VERSION}, in CI ({RUN_URL}) |
| License | GPL-3.0 (firmware), MIT (ESPM), Apache-2.0 (ESP-IDF), Espressif binary libraries under their own terms |

## Pick your files

Every board needs the four images of ONE row, plus its `flash_args.txt`. Nothing here is a merged image, and no file
covers `nvs` (0x9000), `fctry` (0x14000) or `nvs_key` (0x1a000): flashing an update never erases a provisioned board.

| Chip | Variant | Prefix | Bootloader at | Notes |
|---|---|---|---|---|
| ESP32 | noble | `espilon-firmware-{VERSION}-esp32-noble-` | `0x1000` | Bluetooth not built |
| ESP32-C3 | ble / noble | `espilon-firmware-{VERSION}-esp32c3-ble-` / `...-esp32c3-noble-` | `0x0` | memory protection (W^X) is off on C3, required to run modules |
| ESP32-C6 | ble / noble | `espilon-firmware-{VERSION}-esp32c6-ble-` / `...-esp32c6-noble-` | `0x0` | |
| ESP32-S3 | ble / noble | `espilon-firmware-{VERSION}-esp32s3-ble-` / `...-esp32s3-noble-` | `0x0` | **revision v0.2: use `noble`** (BT controller ROM errata) |

Each prefix is followed by `bootloader.bin`, `partition-table.bin`, `ota-data.bin`, `app.bin`, `flash_args.txt` and
`manifest.json`. `-noble` = Bluetooth compiled out. Your chip revision is printed by any esptool command
(`Chip is ESP32-S3 (revision v0.2)`).

## Verify

```bash
sha256sum -c --ignore-missing SHA256SUMS
```

`SHA256SUMS` covers every file of this release, the manifests and `flash_args.txt` included.
`espm-{ESPM_VERSION}-include.tar.gz` holds the ESPM headers this firmware was built with: modules compile against
them, and C3PO checks its own copy against this archive.

## Flash a new board (serial)

```bash
esptool --chip <chip> -p /dev/ttyACM0 -b 460800 \
    write_flash @espilon-firmware-{VERSION}-<chip>-<variant>-flash_args.txt
```

Run it from the directory holding the files. Never `erase_flash`, never `--erase-all`: they wipe the provisioning.
`esptool.py` (ESP-IDF 5.3) and `esptool` (pip, v5) both accept this file.

## Update a board already in service (OTA)

`ota_update <url>` takes the `-app.bin` file ONLY. Any other file starts with a bootloader or a partition table and is
refused at image validation.

## Provision

A fresh board has no WiFi credentials, no server address and no key. {PROVISIONING_TEXT}
<!-- While C3PO is not public: "Provisioning is done by copland, part of C3PO, which is not public yet.
     Until then this firmware boots, prints its unprovisioned state on the serial console, and waits." -->

## Compatibility

- Modules must be built against ESPM {ESPM_VERSION} headers (`ESPM_API_VERSION {ESPM_API}`). The loader refuses a module
  asking for a higher API. Prebuilt modules from the pre-release period (labels "v4".."v9", "API 5", "API 6") are refused:
  rebuild them.
- Partition layout: {PARTITION_SUMMARY} (unchanged since {LAYOUT_SINCE}).
- {UPGRADE_NOTE}
<!-- e.g. "Boards running the v0.2.1 to v0.2.3 images published earlier from a retired repository speak protocol v1 only: reflash them over serial; they then need a server that speaks v2 (C3PO is not public yet)." -->

## Security posture of this image (read before deploying)

- **No flash encryption, no secure boot.** Anyone with the board can read the flash, including the provisioned key material.
- **OTA over plain HTTP is {OTA_HTTP_STATE}**; OTA images are not signed. {OTA_HTTP_ADVICE}
- ROM download mode and JTAG are left enabled (eFuses are never burned by this image).
- The ESP-IDF WiFi library is patched at build time so that modules can transmit raw 802.11 management frames
  (`scripts/patch_wifi_blob.sh`). Transmitting such frames is regulated: use a shielded or authorized setup.
- Report vulnerabilities privately: see [SECURITY.md](https://github.com/EspilonOrg/Espilon-Firmware/blob/v{VERSION}/SECURITY.md).

## Validated on

| Suite | {CHIP_A} | {CHIP_B} | {CHIP_C} |
|---|---|---|---|
| `full` | {N}/{M} | {N}/{M} | {N}/{M} |

Measured {DATE} on the CI artifacts of this release (app sha256 `{APP_SHA_PREFIX}...`), not on a local build.
Not validated on silicon: {UNVALIDATED_TARGETS}.

## Source

ESPM is a git submodule, which GitHub's "Source code" archives leave out. The complete source of this release:
`git clone --recursive --branch v{VERSION} https://github.com/EspilonOrg/Espilon-Firmware`

## Changes

{CHANGELOG_SECTION}
<!-- copy of this version's section of CHANGELOG.md -->

Full history: [CHANGELOG.md](https://github.com/EspilonOrg/Espilon-Firmware/blob/v{VERSION}/CHANGELOG.md)
