/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * name_list.h - emit a list of names without ever cutting one.
 *
 * c3po.AgentMessage.payload holds 256 bytes (nanopb/c3po.options) and
 * agent_send() drops what goes past it. The list spills across as many
 * messages as needed and a name is never cut: either it fits in the current
 * message, or it opens the next one. The prefix is repeated so each line
 * reads standalone. Used by cmd_cmds and cmd_status (process.c).
 *
 * Header-only: it compiles on a host as it is.
 */
#pragma once

#include <stdio.h>
#include <string.h>

#include "messages.h"

#define AGENT_PAYLOAD_MAX 256

typedef struct {
    char        buf[AGENT_PAYLOAD_MAX];
    int         pos;
    int         plen;        /* prefix length, to know if empty */
    const char *tag;
    const char *prefix;
    const char *rid;
} name_list_t;

static inline void nl_reset(name_list_t *l)
{
    l->pos = snprintf(l->buf, sizeof(l->buf), "%s", l->prefix);
    if (l->pos < 0 || l->pos >= (int)sizeof(l->buf)) l->pos = 0;   /* absurd prefix */
    l->plen = l->pos;
}

static inline void nl_begin(name_list_t *l, const char *tag, const char *prefix,
                            const char *rid)
{
    l->tag    = tag;
    l->prefix = prefix;
    l->rid    = rid;
    nl_reset(l);
}

static inline void nl_flush(name_list_t *l)
{
    if (l->pos > l->plen) {
        l->buf[l->pos] = '\0';
        msg_info(l->tag, l->buf, l->rid);
        nl_reset(l);
    }
}

static inline void nl_add(name_list_t *l, const char *name)
{
    int n = (int)strlen(name);
    /* +1 separator space, +1 for NUL terminator */
    if (l->pos + 1 + n + 1 > (int)sizeof(l->buf)) {
        nl_flush(l);
        /* A name longer than the entire message cannot be delivered. Say so
         * rather than send a truncated piece: ESPM_NAME_MAX is 16, so this
         * case does not happen today, but silent truncation is precisely
         * what this function exists to prevent. */
        if (l->pos + 1 + n + 1 > (int)sizeof(l->buf)) {
            msg_info(l->tag, "(a name too long to fit in a message was omitted)", l->rid);
            return;
        }
    }
    if (l->pos > l->plen) l->buf[l->pos++] = ' ';
    memcpy(l->buf + l->pos, name, (size_t)n);
    l->pos += n;
}

static inline void nl_end(name_list_t *l, const char *if_empty)
{
    if (l->pos == l->plen) {
        snprintf(l->buf, sizeof(l->buf), "%s%s", l->prefix, if_empty);
        msg_info(l->tag, l->buf, l->rid);
        return;
    }
    nl_flush(l);
}
