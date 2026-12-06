/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * espm_usb_bounds.h - length and range rules between what a module hands the
 * USB syscalls and what the firmware then does with it.
 *
 * The rule: a length announced to the USB host never exceeds the number of
 * bytes the firmware copied and holds. A raw configuration descriptor whose
 * wTotalLength is above the bytes held is refused, and a vendor reply
 * declared with no data is sent as zero bytes.
 *
 * Header-only, with no TinyUSB or IDF type, so the host tests in
 * components/espm_usb/test_host compile the exact code espm_usb.c runs.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* wTotalLength as TinyUSB reads it from the firmware copy of a configuration
 * descriptor: bytes 2-3, little endian. The copy is zeroed before the module
 * bytes go in, so a byte the module did not supply reads as zero. */
static inline size_t espm_usb_cfg_announced_len(const uint8_t *desc, size_t copied)
{
    size_t lo = copied > 2 ? desc[2] : 0;
    size_t hi = copied > 3 ? desc[3] : 0;
    return lo | (hi << 8);
}

/* A configuration descriptor may be served only if what TinyUSB will send -
 * wTotalLength, which also bounds its SET_CONFIGURATION walk - stays within
 * the bytes copied. One that announces more is refused, not patched: a crafted
 * case must not change behind the module's back. Announcing less is fine. */
static inline bool espm_usb_cfg_servable(const uint8_t *desc, size_t copied)
{
    return espm_usb_cfg_announced_len(desc, copied) <= copied;
}

/* Bytes kept for a declared control reply: min(declared, cap) when the module
 * gave data to reply with, 0 otherwise. The length stored next to the copy is
 * this figure, never the module's own. */
static inline size_t espm_usb_ctrl_held_len(bool with_data, size_t declared, size_t cap)
{
    if (!with_data) return 0;
    return declared > cap ? cap : declared;
}

/* Bytes a control reply may send: the stored length, bounded by the buffer
 * that holds it, then by the host's wLength. Computed in size_t and narrowed
 * last, so a length above 0xFFFF cannot wrap. */
static inline uint16_t espm_usb_ctrl_send_len(size_t stored, size_t held_cap, uint16_t wlength)
{
    size_t n = stored;
    if (n > held_cap) n = held_cap;
    if (n > wlength)  n = wlength;
    return (uint16_t)n;
}

/* A module timeout in milliseconds as a tick count that a deadline of the
 * form now + ticks, compared with a signed 32-bit difference, can hold. The
 * product is taken in 64 bits, so a long timeout cannot wrap to a short one,
 * and it is capped at INT32_MAX ticks. A non-zero timeout is at least 1 tick. */
static inline uint32_t espm_usb_ms_to_ticks(uint32_t ms, uint32_t tick_rate_hz)
{
    uint64_t t = ((uint64_t)ms * tick_rate_hz) / 1000u;
    if (ms && t == 0) t = 1;
    if (t > 0x7FFFFFFFu) t = 0x7FFFFFFFu;
    return (uint32_t)t;
}

/* MSC geometry a module may declare: at least one block, a power-of-two
 * block size in [512, max_block]. A zero block count would make TinyUSB
 * report last LBA 0xFFFFFFFF in READ CAPACITY(10). */
static inline bool espm_usb_msc_geometry_ok(uint32_t block_count, uint32_t block_size,
                                            uint32_t max_block)
{
    if (block_count == 0) return false;
    if (block_size < 512 || block_size > max_block) return false;
    return (block_size & (block_size - 1)) == 0;
}

/* MODE SENSE(10) reply: the 8-byte mode parameter header, no block
 * descriptor, no mode page. Mode data length counts the bytes after itself
 * (6). Byte 3 bit 7 is the write-protect flag. Returns the bytes written,
 * at most bufsize. */
static inline uint16_t espm_usb_mode_sense10(uint8_t *buf, uint16_t bufsize, bool writable)
{
    const uint8_t hdr[8] = { 0x00, 0x06, 0x00, (uint8_t)(writable ? 0x00 : 0x80),
                             0x00, 0x00, 0x00, 0x00 };
    uint16_t n = bufsize < sizeof(hdr) ? bufsize : (uint16_t)sizeof(hdr);
    for (uint16_t i = 0; i < n; i++) buf[i] = hdr[i];
    return n;
}
