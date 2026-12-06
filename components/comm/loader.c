/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * loader.c - Volatile module loader (c3po → IRAM, PSRAM on the S3)
 *
 * Flow: mod_chunk × N  →  mod_load  →  [module runs]
 *                                        →  mod_stop / mod_purge
 *
 * Chunks arrive directly as binary via cmd->binary_data
 * (protobuf bytes field, max 1024 bytes per command).
 */
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "messages.h"
#include "loader.h"
#include "comm_prio.h"

#ifdef CONFIG_MOD_ENABLE

#include "espm_registry.h"
#include "espm_persist.h"
#include "loader_args.h"
#include "loader_stage.h"

_Static_assert(ESPM_CORE_ANY == LOADER_CORE_ANY, "mod_load core -1 is ESPM_CORE_ANY");

/* pdMS_TO_TICKS computes ms * configTICK_RATE_HZ in a 32-bit TickType_t
 * (projdefs.h): above this the product wraps and the watchdog gets a
 * period nobody asked for. */
#define LOADER_TIMEOUT_MAX_MS ((uint32_t)(UINT32_MAX / (uint32_t)configTICK_RATE_HZ))

/* Defined in process.c - removes all commands registered by a module */
extern void espilon_cmd_unregister_by_module(const char *module_name);

static const char *TAG = "LOADER";

#define MOD_SLOTS    CONFIG_ESPM_MAX_MODULES
#define MOD_NAME_MAX ESPM_NAME_MAX

/* ── Staging DRAM ──────────────────────────────────────────── */

typedef struct {
    char     name[MOD_NAME_MAX];
    uint8_t *buf;
    uint32_t total;
    uint32_t written;   /* covered from 0, without a hole (loader_stage.h) */
} mod_stage_t;

static mod_stage_t s_stage[MOD_SLOTS];
static SemaphoreHandle_t s_stage_mutex = NULL;

static inline void _stage_lock(void) {
    if (!s_stage_mutex) s_stage_mutex = xSemaphoreCreateMutex();
    xSemaphoreTake(s_stage_mutex, portMAX_DELAY);
}

static inline void _stage_unlock(void) {
    if (s_stage_mutex) xSemaphoreGive(s_stage_mutex);
}

static mod_stage_t *stage_find(const char *name)
{
    for (int i = 0; i < MOD_SLOTS; i++)
        if (s_stage[i].buf && strcmp(s_stage[i].name, name) == 0)
            return &s_stage[i];
    return NULL;
}

static mod_stage_t *stage_alloc(const char *name, uint32_t total)
{
    for (int i = 0; i < MOD_SLOTS; i++) {
        if (!s_stage[i].buf) {
            s_stage[i].buf = calloc(1, total);  /* zero-init - no garbage if out-of-order */
            if (!s_stage[i].buf) return NULL;
            strlcpy(s_stage[i].name, name, MOD_NAME_MAX);
            s_stage[i].total   = total;
            s_stage[i].written = 0;
            return &s_stage[i];
        }
    }
    return NULL;
}

/* Caller must hold the stage lock.
 *
 * NULL-safe on s->buf: mod_load takes the buffer out of its slot for the load
 * task, leaving buf == NULL behind. A mod_purge then finds an empty slot and
 * must do nothing rather than free a pointer it no longer owns. */
static void stage_free(mod_stage_t *s)
{
    if (!s) return;
    if (s->buf) {
        memset(s->buf, 0, s->total);   /* zero-on-free anti-forensic measure */
        free(s->buf);
    }
    memset(s, 0, sizeof(*s));
}

void mod_stage_clear(void)
{
    _stage_lock();
    for (int i = 0; i < MOD_SLOTS; i++) stage_free(&s_stage[i]);
    _stage_unlock();
}

/* ── Helpers ───────────────────────────────────────────────── */

static inline const char *argv0(const c3po_Command *cmd)
{
    return (cmd->argv_count > 0) ? cmd->argv[0] : "";
}

static inline const char *req(const c3po_Command *cmd)
{
    return cmd->request_id[0] ? cmd->request_id : NULL;
}

/* Every handler that takes a module name refuses one that would not fit
 * ESPM_NAME_MAX: stored cut, it would never match the name sent again. */
static bool name_ok(const c3po_Command *cmd, const char *what)
{
    if (loader_name_fits(argv0(cmd), MOD_NAME_MAX)) return true;
    char e[72];
    snprintf(e, sizeof(e), "%s: module name longer than %d chars", what, MOD_NAME_MAX - 1);
    msg_error(TAG, e, req(cmd));
    return false;
}

/* ── mod_chunk ─────────────────────────────────────────────── */
/*
 * Receive an ELF chunk via binary_data.
 * argv[0] = module name
 * binary_total  = total ELF size
 * binary_offset = offset of this chunk in the total
 * binary_data   = bytes of the chunk (max 1024)
 */
void mod_chunk(const c3po_Command *cmd)
{
    const char *name    = argv0(cmd);
    uint32_t    total   = cmd->binary_total;
    uint32_t    offset  = cmd->binary_offset;
    const uint8_t *data = cmd->binary_data.bytes;
    size_t      dlen    = cmd->binary_data.size;

    if (!name[0] || total == 0 || dlen == 0) {
        msg_error(TAG, "mod_chunk: invalid args", req(cmd));
        return;
    }
    if (!name_ok(cmd, "mod_chunk")) return;

    uint32_t max_size = CONFIG_ESPM_MAX_CODE_SIZE + CONFIG_ESPM_MAX_DATA_SIZE;
    if (total > max_size) {
        msg_error(TAG, "mod_chunk: total exceeds IRAM limit", req(cmd));
        return;
    }

    if (offset > total || dlen > total - offset) {
        msg_error(TAG, "mod_chunk: chunk beyond buffer", req(cmd));
        return;
    }

    _stage_lock();
    mod_stage_t *s = stage_find(name);
    loader_chunk_t kind = loader_chunk_decide(s != NULL, s ? s->total : 0,
                                              s ? s->written : 0, total, offset);
    switch (kind) {
    case LOADER_CHUNK_ERR_NOT_STARTED:
        msg_error(TAG, "mod_chunk: no upload of this name in progress - start at offset 0",
                  req(cmd));
        _stage_unlock();
        return;
    case LOADER_CHUNK_ERR_SIZE:
        msg_error(TAG, "mod_chunk: total size mismatch - restart at offset 0", req(cmd));
        _stage_unlock();
        return;
    case LOADER_CHUNK_ERR_GAP: {
        char e[80];
        snprintf(e, sizeof(e), "mod_chunk: gap - offset %"PRIu32", expected <= %"PRIu32,
                 offset, s->written);
        msg_error(TAG, e, req(cmd));
        _stage_unlock();
        return;
    }
    case LOADER_CHUNK_RESTART_RESIZE:
        stage_free(s);
        s = NULL;
        /* Allocate at the new size. */
        __attribute__((fallthrough));
    case LOADER_CHUNK_NEW:
        s = stage_alloc(name, total);
        if (!s) { msg_error(TAG, "mod_chunk: OOM", req(cmd)); _stage_unlock(); return; }
        break;
    case LOADER_CHUNK_RESTART:
        /* Same buffer; what lies past the new coverage is not counted. */
        break;
    case LOADER_CHUNK_APPEND:
        break;
    }

    memcpy(s->buf + offset, data, dlen);
    s->written = loader_covered_after(kind, s->written, offset, (uint32_t)dlen);

    char info[64];
    snprintf(info, sizeof(info), "%.15s: %"PRIu32"/%"PRIu32" bytes",
             name, s->written, s->total);
    msg_info(TAG, info, req(cmd));
    _stage_unlock();
}

/* ── mod_load ──────────────────────────────────────────────── */
/*
 * Load the staged module via espm_registry_load().
 * argv[0] = name
 * argv[1] = core_id (optional, default ESPM_CORE_ANY)
 * argv[2] = watchdog timeout_ms (optional, default 30000, 0 = none)
 * argv[3] = "persist" (optional): keep the module across reboots
 */
typedef struct {
    char     name[MOD_NAME_MAX];
    int      core_id;
    uint32_t timeout_ms;
    bool     persist;
    char     req_id[sizeof(((c3po_Command *)0)->request_id)];
    uint8_t *data;      /* the staged image, taken out of its slot by mod_load */
    uint32_t size;
} load_args_t;

static void load_task(void *pv)
{
    load_args_t  *a = (load_args_t *)pv;

    /* The image is this task's alone: mod_load took it out of its staging
     * slot, on the dispatcher, before this task existed (see there). Nothing
     * else can reach it, so it needs no lock, and only this task frees it. */
    uint8_t *data = a->data;
    uint32_t size = a->size;
    char name[MOD_NAME_MAX];
    strlcpy(name, a->name, MOD_NAME_MAX);

    espm_load_config_t cfg = ESPM_LOAD_CONFIG_DEFAULT();
    cfg.name       = name;
    cfg.data       = data;
    cfg.data_size  = size;
    cfg.core_id    = a->core_id;
    cfg.timeout_ms = a->timeout_ms;
    cfg.stack_size = 4096;
    cfg.priority   = COMM_MOD_MAIN_PRIO;   /* below the command channel (comm_prio.h) */
#ifdef CONFIG_ESPM_VERIFY_ENABLE
    cfg.verify = true;
#else
    cfg.verify = false;
#endif

    espm_err_t err = espm_registry_load(&cfg);

    const char *rid = a->req_id[0] ? a->req_id : NULL;
    if (err != ESPM_OK) {
        char e[64];
        const char *reason;
        switch (err) {
        /* Every code of espm_types.h is named, ESPM_ERR_INVALID above all:
         * it is what a truncated or corrupted ELF returns, the most likely
         * failure when a module build is broken. */
        case ESPM_ERR_INVALID:    reason = "not a valid module image"; break;
        case ESPM_ERR_SIGNATURE:  reason = "signature invalid";     break;
        case ESPM_ERR_ALLOC:      reason = "not enough memory";     break;
        case ESPM_ERR_RELOC:      reason = "relocation failed";     break;
        case ESPM_ERR_SYMBOL:     reason = "unresolved symbol";     break;
        case ESPM_ERR_REGISTRY:   reason = "already loaded";        break;
        case ESPM_ERR_TIMEOUT:    reason = "timed out during load"; break;
        case ESPM_ERR_DECOMPRESS: reason = "decompression failed";  break;
        case ESPM_ERR_NET:        reason = "network error";         break;
        case ESPM_ERR_PERSIST:    reason = "persist store error";   break;
        case ESPM_ERR_NOT_FOUND:  reason = "module not found";      break;
        case ESPM_ERR_STORE:      reason = "store error";           break;
        case ESPM_ERR_BUSY:       reason = "busy, retry later";     break;
        default:                 reason = "unknown error";         break;
        }
        snprintf(e, sizeof(e), "'%.15s' load failed: %s", a->name, reason);
        msg_error(TAG, e, rid);     /* terminal reply: carries eof (messages.h) */
    } else {
        if (a->persist) {
            /* the image is still this task's: it is freed below */
            espm_err_t perr = espm_persist_save(name, data, size,
                                                a->core_id, a->timeout_ms);
            if (perr != ESPM_OK)
                ESP_LOGW(TAG, "'%s' loaded but persist failed (%d)", a->name, perr);
            else
                ESP_LOGI(TAG, "'%s' persisted to NVS", a->name);
        }
        char info[64];
        const char *persisted = a->persist ? " + persisted" : "";
        if (a->core_id < 0)
            snprintf(info, sizeof(info), "'%.15s' loaded (any core)%s", a->name, persisted);
        else
            snprintf(info, sizeof(info), "'%.15s' loaded (core %d)%s", a->name, a->core_id, persisted);
        msg_info(TAG, info, rid);
        msg_result(TAG, "", rid);
    }

    /* The buffer is ours alone since mod_load handed it over, so no lock is
     * needed and no other path can double-free it. */
    if (data) {
        memset(data, 0, size);      /* zero-on-free anti-forensic measure */
        free(data);
    }
    free(a);
    vTaskDelete(NULL);
}

void mod_load(const c3po_Command *cmd)
{
    const char *name = argv0(cmd);
    if (!name[0]) { msg_error(TAG, "mod_load: <name> required", req(cmd)); return; }
    if (!name_ok(cmd, "mod_load")) return;

    /* Snapshot under the lock. Reading written/total unlocked raced against a
     * concurrent mod_chunk or mod_purge, and the pointer could be freed between
     * the find and the dereference. */
    uint32_t written = 0, total = 0;
    bool staged;
    _stage_lock();
    {
        mod_stage_t *s = stage_find(name);
        staged = (s != NULL);
        if (staged) { written = s->written; total = s->total; }
    }
    _stage_unlock();

    if (!staged) { msg_error(TAG, "mod_load: module not staged", req(cmd)); return; }

    if (written < total) {
        char e[64];
        snprintf(e, sizeof(e), "incomplete: %"PRIu32"/%"PRIu32" bytes",
                 written, total);
        msg_error(TAG, e, req(cmd)); return;
    }

    int core_id = ESPM_CORE_ANY;
    if (cmd->argv_count >= 2 &&
        !loader_parse_core(cmd->argv[1], configNUMBER_OF_CORES, &core_id)) {
        char e[80];
        snprintf(e, sizeof(e), "mod_load: core '%.8s' refused: -1 (any) or 0..%d",
                 cmd->argv[1], configNUMBER_OF_CORES - 1);
        msg_error(TAG, e, req(cmd));
        return;
    }

    uint32_t timeout_ms = 30000;
    if (cmd->argv_count >= 3 &&
        !loader_parse_timeout(cmd->argv[2], LOADER_TIMEOUT_MAX_MS, &timeout_ms)) {
        char e[96];
        snprintf(e, sizeof(e), "mod_load: timeout '%.10s' refused: 0 (none) or %u..%lu ms",
                 cmd->argv[2], LOADER_TIMEOUT_MIN_MS, (unsigned long)LOADER_TIMEOUT_MAX_MS);
        msg_error(TAG, e, req(cmd));
        return;
    }

    load_args_t *a = malloc(sizeof(load_args_t));
    if (!a) { msg_error(TAG, "mod_load: OOM", req(cmd)); return; }

    strlcpy(a->name, name, MOD_NAME_MAX);
    a->core_id    = core_id;
    a->timeout_ms = timeout_ms;
    a->persist    = (cmd->argv_count >= 4 && strcmp(cmd->argv[3], "persist") == 0);
    strlcpy(a->req_id, cmd->request_id, sizeof(a->req_id));

    /* Take the image out of its staging slot HERE, before the load task
     * exists, and hand it to that task. espm_registry_load() relocates straight
     * out of it for hundreds of milliseconds (HMAC, ELF validation, relocation,
     * a notify wait), and the dispatcher can handle the next frames before the
     * load task first runs: on two cores at any priority, on one core whenever
     * the dispatcher outranks it. The load task used to take the image from the
     * slot itself, so a mod_purge in that gap freed it, and a second mod_load
     * of the same name got a load task of its own: either load task then found
     * nothing and answered nothing. Taken here, the slot is empty from this
     * reply on: a second mod_load answers "not staged", a mod_purge finds
     * nothing of it to free. */
    _stage_lock();
    mod_stage_t *s = stage_find(name);
    a->data = s ? s->buf : NULL;
    a->size = s ? s->total : 0;
    if (s) memset(s, 0, sizeof(*s));
    _stage_unlock();
    if (!a->data) {
        free(a);
        msg_error(TAG, "mod_load: module not staged", req(cmd));
        return;
    }

    ESP_LOGI(TAG, "loading '%s'...", name);
    if (xTaskCreate(load_task, "mod_load", 4096, a, COMM_WORK_PRIO, NULL) != pdPASS) {
        /* Nothing would ever answer, and the image and `a` would leak. The
         * image goes back to the slot it left, still free (slots are taken
         * only on this task), so the same mod_load can be sent again. */
        _stage_lock();
        strlcpy(s->name, a->name, MOD_NAME_MAX);
        s->buf     = a->data;
        s->total   = a->size;
        s->written = a->size;
        _stage_unlock();
        free(a);
        msg_error(TAG, "mod_load: load task not started (memory), still staged",
                  req(cmd));
    }
}

/* ── mod_stop ──────────────────────────────────────────────── */

/* Names whose stop the registry answered ESPM_ERR_BUSY. Since ESPM 1e4e3bf
 * such a stop stays pending and completes on its own (espm_registry.h,
 * espm_registry_unload): asked again, the registry answers BUSY while the
 * module is still going down, then NOT_FOUND once it is gone. A NOT_FOUND
 * for a name listed here is therefore "stopped", not an error.
 * Only mod_stop and mod_purge touch it, both on the dispatcher. */
static char s_stop_pending[MOD_SLOTS][MOD_NAME_MAX];
static int  s_stop_pending_next;

static int stop_pending_find(const char *name)
{
    for (int i = 0; i < MOD_SLOTS; i++)
        if (s_stop_pending[i][0] && strncmp(s_stop_pending[i], name, MOD_NAME_MAX) == 0)
            return i;
    return -1;
}

static void stop_pending_add(const char *name)
{
    if (stop_pending_find(name) >= 0) return;
    int slot = -1;
    for (int i = 0; i < MOD_SLOTS; i++)
        if (!s_stop_pending[i][0]) { slot = i; break; }
    if (slot < 0) {
        /* Full: forget the oldest; at worst its later NOT_FOUND reads as
         * "not found" instead of "stopped". */
        slot = s_stop_pending_next;
        s_stop_pending_next = (s_stop_pending_next + 1) % MOD_SLOTS;
    }
    strncpy(s_stop_pending[slot], name, MOD_NAME_MAX - 1);
    s_stop_pending[slot][MOD_NAME_MAX - 1] = '\0';
}

/* Forget a name; returns true if its stop was pending. */
static bool stop_pending_take(const char *name)
{
    int i = stop_pending_find(name);
    if (i < 0) return false;
    s_stop_pending[i][0] = '\0';
    return true;
}

void mod_stop(const c3po_Command *cmd)
{
    const char *name = argv0(cmd);
    if (!name[0]) { msg_error(TAG, "mod_stop: <name> required", req(cmd)); return; }
    if (!name_ok(cmd, "mod_stop")) return;

    /* The registry decides first. Once it takes the stop it drops the module's
     * commands itself, before the module's memory goes away; when it refuses,
     * the module keeps running and keeps its commands. Dropping them here,
     * ahead of the answer, made a refused stop cost the module its commands.
     *
     * One of the three callers of espm_registry_unload, with mod_purge below
     * and cmd_worker_unload_pending (process.c), all on the dispatcher or the
     * command worker: pending_add (process.c) rests on that (P2). A stop
     * asked from any other task could run while pending_add writes and
     * looks, and leave an entry for a module on its way out. */
    espm_err_t err = espm_registry_unload(name);
    if (err == ESPM_OK || err == ESPM_ERR_NOT_FOUND) {
        /* Stopped, or unknown to the registry: anything left under that
         * name is stale. */
        espilon_cmd_unregister_by_module(name);
    }
    if (err == ESPM_ERR_BUSY) {
        /* The stop is not lost: it stays pending and completes on its own.
         * Asking again answers BUSY until then, "stopped" after. The
         * "refused: busy" wording is what host retry loops match. */
        stop_pending_add(name);
        char e[72];
        snprintf(e, sizeof(e), "stop '%.15s' refused: busy, stop pending - ask again", name);
        msg_error(TAG, e, req(cmd));
        return;
    }
    bool was_pending = stop_pending_take(name);
    if (err == ESPM_ERR_NOT_FOUND && was_pending) {
        /* BUSY earlier, gone now: the pending stop completed. */
        err = ESPM_OK;
    }
    if (err != ESPM_OK) {
        char e[48];
        snprintf(e, sizeof(e), "stop '%.15s' err (%d)", name, err);
        msg_error(TAG, e, req(cmd));
        return;
    }
    char info[48];
    snprintf(info, sizeof(info), "'%.15s' stopped + IRAM freed", name);
    msg_result(TAG, info, req(cmd));
}

/* ── mod_list ──────────────────────────────────────────────── */

void mod_list(const c3po_Command *cmd)
{
    espm_registry_entry_t entries[MOD_SLOTS];
    int count = espm_registry_list(entries, MOD_SLOTS);

    if (count == 0) { msg_result(TAG, "no modules in IRAM", req(cmd)); return; }

    static const char *st_str[] = {
        [ESPM_STATE_EMPTY]   = "empty",
        [ESPM_STATE_LOADED]  = "loaded",
        [ESPM_STATE_RUNNING] = "running",
        [ESPM_STATE_STOPPED] = "stopped",
        [ESPM_STATE_ORPHANED] = "orphaned",
    };

    char line[80];
    for (int i = 0; i < count; i++) {
        const espm_registry_entry_t *e = &entries[i];
        const char *state = (e->state <= ESPM_STATE_ORPHANED) ? st_str[e->state] : "?";
        /* Precision = what a module name holds: the output is the same,
         * and -Os's -Wformat-truncation can see that the line fits. */
        snprintf(line, sizeof(line), "[%d] %-16.*s core=%-2d %s",
                 i, ESPM_NAME_MAX - 1, e->name, e->core_id, state);
        msg_info(TAG, line, req(cmd));
    }
    msg_result(TAG, "", req(cmd));
}

/* ── mod_purge ─────────────────────────────────────────────── */

void mod_purge(const c3po_Command *cmd)
{
    /* Unload all IRAM modules */
    espm_registry_entry_t entries[MOD_SLOTS];
    int count   = espm_registry_list(entries, MOD_SLOTS);
    int purged  = 0;
    int busy    = 0;
    for (int i = 0; i < count; i++) {
        /* Same order as mod_stop: a module the registry refuses keeps its
         * commands. On the dispatcher, as pending_add needs of every caller
         * of espm_registry_unload (P2, process.c). */
        espm_err_t err = espm_registry_unload(entries[i].name);
        if (err == ESPM_OK || err == ESPM_ERR_NOT_FOUND)
            espilon_cmd_unregister_by_module(entries[i].name);
        /* NOT_FOUND here: listed a moment ago, gone now - a stop that was
         * pending (an earlier BUSY) completed. It counts as purged. */
        if (err == ESPM_OK || err == ESPM_ERR_NOT_FOUND) {
            stop_pending_take(entries[i].name);
            purged++;
        } else if (err == ESPM_ERR_BUSY) {
            stop_pending_add(entries[i].name);
            busy++;
        }
    }

    /* Zero all remaining staging DRAM.
     * Under the lock, like every access to the slots. An image mod_load handed
     * to a load task is in no slot any more, so it is not freed here. */
    _stage_lock();
    for (int i = 0; i < MOD_SLOTS; i++) stage_free(&s_stage[i]);
    _stage_unlock();

    if (busy) {
        /* Not "IRAM clean": those modules are still there, their stop
         * pending; a later mod_purge or mod_stop confirms it. */
        char e[96];
        snprintf(e, sizeof(e), "%d modules purged, %d busy, stop pending - retry",
                 purged, busy);
        msg_error(TAG, e, req(cmd));
        return;
    }
    char info[48];
    snprintf(info, sizeof(info), "%d modules purged - IRAM clean", purged);
    msg_result(TAG, info, req(cmd));
}

/* ── mod_unpersist ─────────────────────────────────────────── */

void mod_unpersist(const c3po_Command *cmd)
{
    const char *name = argv0(cmd);
    if (!name[0]) { msg_error(TAG, "mod_unpersist: <name> required", req(cmd)); return; }
    if (!name_ok(cmd, "mod_unpersist")) return;

    espm_err_t err = espm_persist_delete(name);
    char info[48];
    if (err == ESPM_OK) {
        snprintf(info, sizeof(info), "'%.15s' removed from NVS", name);
        msg_result(TAG, info, req(cmd));
    } else {
        snprintf(info, sizeof(info), "'%.15s' not in NVS (%d)", name, err);
        msg_error(TAG, info, req(cmd));
    }
}

#else  /* CONFIG_MOD_ENABLE not set */

void mod_chunk    (const c3po_Command *cmd) { (void)cmd; }
void mod_load     (const c3po_Command *cmd) { (void)cmd; }
void mod_stop     (const c3po_Command *cmd) { (void)cmd; }
void mod_list     (const c3po_Command *cmd) { (void)cmd; }
void mod_purge    (const c3po_Command *cmd) { (void)cmd; }
void mod_unpersist(const c3po_Command *cmd) { (void)cmd; }
void mod_stage_clear(void) { }

#endif /* CONFIG_MOD_ENABLE */
