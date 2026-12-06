# Architecture

## Overview

Espilon Firmware is a hollow-shell ESP32 firmware. The flash contains zero capabilities at rest - all features arrive as signed relocatable ELF modules loaded into IRAM (or PSRAM on S3) at runtime over an encrypted channel. No module is in flash unless one was loaded with `persist`.

---

## Component structure

```
espilon-firmware/
├── main/
│   └── espilon.c               Entry point - boot sequence only
├── components/
│   ├── nanopb/                 nanoPB + command protobuf schema
│   │   ├── c3po.proto          Command schema (source of truth)
│   │   └── c3po.pb.c / pb_*.c
│   ├── crypto/                 ChaCha20-Poly1305 AEAD + HKDF
│   │   └── include/crypto.h
│   ├── comm/                   Command stack: transport + protocol + dispatch
│   │   ├── com.c               Transport start (WiFi or GPRS)
│   │   ├── transport.c         Shared TCP transport (WiFi + GPRS)
│   │   ├── wifi.c              WiFi STA - connect, TCP client
│   │   ├── gprs.c              GPRS/PPP - esp_modem, NVS pin config
│   │   ├── wifi_raw_tx.c       Raw 802.11 frame override (see BUILDING.md)
│   │   ├── nvs_config.c        Decrypts the WiFi/server config from nvs
│   │   ├── messages.c          Outbound: proto encode + encrypt + net_send
│   │   ├── dispatch.c          Receive pipeline: base64 + decrypt + proto + exec
│   │   ├── process.c           Static + dynamic command registry (mutex-protected)
│   │   ├── ota.c               ota_update / ota_status
│   │   ├── loader.c            ESPM commands: mod_chunk / mod_load / mod_stop ...
│   │   └── tun_hooks.c         Tunnel syscalls tun_begin / tun_seal / tun_open, forwarded to crypto
│   ├── espm_usb/               USB device platform glue (ESP32-S3, see USB.md)
│   └── espm/                   ESPM submodule - dynamic ELF loader
│       ├── include/            16 public headers (module ABI in espm_module.h, ABI 2)
│       └── src/                loader, Xtensa and RISC-V relocators, signature
│                               verifier, syscall table, registry, watchdog
└── partitions.csv
```

---

## Dependency graph

```
nanopb  <--  crypto  <--  comm  <--  main
                 ^          ^
               espm        espm
```

- `nanopb`: no local dependencies
- `crypto`: depends on `espm` (signing key init) and `nanopb`
- `comm`: depends on `crypto`, `nanopb` and `espm` (`loader.c` calls the ESPM loader and registry)
- `espm`: standalone, no dependency on `comm` or `crypto`

(`components/comm/CMakeLists.txt` and `components/crypto/CMakeLists.txt` are the authority.)

---

## Boot sequence

```
app_main()
  |
  +-- init_nvs()                  Init default NVS partition
  |
  +-- crypto_init()               Open fctry NVS -> read master_key (32 bytes, in clear)
  |     +-- HKDF -> derived_key   Handshake key, transport key until a session key exists
  |     +-- HKDF -> signing_key   HMAC-SHA256 module verification key
  |     +-- HKDF -> config_key    Decrypts the espilon-cfg values in nvs
  |     +-- zero master_key       Immediate wipe after derivation
  |
  +-- nvs_config_load()           Decrypt WiFi SSID/pass + server IP/port
  |
  +-- espm_registry_init()        Init dynamic command registry
  |
  +-- espilon_cmd_registry_init() Register static commands
  |
  +-- espm_persist_init()         Open the persisted-module store
  |
  +-- espm_persist_autoload()     Reload persisted modules from NVS (if any)
  |
  +-- vTaskDelay(1200 ms)         Radio stabilisation delay
  |
  +-- com_init()                  Start transport:
        WiFi  -> tcp_client_task (core 0, 12 KB stack)
        GPRS  -> gprs_init() -> tcp_client_task on PPP_GOT_IP
```

---

## Silent handshake

No plaintext device ID or credentials are ever sent over the wire. Both sides
contribute a nonce and the session key depends on both, so a recording does not replay on a new connection (within one connection a frame can be repeated, see [CRYPTO.md](CRYPTO.md)). The message sequence and the key
derivation are in [CRYPTO.md](CRYPTO.md#handshake).

---

## FreeRTOS tasks

The priority column matters: the receive task and the command worker sit above module tasks, so a busy module cannot starve the channel (`components/comm/comm_prio.h`).

| Task | Stack | Priority | Core | Launched by | Role |
|------|-------|:--------:|------|-------------|------|
| `c3po_task` | 12 KB | 7 | 0 | `wifi.c` on `IP_EVENT_STA_GOT_IP` | WiFi: connect to C3PO + RX loop |
| `c3po_task` | 12 KB | 7 | 0 | `gprs.c` on `IP_EVENT_PPP_GOT_IP` | GPRS: same task, different trigger |
| `espm_cmdw` | 12 KB | 6 | -1 | `process.c` at command registry init | Command worker: runs commands off the receive task |
| `mod_load` | 4 KB | 5 | -1 | `loader.c` on `mod_load` | Verify, relocate and start one module (self-deletes) |
| `ota_task` | 8 KB | 5 | -1 | `ota.c` on `ota_update` command | OTA download + flash (self-deletes) |
| `ppp_restart` | 3 KB | 4 | -1 | `gprs.c` on `IP_EVENT_PPP_LOST_IP` | GPRS: reconnect on link loss (self-deletes) |
| `espm_wd` | 6 KB | 8 | -1 | ESPM, at registry init | Module watchdog |
| `espm_reap` | 6 KB | 8 | -1 | ESPM, at registry init | Finishes the teardown of a stopped module |
| `espm_<name>` | configurable | 5 requested | -1 | `loader.c` on `mod_load` | The module's own task. Its priority, and that of every task a module creates, is capped by `ESPM_MODULE_TASK_PRIO_MAX` (default 4, at most 5 in this firmware: `comm_prio.h` stops the build when the ceiling reaches the priority of `espm_cmdw`), always below `espm_cmdw` and `c3po_task` |

---

## Flash layout

| Partition | Offset | Size | Purpose |
|-----------|--------|------|---------|
| `nvs` | 0x009000 | 32 KB | WiFi driver state (namespace `nvs.net80211`, which holds the WiFi SSID and password in clear), the `espilon-cfg` namespace (WiFi SSID/password and server address, as ChaCha20-Poly1305 blobs) and the `espm` namespace of persisted modules |
| `otadata` | 0x011000 | 8 KB | OTA slot selection |
| `phy_init` | 0x013000 | 4 KB | RF calibration |
| `fctry` | 0x014000 | 24 KB | `master_key` + `device_id`, written once by Copland and **stored in clear** (plain NVS) |
| `nvs_key` | 0x01a000 | 4 KB | Reserved for NVS encryption. Nothing uses it in 0.2.0: NVS encryption is off |
| `ota_0` | 0x020000 | 1.9 MB | Running firmware |
| `ota_1` | 0x200000 | 1.9 MB | OTA target slot |

`fctry` is written once at provisioning by **Copland**, the provisioning tool of C3PO (not public yet; see [PROVISIONING.md](PROVISIONING.md) for the manual recipe), and is never erased by OTA. `espilon-cfg` is an NVS namespace inside `nvs`, not a partition. Flash encryption and NVS encryption are off in 0.2.0, so every partition above can be read in clear from the flash. `partitions.csv` is the authoritative table.

---

## Message flow

```
C3PO (Python)                         ESP32
---------------------------------------------
proto encode (c3po_Command)
  -> ChaCha20-Poly1305 encrypt
    -> base64 encode
      -> TCP send line
                                      TCP recv
                                        -> base64 decode
                                          -> ChaCha20 decrypt + AEAD verify
                                            -> pb_decode (c3po_Command)
                                              -> process_command()
                                                  -> handler()
                                                      -> msg_info/result/data()
                                                          proto encode (c3po_AgentMessage)
                                                            -> encrypt -> base64 -> send
```

---

## Static commands

Registered at boot regardless of loaded modules. The user-facing list is in [COMMANDS.md](COMMANDS.md). One more command exists, `mod_chunk`: it is internal, the server sends it to stage a module in pieces before `mod_load`.

---

## Chip-specific notes

| Chip | IRAM for modules | PSRAM exec | BLE | Panic isolation |
|------|-----------------|:---:|:---:|:---:|
| ESP32 classic | ~128 KB | no | no | yes (Xtensa) |
| ESP32-C3 | not measured here | no | on-demand | RISC-V patch, same code path as C6, untested |
| ESP32-C6 | 256 KB | no | on-demand | yes (RISC-V patch, verified) |
| ESP32-S3 v0.2 | 256 KB + 8 MB PSRAM | yes | no (errata) | yes (Xtensa) |
| ESP32-S3 v0.3+ | 256 KB + 8 MB PSRAM | yes | yes | yes (Xtensa) |

**BLE on C6:** BLE starts on demand, when a module calls `ble_controller_init()`, never at boot.

**PSRAM execution on S3:** modules are written to the data bus (`0x3C...`) and executed via the instruction bus alias (`+0x06000000`). The loader flushes and invalidates the cache before jumping.
