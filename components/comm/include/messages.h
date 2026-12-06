/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include "c3po.pb.h"

/*
 * Closing a command: every command ends with exactly ONE message that carries
 * eof=true - msg_result on success, msg_error on failure (both set it).
 * C3PO closes the request on the first eof it receives
 * (c3po/proto/commands.py, notify_response), so a msg_result after a
 * msg_error is not needed and lands on a request that is already closed.
 * msg_info, and msg_data with eof=false, never close a request.
 */
bool agent_send(c3po_AgentMsgType type, const char *source, const char *request_id,
                const void *data, size_t len, bool eof);
bool msg_info  (const char *src, const char *msg,               const char *req);
bool msg_result(const char *src, const char *msg,               const char *req);
bool msg_error (const char *src, const char *msg,               const char *req);
bool msg_data  (const char *src, const void *data, size_t len, bool eof, const char *req);

#ifdef __cplusplus
}
#endif
