/* SPDX-License-Identifier: GPL-3.0-only */
// dispatch.c - c3po receive pipeline: base64 → decrypt → protobuf → exec
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "mbedtls/platform_util.h"
#include "pb_decode.h"
#include "c3po.pb.h"

#include "crypto.h"
#include "process.h"
#include "messages.h"
#include "transport.h"
#include "frame_limits.h"

static const char *TAG = "DISPATCH";

/* tmp holds the longest legal line (base64, CR, LF) plus its terminator.
 * plain holds any opened frame: the base64 decode of C3PO_FRAME_B64_MAX
 * characters is at most C3PO_FRAME_SEALED_MAX bytes, and opening only
 * shrinks it. Both follow c3po.options through frame_limits.h. */
#define TMP_CAP    ((size_t)C3PO_LINE_MAX + 1)
#define PLAIN_CAP  ((size_t)C3PO_FRAME_SEALED_MAX)

/* ============================================================
 * c3po_decode_and_exec - called by WiFi and GPRS receive paths
 *
 * frame : null-terminated base64 string (may have trailing CR/LF)
 * ============================================================ */
bool c3po_decode_and_exec(const char *frame)
{
    if (!frame || !frame[0]) {
        ESP_LOGW(TAG, "Empty c3po frame");
        return false;
    }

    /* Longer than the longest legal line: refuse it whole. Copying a prefix
     * (what a bounded strnlen did) hands a cut frame to crypto_open, which
     * fails and closes the connection with nothing said to the server. The
     * transport never passes such a line (its buffer is C3PO_RX_BUF_SIZE);
     * this keeps the function safe on its own. Reported like the transport's
     * own oversized drop: an error without request id, socket not closed
     * here. On a v2 session the connection only survives until the next
     * frame: the dropped one consumed a server send counter that never
     * reached crypto_open, so the next frame fails the counter check and
     * that closes the connection (crypto.c, ctr != expected). */
    size_t n = strnlen(frame, TMP_CAP);
    if (n == TMP_CAP) {
        ESP_LOGE(TAG, "frame over %u bytes - refusing", (unsigned)(TMP_CAP - 1));
        msg_error("DISPATCH", "frame over the protocol line cap dropped", NULL);
        return false;
    }

    /* Trim CR/LF/spaces at end (SIM800 sometimes adds \r) */
    /* Heap-allocated to avoid stack overflow in deep call chains */
    char *tmp = malloc(TMP_CAP);
    if (!tmp) { ESP_LOGE(TAG, "OOM tmp"); return false; }
    memcpy(tmp, frame, n);
    tmp[n] = '\0';
    while (n > 0 && (tmp[n - 1] == '\r' || tmp[n - 1] == '\n' || tmp[n - 1] == ' ')) {
        tmp[--n] = '\0';
    }

    ESP_LOGD(TAG, "c3po RX b64 (%u bytes)", (unsigned)n);

    /* 1) Base64 decode. On an authenticated channel a line that is not valid
     * base64 is an injection, not noise: close the connection. */
    size_t decoded_len = 0;
    char *decoded = base64_decode(tmp, &decoded_len);
    /* Every buffer of this pipeline is wiped before free, with
     * mbedtls_platform_zeroize (a memset right before free may be elided).
     * tmp and decoded carry the sealed frame, plain and cmd the cleartext
     * command, whose argv may be a credential (a WiFi key, a token). */
    mbedtls_platform_zeroize(tmp, TMP_CAP);
    free(tmp);
    if (!decoded || decoded_len == 0) {
        ESP_LOGE(TAG, "Base64 decode failed - closing");
        if (decoded) mbedtls_platform_zeroize(decoded, decoded_len);
        free(decoded);
        net_close();
        return false;
    }

    /* 2) Open + authenticate (AEAD, counter). A failure (tag, counter, length)
     * means a tampered or injected frame: close the connection immediately,
     * send nothing back. The device reconnects and renegotiates fresh keys and
     * counters. There is no fallback to a static key. */
    uint8_t *plain = malloc(PLAIN_CAP);
    if (!plain) {
        mbedtls_platform_zeroize(decoded, decoded_len);
        free(decoded);
        ESP_LOGE(TAG, "OOM plain");
        return false;
    }
    int plain_len = crypto_open(
        (const uint8_t *)decoded, decoded_len,
        plain, PLAIN_CAP
    );
    mbedtls_platform_zeroize(decoded, decoded_len);
    free(decoded);

    if (plain_len < 0) {
        /* Length unknown on failure, and crypto_open may have written before
         * refusing: wipe the whole buffer. */
        mbedtls_platform_zeroize(plain, PLAIN_CAP);
        free(plain);
        ESP_LOGE(TAG, "Open/auth failed - tampered, replayed or wrong key; closing");
        net_close();
        return false;
    }

    /* 3) Protobuf decode -> c3po_Command */
    c3po_Command cmd = c3po_Command_init_zero;
    pb_istream_t is = pb_istream_from_buffer(plain, (size_t)plain_len);

    bool pb_ok = pb_decode(&is, c3po_Command_fields, &cmd);
    mbedtls_platform_zeroize(plain, (size_t)plain_len);
    free(plain);
    if (!pb_ok) {
        ESP_LOGE(TAG, "PB decode error: %s", PB_GET_ERROR(&is));
        mbedtls_platform_zeroize(&cmd, sizeof(cmd));   /* partly decoded */
        /* Authentic frame, so the server sent it: tell it, or its request
         * waits for a timeout. The request id is not decoded, so none. */
        msg_error("DISPATCH", "command rejected: field over limit or malformed", NULL);
        return false;
    }

    /* 4) Log + dispatch */
#ifdef CONFIG_ESPILON_LOG_C2_VERBOSE
    ESP_LOGI(TAG, "==== c3po COMMAND ====");
    ESP_LOGI(TAG, "name: %s", cmd.command_name);
    ESP_LOGI(TAG, "argc: %d", cmd.argv_count);
    if (cmd.request_id[0]) ESP_LOGI(TAG, "req : %s", cmd.request_id);
    for (int i = 0; i < cmd.argv_count; i++) {
        ESP_LOGI(TAG, "arg[%d]=%s", i, cmd.argv[i]);
    }
    ESP_LOGI(TAG, "====================");
#else
    ESP_LOGI(
        TAG,
        "c3po CMD: %s argc=%d req=%s",
        cmd.command_name,
        cmd.argv_count,
        cmd.request_id[0] ? cmd.request_id : "-"
    );
    for (int i = 0; i < cmd.argv_count; i++) {
        ESP_LOGD(TAG, "arg[%d]=%s", i, cmd.argv[i]);
    }
#endif

    /* process_command copies what outlives it (the job queue copies argv),
     * and cmd is dead after this function anyway: nothing reads it after. */
    process_command(&cmd);
    mbedtls_platform_zeroize(&cmd, sizeof(cmd));
    return true;
}
