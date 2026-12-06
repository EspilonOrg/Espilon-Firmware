/* SPDX-License-Identifier: GPL-3.0-only */
/* test_bounds.c - host test of the pure rules in espm_usb_bounds.h. */
#include <stdio.h>
#include <string.h>
#include "espm_usb_bounds.h"
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
int main(void)
{
    CHECK(espm_usb_ms_to_ticks(0, 1000) == 0);
    CHECK(espm_usb_ms_to_ticks(1, 100) == 1);
    CHECK(espm_usb_ms_to_ticks(60000, 1000) == 60000);
    CHECK(espm_usb_ms_to_ticks(0xFFFFFFFFu, 1000) == 0x7FFFFFFFu);
    CHECK(espm_usb_ms_to_ticks(5000000u, 1000) == 5000000u);   /* 32-bit product would wrap at 4294968 ms */
    CHECK(!espm_usb_msc_geometry_ok(0, 512, 4096));
    CHECK(espm_usb_msc_geometry_ok(1, 512, 4096));
    CHECK(!espm_usb_msc_geometry_ok(8, 768, 4096));
    CHECK(!espm_usb_msc_geometry_ok(8, 8192, 4096));
    uint8_t b[8]; memset(b, 0xEE, sizeof b);
    CHECK(espm_usb_mode_sense10(b, 8, false) == 8 && b[1] == 6 && b[3] == 0x80 && b[7] == 0);
    CHECK(espm_usb_mode_sense10(b, 3, true) == 3);
    CHECK(espm_usb_cfg_servable((const uint8_t[]){ 9, 2, 9, 0 }, 9));
    CHECK(!espm_usb_cfg_servable((const uint8_t[]){ 9, 2, 0xFF, 0xFF }, 9));
    CHECK(espm_usb_ctrl_send_len(300, 256, 0xFFFF) == 256);
    printf("bounds: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
