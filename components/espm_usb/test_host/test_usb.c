/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_usb.c - host test of espm_usb.c ownership, descriptor and MSC state.
 *
 * Compiles the firmware file itself (USB_C, default ../espm_usb.c) against the
 * stand-ins in stubs/, and drives it through its syscall implementations and
 * TinyUSB callbacks. Each case runs in its own forked process, so every case
 * starts from the file's initial static state. Single thread: the cases check
 * state after a sequence of calls, not interleavings.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#ifndef USB_C
#define USB_C "../espm_usb.c"
#endif
#include USB_C

/* ---- stand-in state ---------------------------------------------------- */
int  g_logw;
char g_last_logw[256];
static TickType_t g_tick;
static int g_feeds, g_exit_after_feeds = -1;
static char g_task_name[16] = "mod_a";
static int g_task_id = 1;                       /* current task handle = &g_task_id */
static const tusb_desc_device_t *g_inst_dev;    /* what GET_DESCRIPTOR serves */
static const uint8_t *g_inst_cfg;
static int g_installs, g_uninstalls, g_connected;
static uint8_t g_sense_key, g_sense_asc;
static int g_deletes, g_bad_free;
static portMUX_TYPE *g_locks_seen[64];
static int g_nlocks;
static espm_registry_entry_t g_reg[2];
static int g_reg_n;
static void *g_live[64];

struct stub_q { int count, depth, item; uint8_t buf[64 * 16]; int given; };

void stub_enter_critical(portMUX_TYPE *m) { if (g_nlocks < 64) g_locks_seen[g_nlocks++] = m; }
void stub_exit_critical(portMUX_TYPE *m) { (void)m; }
void *heap_caps_malloc(size_t n, uint32_t caps) {
    (void)caps; void *p = malloc(n);
    for (int i = 0; i < 64; i++) if (!g_live[i]) { g_live[i] = p; break; }
    return p;
}
void heap_caps_free(void *p) {
    if (!p) return;
    for (int i = 0; i < 64; i++) if (g_live[i] == p) { g_live[i] = NULL; free(p); return; }
    g_bad_free++;   /* freed twice, or never allocated here */
}
TickType_t xTaskGetTickCount(void) { return g_tick; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &g_task_id; }
char *pcTaskGetName(TaskHandle_t t) { (void)t; return g_task_name; }
TaskHandle_t xTaskGetHandle(const char *n) { (void)n; return NULL; }
BaseType_t xTaskNotifyGive(TaskHandle_t t) { (void)t; return pdTRUE; }
uint32_t ulTaskNotifyTake(BaseType_t c, TickType_t t) { (void)c; g_tick += t; return 0; }
void vTaskDelay(TickType_t t) { g_tick += t; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { struct stub_q *q = calloc(1, sizeof *q); q->depth = 1; return q; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) {
    if (s->count) { s->count--; return pdTRUE; }
    if (t != portMAX_DELAY) g_tick += t;
    return pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { s->given++; if (s->count) return pdFALSE; s->count = 1; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { g_deletes++; free(s); }
QueueHandle_t xQueueCreate(UBaseType_t d, UBaseType_t i) { struct stub_q *q = calloc(1, sizeof *q); q->depth = (int)d; q->item = (int)i; return q; }
BaseType_t xQueueReceive(void *qq, void *out, TickType_t t) {
    struct stub_q *q = qq;
    if (q->count) { memcpy(out, q->buf, q->item); q->count--; memmove(q->buf, q->buf + q->item, q->count * q->item); return pdTRUE; }
    g_tick += t; return pdFALSE;
}
BaseType_t xQueueSend(void *qq, const void *it, TickType_t t) {
    (void)t; struct stub_q *q = qq;
    if (q->count >= q->depth) return pdFALSE;
    memcpy(q->buf + q->count * q->item, it, q->item); q->count++; return pdTRUE;
}
BaseType_t xQueueReset(void *qq) { ((struct stub_q *)qq)->count = 0; return pdTRUE; }
esp_err_t tinyusb_driver_install(const tinyusb_config_t *c) {
    g_installs++; g_inst_dev = c->device_descriptor; g_inst_cfg = c->configuration_descriptor; g_connected = 1; return ESP_OK;
}
esp_err_t tinyusb_driver_uninstall(void) { g_uninstalls++; g_inst_dev = NULL; g_inst_cfg = NULL; return ESP_OK; }
void tud_connect(void) { g_connected = 1; }
void tud_disconnect(void) { g_connected = 0; }
bool tud_mounted(void) { return true; }
bool tud_control_xfer(uint8_t rh, tusb_control_request_t const *r, void *b, uint16_t l) { (void)rh; (void)r; (void)b; (void)l; return true; }
bool tud_hid_report(uint8_t id, void const *r, uint16_t l) { (void)id; (void)r; (void)l; return true; }
bool tud_msc_set_sense(uint8_t lun, uint8_t k, uint8_t a, uint8_t q) { (void)lun; (void)q; g_sense_key = k; g_sense_asc = a; return true; }
bool espm_registry_should_exit(void) { return g_exit_after_feeds >= 0 && g_feeds >= g_exit_after_feeds; }
void espm_registry_resource_set(TaskHandle_t t, uint32_t f) { (void)t; (void)f; }
int espm_registry_list(espm_registry_entry_t *e, int max) {
    int n = g_reg_n < max ? g_reg_n : max; memcpy(e, g_reg, n * sizeof *e); return n;
}
espm_err_t __real_espm_syscall_init(espm_sys_t *s) { (void)s; return ESPM_OK; }
static void feed(void) { g_feeds++; }

/* ---- helpers ------------------------------------------------------------ */
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("    FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
static void as(const char *name) { snprintf(g_task_name, sizeof g_task_name, "%s", name); }
static const uint8_t RD10[10] = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0xC0, 0xC0 };
static const uint8_t RD20[20] = { 0x05, 0x01, 0x09, 0x06, 0xA1, 0x01 };
static const uint8_t DEV18[18] = { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0, 1, 1, 2, 3, 1 };
static const uint8_t CFG18[18] = { 9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 0xFF, 0, 0, 0 };
static uint16_t hid_rlen(void) { return (uint16_t)(s_cfg_desc_hid[25] | (s_cfg_desc_hid[26] << 8)); }

/* ---- cases -------------------------------------------------------------- */
static void t_hid_second_owner(void) {
    espm_usb_hid_report_desc_t a = { RD10, sizeof RD10 }, b = { RD20, sizeof RD20 };
    as("mod_a"); CHECK(usb_dev_config_impl(NULL, USB_CLASS_HID) == USB_OK, "config A");
    CHECK(usb_hid_add_impl(&a) == USB_OK, "hid_add A");
    CHECK(w_usb_dev_start() == USB_OK, "start A");
    espm_usb_detach_on_teardown("mod_a");
    as("mod_b"); CHECK(usb_dev_config_impl(NULL, USB_CLASS_HID) == USB_OK, "config B");
    CHECK(w_usb_dev_start() == USB_ERR_NOT_READY, "B starts HID on A's report descriptor");
    CHECK(usb_hid_add_impl(&b) == USB_OK, "hid_add B refused after A's teardown");
    CHECK(w_usb_dev_start() == USB_OK, "start B");
    CHECK(hid_rlen() == sizeof RD20, "wReportDescriptorLength %u, want %u (B's)", hid_rlen(), (unsigned)sizeof RD20);
}
static void t_kill_raw_then_msc(void) {
    as("mod_a"); usb_dev_config_impl(NULL, 0);
    CHECK(usb_raw_mode_impl(1) == USB_OK, "raw_mode A");
    CHECK(usb_raw_set_descriptors_impl(DEV18, 18, CFG18, 18, NULL, NULL, 0) == USB_OK, "set A");
    CHECK(w_usb_dev_start() == USB_OK, "start A");
    CHECK(g_inst_cfg == s_raw_cfg_desc, "A installed raw");
    espm_usb_detach_on_teardown("mod_a");               /* kill: no force_shutdown */
    as("mod_b"); usb_dev_config_impl(NULL, USB_CLASS_MSC);
    CHECK(usb_msc_add_impl(64, 512) == USB_OK, "msc_add B");
    CHECK(w_usb_dev_start() == USB_OK, "start B");
    CHECK(g_inst_cfg == s_cfg_desc_msc, "host is served %s config descriptor, want B's MSC one",
          g_inst_cfg == s_raw_cfg_desc ? "A's raw" : "another");
    CHECK(g_inst_dev == &s_dev_desc, "device descriptor is not B's");
}
static void t_stop_then_other_class(void) {
    espm_usb_hid_report_desc_t a = { RD10, sizeof RD10 };
    as("mod_a"); usb_dev_config_impl(NULL, USB_CLASS_HID); usb_hid_add_impl(&a); w_usb_dev_start();
    usb_dev_stop_impl();
    as("mod_b"); usb_dev_config_impl(NULL, USB_CLASS_MSC); usb_msc_add_impl(64, 512);
    CHECK(w_usb_dev_start() == USB_OK, "start B");
    CHECK(g_inst_cfg == s_cfg_desc_msc, "B enumerates with A's HID configuration");
}
static void t_raw_mode_after_kill(void) {
    as("mod_a"); usb_dev_config_impl(NULL, 0); w_usb_dev_start();
    espm_usb_detach_on_teardown("mod_a");
    as("mod_b"); usb_dev_config_impl(NULL, 0);
    CHECK(usb_raw_mode_impl(1) == USB_OK, "raw_mode refused for every module after the first install");
}
static void t_short_dev_desc(void) {
    static const uint8_t DEV8[8] = { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11 };
    as("mod_a"); usb_dev_config_impl(NULL, 0);
    usb_raw_set_descriptors_impl(DEV18, 18, CFG18, 18, NULL, NULL, 0);
    espm_usb_detach_on_teardown("mod_a");
    as("mod_b"); usb_dev_config_impl(NULL, 0);
    CHECK(usb_raw_set_descriptors_impl(DEV8, 8, CFG18, 18, NULL, NULL, 0) == USB_OK, "set B");
    int stale = 0; for (int i = 8; i < 18; i++) stale |= s_raw_dev_desc[i];
    CHECK(!stale, "bytes 8..17 of B's device descriptor are A's");
    CHECK(usb_raw_set_descriptors_impl(DEV18, 18, NULL, 0, NULL, NULL, 0) == USB_OK,
          "a loaded module cannot change its descriptors");
}
static void t_raw_strings(void) {
    const uint8_t s1[4] = { 4, 3, 'A', 0 }; const uint8_t *sp[1] = { s1 }; size_t sl[1] = { 4 };
    as("mod_a"); usb_dev_config_impl(NULL, 0);
    CHECK(usb_raw_set_descriptors_impl(DEV18, 18, CFG18, 18, sp, sl, 1) == USB_ERR_NOT_READY,
          "string descriptors accepted (USB_OK) but never served");
}
static void t_poll_setup_feeds(void) {
    espm_usb_setup_t pkt;
    s_watchdog_feed = feed;
    as("mod_a"); usb_dev_config_impl(NULL, 0); usb_raw_mode_impl(1); w_usb_dev_start();
    TickType_t t0 = g_tick;
    CHECK(usb_raw_poll_setup_impl(&pkt, 60000) == USB_ERR_TIMEOUT, "rc");
    CHECK(g_feeds >= 60000 / 40, "watchdog fed %d times over a 60 s wait", g_feeds);
    CHECK(g_tick - t0 >= 60000 && g_tick - t0 < 60100, "waited %u ticks", (unsigned)(g_tick - t0));
    g_feeds = 0; g_exit_after_feeds = 3; t0 = g_tick;
    usb_raw_poll_setup_impl(&pkt, 60000);
    CHECK(g_tick - t0 <= 200, "stop pending: still waited %u ticks", (unsigned)(g_tick - t0));
    g_exit_after_feeds = -1; t0 = g_tick;
    usb_raw_poll_setup_impl(&pkt, 0xFFFFFFFFu);
    CHECK(g_tick - t0 >= 0x7FFFFFFFu / 2, "timeout 0xFFFFFFFF ms wrapped to %u ticks", (unsigned)(g_tick - t0));
}
static void t_endpoint_read(void) {
    uint8_t buf[64];
    s_watchdog_feed = feed;
    as("mod_a"); usb_dev_config_impl(NULL, 0); w_usb_dev_start();
    TickType_t t0 = g_tick;
    int rc = usb_raw_endpoint_read_impl(0x01, buf, sizeof buf, 30000);
    CHECK(rc == USB_ERR_NOT_READY, "rc %d, want NOT_READY with no vendor class driver", rc);
    CHECK(g_tick - t0 < 100, "waited %u ticks for data that cannot come", (unsigned)(g_tick - t0));
}
static void t_scsi(void) {
    uint8_t cmd[16] = { 0x35 }, buf[64];
    memset(buf, 0xEE, sizeof buf);
    CHECK(tud_msc_scsi_cb(0, cmd, buf, sizeof buf) < 0, "SYNCHRONIZE CACHE answered GOOD");
    CHECK(g_sense_key == SCSI_SENSE_ILLEGAL_REQUEST && g_sense_asc == 0x20, "sense %u/%u", g_sense_key, g_sense_asc);
    cmd[0] = 0x5A;
    int32_t n = tud_msc_scsi_cb(0, cmd, buf, sizeof buf);
    CHECK(n == 8, "MODE SENSE(10) length %d, want 8", (int)n);
    CHECK(buf[0] == 0 && buf[1] == 6, "mode data length %u, want 6", (buf[0] << 8) | buf[1]);
    CHECK(buf[3] & 0x80, "read-only device without the write-protect bit");
    CHECK(usb_msc_add_impl(0, 512) == USB_ERR_PARAM, "msc_add(0 blocks) accepted");
}
static void t_detach_wakes_reader(void) {
    as("mod_a"); usb_dev_config_impl(NULL, USB_CLASS_MSC); usb_msc_add_impl(64, 512); w_usb_dev_start();
    SemaphoreHandle_t r = s_msc_ready_sem;
    int before = r->given;
    espm_usb_detach_on_teardown("mod_a");
    CHECK(s_msc_stopping, "detach leaves a waiting read10 to its 5 s budget");
    CHECK(r->given > before, "detach does not give ready_sem");
}
static void t_stop_keeps_sems_and_frees_once(void) {
    as("mod_a"); usb_dev_config_impl(NULL, USB_CLASS_MSC); usb_msc_add_impl(64, 512); w_usb_dev_start();
    espm_usb_detach_on_teardown("mod_a");            /* stash the cache */
    as("mod_b"); usb_dev_config_impl(NULL, USB_CLASS_MSC);
    usb_dev_stop_impl();                              /* no cache, a stash */
    CHECK(g_deletes == 0, "stop deleted %d semaphore(s) a waiter may hold", g_deletes);
    as("mod_c"); usb_dev_config_impl(NULL, USB_CLASS_MSC);
    usb_msc_add_impl(64, 512);
    CHECK(g_bad_free == 0, "%d double free(s) of the MSC cache", g_bad_free);
    usb_dev_stop_impl();
    CHECK(usb_msc_set_block_impl(0, "x", 1) == USB_ERR_NOT_CONFIGURED, "set_block after stop");
}
static void t_clear_takes_ctrl_lock(void) {
    as("mod_a"); usb_dev_config_impl(NULL, 0);
    g_nlocks = 0;
    espm_usb_detach_on_teardown("mod_a");
    int seen = 0; for (int i = 0; i < g_nlocks; i++) seen |= g_locks_seen[i] == &s_raw_ctrl_mux;
    CHECK(seen, "teardown resets the control count without s_raw_ctrl_mux");
}
static void t_owner_from_worker(void) {             /* owner identity from a command handler */
    snprintf(g_reg[0].name, sizeof g_reg[0].name, "usbraw");
    g_reg[0].task = (TaskHandle_t)0x1234; g_reg[0].borrower = &g_task_id; g_reg_n = 1;
    as("espm_cmdw"); CHECK(usb_dev_config_impl(NULL, 0) == USB_OK, "config from handler");
    espm_usb_detach_on_teardown("usbraw");
    g_reg_n = 0;
    as("mod_b");
    CHECK(usb_dev_config_impl(NULL, 0) == USB_OK, "USB still owned after its owner's teardown");
}
static void t_console_warning(void) {
    as("mod_a"); usb_dev_config_impl(NULL, 0); g_logw = 0;
    w_usb_dev_start();
    CHECK(g_logw > 0 && strstr(g_last_logw, "console"), "console taken without a word");
}

static const struct { const char *id; void (*fn)(void); } cases[] = {
    { "second HID owner",            t_hid_second_owner },
    { "killed raw owner, then MSC",  t_kill_raw_then_msc },
    { "stop, then another class",    t_stop_then_other_class },
    { "raw mode after a kill",       t_raw_mode_after_kill },
    { "short device descriptor",     t_short_dev_desc },
    { "raw strings refused",         t_raw_strings },
    { "poll_setup sliced",           t_poll_setup_feeds },
    { "endpoint_read not wired",     t_endpoint_read },
    { "SCSI replies",                t_scsi },
    { "detach wakes read10",         t_detach_wakes_reader },
    { "stop: sems kept, one free",   t_stop_keeps_sems_and_frees_once },
    { "clear under ctrl lock",       t_clear_takes_ctrl_lock },
    { "owner set from a handler",    t_owner_from_worker },
    { "console warning",             t_console_warning },
};

int main(void)
{
    int bad = 0, n = (int)(sizeof cases / sizeof cases[0]);
    for (int i = 0; i < n; i++) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) { cases[i].fn(); fflush(stdout); _exit(fails ? 1 : 0); }
        int st = 0; waitpid(pid, &st, 0);
        int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        printf("%s  %s%s\n", ok ? "PASS" : "FAIL", cases[i].id, WIFSIGNALED(st) ? " (crashed)" : "");
        bad += !ok;
    }
    printf("%d/%d passed\n", n - bad, n);
    return bad ? 1 : 0;
}
