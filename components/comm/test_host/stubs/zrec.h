/* SPDX-License-Identifier: GPL-3.0-only */
/* Recording mbedtls_platform_zeroize: wipes like the real one and remembers
 * each range, so a test can ask "was this buffer wiped" about a stack buffer
 * of the code under test without reading a dead frame (only addresses are
 * compared). */
#pragma once
#include <stdint.h>
#include <string.h>
#define ZREC_MAX 256
static struct { uintptr_t p; size_t n; } zrec[ZREC_MAX];
static int zrec_n;
void mbedtls_platform_zeroize(void *buf, size_t len)
{
    if (zrec_n < ZREC_MAX) { zrec[zrec_n].p = (uintptr_t)buf; zrec[zrec_n].n = len; zrec_n++; }
    memset(buf, 0, len);
}
static void zrec_reset(void) { zrec_n = 0; }
/* True if one recorded wipe covers [p, p+n). */
static int zrec_covers(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    for (int i = 0; i < zrec_n; i++)
        if (zrec[i].p <= a && a + n <= zrec[i].p + zrec[i].n) return 1;
    return 0;
}
