# Building from Source

You only need this to change the firmware. To run it, [flash a release](../README.md#quick-start).

Requirements:

- ESP-IDF v5.3.2, in a **dedicated copy** at `~/esp-idf-espilon`. The build scripts
  modify it (the WiFi library and, for RISC-V chips, the panic handler), so do not
  point them at a shared ESP-IDF install.
- Python 3.11 or later, and `git`.
- Copland and C3PO are **not** needed to build.

The build has three steps: prepare ESP-IDF (step 1), weaken the WiFi blob (step 2), then build (step 3, by hand or with the release script).

## 1. Get the source and prepare ESP-IDF

**Create the dedicated ESP-IDF copy.** Clone ESP-IDF v5.3.2 (the version
pinned by `IDF_VERSION` in `.github/workflows/release.yml`) into a directory
named `esp-idf-espilon`, then install its tools. These are the standard
Espressif commands, with the destination changed:

```bash
git clone -b v5.3.2 --recursive https://github.com/espressif/esp-idf.git ~/esp-idf-espilon
cd ~/esp-idf-espilon
./install.sh esp32,esp32c3,esp32c6,esp32s3
```

- The name matters: `scripts/patch_wifi_blob.sh` refuses any `IDF_PATH` whose
  path does not contain `esp-idf-espilon` (step 2).
- `install.sh` takes `all`, one target, or a comma-separated list of targets.
  The list above is the four chips that `patch_wifi_blob.sh` handles by
  default.
- Nothing else is done by hand: step 2 weakens the WiFi blob, and
  `scripts/build_release.sh` applies the RISC-V patch to this copy when it is
  missing (see below for a manual build).

Then get the firmware source:

```bash
git clone --recurse-submodules https://github.com/EspilonOrg/Espilon-Firmware
cd Espilon-Firmware
```

`components/espm` is the ESPM git submodule (MIT). GitHub's "Source code" archives
leave submodules out and cannot build, so clone with `--recurse-submodules`.

**Building a RISC-V target (ESP32-C3, ESP32-C6) by hand?** `scripts/build_release.sh`
applies the panic-isolation patch to your ESP-IDF copy when it is missing. A bare
`idf.py` does not, and `CMakeLists.txt` then **refuses to configure** the target
with "RISC-V panic-isolation patch is not applied to this ESP-IDF checkout" rather
than silently producing a firmware where a module crash reboots the whole device.
To apply it yourself:

```bash
cd $IDF_PATH && patch -p1 --forward < /path/to/Espilon-Firmware/patches/riscv-vectors-espm-panic.patch
```

See `patches/riscv-vectors-espm-panic.patch` for why. It is not needed for Xtensa
targets (ESP32, ESP32-S3), which get this natively from ESP-IDF.

**If you have other RISC-V ESP-IDF projects**, patch a dedicated `$IDF_PATH`
for Espilon-Firmware instead of your default/shared install - the patch
redirects a global ESP-IDF symbol to one that only exists in this repo, so
any other RISC-V project sharing the same patched install will fail to
link.

## 2. Weaken the WiFi blob

Required for **every** target, Xtensa included, and not only for release
builds:

```bash
IDF_PATH=~/esp-idf-espilon ./scripts/patch_wifi_blob.sh
```

`components/comm/wifi_raw_tx.c` defines a strong
`ieee80211_raw_frame_sanity_check` to override the one in `libnet80211.a`,
which is what lets a module transmit raw 802.11 management frames. Both are strong in a
stock ESP-IDF, and `components/comm` is `WHOLE_ARCHIVE`, so the link fails
outright:

```
multiple definition of `ieee80211_raw_frame_sanity_check'
collect2: error: ld returned 1 exit status
```

`build_release.sh` runs this for you. A manual build with a bare `idf.py` does
not touch the IDF, so run it once yourself before building by hand.

The script refuses to patch anything whose path does not contain
`esp-idf-espilon`, so that a shared ESP-IDF is never modified behind your
back. In a disposable CI container, `ESPILON_IDF_EPHEMERAL=1` lifts that.

## 3. Build

### Manual build

Three commands, once steps 1 and 2 are done:

```bash
export IDF_PATH=~/esp-idf-espilon          # not the shared ~/esp-idf
. $IDF_PATH/export.sh

idf.py -D SDKCONFIG_DEFAULTS='configs/base;configs/esp32c6' set-target esp32c6
idf.py build
```

The overlays must be given on the `set-target` command. `set-target` is the step that writes `sdkconfig`; once that file exists, the overlays of a later command are ignored, and the build falls back to the single-app partition table (a 1 MB factory slot at 0x10000, which covers `fctry` and `nvs_key`) instead of `partitions.csv`. If you change the overlays or the chip, delete `sdkconfig` first.

The config overlays, and a caveat about `sdkconfig.defaults.<target>` files, are listed at the end of this section.

### Release build

The release script is what produces the published files. It adds the ABI guard and the staging and verification of a release set.

`scripts/build_release.sh <version> [target ...]` is the canonical build. It
composes the config overlays (`configs/base`, the chip, an optional board), weakens
the WiFi raw-frame gate, applies the RISC-V patch to the ESP-IDF copy if it is
missing, enforces the ESPM ABI guard, and writes each target to
`dist/build/<version>/<target>/`. With no target it builds the seven targets of
[Supported Boards](FLASHING.md#supported-boards):

```bash
export IDF_PATH=~/esp-idf-espilon          # the patched copy, see above
ESPILON_ABI_GUARD=publish-reference ./scripts/build_release.sh v0.2.0 esp32c6
```

The version you pass names the output folder and the files, and `version.txt` must
say the same number without the `v`: the application descriptor is built from it,
and `verify_release.sh` refuses a set whose descriptor and manifest disagree.

**The ABI guard.** C3PO, the module compiler, keeps a vendored copy of the ESPM
headers. A firmware and a module compiler that disagree on them both build cleanly
and then misbehave at run time, so the build refuses to start when the copies
differ. By default it compares with `../c3po/espm/include`, and with no C3PO
checked out there it stops:

```
ERROR: vendored ESPM headers not found: .../c3po/espm/include
  The ABI guard cannot run, and a build without it proves nothing.
  Point ESPM_VENDORED_DIR at the c3po espm/include directory.
```

C3PO is not public yet, so the command above asks for the other half of the guard
by name. `ESPILON_ABI_GUARD=publish-reference` skips the comparison, says so in the
log (`ABI guard: comparison SKIPPED on request`), and writes the canonical headers
as `dist/build/<version>/espm-<ESPM version>-include.tar.gz`, the archive a release
publishes. The comparison then belongs to C3PO's CI. Any other value of
`ESPILON_ABI_GUARD` is refused, and so is setting `ESPM_VENDORED_DIR` together with
it.

Then stage the build as a release set and verify it:

```bash
./scripts/stage_dist.sh v0.2.0
./scripts/verify_release.sh dist/release/v0.2.0/esp32c6-ble esp32c6
```

`stage_dist.sh <version>` turns `dist/build/<version>/<target>/` into
`dist/release/<version>/<chip>-<variant>/`, the six files of a release set.
`verify_release.sh <folder> [chip]` checks the whole set: the manifest, the
`flash_args.txt` against the partition table, that no write reaches `nvs`, `fctry`
or `nvs_key`, the image headers and checksums, the version, and the BLE variant. It
takes a DIRECTORY: what matters is not that one file is valid but that these files
together start a board. It prints nothing and exits 0 when the set is sound;
otherwise it prints `[ XX ] <set>` with the reasons and exits 1.

### Config overlays

Config overlays live in `configs/`: `esp32`, `esp32c3`, `esp32c3-noble`, `esp32c6`,
`esp32c6-noble`, `esp32s3`, `esp32s3-noble`, `esp32s3-v0.2`, `esp32s3-cam` (does not
build in 0.2.0), the board overlays under `configs/boards/` and the profiles under
`configs/profiles/`. A `-noble` overlay builds the same target with Bluetooth
compiled out. `configs/profiles/dev-ota-http` is for development builds that must
accept `http://` OTA URLs; `build_release.sh` never composes it.

> A bare `idf.py` also reads any `sdkconfig.defaults.<target>` file next to the
> defaults you pass; a stray one can silently re-enable Bluetooth in a `-noble`
> build. `build_release.sh` avoids this by composing into a name with no
> per-target sibling - prefer it for anything you intend to ship.

In the release images, credentials (WiFi SSID/password, server address, device identity) are not compiled into the binary. A build you configure yourself can carry `CONFIG_*` fallback values, which the firmware uses when no config is found in NVS (`main/espilon.c:96-98`, `:122`). Provisioning writes the master key and the device identity to the `fctry` NVS partition, in clear, and the WiFi and server settings to the `nvs` partition as encrypted blobs: see the [Security Model](SECURITY-MODEL.md#security-model).

## Validation

Release images are validated on real boards before a release is published, with the
test suite the maintainers run on their bench. That suite is not part of this
repository. The results for the exact files of a release are in the "Validated on"
section of that release's notes, with the sha256 prefix of the application that was
tested; the notes also say which targets were not validated on silicon.

Results measured on earlier local builds are not repeated here: they predate the
renumbering of the module ABI to 1 and do not describe 0.2.0.
