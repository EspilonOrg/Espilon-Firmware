# dist/

Build output and release artifacts. The first segment of a path tells which of the two families a directory belongs to.

```
dist/
  build/<version>/<target>/                what build_release.sh produces
  release/<version>/<chip>-<variant>/      what a release publishes
```

Git tracks nothing under `dist/` except this file (see `.gitignore`). The source of truth for a published binary is the GitHub release.

## What a release contains

Six files per set, in one flat folder. There is no merged image.

| File | Offset | Role |
|---|---|---|
| `...-app.bin` | `0x20000` | the application |
| `...-bootloader.bin` | `0x0` (`0x1000` on esp32 and esp32s2) | bootloader |
| `...-partition-table.bin` | `0x8000` | partition table |
| `...-ota-data.bin` | `0x11000` | which OTA slot boots |
| `...-flash_args.txt` | n/a | flash settings and the offset of each file: the authority on offsets |
| `...-manifest.json` | n/a | role, offset, sha256 and size of each image |

None of these files covers `nvs` (`0x9000`), `fctry` (`0x14000`) or `nvs_key` (`0x1a000`), so flashing a release does not overwrite the provisioning data of a board.

## Flash a new board

```
esptool --chip esp32c6 -p /dev/ttyACM0 write_flash @espilon-firmware-<version>-esp32c6-ble-flash_args.txt
```

Take the offsets from `flash_args.txt`; do not retype them. Never run `erase_flash`: it erases the provisioning partitions.

## Update a board in service

`ota_update <url>` takes the application only, that is the `...-app.bin` file. Any other file starts with a bootloader or a partition table and is refused when the image is validated.

## The chain

```
scripts/build_release.sh              -> dist/build/<version>/<target>/
scripts/stage_dist.sh                 -> dist/release/<version>/<chip>-<variant>/
scripts/verify_release.sh <folder>    checks the whole set
```

`verify_release.sh` takes a folder, not a file. It checks the manifest checksums, that the four roles are present once each, and that the announced bootloader offset is the one the ROM of that chip reads, taken from its own table and not from `flash_args.txt`.

## Variants

`-noble` means Bluetooth is compiled out of the image. Use it on an ESP32-S3 revision v0.2, whose Bluetooth ROM has an erratum.
