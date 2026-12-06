/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ota.c - Firmware OTA update over HTTP(S)
 *
 * Commands:
 *   ota_update <url>   Download + flash + reboot (non-blocking, runs in task)
 *   ota_status         Current slot info + app version
 *
 * Dual-slot layout (partitions.csv):
 *   ota_0  0x020000  1.875 MB
 *   ota_1  0x200000  1.875 MB
 *
 * https:// only in a release image, for the URL given and for every redirect
 * hop: a hop that leaves TLS aborts the update before anything is written.
 * http:// is accepted by a dev build alone (configs/profiles/dev-ota-http sets
 * CONFIG_ESPILON_OTA_ALLOW_HTTP=y); the rules live in ota_url.h.
 */
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_app_desc.h"
#ifdef CONFIG_NETWORK_WIFI
#include "esp_wifi.h"
#endif
#include "esp_crt_bundle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "messages.h"
#include "ota.h"
#include "ota_url.h"
#include "comm_prio.h"

#ifdef CONFIG_ESPILON_OTA_ALLOW_HTTP
#define OTA_ALLOW_HTTP true
#else
#define OTA_ALLOW_HTTP false
#endif

static const char *TAG = "OTA";

/* Guards against a replayed/duplicate ota_update spawning a second
 * concurrent ota_task - two esp_https_ota_* sessions writing the same
 * OTA partition at once is a real corruption risk, not just wasted RAM. */
static atomic_bool s_ota_in_progress = false;

/* ── OTA task ────────────────────────────────────────────────── */

typedef struct {
    char url[512];
    char request_id[sizeof(((c3po_Command *)0)->request_id)];
    bool insecure_hop;   /* set by ota_http_event, read by ota_task */
} ota_task_arg_t;

#define OTA_HOP_REFUSED "OTA refused - a redirect left https://"

/* HTTP client events. The client is synchronous: this runs inside
 * esp_https_ota_begin/perform, in ota_task's own context. */
static esp_err_t ota_http_event(esp_http_client_event_t *evt)
{
    ota_task_arg_t *a = evt->user_data;
    if (!a) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_HEADER &&
        ota_header_refused(evt->header_key, evt->header_value, OTA_ALLOW_HTTP)) {
        ESP_LOGE(TAG, "redirect refused: %.96s", evt->header_value);
        a->insecure_hop = true;
    } else if (evt->event_id == HTTP_EVENT_ON_CONNECTED &&
               ota_connection_refused(esp_http_client_get_transport_type(evt->client)
                                      == HTTP_TRANSPORT_OVER_SSL, OTA_ALLOW_HTTP)) {
        ESP_LOGE(TAG, "connection without TLS refused");
        a->insecure_hop = true;
    }
    return ESP_OK;
}

static void ota_task(void *arg)
{
    ota_task_arg_t *a   = arg;
    const char     *rid = a->request_id[0] ? a->request_id : NULL;
    char            buf[128];

    ESP_LOGI(TAG, "OTA start: %s", a->url);
    msg_info(TAG, "OTA starting - do not power off", rid);

    esp_http_client_config_t http_cfg = {
        .url             = a->url,
        .keep_alive_enable = true,
        .event_handler   = ota_http_event,
        .user_data       = a,
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    /* Redirects are followed inside esp_https_ota_begin(). The partition is
     * first erased by esp_ota_begin(), in the first esp_https_ota_perform():
     * refusing here leaves flash untouched. */
    if (a->insecure_hop) {
        msg_error(TAG, OTA_HOP_REFUSED, rid);
        if (err == ESP_OK) esp_https_ota_abort(handle);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }
    if (err != ESP_OK) {
        snprintf(buf, sizeof(buf), "OTA begin failed: %s", esp_err_to_name(err));
        msg_error(TAG, buf, rid);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }

    /* Verify the image header before writing anything: reject invalid images */
    esp_app_desc_t new_desc;
    if (esp_https_ota_get_img_desc(handle, &new_desc) == ESP_OK) {
        /* Validate magic word - reject bootloader/partition-table early */
        if (new_desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
            msg_error(TAG, "OTA image rejected - invalid magic word", rid);
            esp_https_ota_abort(handle);
            free(a);
            atomic_store(&s_ota_in_progress, false);
            vTaskDelete(NULL);
            return;
        }
        snprintf(buf, sizeof(buf), "OTA image: %s %s",
                 new_desc.project_name, new_desc.version);
        msg_info(TAG, buf, rid);
    } else {
        /* No application descriptor: nothing says this is an app image. */
        msg_error(TAG, "OTA image rejected - no application descriptor", rid);
        esp_https_ota_abort(handle);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }

    /* Flash loop with progress + stall detection (30 s without new bytes) */
    int written      = 0;
    int last_done    = 0;
    TickType_t last_progress = xTaskGetTickCount();

    while (1) {
        err = esp_https_ota_perform(handle);
        if (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            int total = esp_https_ota_get_image_size(handle);
            int done  = esp_https_ota_get_image_len_read(handle);
            if (done > last_done) {
                last_done    = done;
                last_progress = xTaskGetTickCount();
            } else if ((xTaskGetTickCount() - last_progress) > pdMS_TO_TICKS(30000)) {
                msg_error(TAG, "OTA stalled - no data for 30 s", rid);
                esp_https_ota_abort(handle);
                free(a);
                atomic_store(&s_ota_in_progress, false);
                vTaskDelete(NULL);
                return;
            }
            if (total > 0) {
                int pct = (done * 100) / total;
                if (pct / 10 > written / 10) {
                    snprintf(buf, sizeof(buf), "OTA progress: %d%% (%d / %d bytes)",
                             pct, done, total);
                    msg_info(TAG, buf, rid);
                }
                written = done;
            }
            continue;
        }
        break;
    }

    if (!esp_https_ota_is_complete_data_received(handle)) {
        msg_error(TAG, "OTA incomplete - download truncated", rid);
        esp_https_ota_abort(handle);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }

    /* Backstop: without partial download no hop is opened after begin(), but
     * the boot slot is only switched (finish) if every hop stayed on TLS. */
    if (a->insecure_hop) {
        msg_error(TAG, OTA_HOP_REFUSED, rid);
        esp_https_ota_abort(handle);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }

    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        snprintf(buf, sizeof(buf), "OTA finish failed: %s", esp_err_to_name(err));
        msg_error(TAG, buf, rid);
        free(a);
        atomic_store(&s_ota_in_progress, false);
        vTaskDelete(NULL);
        return;
    }

    msg_result(TAG, "OTA flash OK - rebooting in 3 s", rid);
    ESP_LOGI(TAG, "OTA success, rebooting");
    free(a);
    /* Do NOT reset s_ota_in_progress before reboot: during the 3s delay,
     * another concurrent ota_update could pass the guard and corrupt the slot.
     * We are rebooting anyway, so the flag will reset at boot time. */
    vTaskDelay(pdMS_TO_TICKS(3000));
#ifdef CONFIG_NETWORK_WIFI
    /* Clean deauth before the reset so the AP releases us and the post-reboot
     * reassociation is fast (see cmd_reboot in process.c for the full why). */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
#endif
    esp_restart();
}

/* ── cmd_ota_update ──────────────────────────────────────────── */

void cmd_ota_update(const c3po_Command *cmd)
{
    const char *rid = cmd->request_id[0] ? cmd->request_id : NULL;

    if (cmd->argv_count < 1 || !cmd->argv[0][0]) {
        msg_error(TAG, "usage: ota_update <url>", rid);
        return;
    }

    const char *url = cmd->argv[0];

    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_ota_in_progress, &expected, true)) {
        msg_error(TAG, "OTA already in progress", rid);
        return;
    }

    /* Allow-list, case-insensitive (ota_url.h): the old guard refused the
     * exact string "http://" only, and "HTTP://" was downloaded in clear. */
    if (!ota_url_allowed(url, OTA_ALLOW_HTTP)) {
        msg_error(TAG, OTA_ALLOW_HTTP
                  ? "only http:// or https:// URLs are accepted"
                  : "only https:// URLs are accepted - plain HTTP needs a dev build",
                  rid);
        atomic_store(&s_ota_in_progress, false);
        return;
    }

    ota_task_arg_t *a = malloc(sizeof(ota_task_arg_t));
    if (!a) {
        msg_error(TAG, "OOM", rid);
        atomic_store(&s_ota_in_progress, false);
        return;
    }

    strlcpy(a->url,        url,                       sizeof(a->url));
    strlcpy(a->request_id, cmd->request_id[0] ? cmd->request_id : "",
            sizeof(a->request_id));
    a->insecure_hop = false;

    /* Below the command channel (comm_prio.h): ota_status answers during the
     * download. Everything the task needs is copied into `a` above, and the
     * in-progress flag is set here, so the dispatcher running first is fine. */
    if (xTaskCreate(ota_task, "ota_task", 8192, a, COMM_WORK_PRIO, NULL) != pdPASS) {
        msg_error(TAG, "failed to start OTA task", rid);
        free(a);
        atomic_store(&s_ota_in_progress, false);
    }
}

/* ── cmd_ota_status ──────────────────────────────────────────── */

void cmd_ota_status(const c3po_Command *cmd)
{
    const char *rid = cmd->request_id[0] ? cmd->request_id : NULL;
    char buf[160];

    /* Running partition */
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        snprintf(buf, sizeof(buf), "running slot : %s  offset=0x%06"PRIx32"  size=%"PRIu32" KB",
                 running->label, running->address, running->size / 1024u);
        msg_info(TAG, buf, rid);
    } else {
        msg_info(TAG, "running slot : unknown", rid);
    }

    /* State of the running image. PENDING_VERIFY = the bootloader rolls back
     * to the previous slot unless this image reaches an authenticated
     * session before the next reset (transport.c). */
    esp_ota_img_states_t st;
    const char *st_name = "unknown (no OTA state)";
    if (running && esp_ota_get_state_partition(running, &st) == ESP_OK) {
        switch (st) {
        case ESP_OTA_IMG_NEW:            st_name = "new"; break;
        case ESP_OTA_IMG_PENDING_VERIFY: st_name = "pending verify - rollback armed"; break;
        case ESP_OTA_IMG_VALID:          st_name = "valid - no rollback pending"; break;
        case ESP_OTA_IMG_INVALID:        st_name = "invalid"; break;
        case ESP_OTA_IMG_ABORTED:        st_name = "aborted"; break;
        default:                         st_name = "undefined"; break;
        }
    }
    snprintf(buf, sizeof(buf), "state        : %s", st_name);
    msg_info(TAG, buf, rid);

    /* Boot partition (next boot) */
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot && boot != running) {
        snprintf(buf, sizeof(buf), "boot slot    : %s (pending reboot)", boot->label);
        msg_info(TAG, buf, rid);
    }

    /* App description */
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) {
        snprintf(buf, sizeof(buf), "version      : %s", desc->version);
        msg_info(TAG, buf, rid);
        snprintf(buf, sizeof(buf), "project      : %s", desc->project_name);
        msg_info(TAG, buf, rid);
        snprintf(buf, sizeof(buf), "built        : %s %s", desc->date, desc->time);
        msg_info(TAG, buf, rid);
        snprintf(buf, sizeof(buf), "idf          : %s", desc->idf_ver);
        msg_info(TAG, buf, rid);
    }
    msg_result(TAG, "", rid);
}
