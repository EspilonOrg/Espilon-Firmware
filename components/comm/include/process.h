/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "c3po.pb.h"

void process_command(const c3po_Command *cmd);
void espilon_cmd_registry_init(void);

#ifdef __cplusplus
}
#endif
