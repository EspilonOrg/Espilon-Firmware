/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * espm_usb.c - firmware USB-device glue for ESPM (neutral device plumbing).
 *
 *
 * What this file wires:
 *   - the 5 Lifecycle syscalls (config / start / stop / mounted / poll_event),
 *   - the eager, non-blocking teardown detach (strong override of the ESPM
 *     weak hook, run before iram_zero on every unload/kill path),
 *   - the single-owner lock (atomic on the ownership flag only),
 *   - the TinyUSB transport, fully encapsulated - the module never sees it.
 *
 * What is still a stub (returns USB_ERR_NOT_READY): CDC / NET, HID output
 * reports, class malformation and the vendor bulk endpoints. Their slots are
 * wired to honest stubs so a module calling them gets -6, never a jump
 * through a NULL pointer.
 *
 * The syscall table is filled by the ESPM submodule's espm_syscall_init(),
 * which leaves the USB slots NULL and offers no wiring seam. We do NOT edit the
 * submodule. Instead the final link is built with -Wl,--wrap=espm_syscall_init
 * (see components/usb/CMakeLists.txt) and __wrap_espm_syscall_init() below fills
 * the USB slots right after the real init returns.
 */

#include <string.h>
#include <stdbool.h>
#include <stdlib.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "espm_module.h"
#include "espm_types.h"
#include "espm_registry.h"   /* espm_registry_should_exit() */
#include "espm_usb.h"
#include "espm_usb_bounds.h" /* wire length never above the bytes held */

/* espm_syscall_init() lives in the ESPM submodule; --wrap gives us __real_. */
extern espm_err_t __real_espm_syscall_init(espm_sys_t *sys);

/* Captured from the syscall table at wire time so poll_event can feed the
 * per-module watchdog without reaching into ESPM's private TLS layout. It
 * decodes the calling task's watchdog handle itself, so it is correct as long
 * as it runs in the module task - which is exactly where poll_event runs. */
static void (*s_watchdog_feed)(void);

/* ─────────────────────────────────────────────────────────────────────────
 * S3-only path: real TinyUSB device.
 * ───────────────────────────────────────────────────────────────────────── */
#if CONFIG_IDF_TARGET_ESP32S3

#include "tinyusb.h"
#include "tusb.h"
#include "class/vendor/vendor_device.h"
#include "class/msc/msc_device.h"
#include "class/hid/hid_device.h"
#include "driver/usb_serial_jtag.h"

/* ── Ownership: single module holds USB at a time ──────────────────────────
 * The critical section protects ONLY the test-and-set of the owner flag. All
 * of the configuration work (descriptor fill, TinyUSB install) runs OUTSIDE
 * it - wrapping malloc/driver install in a spinlock would deadlock or crash
 * (contract garantie #1). */
static portMUX_TYPE   s_owner_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int   s_owner_taken;    /* test-and-set under s_owner_lock */

/* Name of the module that currently owns USB, copied (never a pointer into
 * module memory) at usb_dev_config time from the registry entry the calling
 * task works for (resolve_caller_module). The teardown hook detaches ONLY when
 * the torn-down module matches this. Same bound as a registry module name. */
#define USB_OWNER_NAME_MAX  ESPM_NAME_MAX
static char           s_owner_name[USB_OWNER_NAME_MAX];

/* Device state. Single owner => no per-field locking needed beyond the flag. */
static volatile int   s_configured;     /* usb_dev_config() done            */
static volatile int   s_started;        /* usb_dev_start() done             */
static volatile int   s_tud_installed;  /* tinyusb_driver_install() done once */
static volatile bool  s_mounted;        /* set from tud_mount/umount cb     */
static bool           s_reported_mounted;/* last mount state poll returned   */
static volatile uint8_t s_pending_evt;  /* suspend/resume set from cb       */
static uint32_t       s_classes;        /* class bitmask from usb_dev_config */

/* USB host presence monitoring (liveness state, read by module via syscall) */
static volatile uint32_t s_mount_tick = 0;        /* xTaskGetTickCount at last mount */
static volatile uint32_t s_unmount_tick = 0;      /* xTaskGetTickCount at host departure */
static volatile uint8_t  s_transitions = 0;       /* count of mount/unmount events */
static volatile bool     s_suspended_after_mount = false;  /* suspend after mount = host gone */

/* USB HID keyboard state (module provides report descriptor, firmware owns the buffer) */
#define HID_REPORT_DESC_MAX  256
static uint8_t           s_hid_report_desc[HID_REPORT_DESC_MAX];  /* module's report desc, firmware-owned */
static size_t            s_hid_report_desc_len = 0;               /* length of report desc copied */

/* ── Descriptors ───────────────────────────────────────────────────────────
 * Static, so usb_dev_config() never allocates. Identity fields are patched in
 * from the module's espm_usb_desc_t. Strings are COPIED into firmware-owned
 * fixed buffers (never TinyUSB reads a module pointer): TinyUSB snapshots the
 * string POINTERS and dereferences them lazily during GET_DESCRIPTOR at
 * enumeration time, so a module pointer would dangle once the module unloads
 * and a re-enumeration would read freed memory. These buffers outlive any
 * module and are reset to defaults in release_owner(). */
#define USB_DEFAULT_VID  0x303A   /* Espressif VID, restored on release */
#define USB_DEFAULT_PID  0x4000
#define USB_STR_MAX  40   /* bounded copy: manufacturer / product / serial */
static char s_str_manufacturer[USB_STR_MAX] = "Espilon";
static char s_str_product[USB_STR_MAX]      = "Espilon USB Device";
static char s_str_serial[USB_STR_MAX]       = "000000";

static tusb_desc_device_t s_dev_desc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,   /* class defined per-interface */
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = USB_DEFAULT_VID, /* Espressif VID; overridden by desc */
    .idProduct          = USB_DEFAULT_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

/* Index 0 is the supported-language descriptor (English, 0x0409). Indices 1..3
 * point at the firmware-owned buffers above and NEVER at module memory, so the
 * pointers TinyUSB caches stay valid across a module unload. */
static const char *s_str_desc[4] = {
    (const char[]){ 0x09, 0x04 },
    s_str_manufacturer,
    s_str_product,
    s_str_serial,
};

/* Configuration descriptor: const arrays selected at usb_dev_config time based on s_classes.
 * Using TinyUSB macros eliminates manual byte-packing and alignment issues. */

/* Configuration with zero interfaces (no classes declared). */
static const uint8_t s_cfg_desc_empty[] = {
    TUD_CONFIG_DESCRIPTOR(1, 0, 0, TUD_CONFIG_DESC_LEN, 0x00, 100),
};

/* Configuration with MSC interface (interface count=1, MSC descriptor appended).
 * Built with TinyUSB macros: no manual byte-packing, zero alignment issues. */
static const uint8_t s_cfg_desc_msc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN, 0x00, 100),
    TUD_MSC_DESCRIPTOR(0, 0, 0x01, 0x81, 64),
};

/* Configuration with HID interface (keyboard boot class, interface count=1).
 * Built with TinyUSB macros. Report descriptor length patched at usb_dev_start time.
 * Mutable: wReportDescriptorLength (offset 16-17) gets patched to match s_hid_report_desc_len. */
static uint8_t s_cfg_desc_hid[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN, 0x00, 100),
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_KEYBOARD, 64, 0x81, 8, 10),
};

/* Configuration descriptor pointer: selected at usb_dev_config time, used at start time. */
static const uint8_t *s_cfg_desc = NULL;
static size_t s_cfg_desc_len = 0;

/* Descriptor pointers handed to tinyusb_driver_install. esp_tinyusb keeps
 * these pointers and serves GET_DESCRIPTOR from them until uninstall, so a
 * start that wants another source reinstalls the driver (usb_dev_start_impl). */
static const tusb_desc_device_t *s_inst_dev_desc;
static const uint8_t            *s_inst_cfg_desc;

/* Select configuration descriptor at config time based on s_classes. */
static void select_config_descriptor(uint32_t classes)
{
    if (classes & USB_CLASS_MSC) {
        s_cfg_desc = s_cfg_desc_msc;
        s_cfg_desc_len = sizeof(s_cfg_desc_msc);
    } else if (classes & USB_CLASS_HID) {
        s_cfg_desc = s_cfg_desc_hid;
        s_cfg_desc_len = sizeof(s_cfg_desc_hid);
    } else {
        s_cfg_desc = s_cfg_desc_empty;
        s_cfg_desc_len = sizeof(s_cfg_desc_empty);
    }
}

/* ── Ownership helpers ─────────────────────────────────────────────────── */
static int try_acquire_owner(void)
{
    int already;
    portENTER_CRITICAL(&s_owner_lock);
    already = s_owner_taken;
    if (!already) {
        s_owner_taken = 1;
    }
    portEXIT_CRITICAL(&s_owner_lock);
    return already;   /* 0 = acquired, 1 = already owned */
}

/* Bounded copy into a firmware-owned buffer; never allocates, always NUL
 * terminates. Safe from any context. */
static void copy_str_bounded(char *dst, const char *src, size_t dstsz)
{
    strncpy(dst, src, dstsz - 1);
    dst[dstsz - 1] = '\0';
}

/* Name of the module the calling task works for: the module's own task, or
 * the command worker while it runs one of the module's handlers (the entry's
 * borrower). A task the registry does not list, such as a module's child
 * task, falls back to its task name. Blocking (registry mutex, one heap copy
 * of the table): lifecycle calls only, never the panic path. */
static void resolve_caller_module(char *out, size_t outsz)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    out[0] = '\0';
    espm_registry_entry_t *tab = malloc(sizeof(*tab) * ESPM_REGISTRY_MAX);
    if (tab) {
        int n = espm_registry_list(tab, ESPM_REGISTRY_MAX);
        for (int i = 0; i < n; i++) {
            if (tab[i].task == self || tab[i].borrower == self) {
                copy_str_bounded(out, tab[i].name, outsz);
                break;
            }
        }
        free(tab);
    }
    if (out[0] == '\0') {
        const char *t = pcTaskGetName(NULL);
        if (t) {
            copy_str_bounded(out, t, outsz);
        }
    }
}

/* Release ownership AND reset the device identity to firmware defaults, so the
 * next enumeration (whether the next module or a bare re-plug) advertises the
 * firmware defaults and never dereferences a stale module-supplied identity.
 * Also called from the panic-trampoline detach, which must not take a spinlock
 * or allocate: every write below is a plain store or a fixed-size copy into a
 * static buffer. A single word write is atomic on both Xtensa and RISC-V. */
static inline void release_owner(void)
{
    s_dev_desc.idVendor  = USB_DEFAULT_VID;
    s_dev_desc.idProduct = USB_DEFAULT_PID;
    copy_str_bounded(s_str_manufacturer, "Espilon",            USB_STR_MAX);
    copy_str_bounded(s_str_product,      "Espilon USB Device", USB_STR_MAX);
    copy_str_bounded(s_str_serial,       "000000",             USB_STR_MAX);
    /* The HID report descriptor belongs to the owner: the next module adds
     * its own, and HID reads as not ready until it does. */
    s_hid_report_desc_len = 0;
    memset(s_hid_report_desc, 0, sizeof(s_hid_report_desc));
    s_owner_name[0] = '\0';
    s_owner_taken = 0;
}

/* ── USB raw mode (API 6, S3 only) ────────────────────────────────────────
 * DECLARE/APPLY model: a module pre-declares DATA (descriptors, control
 * responses, default fallback). The firmware matches and applies that data
 * inside the TinyUSB task WITHOUT ever calling module code from that task.
 * The module observes via usb_raw_poll_setup() from its own cooperative task.
 *
 * This is the isolation boundary: no module code runs inside TinyUSB. Zero
 * callbacks, zero function pointers from module memory. All payload is
 * firmware-owned buffers that survive the module's unload.
 *
 * ─── Architecture & Wiring ───
 * Raw mode is ENABLED BEFORE usb_dev_start(). Each start selects the
 * descriptor source: s_raw_dev_desc and s_raw_cfg_desc if raw mode is on and
 * both are set, otherwise the firmware descriptors. esp_tinyusb keeps the
 * pointers it was installed with, so a start whose source differs from the
 * installed one reinstalls the driver. The bytes behind a pointer are served
 * live: usb_raw_set_descriptors() on a device serving them takes it off the
 * bus, copies, and puts it back, so the host enumerates the new descriptors.
 *
 * ─── Known Limits ───
 * 1. STRING DESCRIPTORS are NOT served raw: esp_tinyusb rebuilds strings from
 *    the char pointers it was installed with (ASCII->UTF16, 31 chars at most),
 *    so usb_raw_set_descriptors() refuses string descriptors with
 *    USB_ERR_NOT_READY instead of storing bytes nothing would serve.
 * 2. CONTROL TRANSFERS: only VENDOR-type requests are served from the
 *    usb_raw_declare_control / usb_raw_declare_default declarations, by
 *    tud_vendor_control_xfer_cb (TinyUSB hands it every vendor request, see
 *    there). Standard requests stay with TinyUSB, which answers GET_DESCRIPTOR
 *    from the descriptors above; class requests go to the class drivers.
 *    Each vendor SETUP is also reported to usb_raw_poll_setup() (raw mode
 *    only, never blocking; dropped and counted when its queue is full).
 * 3. MODE TOGGLE: raw mode is set BEFORE usb_dev_start(). On a started
 *    device usb_raw_mode() returns USB_ERR_ALREADY and leaves the mode as it
 *    was; a mode set while stopped applies at the next start. */

/* Raw mode enable flag: when true, use raw descriptors and control routing.
 * Swappable with class mode, atomic on the flag only. */
static volatile int s_raw_mode_enabled;

/* Raw descriptor buffers (FIRMWARE-OWNED, never module pointers) ─────────
 * These survive module unload. Sized to hold realistic USB descriptors. */
#define RAW_DESC_DEVICE_MAX  18   /* sizeof(tusb_desc_device_t) */
#define RAW_DESC_CONFIG_MAX  256  /* realistic max config size */

static uint8_t  s_raw_dev_desc[RAW_DESC_DEVICE_MAX];
static size_t   s_raw_dev_desc_len;

static uint8_t  s_raw_cfg_desc[RAW_DESC_CONFIG_MAX];
static size_t   s_raw_cfg_desc_len;

/* Raw control declarations ────────────────────────────────────────────────
 * Table of (SETUP match, response) pairs, one entry per match tuple:
 * declaring a tuple already held replaces its entry in place (the last
 * declaration wins), so an observe -> re-declare loop never grows the
 * table. Firmware applies from the TinyUSB task by table lookup.
 * ~256 entries is realistic for conformance testing scenarios. */
#define RAW_CONTROL_TABLE_MAX  256
#define RAW_CTRL_OUT_MAX       256  /* longest vendor OUT data stage taken */

typedef struct {
    espm_usb_setup_match_t      match;
    espm_usb_control_response_t resp;
    uint8_t                     resp_buf[256]; /* response data copied here */
} raw_control_entry_t;

static raw_control_entry_t  s_raw_control_table[RAW_CONTROL_TABLE_MAX];
/* Entries [0, count) are reachable. An append writes its entry, then stores
 * count with release; the TinyUSB task loads count with acquire, so an entry
 * it can reach is a written one. Stored only under s_raw_ctrl_mux: by a
 * declaring module task, and by the teardown, which alone lowers it (to 0,
 * raw_clear_state). */
static uint16_t             s_raw_control_count;

/* The declarations (module tasks) write a reply, entry or default,
 * under this lock, and tud_vendor_control_xfer_cb (TinyUSB task) looks the
 * reply up and copies it under it. A SETUP thus copies a reply whole, from
 * before or from after a re-declaration, never from both, and two
 * declarations never append into the same slot. Task context on both sides;
 * each holds it for one lookup of 256 entries at most and one copy of 256
 * bytes at most, and calls nothing that blocks or yields. The teardown
 * takes it too, to zero the count and reset the default (raw_clear_state). */
static portMUX_TYPE         s_raw_ctrl_mux = portMUX_INITIALIZER_UNLOCKED;

/* Default control response (fallback for unmatched SETUP) ────────────────
 * Action and data copied at declaration time. */
static struct {
    int     action;
    uint8_t resp_buf[256];
    size_t  resp_len;
} s_raw_control_default = {
    .action = USB_RAW_STALL,   /* firmware default */
    .resp_len = 0,
};

/* SETUP packet queue ───────────────────────────────────────────────────────
 * Module task polls this to observe and re-declare in a loop. FreeRTOS queue
 * with item size = sizeof(espm_usb_setup_t), depth = 32. Written only by
 * tud_vendor_control_xfer_cb at SETUP, for vendor requests in raw mode, with
 * 0 ticks so the TinyUSB task never waits on it: a packet that finds it
 * full is dropped and counted in s_setup_dropped (atomic add), which
 * raw_clear_state takes and zeroes in one atomic exchange at teardown. */
static void *s_setup_queue;
static volatile uint32_t s_setup_dropped; /* vendor SETUPs that found it full */
#define SETUP_QUEUE_DEPTH  32

/* Bulk endpoint I/O ──────────────────────────────────────────
 * TX: not wired to the host. usb_raw_endpoint_write() checks the device
 * state and returns USB_ERR_NOT_READY (usb_raw_endpoint_write_impl).
 *
 * RX buffers: per-endpoint, populated by tud_vendor_rx_cb(). Module polls
 * via usb_raw_endpoint_read() with timeout. Lost packets if module doesn't
 * poll fast enough (finite buffer, not lossless queue).
 *
 * Per-endpoint RX state: buffer, occupancy, and a flag to track mount.
 * Endpoint numbers are 0x01..0x0F (OUT) and 0x81..0x8F (IN). We track
 * a simple table of RX buffers indexed by endpoint number & 0x0F. */
#define RAW_ENDPOINT_TX_MAX  512
#define RAW_ENDPOINT_RX_MAX  256
#define RAW_ENDPOINT_COUNT   16  /* endpoints 0x0..0x0F (& 0x0F) */

typedef struct {
    uint8_t     buffer[RAW_ENDPOINT_RX_MAX];
    uint16_t    occupancy;  /* bytes in buffer */
    uint32_t    last_rx_tick;  /* FreeRTOS tick of last RX data */
} raw_endpoint_rx_t;

static uint16_t         s_raw_endpoint_tx_occupancy;

static raw_endpoint_rx_t s_raw_endpoint_rx[RAW_ENDPOINT_COUNT];

/* Spinlock protecting all s_raw_endpoint_rx access (RX buffer, occupancy).
 * Guards against concurrent access from tud_vendor_rx_cb (USB task) and
 * usb_raw_endpoint_read_impl (module task) + raw_clear_state (teardown task). */
static portMUX_TYPE s_raw_ep_mux = portMUX_INITIALIZER_UNLOCKED;

/* Forward declaration of raw_clear_state, called from espm_usb_detach_on_teardown */
static void raw_clear_state(void);

/* ── MSC sparse block backing (S3 only) ──────────────────────
 * Module declares MSC geometry via usb_msc_add(block_count, block_size),
 * then populates a sparse index of crafted blocks via usb_msc_set_block().
 * Firmware serves reads from the sparse index or zero-fills. No writes.
 *
 * Sparse index: 256-block limit (256 * 4096 = ~1 MB), firmware-owned
 * buffers. LRU cache with fixed size (64 blocks ~262 KB, decoupled from device size).
 * Eviction on full cache. All blocks cleared on module detach (eager teardown). */
#define MSC_BLOCK_SIZE_MAX  4096
#define MSC_CACHE_BLOCKS    64   /* fixed-size LRU cache (~262 KB PSRAM) */

typedef struct {
    uint32_t lba;                         /* logical block address */
    uint8_t  data[MSC_BLOCK_SIZE_MAX];   /* block content (firmware-owned) */
    uint16_t len;                        /* bytes in data (may be < block_size) */
    uint32_t last_used;                  /* LRU timestamp: incremented on each set/hit */
} msc_block_entry_t;

static volatile int      s_msc_configured;        /* geometry set */
static uint32_t          s_msc_block_count;       /* total blocks device reports (device size, independent of cache) */
static uint16_t          s_msc_block_size;        /* size of each block */
static uint32_t          s_msc_lru_clock = 0;     /* global LRU counter, incremented on each set_block/cache-hit */
/* LRU block cache: fixed-size allocation in PSRAM (MSC_CACHE_BLOCKS entries ~262 KB).
 * Device can be arbitrarily large (block_count >> MSC_CACHE_BLOCKS).
 * On cache miss, demand-fetch or zero-fill. On full cache, evict LRU entry.
 * Freed in blocking contexts only (never in panic/detach for panic-safety). */
static msc_block_entry_t *s_msc_blocks = NULL;   /* dynamically allocated, size = MSC_CACHE_BLOCKS entries */
static uint32_t          s_msc_blocks_capacity = 0;  /* always == MSC_CACHE_BLOCKS when allocated */
static msc_block_entry_t *s_msc_blocks_pending_free = NULL;  /* stashed for deferred free (panic-safe detach) */
static uint16_t          s_msc_block_count_idx;   /* number of entries currently in cache (0..MSC_CACHE_BLOCKS) */

/* Spinlock protecting MSC sparse block index (s_msc_blocks + s_msc_block_count_idx).
 * Guards against concurrent access from usb_msc_set_block_impl (module task) and
 * tud_msc_read10_cb (USB task) on dual-core S3. Same pattern as s_raw_ep_mux. */
static portMUX_TYPE s_msc_blocks_mux = portMUX_INITIALIZER_UNLOCKED;

/* ── Demand-fetch streaming ────────────────────────────────────
 * Request queue: read10 enqueues LBA requests on cache-miss, module polls.
 * Two semaphores prevent race/deadlock on dual-core:
 *   s_msc_request_sem: read10 gives (wake module), module takes (poll requests)
 *   s_msc_ready_sem: read10 takes (wait for block), set_block gives (block filled)
 * Consumer flag: set when module calls usb_msc_wait_block_ready; gates demand-fetch
 *   If unset: cache-miss -> zero-fill immediately (backward-compat sparse mode)
 *   If set: cache-miss -> enqueue + wait on s_msc_ready_sem (streaming mode)
 * Both semaphores are created at the first MSC start and live until
 * espm_usb_force_shutdown, which runs once the TinyUSB task and the module's
 * tasks are gone. A stop or a detach gives them to wake a waiter and never
 * deletes them, so no waiter can hold a freed handle. The request queue and
 * the cache are read and written under s_msc_blocks_mux; the semaphores are
 * given outside it. */
#define MSC_REQUEST_QUEUE_MAX  16  /* max pending read10 requests */

typedef struct {
    uint32_t lba;      /* starting LBA of the read request */
    uint16_t count;    /* number of sectors requested */
} msc_read_request_t;

static msc_read_request_t s_msc_request_queue[MSC_REQUEST_QUEUE_MAX];
static uint16_t s_msc_request_queue_len = 0;  /* number of items in queue */
static SemaphoreHandle_t s_msc_request_sem = NULL;   /* read10 gives, module takes */
static SemaphoreHandle_t s_msc_ready_sem = NULL;     /* read10 takes, set_block gives */
static volatile uint8_t s_msc_demand_consumer = 0;   /* armed by wait_block_ready, gates demand-fetch */
static volatile uint8_t s_msc_stopping = 0;          /* flag to abort read10 on stop path */

/* ── Lifecycle ─────────────────────────────────────────────────────────── */
static int usb_dev_config_impl(const espm_usb_desc_t *desc, uint32_t classes)
{
    /* Atomic test-and-set on the owner flag only (contract garantie #1). */
    if (try_acquire_owner()) {
        return USB_ERR_ALREADY;
    }

    /* Record the owning module by name, the identity the registry passes to
     * the teardown hook. The caller is the module's own task or the command
     * worker running one of its handlers; resolve_caller_module covers both.
     * Copied into a firmware buffer - never a pointer into module memory. */
    resolve_caller_module(s_owner_name, USB_OWNER_NAME_MAX);

    /* Everything below runs OUTSIDE the critical section. No allocation: the
     * descriptors are static. Identity fields are patched and module strings
     * are COPIED into firmware-owned buffers (never referenced by pointer), so
     * TinyUSB never dereferences module memory during a later enumeration. */
    s_classes = classes;

    /* Select configuration descriptor based on declared classes.
     * Pointers to const arrays (TinyUSB macro-built), no runtime assembly. */
    select_config_descriptor(classes);

    if (desc) {
        if (desc->vendor_id)    s_dev_desc.idVendor  = desc->vendor_id;
        if (desc->product_id)   s_dev_desc.idProduct = desc->product_id;
        if (desc->manufacturer) copy_str_bounded(s_str_manufacturer, desc->manufacturer, USB_STR_MAX);
        if (desc->product)      copy_str_bounded(s_str_product,      desc->product,      USB_STR_MAX);
        if (desc->serial)       copy_str_bounded(s_str_serial,       desc->serial,       USB_STR_MAX);
    }
    s_configured = 1;

    /* Mark the owning module's registry entry as holding the USB resource. This
     * is the seam the clean unload path reads: _cleanup_resources sees
     * ESPM_RES_USB and runs the blocking espm_usb_force_shutdown() below when
     * this module is torn down, reclaiming the ~40 KB TinyUSB holds instead of
     * leaking it across reload cycles. Mirrors wrap_ble_controller_init(), which
     * sets ESPM_RES_BLE the same way. Resolved via the current task: the command
     * worker has re-pointed the module's borrower at itself (set_borrower), so
     * find_owner_of_task attributes the flag to the module, not to the worker.
     * The registry clears the flag itself after force_shutdown, so we never
     * clear it here - clearing it on the panic detach path would defeat the
     * deferred cleanup (see espm_usb_detach_on_teardown). */
    espm_registry_resource_set(xTaskGetCurrentTaskHandle(), ESPM_RES_USB);
    return USB_OK;
}

static int usb_dev_start_impl(void)
{
    if (!s_configured) {
        return USB_ERR_NOT_CONFIGURED;
    }

    /* Robustness: if MSC class is declared, verify it has valid backing.
     * Prevents enumerating a broken device (host cannot mount) if MSC add failed. */
    if ((s_classes & USB_CLASS_MSC) && !s_msc_configured) {
        return USB_ERR_NOT_READY;  /* MSC declared but not initialized */
    }

    /* Robustness: if HID class is declared, verify report descriptor is added. */
    if ((s_classes & USB_CLASS_HID) && s_hid_report_desc_len == 0) {
        return USB_ERR_NOT_READY;  /* HID declared but no report descriptor */
    }

    /* MSC demand-fetch semaphores, created at the first MSC start and kept
     * until espm_usb_force_shutdown. Drained here, before the device goes on
     * the bus, so a token left by the previous session wakes nobody. */
    if (s_classes & USB_CLASS_MSC) {
        if (s_msc_request_sem == NULL) {
            s_msc_request_sem = xSemaphoreCreateBinary();
            if (s_msc_request_sem == NULL) {
                return USB_ERR_NOMEM;
            }
        }
        if (s_msc_ready_sem == NULL) {
            s_msc_ready_sem = xSemaphoreCreateBinary();
            if (s_msc_ready_sem == NULL) {
                return USB_ERR_NOMEM;
            }
        }
        while (xSemaphoreTake(s_msc_request_sem, 0) == pdTRUE) { }
        while (xSemaphoreTake(s_msc_ready_sem, 0) == pdTRUE) { }
        s_msc_demand_consumer = 0;
        s_msc_stopping = 0;
    }

    /* Descriptor source for this start: the raw buffers if raw mode is on and
     * both are set, the firmware descriptors otherwise. Raw device and
     * configuration descriptors are served verbatim; strings always come from
     * the firmware buffers (see "Known Limits"). */
    const tusb_desc_device_t *dev_desc = &s_dev_desc;
    const uint8_t            *cfg_desc = s_cfg_desc;
    if (s_raw_mode_enabled && s_raw_dev_desc_len > 0 && s_raw_cfg_desc_len > 0) {
        dev_desc = (const tusb_desc_device_t *)s_raw_dev_desc;
        cfg_desc = s_raw_cfg_desc;
    }

    /* HID: wReportDescriptorLength in the HID descriptor (bLength 0x09,
     * bDescriptorType 0x21, length at +7..+8, little endian) is set to the
     * report descriptor this owner added. Patched on every start, while the
     * device is off the bus: esp_tinyusb serves these bytes live. */
    if (cfg_desc == (const uint8_t *)s_cfg_desc_hid) {
        int hpos = -1;
        for (int i = 0; i + 1 < (int)sizeof(s_cfg_desc_hid); i++) {
            if (s_cfg_desc_hid[i] == 0x09 && s_cfg_desc_hid[i+1] == 0x21) {
                hpos = i;
                break;
            }
        }
        if (hpos >= 0 && hpos + 8 < (int)sizeof(s_cfg_desc_hid)) {
            uint16_t len = (uint16_t)s_hid_report_desc_len;
            s_cfg_desc_hid[hpos + 7] = len & 0xFF;
            s_cfg_desc_hid[hpos + 8] = (len >> 8) & 0xFF;
        }
    }

    /* esp_tinyusb serves GET_DESCRIPTOR from the pointers it was installed
     * with until uninstall. A start that wants another source - another class
     * set, raw descriptors set or cleared since, a previous owner killed
     * without the blocking shutdown - uninstalls the driver first, then
     * installs it below with this start's pointers. Runs in the calling
     * module task, which may block. */
    if (s_tud_installed && (s_inst_dev_desc != dev_desc || s_inst_cfg_desc != cfg_desc)) {
        ESP_LOGI("espm_usb", "descriptor source changed: reinstalling TinyUSB");
        s_tud_installed = 0;
        tud_disconnect();
        if (tinyusb_driver_uninstall() != ESP_OK) {
            ESP_LOGE("espm_usb", "TinyUSB uninstall failed: start refused");
            s_tud_installed = 1;
            return USB_ERR_BUSY;
        }
        s_inst_dev_desc = NULL;
        s_inst_cfg_desc = NULL;
    }

    if (!s_tud_installed) {
        /* Claim the shared USB PHY (GPIO19/20) for USB-OTG: installing
         * TinyUSB routes the internal PHY to the USB-OTG controller. Every
         * shipped S3 config puts the console on USB-Serial-JTAG, and with it
         * no log, panic report or esptool auto-reset leaves the chip on that
         * port from here until reboot: espm_usb_force_shutdown deletes the
         * OTG PHY and does not give the port back. The warning below says so
         * before it happens. The console does not install the
         * USB-Serial-JTAG driver, so the uninstall normally finds nothing,
         * logs ESP_LOGE("uninstall without install called") and returns
         * ESP_OK; that tag is muted across the call. */
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
        ESP_LOGW("espm_usb", "USB-OTG takes the shared PHY: the USB-Serial-JTAG console "
                             "is gone until reboot");
#endif
        esp_log_level_set("usb_serial_jtag", ESP_LOG_NONE);
        usb_serial_jtag_driver_uninstall();
        esp_log_level_set("usb_serial_jtag", ESP_LOG_ERROR);

        tinyusb_config_t tcfg;
        memset(&tcfg, 0, sizeof(tcfg));
        tcfg.external_phy             = false;
        tcfg.device_descriptor        = dev_desc;
        tcfg.configuration_descriptor = cfg_desc;
        tcfg.string_descriptor        = s_str_desc;
        tcfg.string_descriptor_count  = 4;
        if (tinyusb_driver_install(&tcfg) != ESP_OK) {
            return USB_ERR_NOMEM;
        }
        s_inst_dev_desc = dev_desc;
        s_inst_cfg_desc = cfg_desc;
        s_tud_installed = 1;
    } else {
        /* Same source as installed: re-arm the bus without reinstalling. */
        tud_connect();
    }

    s_started = 1;
    return USB_OK;
}

static int usb_dev_stop_impl(void)
{
    if (!s_configured) {
        return USB_ERR_NOT_CONFIGURED;
    }
    if (s_tud_installed) {
        tud_disconnect();
    }
    s_started          = 0;
    s_mounted          = false;
    s_reported_mounted = false;
    s_pending_evt      = 0;
    s_configured       = 0;
    release_owner();

    /* MSC: stop serving. s_msc_stopping sends a read10 that waits on a block
     * to STALL. Under the lock the cache pointer is cleared and the counts
     * zeroed, so a set_block or a read10 that comes later finds no cache; the
     * cache and any stash a detach left are then freed here, a blocking
     * context. Both semaphores are given outside the lock, to wake a read10
     * and a usb_msc_wait_block_ready caller, and never deleted here: a waiter
     * may still hold the handle. */
    s_msc_stopping = 1;
    msc_block_entry_t *free_active = NULL;
    msc_block_entry_t *free_stash  = NULL;
    portENTER_CRITICAL(&s_msc_blocks_mux);
    s_msc_configured          = 0;
    free_active               = s_msc_blocks;
    free_stash                = s_msc_blocks_pending_free;
    s_msc_blocks              = NULL;
    s_msc_blocks_pending_free = NULL;
    s_msc_blocks_capacity     = 0;
    s_msc_block_count_idx     = 0;
    s_msc_request_queue_len   = 0;
    portEXIT_CRITICAL(&s_msc_blocks_mux);

    if (s_msc_ready_sem != NULL) {
        xSemaphoreGive(s_msc_ready_sem);
    }
    if (s_msc_request_sem != NULL) {
        xSemaphoreGive(s_msc_request_sem);
    }
    if (free_active) {
        heap_caps_free(free_active);
    }
    if (free_stash) {
        heap_caps_free(free_stash);
    }

    return USB_OK;
}

static int usb_dev_mounted_impl(void)
{
    return tud_mounted() ? 1 : 0;
}

static int usb_dev_poll_event_impl(espm_usb_evt_t *out, uint32_t timeout_ms)
{
    if (!out) {
        return USB_ERR_PARAM;
    }
    if (!s_started) {
        return USB_ERR_NOT_CONFIGURED;
    }
    memset(out, 0, sizeof(*out));

    TickType_t deadline = xTaskGetTickCount() +
                          espm_usb_ms_to_ticks(timeout_ms, configTICK_RATE_HZ);
    for (;;) {
        /* Feed the per-module watchdog every cycle. */
        if (s_watchdog_feed) {
            s_watchdog_feed();
        }
        /* Teardown pending? Return promptly (<50 ms). should_exit() reads the
         * registry's dying flag, set alongside the stop notify. */
        if (espm_registry_should_exit()) {
            return USB_ERR_TIMEOUT;
        }
        /* Mount transition. */
        bool m = tud_mounted();
        if (m != s_reported_mounted) {
            s_reported_mounted = m;
            out->type = m ? USB_EVT_MOUNTED : USB_EVT_UNMOUNTED;
            return USB_OK;
        }
        /* Suspend / resume, latched by the TinyUSB callbacks. */
        uint8_t pe = s_pending_evt;
        if (pe) {
            s_pending_evt = 0;
            out->type = pe;
            return USB_OK;
        }
        /* Timeout expired with nothing to report. */
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            out->type = USB_EVT_NONE;
            return USB_ERR_TIMEOUT;
        }
        /* Bounded wait on notification INDEX 0 - the same index the ESPM
         * registry uses for its stop signal (xTaskNotifyGive index 0). The
         * stop notify wakes us immediately; the 40 ms slice caps the wait in
         * the event only the dying flag was set without a notify, keeping the
         * stop response under 50 ms either way. */
        TickType_t remaining = deadline - now;
        TickType_t slice = pdMS_TO_TICKS(40);
        if (slice == 0) {
            slice = 1;
        }
        if (remaining < slice) {
            slice = remaining;
        }
        ulTaskNotifyTake(pdTRUE, slice);
        /* Loop: re-evaluate should_exit() and tud_mounted() after every wake. */
    }
}

static int usb_query_liveness_impl(espm_usb_liveness_t *out)
{
    if (!out) {
        return USB_ERR_PARAM;
    }
    if (!s_started) {
        return USB_ERR_NOT_CONFIGURED;
    }

    /* Snapshot current liveness state. USB task writes scalars, this reads atomically. */
    TickType_t now = xTaskGetTickCount();

    out->mounted = s_mounted && !s_suspended_after_mount ? 1 : 0;
    out->ticks_since_mount = now - s_mount_tick;
    out->ticks_since_unmount = now - s_unmount_tick;
    out->transitions = s_transitions;

    return USB_OK;
}

/* ── Eager teardown detach (strong override of ESPM's weak hook) ───────────
 * Runs at the very entry of espm_registry_unload() and
 * espm_registry_on_module_killed(), before _defer_if_borrowed and before the
 * module's IRAM is zeroed - including from the panic trampoline. MUST be
 * non-blocking: no mutex, no malloc, no waiting on a task. Spinlocks only,
 * taken one after the other: those raw_clear_state names, then
 * s_msc_blocks_mux below.
 *
 * ESPM may call it twice for one death: a kill whose takeover a protected call
 * turns away runs it, then the takeover runs it again when the task leaves the
 * call; a stop the same call defers, then the takeover. ESPM holds the module,
 * and so its name, in between. The second call must change nothing, and does:
 * the first released the owner, so the second returns at the check below, or
 * finds another owner's name there. Only two calls that are both past that
 * check before either released it (a stop and a kill at once, on two cores)
 * reach the end twice; the MSC stash below is written for that case. */
void espm_usb_detach_on_teardown(const char *name)
{
    /* Scope the detach to the module that actually owns USB. The registry fires
     * this hook on EVERY module teardown; a module that never touched USB (or a
     * teardown while another module owns the bus) must not tear down a device
     * it does not own. No owner, no name, or a name that is not the owner: do
     * nothing. Bounded compare over the owner-name buffer; module names are the
     * task name (<= 15 chars), so this is an exact match in practice. */
    if (!s_owner_taken || !name) {
        return;
    }
    if (strncmp(name, s_owner_name, USB_OWNER_NAME_MAX - 1) != 0) {
        return;
    }

    if (s_tud_installed) {
        /* Non-blocking: pulls D+ so the host sees the device leave promptly. */
        tud_disconnect();
    }
    /* No module-owned class callbacks are registered here (HID/MSC/CDC/NET
     * are stubs), so there is nothing to reroute yet; when those classes land
     * they register their reroute-to-error stubs here. Mark unmounted and
     * invalidate ownership (release_owner also resets identity to firmware
     * defaults) so the next module can take USB after a clean reload. */
    s_started          = 0;
    s_mounted          = false;
    s_reported_mounted = false;
    s_pending_evt      = 0;
    s_configured       = 0;
    release_owner();   /* plain stores / fixed copies, no spinlock from panic ctx */
    raw_clear_state(); /* reset raw descriptors and setup queue for isolation */

    /* MSC: invalidate all crafted blocks on module detach (isolation guarantee).
     * MUST be non-blocking (it runs from the panic/watchdog trampoline).
     * Stash the pointer for deferred free in blocking contexts (force_shutdown or add_impl).
     * Protect state reset with spinlock for consistency with set_block and read10_cb access.
     * Only a cache that is there is stashed, as usb_dev_stop_impl does: the second of two
     * detaches that both passed the owner check finds s_msc_blocks NULL, and storing
     * that over the first one's stash lost the cache until the next reboot. */
    s_msc_stopping = 1;
    portENTER_CRITICAL(&s_msc_blocks_mux);
    s_msc_configured = 0;
    s_msc_block_count_idx = 0;
    s_msc_blocks_capacity = 0;
    s_msc_request_queue_len = 0;
    if (s_msc_blocks) {
        s_msc_blocks_pending_free = s_msc_blocks;  /* stash for deferred free */
        s_msc_blocks = NULL;
    }
    portEXIT_CRITICAL(&s_msc_blocks_mux);
    /* Wake a read10 that waits on a block of this module: it sees
     * s_msc_stopping and STALLs now, not at the end of its 5 s budget. A give
     * never blocks; outside the lock. The stash is freed in a blocking
     * context: espm_usb_force_shutdown or the next usb_msc_add_impl. */
    if (s_msc_ready_sem != NULL) {
        xSemaphoreGive(s_msc_ready_sem);
    }
    if (s_msc_request_sem != NULL) {
        xSemaphoreGive(s_msc_request_sem);
    }
}

/* ── Blocking teardown (strong override of ESPM's weak hook) ───────────────
 * The parallel of espm_ble_force_shutdown(): the COMPLETE, BLOCKING teardown of
 * the TinyUSB stack. It stops the TinyUSB device task, tears the stack down,
 * frees the cached descriptors and deletes the USB PHY - reclaiming the ~40 KB
 * TinyUSB holds, so repeated USB module reload/crash cycles do not accumulate a
 * leak and the next module never inherits a half-dead driver.
 *
 * SAFETY (must stay exact - the registry comment guards on it): runs ONLY from
 * _cleanup_resources, i.e. the espm_registry_unload() / dispatcher path, which
 * is allowed to block. NEVER from the panic or watchdog trampoline: stopping the
 * TinyUSB task there means deleting a task from an exception context, which
 * reboots the dual-core esp32. The panic path uses the non-blocking
 * espm_usb_detach_on_teardown() above and leaves the driver installed: its
 * ~40 KB stay allocated, and the next usb_dev_start() reuses that driver, or
 * reinstalls it when it wants other descriptors.
 *
 * Pure teardown, no registry touch: _cleanup_resources clears ESPM_RES_USB
 * itself right after this returns. */
void espm_usb_force_shutdown(void)
{
    if (!s_tud_installed) {
        return;
    }
    /* Flip the installed flag BEFORE tearing down, not after: a lifecycle
     * syscall that slips past its own guard now sees the stack as down instead
     * of descending into a driver we are mid-uninstall. Belt-and-suspenders -
     * the registry only calls this once every task of the owning module has
     * already left, so no module code should be inside the stack here. */
    s_tud_installed = 0;
    tud_disconnect();
    /* Blocking: vTaskDelete(TinyUSB task) + tusb_teardown() + usb_del_phy(). */
    tinyusb_driver_uninstall();
    /* Back to a clean slate; release_owner() also restores the firmware-default
     * identity so the next enumeration never reads a stale module string. */
    s_started          = 0;
    s_mounted          = false;
    s_reported_mounted = false;
    s_pending_evt      = 0;
    s_configured       = 0;
    s_msc_configured   = 0;  /* reset MSC so next add doesn't return ALREADY */
    release_owner();
    s_inst_dev_desc = NULL;
    s_inst_cfg_desc = NULL;

    /* The TinyUSB task is deleted and the owning module's tasks have left:
     * nothing waits on these any more. */
    if (s_msc_request_sem != NULL) {
        vSemaphoreDelete(s_msc_request_sem);
        s_msc_request_sem = NULL;
    }
    if (s_msc_ready_sem != NULL) {
        vSemaphoreDelete(s_msc_ready_sem);
        s_msc_ready_sem = NULL;
    }

    /* MSC: deferred free (safe in blocking context).
     * ATOMIC capture-and-erase under lock (BLOCK: prevent double-free race). */
    msc_block_entry_t *to_free = NULL;
    portENTER_CRITICAL(&s_msc_blocks_mux);
    to_free = s_msc_blocks_pending_free;
    s_msc_blocks_pending_free = NULL;
    portEXIT_CRITICAL(&s_msc_blocks_mux);
    if (to_free) {
        heap_caps_free(to_free);  /* outside lock */
    }
}

/* ── TinyUSB device callbacks ─────────────────────────────────────────────
 * This is the poll/queue boundary the teardown contract depends on: these
 * callbacks run in the internal "TinyUSB" device task, and they touch ONLY
 * firmware-owned static flags - never module code. No module callback is ever
 * invoked from the TinyUSB task, so a faulting module leaves no borrow inside
 * that task and its death cannot wedge the USB stack. A module observes these
 * transitions only by polling usb_dev_poll_event() from its own (cooperative)
 * task. When class transports (HID/MSC/CDC/NET) land, their TinyUSB callbacks
 * MUST keep this boundary: latch into a firmware queue/flag here, hand the data
 * to the module through poll only - never call into module .text from here. */
void tud_mount_cb(void)
{
    s_mounted = true;
    s_mount_tick = xTaskGetTickCount();
    s_suspended_after_mount = false;
    s_transitions++;
}

void tud_umount_cb(void)
{
    s_mounted = false;
    s_unmount_tick = xTaskGetTickCount();
    s_suspended_after_mount = false;
    s_transitions++;
}

void tud_suspend_cb(bool remote_wakeup)
{
    (void)remote_wakeup;
    s_pending_evt = USB_EVT_SUSPEND;

    /* If suspended after mount, treat as host departure for liveness purposes.
     * Host may have crashed (no SOF), requiring module to detect via query. */
    if (s_mounted) {
        s_suspended_after_mount = true;
        s_unmount_tick = xTaskGetTickCount();
    }
}

void tud_resume_cb(void)
{
    s_pending_evt = USB_EVT_RESUME;

    /* Restore mounted state if resumed (host back online) */
    if (s_suspended_after_mount) {
        s_suspended_after_mount = false;
        s_mount_tick = xTaskGetTickCount();
        s_transitions++;
    }
}

/* ── Vendor class RX callback ────────────────────────────────
 * TinyUSB calls this when the host sends data to a vendor OUT endpoint.
 * We copy it into the firmware RX buffer for that endpoint and notify the
 * module task. Module polls via usb_raw_endpoint_read() from its own task.
 *
 * Compiled only when the vendor class driver is (CONFIG_TINYUSB_VENDOR_COUNT
 * above 0, which no shipped config sets); otherwise
 * usb_raw_endpoint_read() returns USB_ERR_NOT_READY.
 *
 * Simplified to handle endpoint 0x01 (OUT endpoint 1) only,
 * matching the single vendor interface assumption.
 *
 * Note: TinyUSB passes the data directly to this callback (not a polling API).
 * We copy into firmware RX buffer; if full, excess is dropped (lossy, per spec).
 *
 * CRITICAL SECTION: Protects s_raw_endpoint_rx access (buffer, occupancy) from
 * concurrent access by usb_raw_endpoint_read_impl (module task) and raw_clear_state. */
#if CFG_TUD_VENDOR
#if CFG_TUD_API_V0_19_COMPAT
void tud_vendor_rx_cb(uint8_t idx, const uint8_t *buffer, uint16_t bufsize)
#else
void tud_vendor_rx_cb(uint8_t idx, const uint8_t *buffer, uint32_t bufsize)
#endif
{
    (void)idx;
    if (!buffer) {
        return;   /* CFG_TUD_VENDOR_TXRX_BUFFERED: data stays in the class FIFO */
    }

    /* Endpoint index for our fixed OUT endpoint 1 */
    uint8_t ep_idx = 0x01 & 0x0F;
    raw_endpoint_rx_t *rx = &s_raw_endpoint_rx[ep_idx];

    TaskHandle_t owner_task = NULL;

    /* CRITICAL SECTION: protect RX buffer and occupancy update. */
    portENTER_CRITICAL(&s_raw_ep_mux);
    {
        /* Copy what fits into the RX buffer. Drop excess if full. */
        size_t space_left = RAW_ENDPOINT_RX_MAX - rx->occupancy;
        size_t to_copy = (bufsize < space_left) ? bufsize : space_left;

        if (to_copy > 0) {
            memcpy(rx->buffer + rx->occupancy, buffer, to_copy);
            rx->occupancy += to_copy;
            rx->last_rx_tick = xTaskGetTickCount();
        }
    }
    portEXIT_CRITICAL(&s_raw_ep_mux);

    /* Notify the module task OUTSIDE the critical section.
     * (Never call FreeRTOS APIs inside a spinlock.) */
    if (s_owner_name[0] != '\0') {
        owner_task = xTaskGetHandle(s_owner_name);
        if (owner_task) {
            xTaskNotifyGive(owner_task);
        }
    }
    /* Drop any remaining data if buffer is full (lossy FIFO, per spec). */
}
#endif /* CFG_TUD_VENDOR */

/* -- Vendor control serving ------------------------------------------------
 * TinyUSB 0.21 (src/device/usbd.c:1093) hands this function every request
 * whose type bits (bmRequestType 6..5) read VENDOR, whatever its recipient and
 * whatever CFG_TUD_VENDOR: first with CONTROL_STAGE_SETUP (1, not 0), then,
 * as the transfer's complete callback, with CONTROL_STAGE_DATA once a data
 * stage is through and CONTROL_STAGE_ACK once the status stage is. A request
 * of the reserved type 0b11 never gets here (usbd.c:1090 stalls it). With
 * CFG_TUD_VENDOR > 0 the vendor class driver also routes the requests aimed
 * at its interface here (usbd.c:278), standard ones included.
 *
 * At SETUP the tuple (bmRequestType, bRequest, wValue, wIndex) is looked up
 * in s_raw_control_table (exact match, one entry per tuple: the last
 * declaration replaced it in place), else s_raw_control_default applies:
 *  - RESPOND, IN: tud_control_xfer sends the bytes held for it, never more
 *    than the copy nor than wLength. None held is a zero-length data stage:
 *    a complete transfer of 0 bytes, not a timeout.
 *  - RESPOND, OUT: the data stage is taken into a firmware buffer that
 *    nothing reads, then acknowledged. Longer than RAW_CTRL_OUT_MAX: STALL,
 *    as TinyUSB would stop at the buffer while the host is still sending.
 *  - STALL, and any action the ABI does not define: false.
 *  - NAK: true with nothing armed, the endpoint NAKs until the host gives up.
 * The reply's bytes are copied at SETUP into s_in_reply, which only this task
 * touches, and the data stage reads that copy: the packets after the first
 * leave later, while the module runs, and a declaration made meanwhile must
 * not mix into them. The lookup and that copy hold s_raw_ctrl_mux,
 * as every declaration does, so a re-declaration lands wholly before or
 * wholly after the copy, never inside it. Then, in raw mode, the SETUP
 * is copied by value to the usb_raw_poll_setup() queue with 0 ticks, after
 * the reply copy and outside the lock, so a module woken by it that
 * re-declares at once changes the next transfer, never this one. One that
 * finds the queue full is dropped and counted (s_setup_dropped), and its
 * reply still goes out.
 * DATA and ACK only follow a transfer started here: acknowledged. Anything
 * not vendor is false at every stage, so a standard or class request is never
 * swallowed: TinyUSB answers it or STALLs. Every byte sent comes from a
 * firmware-owned copy made at declare time, never from module memory. Runs in
 * the TinyUSB task. */
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request)
{
    static uint8_t s_out_sink[RAW_CTRL_OUT_MAX];
    /* IN reply of the transfer in progress. usbd_control.c copies
     * each data-stage packet out of it from this same task, and only this
     * task writes it: no declaration reaches it mid-transfer. */
    static uint8_t s_in_reply[256];
    _Static_assert(sizeof(s_raw_control_table[0].resp_buf) <= sizeof(s_in_reply) &&
                   sizeof(s_raw_control_default.resp_buf) <= sizeof(s_in_reply),
                   "a declared reply is longer than the copy the data stage reads");

    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR) {
        return false;
    }
    if (stage != CONTROL_STAGE_SETUP) {
        return true;
    }

    /* Under s_raw_ctrl_mux, held by every declaration while it writes
     * a reply: the lookup and the copy below see each reply whole. Held for
     * one lookup and one copy of firmware memory; nothing in it blocks. */
    portENTER_CRITICAL(&s_raw_ctrl_mux);
    int            action = s_raw_control_default.action;
    const uint8_t *data   = s_raw_control_default.resp_buf;
    size_t         held   = s_raw_control_default.resp_len;

    /* Acquire pairs with the release of an append: every entry below
     * count is fully written. The lock orders it as well; the atomic stays
     * for the teardown, which zeroes the count without the lock. */
    uint16_t count = __atomic_load_n(&s_raw_control_count, __ATOMIC_ACQUIRE);
    for (uint16_t i = 0; i < count; i++) {
        const raw_control_entry_t *entry = &s_raw_control_table[i];
        if (entry->match.bmRequestType == request->bmRequestType &&
            entry->match.bRequest == request->bRequest &&
            entry->match.wValue == request->wValue &&
            entry->match.wIndex == request->wIndex) {
            action = entry->resp.action;
            data   = entry->resp_buf;
            held   = entry->resp.response_len;
            break;
        }
    }

    /* Defensive only: every length a reply stores is already within its
     * buffer, and the buffers within the copy (_Static_assert above). */
    if (held > sizeof(s_in_reply)) {
        held = sizeof(s_in_reply);
    }
    bool in_reply = action == USB_RAW_RESPOND &&
                    request->bmRequestType_bit.direction == TUSB_DIR_IN;
    if (in_reply && held) {
        memcpy(s_in_reply, data, held);
    }
    portEXIT_CRITICAL(&s_raw_ctrl_mux);

    /* Raw mode only: without it usb_raw_poll_setup refuses, no module can
     * read the queue. Never a wait here, and no module code runs. Queued
     * after the copy above: a module woken by this SETUP that re-declares at
     * once changes the next transfer, never this one. */
    if (s_raw_mode_enabled && s_setup_queue) {
        espm_usb_setup_t pkt = {
            .bmRequestType = request->bmRequestType,
            .bRequest      = request->bRequest,
            .wValue        = request->wValue,
            .wIndex        = request->wIndex,
            .wLength       = request->wLength,
        };
        if (xQueueSend(s_setup_queue, &pkt, 0) != pdTRUE) {
            /* Atomic: the teardown takes the count with an exchange. */
            __atomic_fetch_add(&s_setup_dropped, 1, __ATOMIC_RELAXED);
        }
    }

    switch (action) {
    case USB_RAW_RESPOND:
        if (in_reply) {
            return tud_control_xfer(rhport, request, s_in_reply,
                                    espm_usb_ctrl_send_len(held, sizeof(s_in_reply),
                                                           request->wLength));
        }
        if (request->wLength > sizeof(s_out_sink)) {
            return false;
        }
        return tud_control_xfer(rhport, request, s_out_sink, request->wLength);
    case USB_RAW_NAK:
        return true;
    default:   /* USB_RAW_STALL, and anything the ABI does not define */
        return false;
    }
}

/* ── Lifecycle syscall wrappers (S3) ──────────────────────────────────── */
static int w_usb_dev_config(const espm_usb_desc_t *desc, uint32_t classes)  { return usb_dev_config_impl(desc, classes); }
static int w_usb_dev_start(void);  /* defined after usb_dev_start_impl_with_raw */
static int w_usb_dev_stop(void)                                              { return usb_dev_stop_impl(); }
static int w_usb_dev_mounted(void)                                           { return usb_dev_mounted_impl(); }
static int w_usb_dev_poll_event(espm_usb_evt_t *out, uint32_t timeout_ms)    { return usb_dev_poll_event_impl(out, timeout_ms); }
static int w_usb_query_liveness(espm_usb_liveness_t *out)                    { return usb_query_liveness_impl(out); }

/* Raw mode wrappers (S3) ──────────────────────────────────────────────── */
static int w_usb_raw_set_descriptors(const uint8_t *dd, size_t ddl,
                                      const uint8_t *cd, size_t cdl,
                                      const uint8_t **sds, const size_t *sls,
                                      uint16_t sc);  /* defined after usb_raw_set_descriptors_impl */
static int w_usb_raw_declare_control(const espm_usb_setup_match_t *m,
                                      const espm_usb_control_response_t *r); /* defined after impl */
static int w_usb_raw_declare_default(const espm_usb_control_response_t *r); /* defined after impl */
static int w_usb_raw_endpoint_write(uint8_t ea, const void *d, size_t l);   /* defined after impl */
static int w_usb_raw_endpoint_read(uint8_t ea, void *b, size_t m, uint32_t t); /* defined after impl */
static int w_usb_raw_poll_setup(espm_usb_setup_t *o, uint32_t t);           /* defined after impl */
static int w_usb_raw_mode(int e);                                            /* defined after impl */
static int w_usb_raw_enum_reset(void);                                       /* defined after impl */
static int w_usb_class_declare_malformation(uint32_t cid,
                                             const espm_usb_malform_spec_t *s); /* defined after impl */

/* Raw mode helpers and implementations ────────────────────────────────────── */

static void raw_init_queues(void)
{
    if (!s_setup_queue) {
        s_setup_queue = xQueueCreate(SETUP_QUEUE_DEPTH, sizeof(espm_usb_setup_t));
    }
}

static void raw_clear_state(void)
{
    s_raw_mode_enabled = 0;
    s_raw_dev_desc_len = 0;
    s_raw_cfg_desc_len = 0;
    /* Under s_raw_ctrl_mux, like every declaration: a declare_control that
     * loaded the count before this cannot store count + 1 over the zero and
     * bring the dead module's entries back. */
    portENTER_CRITICAL(&s_raw_ctrl_mux);
    __atomic_store_n(&s_raw_control_count, 0, __ATOMIC_RELEASE);   /* pairs with the SETUP lookup's acquire */
    s_raw_control_default.action = USB_RAW_STALL;
    s_raw_control_default.resp_len = 0;
    portEXIT_CRITICAL(&s_raw_ctrl_mux);
    s_raw_endpoint_tx_occupancy = 0;

    /* CRITICAL SECTION: protect RX buffer and occupancy reset from concurrent
     * access by tud_vendor_rx_cb (USB task) and usb_raw_endpoint_read_impl. */
    portENTER_CRITICAL(&s_raw_ep_mux);
    memset(s_raw_endpoint_rx, 0, sizeof(s_raw_endpoint_rx));
    portEXIT_CRITICAL(&s_raw_ep_mux);

    /* ESP_DRAM_LOGW, not ESP_LOGW. This path runs from the panic
     * trampoline (see espm_usb_detach_on_teardown): it must never wait on a
     * task, so it takes no mutex. ESP_LOGW would take the IDF log mutex;
     * ESP_DRAM_LOGW prints through esp_rom_printf, which takes none. It does
     * take spinlocks, one after the other: s_raw_ctrl_mux and s_raw_ep_mux
     * above, the queue's own lock in xQueueReset below, then
     * s_msc_blocks_mux in the caller. Logged here, where the count is known, and not in
     * espm_usb_force_shutdown: that one never runs on the panic path, the
     * very path a raw module that stopped polling dies on. One atomic
     * exchange takes the count and zeroes it: a SETUP the TinyUSB task drops
     * meanwhile goes to the next line, it is not lost. */
    uint32_t dropped = __atomic_exchange_n(&s_setup_dropped, 0, __ATOMIC_RELAXED);
    if (dropped) {
        ESP_DRAM_LOGW(DRAM_STR("espm_usb"),
                      "%u vendor SETUP packets dropped: usb_raw_poll_setup queue full",
                      (unsigned)dropped);
    }
    if (s_setup_queue) {
        xQueueReset(s_setup_queue);
    }
}

/* DELETED: tud_descriptor_device_cb_raw, tud_descriptor_config_cb_raw,
 * tud_descriptor_string_cb_raw, tud_control_request_cb_raw, tud_init_cb_raw.
 * These were DEAD CODE: the names do NOT match TinyUSB's expected callbacks,
 * and the real symbols (without _raw suffix) are owned by esp_tinyusb.
 * Descriptor serving is wired at the config install site (see below).
 * Vendor control requests are served by tud_vendor_control_xfer_cb. */

/* Raw syscall implementations ─────────────────────────────────────────────── */

static int usb_raw_set_descriptors_impl(const uint8_t *device_desc, size_t device_desc_len,
                                        const uint8_t *config_desc, size_t config_desc_len,
                                        const uint8_t **string_descs, const size_t *string_lens,
                                        uint16_t string_count)
{
    (void)string_descs; (void)string_lens;

    /* esp_tinyusb serves strings only from the char pointers it was installed
     * with (see "Known Limits"): string descriptors are refused, not stored
     * where nothing would read them. Checked before anything changes. */
    if (string_count > 0) {
        ESP_LOGW("espm_usb", "raw string descriptors refused: not served by this firmware");
        return USB_ERR_NOT_READY;
    }

    /* TinyUSB sends wTotalLength bytes of the config descriptor
     * (and walks that many at SET_CONFIGURATION), whatever was copied. A
     * descriptor announcing more than the bytes held is refused, and before
     * any state changes, so a refused call leaves nothing half-set. */
    size_t cfg_copy = 0;
    if (config_desc && config_desc_len > 0) {
        cfg_copy = config_desc_len > RAW_DESC_CONFIG_MAX ? RAW_DESC_CONFIG_MAX
                                                         : config_desc_len;
        if (!espm_usb_cfg_servable(config_desc, cfg_copy)) {
            ESP_LOGW("espm_usb", "raw config descriptor refused: wTotalLength %u > %u bytes held",
                     (unsigned)espm_usb_cfg_announced_len(config_desc, cfg_copy),
                     (unsigned)cfg_copy);
            return USB_ERR_PARAM;
        }
    }
    size_t dev_copy = 0;
    if (device_desc && device_desc_len > 0) {
        dev_copy = device_desc_len > RAW_DESC_DEVICE_MAX ? RAW_DESC_DEVICE_MAX
                                                         : device_desc_len;
    }

    /* A call replaces the descriptors it gives and keeps the other one. A
     * started device that serves the raw buffers is taken off the bus for the
     * copy, so no GET_DESCRIPTOR reads a half-written descriptor, and put
     * back after it, so the host enumerates the new bytes. A device that
     * serves the firmware descriptors keeps them until its next start. */
    bool live = s_started && s_tud_installed &&
                s_inst_cfg_desc == (const uint8_t *)s_raw_cfg_desc;
    if (live) {
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    /* Each buffer is zeroed before the copy: a byte the module did not supply
     * reads as 0, never as a previous module's or a previous call's. */
    if (dev_copy) {
        memset(s_raw_dev_desc, 0, sizeof(s_raw_dev_desc));
        memcpy(s_raw_dev_desc, device_desc, dev_copy);
        s_raw_dev_desc_len = dev_copy;
    }
    if (cfg_copy) {
        memset(s_raw_cfg_desc, 0, sizeof(s_raw_cfg_desc));
        memcpy(s_raw_cfg_desc, config_desc, cfg_copy);
        s_raw_cfg_desc_len = cfg_copy;
    }

    if (live) {
        tud_connect();
    }
    return USB_OK;
}

static int usb_raw_declare_control_impl(const espm_usb_setup_match_t *match,
                                        const espm_usb_control_response_t *resp)
{
    if (!match || !resp) {
        return USB_ERR_PARAM;
    }

    /* One entry per tuple, on the four fields the SETUP lookup
     * compares. A tuple already held is replaced in place: the last
     * declaration wins and the table does not grow, so an observe ->
     * re-declare loop serves what it declared last, not its first reply, and
     * never meets USB_ERR_NOMEM. Only a new tuple takes a slot.
     * The lookup, the write and the append hold s_raw_ctrl_mux, as the
     * SETUP lookup and copy do: a replacement lands wholly before or wholly
     * after the copy a SETUP of that tuple takes, and two declarations never
     * append into the same slot. The request is read before the lock; under
     * it, only the reply's bytes (256 at most) are read from the module. A
     * bad pointer there faults in firmware code: a device restart, not a
     * module kill (espm_panic.c matches the faulting PC against modules),
     * with or without the lock. */
    const espm_usb_setup_match_t key = *match;
    const int      action = resp->action;
    const uint8_t *src    = resp->response;
    const size_t   want   = resp->response_len;

    /* The stored length is the bytes copied, 0 without data, never the
     * module's response_len: the SETUP callback sends what is stored. */
    bool with_data = action == USB_RAW_RESPOND && src && want > 0;
    size_t held = espm_usb_ctrl_held_len(with_data, want,
                                         sizeof(s_raw_control_table[0].resp_buf));
    int rc = USB_OK;

    portENTER_CRITICAL(&s_raw_ctrl_mux);
    uint16_t count = __atomic_load_n(&s_raw_control_count, __ATOMIC_RELAXED);
    raw_control_entry_t *entry = NULL;
    for (uint16_t i = 0; i < count; i++) {
        const espm_usb_setup_match_t *m = &s_raw_control_table[i].match;
        if (m->bmRequestType == key.bmRequestType && m->bRequest == key.bRequest &&
            m->wValue == key.wValue && m->wIndex == key.wIndex) {
            entry = &s_raw_control_table[i];
            break;
        }
    }
    bool append = entry == NULL;
    if (append && count >= RAW_CONTROL_TABLE_MAX) {
        rc = USB_ERR_NOMEM;
    } else {
        if (append) {
            entry = &s_raw_control_table[count];
            entry->match = key;
        }
        if (held) {
            memcpy(entry->resp_buf, src, held);
        }
        entry->resp.action = action;
        entry->resp.response_len = held;
        entry->resp.response = held ? entry->resp_buf : NULL;  /* point at the copy */
        if (append) {
            /* Release, so the entry is whole before the TinyUSB task can
             * reach it through its acquire load of the count. */
            __atomic_store_n(&s_raw_control_count, (uint16_t)(count + 1), __ATOMIC_RELEASE);
        }
    }
    portEXIT_CRITICAL(&s_raw_ctrl_mux);
    return rc;
}

static int usb_raw_declare_default_impl(const espm_usb_control_response_t *resp)
{
    /* NULL = reset to firmware default (STALL). Written under
     * s_raw_ctrl_mux, like an entry, so a SETUP that falls back on the
     * default copies it whole; the request is read before the lock. */
    int            action   = USB_RAW_STALL;
    const uint8_t *src      = NULL;
    size_t         copy_len = 0;
    if (resp) {
        action = resp->action;
        src    = resp->response;
        if (action == USB_RAW_RESPOND && src && resp->response_len > 0) {
            copy_len = resp->response_len;   /* bounded below */
            if (copy_len > sizeof(s_raw_control_default.resp_buf)) {
                copy_len = sizeof(s_raw_control_default.resp_buf);
            }
        }
    }

    portENTER_CRITICAL(&s_raw_ctrl_mux);
    s_raw_control_default.action = action;
    if (copy_len) {
        memcpy(s_raw_control_default.resp_buf, src, copy_len);
    }
    s_raw_control_default.resp_len = copy_len;
    portEXIT_CRITICAL(&s_raw_ctrl_mux);
    return USB_OK;
}

static int usb_raw_poll_setup_impl(espm_usb_setup_t *out, uint32_t timeout_ms)
{
    if (!out) {
        return USB_ERR_PARAM;
    }

    if (!s_raw_mode_enabled || !s_configured) {
        return USB_ERR_NOT_CONFIGURED;
    }

    if (!s_setup_queue) {
        return USB_ERR_NOT_CONFIGURED;
    }

    /* Sliced like poll_event: the module's watchdog is fed every 40 ms
     * slice and a pending stop returns at once, so a long timeout neither
     * starves the watchdog nor holds mod_stop. The deadline is wrap-safe. */
    TickType_t deadline = xTaskGetTickCount() +
                          espm_usb_ms_to_ticks(timeout_ms, configTICK_RATE_HZ);
    TickType_t max_slice = pdMS_TO_TICKS(40) ? pdMS_TO_TICKS(40) : 1;
    for (;;) {
        if (s_watchdog_feed) {
            s_watchdog_feed();
        }
        if (espm_registry_should_exit()) {
            return USB_ERR_TIMEOUT;
        }
        int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        TickType_t slice = left > 0 ? (TickType_t)left : 0;
        if (slice > max_slice) {
            slice = max_slice;
        }
        if (xQueueReceive(s_setup_queue, out, slice) == pdTRUE) {
            return USB_OK;
        }
        if (left <= 0) {
            return USB_ERR_TIMEOUT;
        }
    }
}

static int usb_raw_mode_impl(int enable)
{
    /* Raw mode is set BEFORE usb_dev_start(): the descriptor source is chosen
     * at start. On a started device the toggle is refused to signal the order
     * dependency; once stopped, the next start applies it. */
    if (s_started) {
        return USB_ERR_ALREADY;
    }

    s_raw_mode_enabled = (enable != 0) ? 1 : 0;
    return USB_OK;
}

static int usb_raw_enum_reset_impl(void)
{
    if (!s_configured) {
        return USB_ERR_NOT_CONFIGURED;
    }

    if (!s_tud_installed) {
        return USB_OK;  /* already disconnected */
    }

    /* Force re-enumeration: disconnect and reconnect. */
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
    tud_connect();

    return USB_OK;
}

static int usb_raw_endpoint_write_impl(uint8_t ep_addr, const void *data, size_t len)
{
    /* Endpoint address validation: must be IN endpoint (0x80 | n). */
    if ((ep_addr & 0x80) == 0) {
        return USB_ERR_PARAM;  /* OUT endpoint; use read instead */
    }

    /* Device must be mounted and configured. */
    if (!s_configured || !s_started || !tud_mounted()) {
        return USB_ERR_NOT_CONFIGURED;
    }

    /* TX transmission NOT WIRED to the host.
     * Vendor bulk IN endpoint is not connected to TinyUSB transmission.
     * Return NOT_READY to signal this truthfully to the module. */
    return USB_ERR_NOT_READY;
}

static int usb_raw_endpoint_read_impl(uint8_t ep_addr, void *buf, size_t max, uint32_t timeout_ms)
{
    /* Endpoint address validation: must be OUT endpoint (0x00 | n). */
    if ((ep_addr & 0x80) != 0) {
        return USB_ERR_PARAM;  /* IN endpoint; use write instead */
    }

    /* Device must be mounted and configured. */
    if (!s_configured || !s_started || !tud_mounted()) {
        return USB_ERR_NOT_CONFIGURED;
    }

#if !CFG_TUD_VENDOR
    /* No vendor class driver in this build (CONFIG_TINYUSB_VENDOR_COUNT 0):
     * tud_vendor_rx_cb is not compiled and nothing fills the RX buffers.
     * Said at once, as endpoint_write does, instead of waiting out the
     * timeout for data that cannot come. */
    (void)buf; (void)max; (void)timeout_ms;
    return USB_ERR_NOT_READY;
#else
    uint8_t ep_idx = ep_addr & 0x0F;
    if (ep_idx >= RAW_ENDPOINT_COUNT || (!buf && max)) {
        return USB_ERR_PARAM;
    }

    raw_endpoint_rx_t *rx = &s_raw_endpoint_rx[ep_idx];

    /* Poll with timeout, sliced like poll_event: watchdog fed and stop
     * honoured every slice. */
    TickType_t deadline = xTaskGetTickCount() +
                          espm_usb_ms_to_ticks(timeout_ms, configTICK_RATE_HZ);
    for (;;) {
        if (s_watchdog_feed) {
            s_watchdog_feed();
        }
        if (espm_registry_should_exit()) {
            return USB_ERR_TIMEOUT;
        }
        /* CRITICAL SECTION: check occupancy and dequeue data from RX buffer.
         * Protects against concurrent updates from tud_vendor_rx_cb. */
        int bytes_read = 0;
        portENTER_CRITICAL(&s_raw_ep_mux);
        {
            if (rx->occupancy > 0) {
                size_t to_read = (rx->occupancy < max) ? rx->occupancy : max;
                memcpy(buf, rx->buffer, to_read);
                if (to_read < rx->occupancy) {
                    /* Partial read: shift remaining. */
                    memmove(rx->buffer, rx->buffer + to_read, rx->occupancy - to_read);
                }
                rx->occupancy -= to_read;
                bytes_read = (int)to_read;
            }
        }
        portEXIT_CRITICAL(&s_raw_ep_mux);

        if (bytes_read > 0) {
            return bytes_read;
        }

        /* Timeout expired? Return error. */
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            return USB_ERR_TIMEOUT;
        }

        /* Wait for notification (set by tud_vendor_rx_cb) or timeout.
         * This blocking wait must be OUTSIDE the critical section. */
        TickType_t remaining = deadline - now;
        TickType_t slice = pdMS_TO_TICKS(40);
        if (slice == 0) slice = 1;
        if (remaining < slice) slice = remaining;
        ulTaskNotifyTake(pdTRUE, slice);
    }
#endif /* CFG_TUD_VENDOR */
}

static int usb_class_declare_malformation_impl(uint32_t class_id,
                                               const espm_usb_malform_spec_t *spec)
{
    (void)class_id; (void)spec;
    return USB_ERR_NOT_READY;  /* stub for next increment */
}

/* ── MSC syscall implementations (S3 only) ────────────────────────────────
 * Module declares geometry once via usb_msc_add(), then populates sparse
 * blocks via usb_msc_set_block(). Firmware serves reads from the sparse
 * index or zero-fills. Read-only device (writes STALL). */
#if CONFIG_IDF_TARGET_ESP32S3

static int usb_msc_add_impl(uint32_t block_count, uint16_t block_size)
{
    /* Deferred free (blocking context; safe to call heap_caps_free).
     * Stashed pointer from prior detach (panic-safe path didn't free).
     * ATOMIC capture-and-erase under lock (BLOCK: prevent double-free race). */
    msc_block_entry_t *to_free = NULL;
    portENTER_CRITICAL(&s_msc_blocks_mux);
    to_free = s_msc_blocks_pending_free;
    s_msc_blocks_pending_free = NULL;
    portEXIT_CRITICAL(&s_msc_blocks_mux);
    if (to_free) {
        heap_caps_free(to_free);  /* outside lock */
    }

    /* At least one block; block size a power of two in [512, 4096]. */
    if (!espm_usb_msc_geometry_ok(block_count, block_size, MSC_BLOCK_SIZE_MAX)) {
        return USB_ERR_PARAM;
    }

    /* Allocate fixed-size LRU cache from PSRAM (decoupled from device size).
     * Device can be arbitrarily large (block_count >> MSC_CACHE_BLOCKS).
     * Cache fixed at MSC_CACHE_BLOCKS entries (~262 KB for 4K block size).
     * On full cache, evict LRU entry. block_count stored separately for device capacity. */
    size_t alloc_size = MSC_CACHE_BLOCKS * sizeof(msc_block_entry_t);
    msc_block_entry_t *new_blocks = heap_caps_malloc(alloc_size, MALLOC_CAP_SPIRAM);
    if (!new_blocks) {
        return USB_ERR_NOMEM;
    }

    /* Zero the buffer OUTSIDE spinlock (private buffer, no concurrent access yet).
     * Prevents 43-210 ms interrupt cutoff that would freeze FreeRTOS ticks/TinyUSB ISR. */
    memset(new_blocks, 0, alloc_size);

    /* CRITICAL SECTION: check-and-reserve configured flag under spinlock (TOCTOU).
     * Prevents two concurrent calls from both allocating and setting configured=1.
     * Section is now just stores (microseconds), not long memset. */
    portENTER_CRITICAL(&s_msc_blocks_mux);
    if (s_msc_configured) {
        portEXIT_CRITICAL(&s_msc_blocks_mux);
        heap_caps_free(new_blocks);
        return USB_ERR_ALREADY;
    }

    /* Store geometry, publish buffer, mark configured */
    s_msc_block_count = block_count;  /* device size (may be >> cache size) */
    s_msc_block_size = block_size;
    s_msc_blocks = new_blocks;  /* publish (now non-NULL) only after zeroed */
    s_msc_blocks_capacity = MSC_CACHE_BLOCKS;  /* fixed cache capacity */
    s_msc_block_count_idx = 0;  /* cache starts empty */
    s_msc_lru_clock = 0;  /* reset LRU clock */
    s_msc_configured = 1;
    portEXIT_CRITICAL(&s_msc_blocks_mux);

    return USB_OK;
}

static int usb_msc_set_block_impl(uint32_t lba, const void *data, uint16_t len)
{
    if (!data && len > 0) {
        return USB_ERR_PARAM;
    }

    /* Every check that reads the cache state runs under the lock that a stop
     * or a detach takes to clear it: a cache seen here is still there when
     * it is written. A block goes in the entry for its LBA, else a free
     * slot, else (streaming mode only) the least recently used entry. */
    int rc = USB_OK;
    portENTER_CRITICAL(&s_msc_blocks_mux);
    do {
        if (!s_msc_configured || !s_msc_blocks) {
            rc = USB_ERR_NOT_CONFIGURED;
            break;
        }
        if (lba >= s_msc_block_count || len > s_msc_block_size) {
            rc = USB_ERR_PARAM;
            break;
        }

        msc_block_entry_t *entry = NULL;
        for (uint16_t i = 0; i < s_msc_block_count_idx; i++) {
            if (s_msc_blocks[i].lba == lba) {
                entry = &s_msc_blocks[i];
                break;
            }
        }
        if (!entry) {
            if (s_msc_block_count_idx < s_msc_blocks_capacity) {
                entry = &s_msc_blocks[s_msc_block_count_idx++];
            } else if (s_msc_demand_consumer == 0) {
                /* Pre-fill mode: refuse eviction, the module must know the
                 * cache is full. */
                rc = USB_ERR_NOMEM;
                break;
            } else {
                uint16_t lru_idx = 0;
                uint32_t lru_min = s_msc_blocks[0].last_used;
                for (uint16_t i = 1; i < s_msc_blocks_capacity; i++) {
                    if (s_msc_blocks[i].last_used < lru_min) {
                        lru_min = s_msc_blocks[i].last_used;
                        lru_idx = i;
                    }
                }
                entry = &s_msc_blocks[lru_idx];
            }
            entry->lba = lba;
        }
        if (len > 0) {
            memcpy(entry->data, data, len);
        }
        entry->len = len;
        entry->last_used = ++s_msc_lru_clock;
    } while (0);
    portEXIT_CRITICAL(&s_msc_blocks_mux);

    /* Wake a read10 waiting on a block, outside the lock. */
    if (rc == USB_OK && s_msc_ready_sem != NULL) {
        xSemaphoreGive(s_msc_ready_sem);
    }
    return rc;
}

/* HID syscalls (keyboard boot class) ──────────────────────────────────────── */
static int usb_hid_add_impl(const espm_usb_hid_report_desc_t *rd)
{
    if (!rd || !rd->bytes || rd->len == 0 || rd->len > HID_REPORT_DESC_MAX) {
        return USB_ERR_PARAM;
    }
    if (s_hid_report_desc_len > 0) {
        return USB_ERR_ALREADY;  /* already added */
    }

    /* Copy report descriptor into firmware-owned buffer */
    memcpy(s_hid_report_desc, rd->bytes, rd->len);
    s_hid_report_desc_len = rd->len;

    return USB_OK;
}

static int usb_hid_ready_impl(void)
{
    return (s_mounted && s_hid_report_desc_len > 0) ? 1 : 0;
}

static int usb_hid_send_impl(uint8_t report_id, const void *data, size_t len)
{
    if (!s_mounted || s_hid_report_desc_len == 0) {
        return USB_ERR_NOT_READY;
    }
    if (len > 64) {
        return USB_ERR_PARAM;  /* max keyboard report size */
    }

    /* Send report via HID interrupt IN endpoint (endpoint 0x81, 8 bytes per transaction) */
    if (!tud_hid_report(report_id, (void *)data, len)) {
        return USB_ERR_BUSY;  /* endpoint full or not ready */
    }

    return USB_OK;
}

/* ── MSC Demand-Fetch Streaming ──────────────────────────────────
 * Module polls pending read10 requests and fills blocks on-demand.
 * These run in the module task (not USB task), accessing firmware request queue. */
static int usb_msc_get_pending_read_impl(uint32_t *out_lba_list, uint16_t *out_count, uint16_t max_count)
{
    if (!s_msc_configured || !s_msc_blocks) {
        return USB_ERR_NOT_CONFIGURED;
    }
    if (!out_lba_list || !out_count || max_count == 0) {
        return USB_ERR_PARAM;
    }

    portENTER_CRITICAL(&s_msc_blocks_mux);
    {
        uint16_t to_copy = (s_msc_request_queue_len < max_count) ? s_msc_request_queue_len : max_count;

        /* Copy pending LBAs to caller's buffer (LBAs only, not counts; contract simplification). */
        for (uint16_t i = 0; i < to_copy; i++) {
            out_lba_list[i] = s_msc_request_queue[i].lba;
        }
        *out_count = to_copy;

        /* Clear the queue after copying (module is now responsible for filling these blocks). */
        s_msc_request_queue_len = 0;
    }
    portEXIT_CRITICAL(&s_msc_blocks_mux);

    return USB_OK;
}

static int usb_msc_wait_block_ready_impl(uint32_t timeout_ms)
{
    if (!s_msc_configured || !s_msc_blocks) {
        return USB_ERR_NOT_CONFIGURED;
    }
    if (s_msc_request_sem == NULL) {
        return USB_ERR_NOT_READY;
    }

    /* Arm demand-fetch consumer mode on first call (signals that streaming is active). */
    s_msc_demand_consumer = 1;

    /* Block until read10 enqueues a pending request (cache-miss on any LBA).
     * Module sleeps here, wakes when read10 gives s_msc_request_sem.
     * Returns USB_OK if request arrived, USB_ERR_TIMEOUT if timeout expires. */
    TickType_t timeout = (timeout_ms == ~0U) ? portMAX_DELAY
                                             : espm_usb_ms_to_ticks(timeout_ms, configTICK_RATE_HZ);
    if (xSemaphoreTake(s_msc_request_sem, timeout) == pdTRUE) {
        return USB_OK;  /* Pending read request is available (call get_pending_read). */
    }

    return USB_ERR_TIMEOUT;  /* Timeout waiting for request. */
}

/* ── TinyUSB MSC callbacks ──────────────────────────────────
 * These run in the TinyUSB task. They access firmware-owned buffers only;
 * no module code or module pointers. Only compiled if CONFIG_TINYUSB_MSC_ENABLED=y. */
#if CFG_TUD_MSC

/* MSC Capacity: report sparse block geometry set via usb_msc_add_impl. */
void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    (void)lun;  /* We don't support LUN 0 - single LUN only */

    if (block_count) {
        *block_count = s_msc_configured ? s_msc_block_count : 0;
    }
    if (block_size) {
        *block_size = s_msc_configured ? s_msc_block_size : 512;
    }
}

/* MSC Read10: serve sparse block data or zero-fill unmapped LBAs. */
int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    (void)lun;  /* Single LUN only */

    if (!s_msc_configured || !s_msc_blocks) {
        return -1;  /* STALL */
    }

    /* Bounds check: offset + bufsize must fit in block_size. */
    if (offset >= s_msc_block_size || (offset + bufsize) > s_msc_block_size) {
        return -1;  /* STALL */
    }

    /* Fast path: scan cache under spinlock, check if block is present.
     * This is the backward-compatible path for mod_msc_image (pre-filled cache). */
    portENTER_CRITICAL(&s_msc_blocks_mux);
    {
        for (uint16_t i = 0; i < s_msc_block_count_idx; i++) {
            if (s_msc_blocks[i].lba == lba) {
                /* Found in cache: update LRU timestamp and copy requested range to buffer */
                s_msc_blocks[i].last_used = ++s_msc_lru_clock;  /* refresh, prevent eviction */
                uint8_t *src = s_msc_blocks[i].data + offset;
                uint16_t avail = (s_msc_blocks[i].len > offset) ? (s_msc_blocks[i].len - offset) : 0;
                uint16_t to_copy = (avail < bufsize) ? avail : bufsize;

                if (to_copy > 0) {
                    memcpy(buffer, src, to_copy);
                }
                if (to_copy < bufsize) {
                    memset((uint8_t *)buffer + to_copy, 0, bufsize - to_copy);
                }
                portEXIT_CRITICAL(&s_msc_blocks_mux);
                return bufsize;  /* Fast path: cached block served immediately */
            }
        }

        /* Cache miss: check if demand-fetch is enabled (consumer active).
         * If no consumer, zero-fill immediately (backward-compat sparse mode).
         * If consumer active, enqueue request and wait for module to fill. */
        if (s_msc_demand_consumer == 0) {
            /* Sparse mode: cache-miss -> zero-fill immediately. */
            portEXIT_CRITICAL(&s_msc_blocks_mux);
            memset(buffer, 0, bufsize);
            return bufsize;
        }

        /* Demand-fetch mode: enqueue request atomically under lock.
         * Record lba, post s_msc_request_sem BEFORE releasing lock to prevent lost-wakeup. */
        if (s_msc_request_queue_len < MSC_REQUEST_QUEUE_MAX && !s_msc_stopping) {
            s_msc_request_queue[s_msc_request_queue_len].lba = lba;
            s_msc_request_queue[s_msc_request_queue_len].count = 1;
            s_msc_request_queue_len++;

            /* Post request semaphore to wake module (task-safe call). */
            if (s_msc_request_sem != NULL) {
                xSemaphoreGive(s_msc_request_sem);
            }
        }
    }
    portEXIT_CRITICAL(&s_msc_blocks_mux);

    /* Exit early if stop is in progress. */
    if (s_msc_stopping) {
        return -1;  /* STALL */
    }

    /* Demand-fetch wait (5 s budget). ready_sem lives until
     * espm_usb_force_shutdown, which deletes this task first, so the handle
     * read here stays valid for the whole wait. Stale tokens from a pre-fill
     * are drained first so they do not wake the first real miss. */
    SemaphoreHandle_t ready_sem = s_msc_ready_sem;
    if (ready_sem == NULL) {
        memset(buffer, 0, bufsize);
        return bufsize;
    }
    while (xSemaphoreTake(ready_sem, 0) == pdTRUE) {
        /* consumed stale token */
    }

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
    for (;;) {
        /* Stop or detach: STALL now. */
        if (s_msc_stopping) {
            return -1;
        }
        int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        if (left <= 0) {
            return -1;  /* budget exhausted: STALL */
        }
        if (xSemaphoreTake(ready_sem, (TickType_t)left) != pdTRUE) {
            return -1;  /* STALL */
        }
        /* Woken: a block was filled, or a stop/detach gave. Look for ours. */
        portENTER_CRITICAL(&s_msc_blocks_mux);
        for (uint16_t i = 0; i < s_msc_block_count_idx; i++) {
            if (s_msc_blocks[i].lba == lba) {
                uint8_t *src = s_msc_blocks[i].data + offset;
                uint16_t avail = (s_msc_blocks[i].len > offset) ? (s_msc_blocks[i].len - offset) : 0;
                uint16_t to_copy = (avail < bufsize) ? avail : bufsize;
                if (to_copy > 0) {
                    memcpy(buffer, src, to_copy);
                }
                if (to_copy < bufsize) {
                    memset((uint8_t *)buffer + to_copy, 0, bufsize - to_copy);
                }
                portEXIT_CRITICAL(&s_msc_blocks_mux);
                return bufsize;
            }
        }
        portEXIT_CRITICAL(&s_msc_blocks_mux);
    }
}

/* MSC Write10: reject all writes (read-only device). */
int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize)
{
    (void)lun; (void)lba; (void)offset; (void)buffer; (void)bufsize;
    return -1;  /* STALL: read-only device */
}

/* MSC Inquiry: report vendor/product/revision strings. */
void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4])
{
    (void)lun;  /* Single LUN only */

    /* Vendor (8 bytes, left-aligned, space-padded) */
    const char *vendor_str = "Espilon";
    memset(vendor_id, ' ', 8);
    memcpy(vendor_id, vendor_str, (strlen(vendor_str) < 8) ? strlen(vendor_str) : 8);

    /* Product (16 bytes, left-aligned, space-padded) */
    const char *product_str = "MSC Device";
    memset(product_id, ' ', 16);
    memcpy(product_id, product_str, (strlen(product_str) < 16) ? strlen(product_str) : 16);

    /* Revision (4 bytes, e.g. "1.00") */
    const char *revision_str = "1.00";
    memset(product_rev, ' ', 4);
    memcpy(product_rev, revision_str, (strlen(revision_str) < 4) ? strlen(revision_str) : 4);
}

/* MSC Test Unit Ready: device is ready if geometry is configured. */
bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    (void)lun;  /* Single LUN only */
    return s_msc_configured;
}

/* MSC Start Stop: handle power/eject requests (no-op for now). */
bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    (void)lun; (void)power_condition; (void)start; (void)load_eject;
    return true;  /* Accept all commands */
}

/* MSC Is Writable: device is read-only. */
bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void)lun;  /* Single LUN only */
    return false;  /* Read-only: host cannot write */
}

/* MSC SCSI: commands TinyUSB does not answer itself. Its built-in handler
 * (msc_device.c proc_builtin_scsi) already takes TEST UNIT READY, START STOP
 * UNIT, PREVENT ALLOW MEDIUM REMOVAL, READ CAPACITY(10), READ FORMAT
 * CAPACITY, INQUIRY, MODE SENSE(6) and REQUEST SENSE. A return of 0 is GOOD
 * status with no data; an unsupported command gets ILLEGAL REQUEST / INVALID
 * COMMAND OPERATION CODE (0x05/0x20/0x00) and -1, which STALLs, so the host
 * never takes an ignored command (a WRITE(16), a SYNCHRONIZE CACHE) as done. */
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *response_buf, uint16_t bufsize)
{
    switch (scsi_cmd[0]) {
    case 0x5A:  /* MODE SENSE(10): 8-byte header, no block descriptor, no page */
        return espm_usb_mode_sense10((uint8_t *)response_buf, bufsize,
                                     tud_msc_is_writable_cb(lun));
    default:
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
        return -1;
    }
}

#endif /* CFG_TUD_MSC */

/* ── TinyUSB HID callbacks ───────────────────────────────────────────────────
 * These run in the TinyUSB task. They access firmware-owned buffers only. */
#if CFG_TUD_HID

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;  /* single instance */
    return s_hid_report_desc_len > 0 ? s_hid_report_desc : NULL;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer, uint16_t reqlen)
{
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)reqlen;
    return 0;  /* not supported */
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t buflen)
{
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)buflen;
    /* no-op: output reports not supported */
}

#endif /* CFG_TUD_HID */

#endif /* CONFIG_IDF_TARGET_ESP32S3 */

/* Lifecycle integration: initialize raw queues on start ────────────────── */
static int usb_dev_start_impl_with_raw(void)
{
    raw_init_queues();
    return usb_dev_start_impl();
}

/* Wrapper implementations (after impl functions are defined) ──────────────
 * These inline wrappers call the impl functions with the same parameters. */
static int w_usb_dev_start(void)
{
    return usb_dev_start_impl_with_raw();
}

static int w_usb_raw_set_descriptors(const uint8_t *dd, size_t ddl,
                                      const uint8_t *cd, size_t cdl,
                                      const uint8_t **sds, const size_t *sls,
                                      uint16_t sc)
{
    return usb_raw_set_descriptors_impl(dd, ddl, cd, cdl, sds, sls, sc);
}

static int w_usb_raw_declare_control(const espm_usb_setup_match_t *m,
                                      const espm_usb_control_response_t *r)
{
    return usb_raw_declare_control_impl(m, r);
}

static int w_usb_raw_declare_default(const espm_usb_control_response_t *r)
{
    return usb_raw_declare_default_impl(r);
}

static int w_usb_raw_endpoint_write(uint8_t ea, const void *d, size_t l)
{
    return usb_raw_endpoint_write_impl(ea, d, l);
}

static int w_usb_raw_endpoint_read(uint8_t ea, void *b, size_t m, uint32_t t)
{
    return usb_raw_endpoint_read_impl(ea, b, m, t);
}

static int w_usb_raw_poll_setup(espm_usb_setup_t *o, uint32_t t)
{
    return usb_raw_poll_setup_impl(o, t);
}

static int w_usb_raw_mode(int e)
{
    return usb_raw_mode_impl(e);
}

static int w_usb_raw_enum_reset(void)
{
    return usb_raw_enum_reset_impl();
}

static int w_usb_class_declare_malformation(uint32_t cid,
                                             const espm_usb_malform_spec_t *s)
{
    return usb_class_declare_malformation_impl(cid, s);
}

#else  /* ─── Chips without USB-OTG (ESP32, C3, C6, H2): no hardware ─────── */

/* No TinyUSB, no PHY, no detach work. Lifecycle reports USB_ERR_NO_HARDWARE. */
void espm_usb_detach_on_teardown(const char *name) { (void)name; /* nothing to detach */ }
void espm_usb_force_shutdown(void) { /* no USB stack to tear down */ }

static int w_usb_dev_config(const espm_usb_desc_t *desc, uint32_t classes) { (void)desc; (void)classes; return USB_ERR_NO_HARDWARE; }
static int w_usb_dev_start(void)                                            { return USB_ERR_NO_HARDWARE; }
static int w_usb_dev_stop(void)                                             { return USB_ERR_NO_HARDWARE; }
static int w_usb_dev_mounted(void)                                          { return USB_ERR_NO_HARDWARE; }
static int w_usb_dev_poll_event(espm_usb_evt_t *out, uint32_t timeout_ms)   { (void)out; (void)timeout_ms; return USB_ERR_NO_HARDWARE; }
static int w_usb_query_liveness(espm_usb_liveness_t *out)                   { (void)out; return USB_ERR_NO_HARDWARE; }

/* Raw mode stubs (non-S3) */
static int w_usb_raw_set_descriptors(const uint8_t *dd, size_t ddl,
                                      const uint8_t *cd, size_t cdl,
                                      const uint8_t **sds, const size_t *sls,
                                      uint16_t sc)  { (void)dd; (void)ddl; (void)cd; (void)cdl; (void)sds; (void)sls; (void)sc; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_declare_control(const espm_usb_setup_match_t *m,
                                      const espm_usb_control_response_t *r) { (void)m; (void)r; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_declare_default(const espm_usb_control_response_t *r)  { (void)r; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_endpoint_write(uint8_t ea, const void *d, size_t l)    { (void)ea; (void)d; (void)l; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_endpoint_read(uint8_t ea, void *b, size_t m, uint32_t t) { (void)ea; (void)b; (void)m; (void)t; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_poll_setup(espm_usb_setup_t *o, uint32_t t)            { (void)o; (void)t; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_mode(int e)                                            { (void)e; return USB_ERR_NO_HARDWARE; }
static int w_usb_raw_enum_reset(void)                                       { return USB_ERR_NO_HARDWARE; }
static int w_usb_class_declare_malformation(uint32_t cid,
                                             const espm_usb_malform_spec_t *s) { (void)cid; (void)s; return USB_ERR_NO_HARDWARE; }

#endif /* CONFIG_IDF_TARGET_ESP32S3 */

/* Class stubs (HID / CDC / NET) and wrappers (MSC S3-only) ──────────────
 * HID/CDC/NET return USB_ERR_NOT_READY (stubs, not yet implemented).
 * MSC: S3 calls real impl, non-S3 calls stub returning USB_ERR_NO_HARDWARE. */
static int stub_usb_hid_poll_output(uint8_t *rid, void *buf, size_t max, uint32_t to) { (void)rid; (void)buf; (void)max; (void)to; return USB_ERR_NOT_READY; }

/* MSC wrappers: S3 real impl, non-S3 stubs returning USB_ERR_NO_HARDWARE */
#if CONFIG_IDF_TARGET_ESP32S3
static int w_usb_msc_add(uint32_t bc, uint16_t bs) { return usb_msc_add_impl(bc, bs); }
static int w_usb_msc_set_block(uint32_t lba, const void *data, uint16_t len) { return usb_msc_set_block_impl(lba, data, len); }
static int w_usb_msc_get_pending_read(uint32_t *out_lba_list, uint16_t *out_count, uint16_t max_count) { return usb_msc_get_pending_read_impl(out_lba_list, out_count, max_count); }
static int w_usb_msc_wait_block_ready(uint32_t timeout_ms) { return usb_msc_wait_block_ready_impl(timeout_ms); }

static int w_usb_hid_add(const espm_usb_hid_report_desc_t *rd) { return usb_hid_add_impl(rd); }
static int w_usb_hid_ready(void) { return usb_hid_ready_impl(); }
static int w_usb_hid_send(uint8_t rid, const void *data, size_t len) { return usb_hid_send_impl(rid, data, len); }
#else
static int w_usb_msc_add(uint32_t bc, uint16_t bs) { (void)bc; (void)bs; return USB_ERR_NO_HARDWARE; }
static int w_usb_msc_set_block(uint32_t lba, const void *data, uint16_t len) { (void)lba; (void)data; (void)len; return USB_ERR_NO_HARDWARE; }
static int w_usb_msc_get_pending_read(uint32_t *out_lba_list, uint16_t *out_count, uint16_t max_count) { (void)out_lba_list; (void)out_count; (void)max_count; return USB_ERR_NO_HARDWARE; }
static int w_usb_msc_wait_block_ready(uint32_t timeout_ms) { (void)timeout_ms; return USB_ERR_NO_HARDWARE; }

static int w_usb_hid_add(const espm_usb_hid_report_desc_t *rd) { (void)rd; return USB_ERR_NO_HARDWARE; }
static int w_usb_hid_ready(void) { return USB_ERR_NO_HARDWARE; }
static int w_usb_hid_send(uint8_t rid, const void *data, size_t len) { (void)rid; (void)data; (void)len; return USB_ERR_NO_HARDWARE; }
#endif

static int stub_usb_cdc_add(void) { return USB_ERR_NOT_READY; }
static int stub_usb_cdc_write(const void *data, size_t len) { (void)data; (void)len; return USB_ERR_NOT_READY; }
static int stub_usb_cdc_read(void *buf, size_t max, uint32_t to) { (void)buf; (void)max; (void)to; return USB_ERR_NOT_READY; }
static int stub_usb_net_add(const uint8_t mac[6]) { (void)mac; return USB_ERR_NOT_READY; }
static int stub_usb_net_rx(void *frame, size_t max, uint32_t to) { (void)frame; (void)max; (void)to; return USB_ERR_NOT_READY; }
static int stub_usb_net_tx(const void *frame, size_t len) { (void)frame; (void)len; return USB_ERR_NOT_READY; }

/* ── Wiring ────────────────────────────────────────────────────────────── */
void espm_usb_wire(espm_sys_t *sys)
{
    if (!sys) {
        return;
    }
    s_watchdog_feed = sys->watchdog_feed;

    /* Lifecycle (5) */
    sys->usb_dev_config     = w_usb_dev_config;
    sys->usb_dev_start      = w_usb_dev_start;
    sys->usb_dev_stop       = w_usb_dev_stop;
    sys->usb_dev_mounted    = w_usb_dev_mounted;
    sys->usb_dev_poll_event = w_usb_dev_poll_event;
    sys->usb_query_liveness = w_usb_query_liveness;

    /* HID (3) - keyboard boot class, S3 real, non-S3 stub */
    sys->usb_hid_add   = w_usb_hid_add;
    sys->usb_hid_ready = w_usb_hid_ready;
    sys->usb_hid_send  = w_usb_hid_send;
    sys->usb_hid_poll_output = stub_usb_hid_poll_output;  /* output reports not supported */

    /* MSC (4) - S3 real, non-S3 stub */
    sys->usb_msc_add = w_usb_msc_add;
    sys->usb_msc_set_block = w_usb_msc_set_block;
    sys->usb_msc_get_pending_read = w_usb_msc_get_pending_read;
    sys->usb_msc_wait_block_ready = w_usb_msc_wait_block_ready;

    /* CDC (3) - stub */
    sys->usb_cdc_add   = stub_usb_cdc_add;
    sys->usb_cdc_write = stub_usb_cdc_write;
    sys->usb_cdc_read  = stub_usb_cdc_read;

    /* NET (3) - stub */
    sys->usb_net_add = stub_usb_net_add;
    sys->usb_net_rx  = stub_usb_net_rx;
    sys->usb_net_tx  = stub_usb_net_tx;

    /* USB raw (9) - API 6 */
    sys->usb_raw_set_descriptors    = w_usb_raw_set_descriptors;
    sys->usb_raw_declare_control    = w_usb_raw_declare_control;
    sys->usb_raw_declare_default    = w_usb_raw_declare_default;
    sys->usb_raw_endpoint_write     = w_usb_raw_endpoint_write;
    sys->usb_raw_endpoint_read      = w_usb_raw_endpoint_read;
    sys->usb_raw_poll_setup         = w_usb_raw_poll_setup;
    sys->usb_raw_mode               = w_usb_raw_mode;
    sys->usb_raw_enum_reset         = w_usb_raw_enum_reset;
    sys->usb_class_declare_malformation = w_usb_class_declare_malformation;
}

/* Link-time interposition: fill the USB slots the moment the real syscall init
 * returns, without touching the ESPM submodule. */
espm_err_t __wrap_espm_syscall_init(espm_sys_t *sys)
{
    espm_err_t rc = __real_espm_syscall_init(sys);
    if (rc == ESPM_OK) {
        espm_usb_wire(sys);
    }
    return rc;
}
