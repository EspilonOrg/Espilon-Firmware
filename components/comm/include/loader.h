/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "c3po.pb.h"

void mod_chunk    (const c3po_Command *cmd);
void mod_load     (const c3po_Command *cmd);
void mod_stop     (const c3po_Command *cmd);
void mod_list     (const c3po_Command *cmd);
void mod_purge    (const c3po_Command *cmd);
void mod_unpersist(const c3po_Command *cmd);

/* Free every staged upload (a new management session starts none). */
void mod_stage_clear(void);

#ifdef __cplusplus
}
#endif
