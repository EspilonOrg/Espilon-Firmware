# How it works

Key hierarchy, boot sequence, handshake, module lifecycle and panic isolation of Espilon-Firmware.

## Key Hierarchy

One 256-bit `master_key` per board, stored **in clear** in the `fctry` NVS partition,
yields three keys at boot (`derived_key`, `signing_key`, `config_key`) and is then
zeroed from RAM. A fourth key, `session_key`, is derived at each connection and never
stored. The copy of `master_key` in flash is not protected: see the [Security Model](SECURITY-MODEL.md#security-model).
The diagram of the keys, the HKDF inputs and what each key is used for are in
[CRYPTO.md](CRYPTO.md#key-hierarchy).

## Boot Sequence

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/boot-sequence-dark.svg">
  <img alt="Boot sequence: Boot reads the master key and decrypts the config from NVS, connects WiFi, starts the encrypted transport, handshakes silently with C3PO, then C3PO injects modules that the agent verifies, relocates and runs" src="img/boot-sequence.svg">
</picture>

In words: the board reads its master key and decrypts its WiFi and server settings
from flash, joins the WiFi network, opens the encrypted connection and performs the
handshake with C3PO. Only then can C3PO send modules, which the board verifies,
relocates and runs. A board with no master key stops at the first step (see
[Provision the board](FLASHING.md#4-provision-the-board)).

## Silent Handshake

No plaintext device ID or credentials are ever sent over the wire. The handshake
is mutual: the server sends a nonce, the board answers with its `device_id` and its
own nonce encrypted under `derived_key`, the server acknowledges with a frame that
binds both nonces, and both sides then derive a per-connection `session_key`.
Frames captured in a past session do not decrypt in a new one. The message
sequence is in [CRYPTO.md](CRYPTO.md#silent-handshake).

## Module Lifecycle

Modules arrive as signed ELF blobs, get relocated into IRAM (or PSRAM on S3), and run in isolated FreeRTOS tasks. Each module has an independent watchdog, unless it was loaded with a timeout of `0`. On stop, IRAM is zeroed. A module loaded with `persist` is the exception to "nothing in flash": its signed blob is also stored in NVS and reloaded at boot until `mod_unpersist` removes it.

## Panic Isolation

On **Xtensa** (ESP32, ESP32-S3): ESPM registers a custom exception handler. An unhandled fault inside a module task kills only that module and frees its IRAM. Other modules keep running. No reboot.

On **RISC-V** (ESP32-C3/C6): ESP-IDF exposes no per-cause exception hook, unlike Xtensa's `xt_set_exception_handler()`. The fix is a patch to ESP-IDF (`patches/riscv-vectors-espm-panic.patch`) that redirects the single `panic_from_exception` entry point to a handler. That handler redirects the faulting task so that it ends the module instead of the board. The build fails loudly if the patch is missing on a RISC-V target. Hardware-verified on ESP32-C6; C3 uses the identical code path but is untested.
