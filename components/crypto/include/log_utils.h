/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdarg.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_log.h"

#ifdef CONFIG_LOG_COLORS
#define ESPILON_LOG_PURPLE "\033[0;35m"
#define ESPILON_LOG_RESET  "\033[0m"
#else
#define ESPILON_LOG_PURPLE ""
#define ESPILON_LOG_RESET  ""
#endif

static inline void espilon_log_purple(const char *tag, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    printf(ESPILON_LOG_PURPLE "I (%" PRIu32 ") %s: ", (uint32_t)esp_log_timestamp(), tag);
    vprintf(fmt, args);
    printf(ESPILON_LOG_RESET "\n");
    va_end(args);
}

#define ESPILON_LOGI_PURPLE(tag, fmt, ...) \
    espilon_log_purple(tag, fmt, ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif
