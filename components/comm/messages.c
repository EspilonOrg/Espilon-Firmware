/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "esp_log.h"

#include "pb_encode.h"
#include "c3po.pb.h"

#include "crypto.h"
#include "com.h"
#include "messages.h"
#include "transport.h"

#define TAG "AGENT_MSG"
#define MAX_PROTOBUF_SIZE 512

/* ============================================================
 * Encode -> seal + write as one line (net_send_sealed)
 *
 * The seal, the frame counter and the write all live inside net_send_sealed
 * under sock_mutex: a command worker recycled mid-frame (process.c) cannot
 * leave the stream split, and concurrent replies keep counter order.
 * ============================================================ */

static bool encode_encrypt_send(c3po_AgentMessage *msg)
{
    bool ok = false;

    uint8_t *pb_buf = malloc(MAX_PROTOBUF_SIZE);
    if (!pb_buf) return false;

    pb_ostream_t stream =
        pb_ostream_from_buffer(pb_buf, MAX_PROTOBUF_SIZE);

    if (!pb_encode(&stream, c3po_AgentMessage_fields, msg)) {
        ESP_LOGE(TAG, "pb_encode failed: %s",
                 PB_GET_ERROR(&stream));
        goto done;
    }

    ok = net_send_sealed(pb_buf, stream.bytes_written);

done:
    free(pb_buf);
    return ok;
}

/* ============================================================
 * Core send API
 * ============================================================ */

bool agent_send(c3po_AgentMsgType type,
                const char *source,
                const char *request_id,
                const void *data,
                size_t len,
                bool eof)
{
    c3po_AgentMessage msg = c3po_AgentMessage_init_zero;

    /* mandatory */
    strncpy(msg.device_id, crypto_device_id(),
            sizeof(msg.device_id) - 1);
    msg.type = type;
    msg.eof = eof;

    /* optional */
    if (source) {
        strncpy(msg.source, source,
                sizeof(msg.source) - 1);
    }

    if (request_id) {
        strncpy(msg.request_id, request_id,
                sizeof(msg.request_id) - 1);
    }

    if (data && len > 0) {
        if (len > sizeof(msg.payload.bytes)) {
            /* The payload field is capped by the frozen wire format
             * (c3po.options). The excess is dropped; logged, not silent. */
            ESP_LOGW(TAG, "%.16s: payload of %u bytes cut to %u",
                     source ? source : "-", (unsigned)len,
                     (unsigned)sizeof(msg.payload.bytes));
            len = sizeof(msg.payload.bytes);
        }

        msg.payload.size = len;
        memcpy(msg.payload.bytes, data, len);
    }

    return encode_encrypt_send(&msg);
}

/* ============================================================
 * High-level helpers (USED EVERYWHERE)
 * ============================================================ */

bool msg_info(const char *src,
              const char *msg,
              const char *req)
{
    return agent_send(
        c3po_AgentMsgType_AGENT_INFO,
        src,
        req,
        msg,
        msg ? strlen(msg) : 0,
        false
    );
}

bool msg_result(const char *src,
                const char *msg,
                const char *req)
{
    return agent_send(
        c3po_AgentMsgType_AGENT_CMD_RESULT,
        src,
        req,
        msg,
        msg ? strlen(msg) : 0,
        true
    );
}

bool msg_error(const char *src,
               const char *msg,
               const char *req)
{
    return agent_send(
        c3po_AgentMsgType_AGENT_ERROR,
        src,
        req,
        msg,
        msg ? strlen(msg) : 0,
        true
    );
}

bool msg_data(const char *src,
              const void *data,
              size_t len,
              bool eof,
              const char *req)
{
    if (!data || len == 0)
        return false;

    return agent_send(
        c3po_AgentMsgType_AGENT_DATA,
        src,
        req,
        data,
        len,
        eof
    );
}
