/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * comm_prio.h - FreeRTOS priorities of the tasks components/comm creates
 *
 * The command channel is two tasks: c3po_task reads and dispatches the frames
 * (wifi.c, gprs.c), espm_cmdw runs the command handlers (process.c). Both run
 * above every task that runs module code or works for a module, so that one
 * that loops, or floods the link, cannot starve the channel that stops it:
 *   - the tasks a module makes with task_create(), which ESPM lowers to
 *     CONFIG_ESPM_MODULE_TASK_PRIO_MAX (4 by default);
 *   - the main task of a module, at COMM_MOD_MAIN_PRIO (loader.c);
 *   - the task that loads a module (mod_load) and the one that writes an OTA
 *     image (ota_task), at COMM_WORK_PRIO.
 * The dispatcher runs above the worker: a handler that never yields cannot
 * hold off the task that comes to recycle it (cmd_worker_reap_if_stuck).
 *
 * Both run below the tasks they depend on: ESPM's watchdog and espm_reap, at
 * COMM_ESPM_TASK_PRIO, which end a module that loops, and the ESP-IDF tasks
 * that carry the link, the lowest of which is lwIP's tcpip task
 * (ESP_TASK_TCPIP_PRIO, CONFIG_LWIP_TCPIP_TASK_PRIO, 18 by default).
 *
 * The checks below stop the build when a configuration breaks that order: a
 * module ceiling raised to the worker's priority first of all.
 */
#pragma once

#include "sdkconfig.h"
#include "esp_task.h"

#define COMM_DISPATCH_PRIO  7   /* c3po_task */
#define COMM_WORKER_PRIO    6   /* espm_cmdw */
#define COMM_MOD_MAIN_PRIO  5   /* a module's main task (espm_load_config_t.priority) */
#define COMM_WORK_PRIO      5   /* mod_load, ota_task */

/* ESPM's watchdog (espm_wd) and espm_reap. COPIED from ESPM, not read: ESPM
 * exports neither priority, so if it moves one, the check below that uses
 * this value goes on comparing against 8 and notices nothing. Check it, on
 * every move of the ESPM submodule, against the two places ESPM sets it,
 * both in components/espm/src/espm_registry.c: the 8 passed to
 * espm_watchdog_start() in espm_registry_init(), and ESPM_REAP_PRIO. The help
 * of ESPM_MODULE_TASK_PRIO_MAX (components/espm/Kconfig, range 1 7) keeps the
 * module ceiling below this same value. */
#define COMM_ESPM_TASK_PRIO 8

#ifndef CONFIG_ESPM_MODULE_TASK_PRIO_MAX
#error "CONFIG_ESPM_MODULE_TASK_PRIO_MAX is not set: nothing keeps module tasks below the command channel"
#endif

_Static_assert(COMM_WORKER_PRIO > CONFIG_ESPM_MODULE_TASK_PRIO_MAX,
               "CONFIG_ESPM_MODULE_TASK_PRIO_MAX reaches espm_cmdw (COMM_WORKER_PRIO): "
               "a module task could starve the command channel");
_Static_assert(COMM_WORKER_PRIO > COMM_MOD_MAIN_PRIO && COMM_WORKER_PRIO > COMM_WORK_PRIO,
               "espm_cmdw must run above a module's main task, mod_load and ota_task");
_Static_assert(COMM_DISPATCH_PRIO > COMM_WORKER_PRIO,
               "c3po_task must run above espm_cmdw, which it recycles");
_Static_assert(COMM_DISPATCH_PRIO < COMM_ESPM_TASK_PRIO,
               "c3po_task must run below ESPM's watchdog and espm_reap");
_Static_assert(COMM_DISPATCH_PRIO < ESP_TASK_TCPIP_PRIO,
               "c3po_task must run below lwIP's tcpip task, which carries its link");
