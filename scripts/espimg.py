# SPDX-License-Identifier: GPL-3.0-only
"""What an ESP32 image must check about itself, shared by the release tools.

The checks hold for any ESP image at a given offset, bootloader or
application. Keeping them in one place means a fix cannot reach one copy and
miss the other.

The tables are held HERE and never read from the flash_args that placed the
parts: that would only prove that esptool agrees with itself, never that the
placement suits the chip written in the name.
"""
import hashlib
import os
import struct

# ROM bootloader offsets, from components/bootloader/Kconfig.projbuild
# (BOOTLOADER_OFFSET_IN_FLASH) and esptool's per-target BOOTLOADER_FLASH_OFFSET.
# ESP32 and S2 load the second stage from 0x1000; P4 and C5 from 0x2000, the
# first two sectors being reserved for the key manager; S3, C2, C3, C6 and H2
# from 0x0.
BOOTLOADER_OFFSET = {
    "esp32": 0x1000, "esp32s2": 0x1000,
    "esp32p4": 0x2000, "esp32c5": 0x2000,
    "esp32s3": 0x0, "esp32c2": 0x0, "esp32c3": 0x0,
    "esp32c6": 0x0, "esp32h2": 0x0,
}
# esp_chip_id_t, components/bootloader_support/include/esp_app_format.h.
# 0x17 is the C5 MP silicon; the C5 beta3 id (0x11) is not accepted.
CHIP_IDS = {0: "esp32", 2: "esp32s2", 5: "esp32c3", 9: "esp32s3",
            12: "esp32c2", 13: "esp32c6", 16: "esp32h2", 18: "esp32p4",
            23: "esp32c5"}

PTABLE_OFFSET, PTABLE_MAGIC, IMAGE_MAGIC = 0x8000, b"\xaa\x50", 0xE9
APP_DESC_MAGIC = 0xABCD5432
# esp_bootloader_desc_t (components/esp_bootloader_format): magic_byte 80, then
# three reserved bytes that ESP-IDF leaves zero. It opens the first segment of
# the second-stage bootloader, at image offset 32. bootloader_descriptor() reads
# it as the whole little-endian word, not masked to the low byte, so a payload
# that merely holds a 0x50 there does not pass.
BOOTLOADER_DESC_WORD = 0x00000050
BLE_MARKERS = (b"nimble", b"ble_hs", b"bt_controller", b"NimBLE")


def chip_id_at(f, off):
    f.seek(off + 12)
    raw = f.read(2)
    return CHIP_IDS.get(int.from_bytes(raw, "little")) if len(raw) == 2 else None


def app_descriptor(f, off):
    """esp_app_desc_t, which every application carries and no bootloader has.

    It sits after the 24-byte image header and the first 8-byte segment header.
    Its magic word is the only cheap way to tell the two apart: both start with
    0xE9, both name the same chip, both have a walkable segment table.
    """
    f.seek(off + 32)
    raw = f.read(48)
    if len(raw) != 48:
        return None, None
    return (int.from_bytes(raw[0:4], "little"),
            raw[16:48].split(b"\0")[0].decode("ascii", "replace"))


def bootloader_descriptor(f, off):
    """True if the image at `off` opens with an esp_bootloader_desc_t.

    The 4-byte word after the 24-byte image header and the first 8-byte
    segment header must equal BOOTLOADER_DESC_WORD.
    """
    f.seek(off + 32)
    raw = f.read(4)
    return len(raw) == 4 and int.from_bytes(raw, "little") == BOOTLOADER_DESC_WORD


def segments_end(f, off, size=None):
    """Offset one past the checksum byte, or None if the image is not whole.

    24-byte header, then segment_count records of an 8-byte header plus that
    many bytes, then padding until the next 16-byte boundary, whose last byte
    is the checksum.

    `size` defaults to the size of the open file, as in check_image.
    """
    if size is None:
        size = os.fstat(f.fileno()).st_size
    f.seek(off)
    hdr = f.read(24)
    if len(hdr) != 24:
        return None
    segments = hdr[1]
    if not 1 <= segments <= 16:
        return None
    pos = off + 24
    for _ in range(segments):
        f.seek(pos)
        seg = f.read(8)
        if len(seg) != 8:
            return None
        seg_len = int.from_bytes(seg[4:8], "little")
        if seg_len > size:
            return None
        pos += 8 + seg_len
    return pos + (16 - (pos % 16))


def check_image(f, off, what, chip=None, size=None):
    """Structure, completeness and integrity of one ESP image at `off`.

    `chip` and `size` are explicit parameters, never taken from the caller's
    context; `size` defaults to the size of the open file. The image must end
    exactly at `size`: a byte after its checksum (or after its SHA-256, when
    one is appended) is reported.
    """
    if size is None:
        size = os.fstat(f.fileno()).st_size
    f.seek(off)
    if f.read(1)[:1] != bytes([IMAGE_MAGIC]):
        return ["no %s at %#x - the image magic is not there." % (what, off)]

    out = []
    if chip is not None:
        # chip_id_at already returns the chip NAME: do not map it through
        # CHIP_IDS again, that turns every valid image into "unknown chip".
        found = chip_id_at(f, off)
        if found != chip:
            out.append("the %s was built for %s, not %s."
                       % (what, found or "an unknown chip", chip))

    end = segments_end(f, off, size)
    if end is None:
        out.append("the %s at %#x is not a whole image - its segment table runs\n"
                   "         past the end of the file, or declares a count no ESP image\n"
                   "         has." % (what, off))
        return out

    f.seek(off)
    hdr = f.read(24)
    hash_appended = hdr[23]
    whole = end + 32 if hash_appended else end
    if size < whole:
        out.append("the %s at %#x is cut short - its own segment table declares\n"
                   "         more than the file contains. An interrupted copy or a full\n"
                   "         disk; the header alone cannot tell." % (what, off))
        return out
    if size > whole:
        out.append("the %s at %#x is followed by %d bytes that are not part of\n"
                   "         the image: the image ends at %#x, the file at %#x."
                   % (what, off, size - whole, whole, size))
        return out

    checksum = 0xEF                      # esptool's ESP_CHECKSUM_MAGIC
    pos = off + 24
    for _ in range(hdr[1]):
        f.seek(pos)
        seg = f.read(8)
        seg_len = int.from_bytes(seg[4:8], "little")
        for b in f.read(seg_len):
            checksum ^= b
        pos += 8 + seg_len
    f.seek(end - 1)
    stored = f.read(1)
    if len(stored) == 1 and stored[0] != checksum:
        out.append("the %s at %#x fails its own checksum byte: computed %#04x,\n"
                   "         stored %#04x. The payload is corrupt, not just the header."
                   % (what, off, checksum, stored[0]))
        return out

    if hash_appended:
        f.seek(off)
        digest = hashlib.sha256(f.read(end - off)).digest()
        f.seek(end)
        if f.read(32) != digest:
            out.append("the %s at %#x fails its appended SHA-256. Every header\n"
                       "         field is intact, so this is a corrupted or truncated copy,\n"
                       "         not a mis-built image. The bootloader would refuse it."
                       % (what, off))
    return out

