/* SPDX-License-Identifier: GPL-3.0-only */
/* Host stub: the tests define mbedtls_platform_zeroize themselves, to record
 * which ranges were wiped (zrec.h). */
#pragma once
#include <stddef.h>
void mbedtls_platform_zeroize(void *buf, size_t len);
