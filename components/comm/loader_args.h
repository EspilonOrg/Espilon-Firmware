/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * loader_args.h - the core argument of mod_load.
 *
 * argv[1] is "-1" (any core) or the index of a core of this chip, in plain
 * decimal. Anything else is refused with an error reply: atoi() read "abc" as
 * core 0, and a core the chip does not have went on to
 * xTaskCreatePinnedToCore, whose configASSERT reboots the board.
 * The authoritative bound belongs to ESPM (espm_registry_load), which also
 * sees modules reloaded from the persist store; this check gives the operator
 * an answer instead of a reboot.
 *
 * Header-only, with no IDF type: it compiles on a host as it is.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define LOADER_CORE_ANY (-1)

/* argv[2], the module watchdog in ms. "0" is no watchdog (espm_registry.c
 * registers none for 0); otherwise LOADER_TIMEOUT_MIN_MS, below which
 * espm_watchdog_register refuses and the module would run unwatched, up to
 * max_ms, the largest value pdMS_TO_TICKS converts without overflow (it
 * multiplies in TickType_t; loader.c derives max_ms from configTICK_RATE_HZ).
 * Plain decimal only: atoi() read "-5" as 4294967291 and "abc" as 0. */
#define LOADER_TIMEOUT_MIN_MS 100u

static inline bool loader_parse_timeout(const char *s, uint32_t max_ms, uint32_t *ms)
{
    if (!s || !ms || s[0] < '0' || s[0] > '9') return false;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10u + (uint64_t)(*s - '0');
        if (v > max_ms) return false;    /* also bounds v: no overflow */
    }
    if (v != 0 && v < LOADER_TIMEOUT_MIN_MS) return false;
    *ms = (uint32_t)v;
    return true;
}

static inline bool loader_parse_core(const char *s, int ncores, int *core)
{
    if (!s || !core) return false;
    if (s[0] == '-') {
        if (s[1] == '1' && s[2] == '\0') {
            *core = LOADER_CORE_ANY;
            return true;
        }
        return false;
    }
    if (s[0] < '0' || s[0] > '9') return false;
    int v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + (*s - '0');
        if (v >= ncores) return false;   /* also bounds v: no overflow */
    }
    *core = v;
    return true;
}
