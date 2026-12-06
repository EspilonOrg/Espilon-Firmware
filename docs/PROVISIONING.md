# Provisioning a board by hand

A freshly flashed board has no master key, no WiFi credentials and no server address (see [Provision the board](FLASHING.md#4-provision-the-board)). Copland, the provisioning tool of C3PO, writes them; it is not public yet. This page is the manual recipe for the same result. It is a recipe, not a tool: you run each step yourself.

It was run on an ESP32-C3 with esptool 5.4.0: the images were generated on a host, written, and the board booted with `config loaded` and the values below. The host-side steps (key, CSV, images) do not depend on the chip. The flash commands are written for `esp32c3`; for another chip change `--chip` and take the offsets from that board's own partition table (rule 2). They were not run on the other chips.

## Rules before you write anything

1. **Never `erase_flash`.** It wipes the `nvs_key` partition and the master key of a board in service. This recipe erases one region and writes two images.
2. **Read the offsets from the partition table of the board, do not copy them from this page.** Read the table back and print it:

    ```bash
    esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset read-flash 0x8000 0xC00 ptable.bin
    python3 $IDF_PATH/components/partition_table/gen_esp32part.py ptable.bin
    ```

    On the boards of the 0.2.0 releases the table is `nvs` at `0x9000` (32 KB), `fctry` at `0x14000` (24 KB) and `nvs_key` at `0x1a000` (4 KB). If your table differs, your offsets and sizes differ.
3. **Do not touch `nvs_key`.** The firmware does not read it (NVS encryption is off). The provisioning recipe writes `nvs` and `fctry` only. The backup and restore section below reads and puts back all three regions exactly as they were, which is not a change to `nvs_key`.
4. **Back up first** if the board is in service (see [Back up and restore](#back-up-and-restore)).
5. **The master key ends up in clear in the flash** (`fctry`). Whoever dumps the flash holds it. See [Security model](SECURITY-MODEL.md#not-protected-in-020).
6. **The server must know the same key.** A board whose key the server does not have fails the handshake. How the server stores keys is outside this page; the board side below only needs the key and the `device_id`.

## What the firmware reads

| Partition | Namespace | Key | Content |
|---|---|---|---|
| `fctry` | `crypto` | `master_key` | 32-byte blob |
| `fctry` | `crypto` | `device_id` | string; it is the salt of the key derivation below |
| `nvs` | `espilon-cfg` | `wifi_ssid`, `wifi_pass`, `c3po_server` | all three required |
| `nvs` | `espilon-cfg` | `c3po_port` | optional, 1 to 65535 |

Each value in `espilon-cfg` is stored as `nonce[12] || ChaCha20-Poly1305(cfg_key, value) || tag[16]`, with no additional data, where:

    cfg_key = HKDF-SHA256(ikm = master_key, salt = device_id, info = "espilon-cfg-v1", L = 32)

If one required key is missing or does not decrypt, the board rejects the whole configuration and falls back to the values compiled into the build. A release build has an empty SSID, so the board then logs `config load failed and no fallback SSID available` and `device serviceable - waiting for re-provisioning via serial`, and stops there: no network connection, no reboot. That is why the `nvs` image is built for the full partition size and the old region is erased first.

## 1. Generate a key

You need Python 3 with the `cryptography` package, and `nvs_partition_gen.py` from ESP-IDF (`components/nvs_flash/nvs_partition_generator/`).

```bash
umask 077
python3 -c "import secrets; print(secrets.token_hex(32))" > master_key.hex
```

Keep `master_key.hex` private and register it with your server (rule 6).

## 2. Build the two images

Save this as `make_cfg_csv.py`:

```python
#!/usr/bin/env python3
"""usage: make_cfg_csv.py <master_key_hex_file> <device_id> <ssid> <wifi_pass> <server> <port>"""
import os, sys
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
mk_file, dev_id, ssid, pw, srv, port = sys.argv[1:7]
mk = bytes.fromhex(open(mk_file).read().strip()); assert len(mk) == 32
cfg_key = HKDF(algorithm=hashes.SHA256(), length=32, salt=dev_id.encode(), info=b"espilon-cfg-v1").derive(mk)
aead = ChaCha20Poly1305(cfg_key)
def enc(v):
    n = os.urandom(12); return (n + aead.encrypt(n, v.encode(), None)).hex()
def w(path, text):
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f: f.write(text)
w("fctry.csv", "key,type,encoding,value\ncrypto,namespace,,\n"
  f"master_key,data,hex2bin,{mk.hex()}\ndevice_id,data,string,{dev_id}\n")
w("cfg.csv", "key,type,encoding,value\nespilon-cfg,namespace,,\n" + "".join(
  f"{k},data,hex2bin,{enc(v)}\n" for k, v in
  [("wifi_ssid", ssid), ("wifi_pass", pw), ("c3po_server", srv), ("c3po_port", port)]))
```

Then generate the CSV files and the binary images. The sizes are the sizes of the partitions in your table (`0x6000` for `fctry`, `0x8000` for `nvs` on the 0.2.0 boards):

```bash
python3 make_cfg_csv.py master_key.hex demo-c3-01 lab-wifi example-pass 192.0.2.10 2626
GEN=$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py
python3 $GEN generate fctry.csv fctry.bin 0x6000
python3 $GEN generate cfg.csv   nvs.bin   0x8000
```

`fctry.csv` looks like this (the key is shown as `<64 hex>`):

```
key,type,encoding,value
crypto,namespace,,
master_key,data,hex2bin,<64 hex>
device_id,data,string,demo-c3-01
```

`cfg.csv` holds the namespace `espilon-cfg`, then one `wifi_ssid`, `wifi_pass`, `c3po_server` and `c3po_port` line, each `data,hex2bin,<nonce||ciphertext||tag in hex>`. The images are `fctry.bin` (24576 bytes) and `nvs.bin` (32768 bytes). The nonce is random, so two runs give different files for the same input.

The size of `nvs.bin` must be the full partition size. A smaller image written without erasing leaves the upper part of the old `nvs` in place, which can leave the configuration incomplete and the board offline with the log lines described above.

## 3. Write the board

Erase the `nvs` region, then write both images, each at the offset read in rule 2:

```bash
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset erase-region 0x9000 0x8000
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset write-flash 0x9000 nvs.bin 0x14000 fctry.bin
```

Expect `Flash memory region erased successfully`, then `Wrote 32768 bytes at 0x00009000` and `Wrote 24576 bytes at 0x00014000`, each followed by `Hash of data verified.`

esptool v5 accepts the hyphenated spelling used here; v4.x needs underscores (`erase_region`, `write_flash`), see the note in [Flash](FLASHING.md#3-flash).

## 4. What you must see on the serial console

Reset the board and read its console. A good provisioning logs, among other lines:

```
I (458) CRYPTO: HKDF salt: fctry device_id = demo-c3-01
I (458) espm_vfy: signing key derived
I (458) CRYPTO: Crypto ready (ChaCha20-Poly1305 + HKDF)
I (468) nvs_cfg: config loaded - ssid=lab-wifi  server=192.0.2.10:2626
```

Trust the board only after `config loaded` shows the SSID and server you wrote (the SSID is cut at 20 characters in that line). With a SSID that does not exist you also see `WiFi disconnected (reason=201), retry` with a growing back-off, which is the expected behaviour and not a reboot loop. When the SSID and server are real and the server holds the key, the next lines are `Connected to <server>` and `handshake: OK - server authenticated`.

If you see `crypto init failed - no master key?`, `fctry` was not written. If you see `config load failed and no fallback SSID available`, the board stays up without network: a required `espilon-cfg` key is missing or was encrypted under another key or `device_id`. Erase the region again and rewrite `nvs`.

## Back up and restore

Before step 3 on a board in service, read the three regions and keep the files private:

```bash
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset read-flash 0x9000  0x8000 bk_nvs.bin
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset read-flash 0x14000 0x6000 bk_fctry.bin
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset read-flash 0x1a000 0x1000 bk_nvs_key.bin
sha256sum bk_*.bin > SHA256SUMS
```

The backup holds the real master key of the board. To restore, repeat the erase of step 3, then write the three saved files back at their offsets (this rewrites `nvs_key` with its own previous bytes, which is the only case where this page writes it):

```bash
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset erase-region 0x9000 0x8000
esptool --chip esp32c3 -p /dev/ttyACM0 --after no-reset write-flash 0x9000 bk_nvs.bin 0x14000 bk_fctry.bin 0x1a000 bk_nvs_key.bin
```

On the board where this was run, reading the three regions back after the restore gave files identical to the backup, and the board reconnected to its usual server.

## Serial port notes

On a board with a native USB-Serial-JTAG port (ESP32-C3, ESP32-S3), opening the port resets the board. Resolve the port name with `readlink -f` just before use, as some monitors truncate long `/dev/serial/by-id` names.

## See also

- [Flashing a release](FLASHING.md)
- [Cryptography](CRYPTO.md), for the key tree these keys belong to
- [Security model](SECURITY-MODEL.md)
