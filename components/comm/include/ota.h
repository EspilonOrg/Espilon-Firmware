/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "c3po.pb.h"

void cmd_ota_update(const c3po_Command *cmd);
void cmd_ota_status(const c3po_Command *cmd);

#ifdef __cplusplus
}
#endif
