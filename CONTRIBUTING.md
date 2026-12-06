# Contributing to Espilon-Firmware

Thank you for helping. This firmware is research tooling for boards you own or are authorized to test; read [Scope and authorized use](README.md#scope-and-authorized-use) first. Contributions are accepted under the project license, GPLv3 ([LICENSE](LICENSE)).

## Before you start

- Open an issue before starting significant work, so the approach can be agreed first.
- A **vulnerability** is not an issue. Report it privately, as [SECURITY.md](SECURITY.md) says.
- The module loader, the syscall table and the module headers belong to ESPM (`components/espm`, a git submodule, MIT). A change to them goes to the ESPM repository, not to a pull request here; do not edit files under `components/espm` in a firmware change.
- Some changes break boards already in service: the wire protocol (`components/nanopb`), the cryptography (`components/crypto`), the layout of what is stored in NVS (`components/comm/nvs_config.c`) and the partition table (`partitions.csv`). Discuss them in an issue first. `scripts/verify_release.sh` keeps its own copy of the partition layout and fails every release if `partitions.csv` changes without it; that is intended.

## Repository layout

| Path | What is in it |
|---|---|
| `main/` | entry point (`espilon.c`) and the Kconfig menu |
| `components/comm/` | WiFi and GPRS transport, message framing, command dispatch, the module-loader commands, OTA |
| `components/crypto/` | ChaCha20-Poly1305, HKDF, key handling |
| `components/espm_usb/` | TinyUSB glue behind the ESPM USB-device syscalls (ESP32-S3 only) |
| `components/nanopb/` | protobuf framing |
| `components/espm/` | ESPM, a git submodule |
| `configs/` | config overlays: `base`, one per chip, `boards/`, `profiles/` |
| `scripts/` | build, stage and verify scripts |
| `patches/` | the ESP-IDF patch that makes panic isolation work on RISC-V |
| `docs/` | user and developer documentation |
| `.github/` | the release workflow and the Dependabot configuration |

## Build

You need ESP-IDF v5.3.2 in a dedicated copy at `~/esp-idf-espilon`, and Python 3.11 or later. [docs/BUILDING.md](docs/BUILDING.md) explains why the copy is dedicated and what the scripts patch in it.

```bash
export IDF_PATH=~/esp-idf-espilon
ESPILON_ABI_GUARD=publish-reference ./scripts/build_release.sh v0.2.0 esp32c6
```

`ESPILON_ABI_GUARD=publish-reference` is for contributors who have no C3PO checkout (C3PO is not public yet): the build skips the comparison of the ESPM headers with the module compiler's copy and says so in its log. C3PO's own CI makes that comparison. `version.txt` must say the version you pass, without the `v`, or the next step refuses the set.

With no target the script builds the seven release targets; name a target to build one, for example `esp32s3-noble`. Build every target your change can reach: a change in `components/comm` reaches all of them, one in `components/espm_usb` only the ESP32-S3 targets.

Then stage the build as a release set and check it:

```bash
./scripts/stage_dist.sh v0.2.0
./scripts/verify_release.sh dist/release/v0.2.0/esp32c6-ble esp32c6
```

`verify_release.sh` prints nothing and exits 0 when the set is sound. Otherwise it prints `[ XX ] <set>` with the reasons and exits 1.

## Test

Three components carry host tests, run on a PC with no board:

- `components/crypto/test_host/run.sh`: send counters, length bounds and session key wipe of `components/crypto/crypto.c`. It compiles the mbedtls sources of `$IDF_PATH` (default `~/esp-idf-espilon`) and exits 0 when every case passes.
- `components/espm_usb/test_host/run.sh`: descriptor and SCSI reply bounds of `components/espm_usb`.
- `components/comm/test_host/run.sh`: `nvs_config.c` wipes the cleartext config values it decrypts, and `c3po_decode_and_exec` wipes its buffers and enforces the line limit. No ESP-IDF needed.

No CI runs them: the only CI workflow is the release workflow (`.github/workflows/release.yml`), which runs on a version tag. The ESPM submodule moves through Dependabot pull requests (`.github/dependabot.yml`), and no CI runs on them either. What we ask for:

1. **Build** every target your change can reach, with the commands above. A change must not add compiler warnings. If it touches `components/comm`, `components/crypto` or `components/espm_usb`, run that component's host tests too.
2. **Stage and verify** the result with `stage_dist.sh` and `verify_release.sh`, as above.
3. **Run it on a board**, and say in the pull request which chip and revision, which image, what you ran and what you saw. Firmware changes need this. Until C3PO is public you cannot provision a board, so most of the run-time path (handshake, module loading) cannot be exercised from outside; say what you could test, for example the boot output on the serial console.
4. For a change to the USB device platform, connect the ESP32-S3 straight to the host. Never put a hub between them: it causes intermittent errors.

## Propose a change

1. Fork the repository and branch from `main`.
2. Keep each commit to one change, with a [Conventional Commits](https://www.conventionalcommits.org/) message in English: a type, a scope, a short imperative subject. For example `fix(usb): refuse more raw strings than the table holds`, `chore(deps): pin managed components exactly`, `security(config): -Os, strong stack protector, silent asserts`.
3. Write code, comments and messages in English.
4. Open a pull request that says what changes and why, which targets you built, which board you ran it on and what you saw, and any visible change for modules or for the server.
5. Never commit credentials, keys, `.env` files or firmware binaries. `build/`, `sdkconfig*`, `managed_components/` and `dist/build/` are ignored; keep it that way. Commit a changed `dependencies.lock.<chip>` only when you changed a component version on purpose.

## License

Firmware contributions are GPLv3. ESPM (`components/espm`) is MIT; contributions to ESPM follow its license.
