/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * process.c - Unique C3PO → device entry point
 *
 * Two-level dispatch:
 *   1. Static table  : status / reboot / cmds / mem / help
 *                      ota_update / ota_status
 *                      mod_stop / mod_list / mod_purge / mod_unpersist
 *                      mod_chunk / mod_load  (sent by C3PO itself)
 *   2. Dynamic registry : commands registered by ESPM modules at INIT
 *
 * Internal API (called from espm_syscall.c and loader.c) :
 *   int  espilon_cmd_register(name, handler, module_name, module_ctx)
 *   void espilon_cmd_unregister(name)
 *   void espilon_cmd_unregister_by_module(module_name)
 */
#include <string.h>
#include <inttypes.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_chip_info.h"
#ifdef CONFIG_NETWORK_WIFI
#include "esp_wifi.h"
#endif
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "log_utils.h"
#include "messages.h"
#include "name_list.h"
#include "crypto.h"
#include "loader.h"
#include "process.h"
#include "ota.h"
#include "espm_module.h"
#include "espm_registry.h"
#include "transport.h"
#include "comm_prio.h"

static const char *TAG = "PROCESS";

/* ── Helper ────────────────────────────────────────────────── */

static inline const char *req(const c3po_Command *cmd)
{
    return cmd->request_id[0] ? cmd->request_id : NULL;
}

/* ── Dynamic registry - defines + variables ────────────────── */
/*
 * Declared early so cmd_status / cmd_cmds (below) can reference them.
 */
#define CMD_REGISTRY_MAX  32
#define CMD_NAME_MAX      32
#define CMD_MODULE_MAX    16  /* matches ESPM_NAME_MAX */

typedef struct {
    char                name[CMD_NAME_MAX];
    char                module_name[CMD_MODULE_MAX];
    espm_cmd_handler_t  handler;
    void               *module_ctx;
} cmd_reg_entry_t;

static cmd_reg_entry_t   s_registry[CMD_REGISTRY_MAX];
static SemaphoreHandle_t s_registry_mutex;

/*
 * Modules whose handler overran (cmd_worker_reap_if_stuck), for the command
 * worker to unload (cmd_worker_unload_pending). One entry per module, so one
 * whose unload is refused for now is never overwritten by the next to
 * overrun. An entry is about the module that held the name when its handler
 * overran, never about one loaded later under that name:
 * espilon_cmd_unregister_by_module drops it. ESPM calls that hook for every
 * stop and kill it carries out, while the module still holds its name; for
 * a stop it defers because a task of the module is inside a protected call,
 * it calls it later, from the takeover that ends that task. Under
 * s_registry_mutex, which that hook takes from whatever task tears the
 * module down; never held across a call into ESPM.
 */
static char s_pending_unload[ESPM_REGISTRY_MAX][ESPM_NAME_MAX];

static int pending_find_locked(const char *name)
{
    for (int i = 0; i < ESPM_REGISTRY_MAX; i++)
        if (s_pending_unload[i][0] && strcmp(s_pending_unload[i], name) == 0) return i;
    return -1;
}

static void pending_drop_locked(const char *name)
{
    int i = pending_find_locked(name);
    if (i >= 0) s_pending_unload[i][0] = '\0';
}

/* Write `module` into the table, once. False when the table is full. */
static bool pending_put(const char *module)
{
    bool room = true;
    xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
    if (pending_find_locked(module) < 0) {
        int i = 0;
        while (i < ESPM_REGISTRY_MAX && s_pending_unload[i][0]) i++;
        room = (i < ESPM_REGISTRY_MAX);
        if (room) strlcpy(s_pending_unload[i], module, ESPM_NAME_MAX);
    }
    xSemaphoreGive(s_registry_mutex);
    return room;
}

/* Whether ESPM holds `module` and has not decided its stop or kill: an entry
 * that is not marked dying. Asked of ESPM, not of the command registry: a
 * module may drop its own commands (cmd_unregister) and stay loaded. Every
 * stop or kill that ESPM decides while a context is inside the module marks
 * it dying (_defer_if_borrowed, module_killed), and a task that holds a
 * borrow of it is such a context. A copy of ESPM's table, as in cmd_status:
 * no lock of ESPM's is held once it is made. */
static bool module_live_in_espm(const char *module)
{
    espm_registry_entry_t entries[ESPM_REGISTRY_MAX];
    int n = espm_registry_list(entries, ESPM_REGISTRY_MAX);
    for (int i = 0; i < n; i++)
        if (strcmp(entries[i].name, module) == 0) return !entries[i].dying;
    return false;
}

/* Name `module` for the worker to unload, unless ESPM says it is gone or
 * going. Called with the borrow of the job that overran still held: until
 * its leave the module can be neither freed nor replaced under its name, so
 * what ESPM says is about this module.
 *
 * Written first, ESPM asked after, and the entry dropped again when the
 * module is gone or going. That order holds only while ESPM keeps two
 * properties that no code here can check. Read at ESPM 0d7984d; read them
 * again at every move of the submodule:
 *
 *   P1  A kill marks the module dying before it calls the hook that drops
 *       entries: module_killed sets entry->dying, then calls
 *       espilon_cmd_unregister_by_module. A kill this look does not see has
 *       its hook still to come, and that hook drops the entry. Looking first
 *       would miss a kill marked and hooked between the look and the write,
 *       and leave an entry for a module on its way out. A stop that
 *       espm_registry_unload defers, its task inside a protected call, marks
 *       first too; its hook comes with the takeover, through module_killed.
 *   P2  Only mod_stop and mod_purge (loader.c), on this task, and
 *       cmd_worker_unload_pending, on the worker, deleted now and not yet
 *       replaced, call espm_registry_unload; ESPM calls it nowhere itself. A
 *       stop that is carried out calls the hook BEFORE it marks the module
 *       (_defer_if_borrowed), the reverse order, so it must not run during
 *       this call, and with P2 it cannot: a stop is over here, its mark
 *       seen, or not begun, its hook to come.
 *
 * Should ESPM reverse P1, or call espm_registry_unload from a task of its
 * own (espm_reap, espm_wd), an entry could outlive its module, and the
 * worker would unload whatever module holds the name next. */
static void pending_add(const char *module)
{
    const bool room = pending_put(module);
    const bool live = module_live_in_espm(module);
    if (!live) {
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        pending_drop_locked(module);
        xSemaphoreGive(s_registry_mutex);
        ESP_LOGW(TAG, "'%s' is already being torn down - nothing to unload", module);
    } else if (!room) {
        ESP_LOGE(TAG, "'%s' left loaded: %d unloads wait already", module, ESPM_REGISTRY_MAX);
    }
}

/* ── Forward declarations - needed by the static table ─────── */

static void cmd_status(const c3po_Command *cmd);
static void cmd_reboot(const c3po_Command *cmd);
static void cmd_cmds  (const c3po_Command *cmd);
static void cmd_mem   (const c3po_Command *cmd);
static void cmd_help  (const c3po_Command *cmd);

/* ── Static dispatch table ─────────────────────────────────── */

/*
 * The help text lives HERE, next to the handler, and nowhere else.
 *
 * The alternative was a table in the operator tool, but the board and the
 * tool are updated separately: a board running an older image would then be
 * described by its newer c3po, which would list commands it does not have and
 * document argument shapes it does not accept. What the board answers is what
 * the board can do.
 *
 * `usage` is the argument shape, "" when there are none; `help` is one line.
 * Both are string literals in .rodata - flash, no RAM.
 */
static const struct {
    const char *name;
    void (*fn)(const c3po_Command *);
    const char *usage;
    const char *help;
} s_static_cmds[] = {
    /* Main */
    { "status",     cmd_status,     "",
      "heap, uptime, chip, and the modules currently loaded" },
    { "reboot",     cmd_reboot,     "",
      "restart the board; deauth first so the AP frees the association" },
    { "cmds",       cmd_cmds,       "",
      "command names only, static then module-registered" },
    { "mem",        cmd_mem,        "",
      "free heap AND largest contiguous block, per capability" },
    { "help",       cmd_help,       "[cmd]",
      "this list, or what one command does" },
    /* OTA */
    { "ota_update", cmd_ota_update, "<url>",
      "flash an app-only image (HTTPS); a merged full-flash image is refused" },
    { "ota_status", cmd_ota_status, "",
      "running partition, its state, and whether a rollback is pending" },
    /* Module management */
    { "mod_stop",      mod_stop,      "<name>",
      "unregister a module's commands, unload it, free its IRAM" },
    { "mod_list",      mod_list,      "",
      "loaded modules, with their core and state" },
    { "mod_purge",     mod_purge,     "",
      "unload every module at once" },
    { "mod_unpersist", mod_unpersist, "<name>",
      "stop reloading a module at boot; does not unload it now" },
    /* Internal - c3po pipeline, excluded from cmds and help listings */
    { "mod_chunk", mod_chunk, "", "" },
    { "mod_load",  mod_load,  "", "" },
};
#define STATIC_CMD_COUNT (sizeof(s_static_cmds) / sizeof(s_static_cmds[0]))

/* ── Command implementations ───────────────────────────────── */

/*
 * mem - the memory picture a module load actually depends on.
 *
 * Reports total free heap AND the largest CONTIGUOUS block per capability,
 * because a module's IRAM/DRAM allocation needs a single contiguous run, not
 * just total free bytes - a fragmented heap can show plenty free yet refuse a
 * module. exec_largest is the number that decides whether the next inject fits.
 * Builtin (no module needed), so it answers even when memory is too low to load
 * mod_heapwatch. The operator/preflight compares a module's size against this.
 */
static void cmd_mem(const c3po_Command *cmd)
{
    const char *rid = req(cmd);
    char buf[160];

    uint32_t exec_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_EXEC);
    uint32_t exec_big  = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC);
    uint32_t d8_free   = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT);
    uint32_t d8_big    = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

    snprintf(buf, sizeof(buf),
             "mem:  exec_free=%luK exec_largest=%luK  data_free=%luK data_largest=%luK",
             (unsigned long)(exec_free / 1024u),
             (unsigned long)(exec_big  / 1024u),
             (unsigned long)(d8_free   / 1024u),
             (unsigned long)(d8_big    / 1024u));
    msg_info(TAG, buf, rid);

#if CONFIG_SPIRAM
    uint32_t ps_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    uint32_t ps_big  = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    snprintf(buf, sizeof(buf), "mem:  psram_free=%luK psram_largest=%luK",
             (unsigned long)(ps_free / 1024u),
             (unsigned long)(ps_big  / 1024u));
    msg_info(TAG, buf, rid);
#endif

    /* Bytes, not KB, so a preflight can compare exactly against a module size. */
    snprintf(buf, sizeof(buf), "mem:  exec_largest_b=%lu data_largest_b=%lu",
             (unsigned long)exec_big, (unsigned long)d8_big);
    msg_info(TAG, buf, rid);
    msg_result(TAG, "", rid);
}

static void cmd_status(const c3po_Command *cmd)
{
    const char *rid = req(cmd);
    char buf[128];

    /* Heap */
    snprintf(buf, sizeof(buf),
             "heap:   %"PRIu32"K free  (min %"PRIu32"K)  internal %"PRIu32"K",
             esp_get_free_heap_size()         / 1024u,
             esp_get_minimum_free_heap_size() / 1024u,
             (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
    msg_info(TAG, buf, rid);

    /* Uptime */
    uint64_t s = (uint64_t)(esp_timer_get_time() / 1000000LL);
    snprintf(buf, sizeof(buf), "uptime: %ud %02uh%02um%02us",
             (unsigned)(s / 86400u),
             (unsigned)((s / 3600u) % 24u),
             (unsigned)((s / 60u)   % 60u),
             (unsigned)(s % 60u));
    msg_info(TAG, buf, rid);

    /* Chip + task count */
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    snprintf(buf, sizeof(buf), "chip:   %s rev%u  cores=%d  tasks=%u",
             CONFIG_IDF_TARGET, (unsigned)chip.revision,
             chip.cores, (unsigned)uxTaskGetNumberOfTasks());
    msg_info(TAG, buf, rid);

    /* Loaded modules */
    espm_registry_entry_t entries[ESPM_REGISTRY_MAX];
    int mod_count = espm_registry_list(entries, ESPM_REGISTRY_MAX);
    if (mod_count == 0) {
        msg_info(TAG, "mods:   (none)", rid);
    } else {
        static const char *st_str[] = {
            [ESPM_STATE_EMPTY]   = "empty",
            [ESPM_STATE_LOADED]  = "loaded",
            [ESPM_STATE_RUNNING] = "running",
            [ESPM_STATE_STOPPED] = "stopped",
            [ESPM_STATE_ORPHANED] = "orphaned",
        };
        for (int i = 0; i < mod_count; i++) {
            const char *st = (entries[i].state <= ESPM_STATE_ORPHANED)
                             ? st_str[entries[i].state] : "?";
            /* Precision = what a module name holds: the output is the same,
             * and -Os's -Wformat-truncation can see that the line fits. */
            snprintf(buf, sizeof(buf), "mod[%d]: %-16.*s core=%-2d  %s",
                     i, ESPM_NAME_MAX - 1, entries[i].name, entries[i].core_id, st);
            msg_info(TAG, buf, rid);
        }
    }

    /* Dynamic commands, as cmd_cmds lists them: one slot at a time under the
     * mutex, never held across a send, and a long list spills onto more
     * "cmds:" lines instead of being cut in the middle of a name. */
    name_list_t l;
    nl_begin(&l, TAG, "cmds:   ", rid);
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        char name[CMD_NAME_MAX] = "";
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        if (s_registry[i].handler) strlcpy(name, s_registry[i].name, sizeof(name));
        xSemaphoreGive(s_registry_mutex);
        if (name[0]) nl_add(&l, name);
    }
    nl_end(&l, "(none)");
    msg_result(TAG, "", rid);
}

static void cmd_reboot(const c3po_Command *cmd)
{
    msg_result(TAG, "rebooting", req(cmd));
    vTaskDelay(pdMS_TO_TICKS(200));   /* let the reply leave before the teardown */
    /* Force TCP teardown before restart: GPRS modem keeps socket alive otherwise,
     * preventing the server from detecting the disconnect. */
    net_close();
    vTaskDelay(pdMS_TO_TICKS(100));   /* let the FIN go out before the restart */
#ifdef CONFIG_NETWORK_WIFI
    /* Announce our departure so the AP releases the association immediately.
     * Without this the AP still believes us associated, and the reassociation
     * after the reboot is rejected (reason 2 / 205) until the stale entry ages
     * out - turning a 3 s reconnect into 60-180 s. The delay lets the deauth
     * frame actually leave before the CPU resets. */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
#endif
    esp_restart();
}

/* Name lists (cmd_status, cmd_cmds) go through name_list.h: never cut. */

static bool is_internal(const char *name)
{
    return strcmp(name, "mod_chunk") == 0 || strcmp(name, "mod_load") == 0;
}

static void cmd_cmds(const c3po_Command *cmd)
{
    const char *rid = req(cmd);
    name_list_t l;

    nl_begin(&l, TAG, "[static]  ", rid);
    for (size_t i = 0; i < STATIC_CMD_COUNT; i++) {
        if (is_internal(s_static_cmds[i].name)) continue;
        nl_add(&l, s_static_cmds[i].name);
    }
    nl_end(&l, "(none)");

    /* One slot at a time, and the mutex NEVER held across a send:
     * agent_send encrypts and writes to the socket, which would block every
     * module trying to register a command. Same reasoning as cmd_help. */
    nl_begin(&l, TAG, "[dynamic] ", rid);
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        char name[CMD_NAME_MAX] = "";
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        if (s_registry[i].handler) strlcpy(name, s_registry[i].name, sizeof(name));
        xSemaphoreGive(s_registry_mutex);
        if (name[0]) nl_add(&l, name);
    }
    nl_end(&l, "(none)");

    msg_result(TAG, "", rid);
}

/*
 * help [cmd] - what each command does, from the board itself.
 *
 * One message PER LINE, deliberately. c3po.AgentMessage.payload is capped at
 * 256 bytes and messages.c cuts past it, so a single buffer holding every
 * command would lose its tail. cmd_cmds uses a list emitter that spills
 * across messages instead; here the longest line is under 100 bytes and
 * cannot be cut.
 *
 * Module-registered commands are listed by name and owning module, with no
 * description: the ESPM ABI's cmd_register takes no help string, and adding
 * one would be an ABI break for a cosmetic gain. Saying "no description" is
 * honest; inventing one from the name would not be.
 */
static void cmd_help(const c3po_Command *cmd)
{
    const char *rid  = req(cmd);
    const char *want = (cmd->argv_count >= 1) ? cmd->argv[0] : NULL;
    char line[200];

    if (want && want[0]) {
        for (size_t i = 0; i < STATIC_CMD_COUNT; i++) {
            if (is_internal(s_static_cmds[i].name)) continue;
            if (strcmp(want, s_static_cmds[i].name) != 0) continue;
            snprintf(line, sizeof(line), "%s %s\n  %s",
                     s_static_cmds[i].name,
                     s_static_cmds[i].usage,
                     s_static_cmds[i].help);
            msg_info(TAG, line, rid);
            msg_result(TAG, "", rid);
            return;
        }
        /* Not static: it may be a module's, which we can name but not describe. */
        char owner[CMD_MODULE_MAX] = "";
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
            if (!s_registry[i].handler) continue;
            if (strcmp(want, s_registry[i].name) != 0) continue;
            strlcpy(owner, s_registry[i].module_name, sizeof(owner));
            break;
        }
        xSemaphoreGive(s_registry_mutex);
        if (owner[0]) {
            snprintf(line, sizeof(line),
                     "%.31s\n  registered by module '%s' - no description available",
                     want, owner);
            msg_info(TAG, line, rid);
            msg_result(TAG, "", rid);
        } else {
            snprintf(line, sizeof(line),
                     "unknown command '%.31s' - run 'help' for the list", want);
            msg_error(TAG, line, rid);
        }
        return;
    }

    for (size_t i = 0; i < STATIC_CMD_COUNT; i++) {
        if (is_internal(s_static_cmds[i].name)) continue;
        snprintf(line, sizeof(line), "%-14s %-8s %s",
                 s_static_cmds[i].name,
                 s_static_cmds[i].usage,
                 s_static_cmds[i].help);
        msg_info(TAG, line, rid);
    }

    /*
     * One slot at a time, and the mutex is NEVER held across a send:
     * agent_send encrypts and writes to the socket, which would block every
     * module trying to register or unregister a command for the duration.
     *
     * A snapshot of the whole registry would be 32 * 48 bytes on the stack of
     * the receive task, which also holds the frame buffers - this costs 48.
     * The loop walks fixed slots, so no entry can be listed twice; one that is
     * registered while we walk may or may not appear, which is what "the list
     * at that instant" means anyway.
     */
    int ndyn = 0;
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        char dname[CMD_NAME_MAX]   = "";
        char dmod [CMD_MODULE_MAX] = "";
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        if (s_registry[i].handler) {
            strlcpy(dname, s_registry[i].name,        sizeof(dname));
            strlcpy(dmod,  s_registry[i].module_name, sizeof(dmod));
        }
        xSemaphoreGive(s_registry_mutex);
        if (!dname[0]) continue;
        ndyn++;
        snprintf(line, sizeof(line), "%-14s %-8s from module '%s'",
                 dname, "", dmod);
        msg_info(TAG, line, rid);
    }
    if (ndyn == 0) {
        msg_info(TAG, "(no module command registered)", rid);
    }
    msg_result(TAG, "", rid);
}

/* ── Registry API ──────────────────────────────────────────── */

void espilon_cmd_registry_init(void)
{
    memset(s_registry, 0, sizeof(s_registry));
    s_registry_mutex = xSemaphoreCreateMutex();
    configASSERT(s_registry_mutex);
}

int espilon_cmd_register(const char *name, espm_cmd_handler_t handler,
                         const char *module_name, void *module_ctx)
{
    if (!name || !handler || !module_name) return -1;
    if (strlen(name) >= CMD_NAME_MAX)      return -1;

    xSemaphoreTake(s_registry_mutex, portMAX_DELAY);

    /* Reject collision with static commands */
    for (size_t i = 0; i < STATIC_CMD_COUNT; i++) {
        if (strcmp(name, s_static_cmds[i].name) == 0) {
            xSemaphoreGive(s_registry_mutex);
            ESP_LOGE(TAG, "cmd_register: '%s' shadows static command", name);
            return -1;
        }
    }

    /* Find free slot, reject duplicate */
    int free_slot = -1;
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        if (!s_registry[i].handler) {
            if (free_slot < 0) free_slot = i;
            continue;
        }
        if (strcmp(s_registry[i].name, name) == 0) {
            xSemaphoreGive(s_registry_mutex);
            ESP_LOGE(TAG, "cmd_register: '%s' already registered", name);
            return -1;
        }
    }

    if (free_slot < 0) {
        xSemaphoreGive(s_registry_mutex);
        ESP_LOGE(TAG, "cmd_register: registry full (%d slots)", CMD_REGISTRY_MAX);
        return -1;
    }

    strlcpy(s_registry[free_slot].name,        name,        CMD_NAME_MAX);
    strlcpy(s_registry[free_slot].module_name, module_name, CMD_MODULE_MAX);
    s_registry[free_slot].handler    = handler;
    s_registry[free_slot].module_ctx = module_ctx;

    xSemaphoreGive(s_registry_mutex);
    ESP_LOGI(TAG, "cmd_register: '%s' ← module '%s'", name, module_name);
    return 0;
}

void espilon_cmd_unregister(const char *name)
{
    if (!name) return;
    xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        if (s_registry[i].handler &&
            strcmp(s_registry[i].name, name) == 0) {
            memset(&s_registry[i], 0, sizeof(s_registry[i]));
            ESP_LOGI(TAG, "cmd_unregister: '%s'", name);
            break;
        }
    }
    xSemaphoreGive(s_registry_mutex);
}

/*
 * ESPM's teardown hook, and the call mod_stop and mod_purge make after ESPM
 * answers. On a kill ESPM calls it after marking the module dying, on a stop
 * that is carried out before: pending_add rests on both orders (P1, P2).
 *
 * ESPM may call it twice for one death: a kill whose takeover a protected
 * call turns away, then the takeover once the task leaves the call. ESPM
 * holds the module, and so its name, in between. The second call then finds
 * nothing to drop, the commands having gone with the first and pending_add
 * keeping no entry for a module marked dying, or a command a child of the
 * module registered meanwhile, which must go as well. So nothing here may
 * count the calls, or act differently on a second one.
 */
void espilon_cmd_unregister_by_module(const char *module_name)
{
    if (!module_name) return;
    int count = 0;
    xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        if (s_registry[i].handler &&
            strcmp(s_registry[i].module_name, module_name) == 0) {
            ESP_LOGI(TAG, "cmd_unregister: '%s' (module stop)", s_registry[i].name);
            memset(&s_registry[i], 0, sizeof(s_registry[i]));
            count++;
        }
    }
    /* Its stop or kill is decided: an unload still pending for it is done
     * with, and must not reach a module loaded later under that name. */
    pending_drop_locked(module_name);
    xSemaphoreGive(s_registry_mutex);
    if (count)
        ESP_LOGI(TAG, "cmd_unregister_by_module: '%s' - %d cmd(s) removed",
                 module_name, count);
}

/* ── Main dispatch ─────────────────────────────────────────── */

/* ── Module command worker ─────────────────────────────────────────────────
 *
 * Module command handlers run on a dedicated worker, one at a time, never on
 * the task that reads incoming frames: a handler that never returns would
 * otherwise take the command channel with it, including the mod_stop and
 * mod_purge an operator would use to recover. Two properties follow:
 *
 *   - the dispatcher never blocks on module code, so status / mod_list /
 *     mod_stop keep working while a module is wedged
 *   - the dispatcher, being responsive, notices a worker that has overrun its
 *     deadline and recycles it
 *
 * Handlers reply through msg_info / msg_result, which write to the socket
 * directly, so nothing has to come back through the dispatcher.
 *
 * The worker is NOT subscribed to the task watchdog; the dispatcher is
 * (transport.c). A handler may block for seconds by design, and
 * CMD_DEADLINE_MS below is what bounds it, not the 60 s reboot.
 */
/*
 * The stack of c3po_task (12288 bytes, created in wifi.c and gprs.c), which
 * every module handler is written against. mod_probe's report, for one,
 * snapshots its whole state plus five buffers on the stack, then calls
 * msg_data, which allocates, encrypts and writes to a socket: on a 4096-byte
 * worker that command stops answering, with no error anywhere.
 */
#define CMD_WORKER_STACK      12288
/*
 * Below the dispatcher and above every task a module runs (comm_prio.h, which
 * checks both at build time). Below the dispatcher: a handler that never
 * yields is preempted by it at the next frame, and the dispatcher is what
 * comes to recycle it. Above the module tasks: one that loops, or floods the
 * link, cannot hold the queued handlers back. Both used to sit at 1, equal,
 * under the module tasks, which then starved the whole channel.
 *
 * What a long handler costs here: one that BLOCKS (wifi_scan, ping, a socket
 * write) costs nothing. One that computes keeps its core from everything
 * below it - the module tasks, mod_load, ota_task, and the idle task that the
 * ESP-IDF task watchdog watches, as it already did at 1 - until it returns, or
 * until the dispatcher recycles it at the first command past CMD_DEADLINE_MS.
 */
#define CMD_WORKER_PRIO       COMM_WORKER_PRIO
#define CMD_WORKER_QUEUE_LEN  4
/*
 * Above every legitimate handler - wifi_scan blocks 3-5 s, ping N a few
 * seconds - and comfortably below the 60 s system watchdog, which is what fires
 * if a spinning handler starves the idle task on its core.
 *
 * The ESPM watchdog is deliberately NOT used for the worker. It kills by
 * calling espm_registry_on_module_killed, which deletes entry->task - the
 * module's own task, not the one actually stuck - so the worker would keep
 * spinning and the dual-core esp32 reboot anyway. The dispatcher owns this
 * recovery alone: it is the only context that knows which task is stuck and
 * can keep its own bookkeeping straight.
 */
#define CMD_DEADLINE_MS       15000

typedef struct {
    espm_cmd_handler_t handler;
    void              *module_ctx;
    char               owner[ESPM_NAME_MAX];
    char               args[256];
    char               rid[sizeof(((c3po_Command *)0)->request_id)];
} cmd_job_t;

static QueueHandle_t      s_job_q;
static TaskHandle_t       s_worker;
static volatile TickType_t s_busy_since;                  /* 0 = idle */
static char                s_busy_owner[ESPM_NAME_MAX];

/*
 * The modules whose handler overran, unloaded here rather than on the
 * dispatcher: espm_registry_unload waits a bounded time for the module's task
 * to leave, then a bounded time for whoever is still inside, can force-delete
 * tasks, and past that gives the module up (ORPHANED) instead of waiting on:
 * exactly the kind of work the task that reads incoming frames must never do.
 * An entry leaves the table once the unload answers anything but BUSY,
 * dropped here if ESPM's hook has not dropped it already (a stop that ESPM
 * defers on a protected call calls the hook only later, from the takeover).
 * It stays on BUSY, to be asked again after the next job, unless the
 * module's teardown is decided meanwhile, which drops it.
 *
 * Not closed: the name is read, then the unload is asked. A teardown of the
 * module AND a new load under its name, both between the two, would get that
 * new module unloaded.
 */
static void cmd_worker_unload_pending(void)
{
    for (int i = 0; i < ESPM_REGISTRY_MAX; i++) {
        char victim[ESPM_NAME_MAX];
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        strlcpy(victim, s_pending_unload[i], sizeof(victim));
        xSemaphoreGive(s_registry_mutex);
        if (!victim[0]) continue;

        ESP_LOGW(TAG, "unloading '%s' after its handler overran", victim);
        /* One of the three callers of espm_registry_unload, with mod_stop and
         * mod_purge: pending_add rests on that (P2). Here between jobs, while
         * s_busy_since is 0, so never on a worker the recycler deletes. */
        if (espm_registry_unload(victim) == ESPM_ERR_BUSY) {
            /* Refused for now: still loading, and nothing was done; or a task
             * of the module is inside a call ESPM must not interrupt, and the
             * stop is posted (stop_requested), for should_exit() to show once
             * the call returns, and nothing else done. The entry stays. */
            ESP_LOGW(TAG, "'%s' is busy - its unload waits for the next command", victim);
            continue;
        }
        xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
        pending_drop_locked(victim);
        xSemaphoreGive(s_registry_mutex);
    }
}

static void cmd_worker_task(void *arg)
{
    (void)arg;
    cmd_job_t job;

    for (;;) {
        cmd_worker_unload_pending();

        if (xQueueReceive(s_job_q, &job, portMAX_DELAY) != pdTRUE) continue;

        s_busy_since = xTaskGetTickCount();
        if (!s_busy_since) s_busy_since = 1;   /* 0 means idle */
        strlcpy(s_busy_owner, job.owner, sizeof(s_busy_owner));

        /* Ownership resolution for anything the handler spawns must name this
         * task, not the dispatcher that took the borrow. */
        if (job.owner[0]) espm_registry_set_borrower(job.owner);

        espm_cmd_ctx_t ctx = {
            .args       = job.args,
            .request_id = job.rid[0] ? job.rid : NULL,
            .module_ctx = job.module_ctx,
        };
        int ret = job.handler(&ctx);
        if (ret != 0) {
            ESP_LOGW(TAG, "CMD handler returned %d", ret);
        }

        /* Close the job under net_send_lock, the lock the recycler decides
         * under (cmd_worker_reap_if_stuck). Either this task takes it first,
         * and the recycler then finds the job closed and leaves this task
         * alone; or the recycler holds it, and this task waits here and is
         * deleted here, before its leave. So the borrow is given back once,
         * here or by the recycler. The leave used to come before the job was
         * marked closed, and a recycler that looked in between gave the borrow
         * back a second time - one borrow of another job's, whose module could
         * then be freed under it. The lock exists before any job reaches this
         * task, so a refusal is a wait that timed out: wait again. */
        while (!net_send_lock()) vTaskDelay(1);
        s_busy_owner[0] = '\0';
        s_busy_since    = 0;
        net_send_unlock();

        if (job.owner[0]) espm_registry_leave(job.owner);
    }
}

static void cmd_worker_spawn(void)
{
    if (!s_job_q) {
        s_job_q = xQueueCreate(CMD_WORKER_QUEUE_LEN, sizeof(cmd_job_t));
        if (!s_job_q) {
            ESP_LOGE(TAG, "command worker queue alloc failed");
            return;
        }
    }
    if (xTaskCreate(cmd_worker_task, "espm_cmdw", CMD_WORKER_STACK, NULL,
                    CMD_WORKER_PRIO, &s_worker) != pdPASS) {
        s_worker = NULL;
        ESP_LOGE(TAG, "command worker task create failed");
    }
}

/*
 * Called from the dispatcher, which is always responsive. A worker still inside
 * a handler past the deadline is deleted and replaced; its borrow is released
 * here because the task will never reach the release itself.
 *
 * Never while the worker may hold the socket lock. A handler past its
 * deadline is often inside net_send: streaming msg_info, or blocked in
 * lwip_write on a full TCP window for up to SO_SNDTIMEO. A FreeRTOS mutex held
 * by a deleted task is never given back: the next reply then waits on it
 * forever, and the board goes mute while TCP keepalive still answers for it.
 * Holding the lock ourselves settles it - the worker is then outside net_send
 * or queued on the lock, and a task queued on a mutex can be deleted. Each
 * frame is one net_send (messages.c), so the stream is at a frame boundary
 * too. If the lock does not come within one write timeout, nothing is
 * deleted and the next command tries again.
 */
static void cmd_worker_reap_if_stuck(void)
{
    if (!s_worker || !s_busy_since) return;
    const TickType_t seen = s_busy_since;
    if ((xTaskGetTickCount() - seen) < pdMS_TO_TICKS(CMD_DEADLINE_MS))
        return;

    if (!net_send_lock()) {
        ESP_LOGE(TAG, "command worker overran but keeps the socket lock - recycle deferred");
        return;
    }
    /* The wait may have outlived the overrun: only the same job, still
     * running, is reaped. */
    if (!s_worker || s_busy_since != seen) {
        net_send_unlock();
        return;
    }

    char owner[ESPM_NAME_MAX];
    strlcpy(owner, s_busy_owner, sizeof(owner));

    TaskHandle_t doomed = s_worker;

    /* ESPM deletes the worker, every time: in one hold of the registry's lock
     * and of the watchdog's, so the worker does not die inside a section of
     * either, and once, also when ESPM suspended it after a fault in module
     * code. Inside a module's handler the worker is that module's
     * borrower: espm_registry_recycle_borrower deletes it and clears the
     * borrow. A built-in handler, or a borrow that has moved on (NOT_FOUND):
     * the worker is a task of ours, and espm_registry_delete_host_task deletes
     * it. Called with net_send_lock held: that lock first, then ESPM's, never
     * the other way round.
     *
     * That is all it covers. ESPM's wait for the other core is bounded (it
     * logs when it gives up), BUSY comes only from the calls ESPM records for
     * module code (a built-in handler inside a firmware call is not one), and
     * a lock the worker holds outside ESPM - NVS, lwIP, the modem, the
     * console, a bus - stays taken, as it did when the firmware deleted the
     * worker itself. net_send_lock is the one lock we hold for it. */
    espm_err_t rc = owner[0] ? espm_registry_recycle_borrower(owner, doomed)
                             : ESPM_ERR_NOT_FOUND;
    if (rc == ESPM_ERR_NOT_FOUND) rc = espm_registry_delete_host_task(doomed);
    if (rc != ESPM_OK) {
        /* BUSY: inside a call ESPM must not interrupt. INVALID: the registry
         * follows the task; of the tasks it follows (espm_registry.h), the
         * worker can only be the borrower of a module other than `owner`.
         * ESPM deletes a borrower only when the firmware asks, through
         * espm_registry_recycle_borrower with the module it borrows. A stop
         * or kill of that module marks it and drops its commands at once,
         * and only the free waits until the borrow is given back (a stop
         * that waits past its bound gives the module up, ORPHANED); the task
         * stays. Either way nothing was done, deleting it here would bring
         * back what the call above avoids, and the next command tries
         * again. */
        net_send_unlock();
        if (rc == ESPM_ERR_BUSY)
            ESP_LOGW(TAG, "command worker overran inside '%s', which is busy - recycle deferred",
                     owner[0] ? owner : "(builtin)");
        else
            ESP_LOGE(TAG, "command worker overran in '%s', ESPM refused its delete (%d) - recycle deferred",
                     owner[0] ? owner : "(builtin)", (int)rc);
        return;
    }
    s_worker        = NULL;
    s_busy_since    = 0;
    s_busy_owner[0] = '\0';
    net_send_unlock();

    ESP_LOGE(TAG, "command handler for '%s' overran %u ms - recycling worker",
             owner[0] ? owner : "(builtin)", (unsigned)CMD_DEADLINE_MS);

    if (owner[0]) {
        /* ESPM holds no handle of the deleted worker: recycle_borrower cleared
         * the borrow, and delete_host_task deletes only a task the registry
         * does not follow. So the borrower is not cleared here: on NOT_FOUND
         * it is another task's.
         *
         * The handler never returned, so the module is not to be trusted with
         * the next command either, and unloading is what makes the failure
         * visible - it leaves mod_list. Handed to the replacement worker
         * rather than done here: unloading waits a bounded time for the
         * module's task and for whoever is inside, and can force-delete
         * tasks, and this task must stay free to read frames.
         * Named BEFORE the borrow is given back: until that leave the module
         * can be neither freed nor replaced under its name, so the entry
         * names this module, and a teardown decided from here on drops it. */
        pending_add(owner);
        espm_registry_leave(owner);
    }
    cmd_worker_spawn();
}

void process_command(const c3po_Command *cmd)
{
    if (!cmd || !cmd->command_name[0]) return;

    if (cmd->device_id[0] && strcmp(cmd->device_id, crypto_device_id()) != 0) {
        ESP_LOGW(TAG, "not for us (target=%s)", cmd->device_id);
        return;
    }

    cmd_worker_reap_if_stuck();

    const char *name = cmd->command_name;
    ESP_LOGI(TAG, "CMD %s argc=%d", name, cmd->argv_count);

    /* 1. Static table */
    for (size_t i = 0; i < STATIC_CMD_COUNT; i++) {
        if (strcmp(name, s_static_cmds[i].name) == 0) {
            s_static_cmds[i].fn(cmd);
            return;
        }
    }

    /* 2. Dynamic registry */
    espm_cmd_handler_t handler    = NULL;
    void              *module_ctx = NULL;
    char               owner[ESPM_NAME_MAX] = "";

    xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
    for (int i = 0; i < CMD_REGISTRY_MAX; i++) {
        if (s_registry[i].handler &&
            strcmp(s_registry[i].name, name) == 0) {
            handler    = s_registry[i].handler;
            module_ctx = s_registry[i].module_ctx;
            strlcpy(owner, s_registry[i].module_name, sizeof(owner));
            break;
        }
    }
    xSemaphoreGive(s_registry_mutex);

    /*
     * Take the borrow here, on the dispatcher, before the job is queued: it
     * keeps the module's text alive from the moment we accept the command
     * until the worker is done with it. The worker re-points the borrower at
     * itself and performs the matching leave. Built-in handlers have no
     * owning module.
     */
    bool borrowed = false;
    if (handler && owner[0]) {
        borrowed = espm_registry_enter(owner);
        if (!borrowed) {
            /* Module is being torn down - its commands are already gone. */
            msg_error(TAG, "unknown command", req(cmd));
            return;
        }
    }

    if (handler) {
        cmd_job_t job = {
            .handler    = handler,
            .module_ctx = module_ctx,
        };
        strlcpy(job.owner, owner, sizeof(job.owner));
        strlcpy(job.rid, req(cmd) ? req(cmd) : "", sizeof(job.rid));

        /* Flatten argv the way the handler expects it. Copied into the job
         * rather than pointed at: the handler runs later, on the worker, which
         * must not read a stack frame this task has already reused. */
        size_t need = 0;
        for (int i = 0; i < cmd->argv_count; i++)
            need += (i > 0) + strlen(cmd->argv[i]);
        if (need > sizeof(job.args) - 1) {
            /* Cut, the handler would run on a value it was not sent. */
            char e[80];
            snprintf(e, sizeof(e), "arguments too long: %u bytes, max %u",
                     (unsigned)need, (unsigned)(sizeof(job.args) - 1));
            msg_error(TAG, e, req(cmd));
            return;
        }
        int pos = 0;
        for (int i = 0; i < cmd->argv_count; i++) {
            if (i > 0) job.args[pos++] = ' ';
            size_t n = strlen(cmd->argv[i]);
            memcpy(job.args + pos, cmd->argv[i], n);
            pos += (int)n;
        }
        job.args[pos] = '\0';

        if (!s_worker) cmd_worker_spawn();

        /* Non-blocking on purpose. A full queue means the worker is behind, and
         * blocking here would hand the command channel back to module code -
         * the exact problem this worker exists to remove. */
        if (!s_worker || xQueueSend(s_job_q, &job, 0) != pdTRUE) {
            ESP_LOGW(TAG, "CMD %s dropped - worker busy", name);
            msg_error(TAG, "device busy, retry", req(cmd));   /* closes it (messages.h) */
            if (borrowed) espm_registry_leave(owner);
            return;
        }
        return;   /* the worker answers; this task stays free */
    }

    /* 3. Unknown */
    msg_error(TAG, "unknown command", req(cmd));
}
