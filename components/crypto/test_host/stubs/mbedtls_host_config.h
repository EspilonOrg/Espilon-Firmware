/* SPDX-License-Identifier: GPL-3.0-only */
/* The mbedtls modules crypto.c calls, nothing else. Same upstream sources
 * as the firmware (the IDF's mbedtls submodule), host-compiled. */
#pragma once
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_BASE64_C
