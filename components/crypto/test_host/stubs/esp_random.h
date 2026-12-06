/* SPDX-License-Identifier: GPL-3.0-only */
/* Host stub: esp_fill_random reads the host CSPRNG (stubs.c). */
#pragma once
#include <stddef.h>
void esp_fill_random(void *buf, size_t len);
