/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* Shared socket state - used by net_send and ESPM msg wrappers */
extern int              sock;
extern SemaphoreHandle_t sock_mutex;

/* True once the silent handshake has completed successfully.
 * ESPM msg wrappers check this before writing to avoid dead-socket writes. */
extern volatile bool g_c3po_connected;

/* Main c3po task - connect to server, run handshake, receive frames.
 * Called by wifi.c (on IP_EVENT_STA_GOT_IP) and gprs.c (on IP_EVENT_PPP_GOT_IP).
 * Runs until the connection drops, then the caller re-starts it on reconnect. */
void tcp_client_task(void *pvParameters);

/* Low-level send - holds sock_mutex for the full write.
 * Safe to call from any task; returns false if socket is closed. */
bool net_send(const void *buf, size_t len);

/* Seal one application message (protobuf bytes) and write it as one base64
 * line. Counter assignment, sealing and the write all happen under sock_mutex,
 * so the counter order matches the wire order when tasks reply concurrently.
 * Returns false if no session is open or the write fails. */
bool net_send_sealed(const void *plain, size_t plain_len);

/* Shut down and close the management socket under its lock, and mark it
 * closed (sock = -1), as every other close of it does. */
void net_close(void);

/* Take the socket lock without sending, waiting at most one blocked write
 * (SO_SNDTIMEO) plus a margin. True = held by the caller, who gives it back
 * with net_send_unlock() from the same task. For a task that must know no
 * other one is inside net_send: process.c, before it deletes a command
 * worker, which must not die holding the lock. */
bool net_send_lock(void);
void net_send_unlock(void);
