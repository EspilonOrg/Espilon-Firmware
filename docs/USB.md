# USB Device Platform (ESP32-S3)

**ESP32-S3 only** (native USB-OTG on GPIO19/20). `usb_dev_config()` returns
`USB_ERR_NO_HARDWARE` on ESP32, C3 and C6. A module configures the device with a
class bitmask (`USB_CLASS_HID | USB_CLASS_MSC | ...`), one module owns the USB
device at a time, and the composite descriptor is built before enumeration starts.
The USB-device syscalls are part of ESPM 1.0.0, module ABI 2 (`ESPM_API_VERSION 2`).

| Class | What it does |
|-------|--------------|
| Raw descriptors | The module declares a vendor-class (`0xFF`) interface and control-transfer responses as pure data (`usb_raw_declare_control` / `usb_raw_declare_default`); the firmware applies them from inside the TinyUSB task. No callback ever runs in module code. VID:PID and the manufacturer/product/serial strings are set per-device (default `0x303A:0x4000`, Espressif's own, if left unset) |
| MSC (mass storage) | The module declares block geometry (`usb_msc_add`) and can pre-load individual blocks (`usb_msc_set_block`, up to 256 crafted blocks); everything else reads back as zero (sparse). Blocks the host reads that are not pre-loaded surface as demand-read requests the module services live (`usb_msc_get_pending_read` / `usb_msc_wait_block_ready`), so a backing image far larger than RAM can be streamed from c3po block by block |
| HID | The module supplies a raw HID report descriptor (`usb_hid_add`, not validated - a malformed one fails enumeration silently) and sends input reports once the host has bound the device (`usb_hid_send`). Output reports from the host are not supported: `usb_hid_poll_output` always returns `USB_ERR_NOT_READY` |
| CDC (serial) and NET | Two more classes have syscalls (`usb_cdc_add` and `usb_cdc_write` / `usb_cdc_read`, `usb_net_add` and `usb_net_rx` / `usb_net_tx`), but in 0.2.0 they are stubs: every call returns `USB_ERR_NOT_READY` and no CDC or NET interface is created |
| Liveness | `usb_query_liveness()` reports mount state, ticks since the last mount/unmount transition, and a transition counter, without a callback - useful to detect whether the host is actually attached |

Claiming the USB-OTG PHY (GPIO19/20) uninstalls the USB-Serial-JTAG driver that
normally carries the console on S3, so the two are mutually exclusive while a USB
device class is active. **Never put a USB hub between the S3 and the host for the
device role**: a hub causes intermittent enumeration errors (`-71`) and an unbound
HID device. Connect the S3 directly to the host port.

On **ESP32-S3 revision v0.2** boards (2022-2023 batches), use `esp32s3-noble`. This
comes from a Bluetooth errata and is unrelated to USB; see
[Supported Boards](FLASHING.md#supported-boards).

The syscalls themselves are documented in the ESPM reference, section "USB device (ESP32-S3 only)" of [ESPM.md](https://github.com/EspilonOrg/ESPM/blob/main/docs/ESPM.md#usb-device-esp32-s3-only).
