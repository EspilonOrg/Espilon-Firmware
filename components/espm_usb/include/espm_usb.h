/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * espm_usb.h - firmware USB-device glue for ESPM.
 *
 *
 * The module never sees TinyUSB. It talks only to the 16 usb_* syscalls in
 * espm_sys_t (espm_module.h). This header exposes just the two seams the rest
 * of the firmware links against:
 *
 *   - espm_usb_wire()               fills the 16 USB slots of a syscall table.
 *                                   Called from __wrap_espm_syscall_init (which
 *                                   this component also provides), never by
 *                                   application code directly.
 *   - espm_usb_detach_on_teardown() strong override of the ESPM weak hook; the
 *                                   registry calls it EAGER on every teardown
 *                                   path (unload / kill), before iram_zero and
 *                                   before _defer_if_borrowed. `name` is the
 *                                   module being torn down: the detach only
 *                                   fires when that module is the USB owner.
 */
#ifndef ESPM_USB_H
#define ESPM_USB_H

#include "espm_module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Populate sys->usb_* (16 slots). Idempotent, no allocation, no USB init. */
void espm_usb_wire(espm_sys_t *sys);

/* Strong override of the ESPM weak hook. Non-blocking, safe from the panic
 * trampoline: when `name` is the module that owns USB, tud_disconnect(), mark
 * unmounted, reset identity to firmware defaults and invalidate owner. When
 * `name` is any other module (or there is no owner), does nothing. */
void espm_usb_detach_on_teardown(const char *name);

/* Strong override of the ESPM weak hook. BLOCKING, complete teardown of the
 * TinyUSB stack (task + driver + PHY, ~40 KB). Runs ONLY from the registry's
 * _cleanup_resources (dispatcher unload path); NEVER from the panic/watchdog
 * trampoline - stopping the TinyUSB task there would reboot the chip. Pure
 * teardown: does not touch the registry (the caller clears ESPM_RES_USB). */
void espm_usb_force_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* ESPM_USB_H */
