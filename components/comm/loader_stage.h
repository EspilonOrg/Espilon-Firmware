/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * loader_stage.h - decisions of the mod_chunk staging, without its storage
 *
 * A staged upload is covered from offset 0 up to `covered`, with no hole:
 * a chunk is taken only if it starts at or before the end of what is
 * already covered. A chunk at offset 0 always starts the upload again, at
 * the size it announces, so an interrupted upload never blocks the next
 * one of the same name.
 *
 * Header-only, with no IDF type: loader.c includes it, and it compiles on a
 * host as it is.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    LOADER_CHUNK_NEW,            /* nothing staged, offset 0: allocate      */
    LOADER_CHUNK_RESTART,        /* staged, offset 0, same size: reuse      */
    LOADER_CHUNK_RESTART_RESIZE, /* staged, offset 0, new size: reallocate  */
    LOADER_CHUNK_APPEND,         /* staged, offset within coverage: copy    */
    LOADER_CHUNK_ERR_NOT_STARTED,/* nothing staged, offset > 0              */
    LOADER_CHUNK_ERR_SIZE,       /* staged, offset > 0, different size      */
    LOADER_CHUNK_ERR_GAP,        /* staged, offset past the covered end     */
} loader_chunk_t;

/* True when `name` is non-empty and fits a buffer of `cap` bytes, NUL
 * included. A longer name would be stored cut and never found again. */
static inline bool loader_name_fits(const char *name, size_t cap)
{
    return name && name[0] && strnlen(name, cap) < cap;
}

static inline loader_chunk_t loader_chunk_decide(bool staged, uint32_t staged_total,
                                                 uint32_t covered, uint32_t total,
                                                 uint32_t offset)
{
    if (offset == 0) {
        if (!staged) return LOADER_CHUNK_NEW;
        return staged_total == total ? LOADER_CHUNK_RESTART
                                     : LOADER_CHUNK_RESTART_RESIZE;
    }
    if (!staged)               return LOADER_CHUNK_ERR_NOT_STARTED;
    if (staged_total != total) return LOADER_CHUNK_ERR_SIZE;
    if (offset > covered)      return LOADER_CHUNK_ERR_GAP;
    return LOADER_CHUNK_APPEND;
}

/* Coverage after a chunk [offset, offset + dlen) the decision accepted.
 * The caller checked offset + dlen <= total, so the sum does not wrap. */
static inline uint32_t loader_covered_after(loader_chunk_t kind, uint32_t covered,
                                            uint32_t offset, uint32_t dlen)
{
    uint32_t end = offset + dlen;
    if (kind != LOADER_CHUNK_APPEND) return end;   /* a (re)start at 0 */
    return end > covered ? end : covered;
}
