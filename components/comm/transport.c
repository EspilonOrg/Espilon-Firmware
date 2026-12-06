/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * transport.c - Shared TCP transport layer
 *
 * Transport-agnostic: works over WiFi, GPRS/PPP, or any lwIP interface.
 * wifi.c and gprs.c each bring up their network interface, then start
 * tcp_client_task() once an IP address is available.
 */
#include <string.h>
#include <stdlib.h>
#include <errno.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "mbedtls/platform_util.h"

#include "transport.h"
#include "com.h"
#include "messages.h"
#include "crypto.h"
#include "nvs_config.h"
#include "log_utils.h"
#include "wifi.h"
#include "loader.h"
#include "frame_limits.h"

static const char *TAG = "c3po";

/* Capability byte of the message-2 "E2" trailer: bit0 = protocol v2. */
#define ESPILON_PROTO_CAP_V2  0x01

/* Largest seal overhead: v1 random-nonce layout nonce[12] || ct || tag[16]. */
#define SEAL_MAX_OVERHEAD     C3PO_SEAL_MAX_OVERHEAD

/* ── Shared socket state ─────────────────────────────────────────────────── */

int               sock       = -1;
SemaphoreHandle_t sock_mutex = NULL;
volatile bool     g_c3po_connected = false;

/* ── RX buffer (reset on every new connection) ───────────────────────────── */

/* Derived from the largest Command the protocol allows (frame_limits.h), not
 * a round number: at 4096 a Command within c3po.options' limits (about 4.4 KB
 * as a base64 line) was dropped as oversized. */
#define RX_BUF_SIZE      C3PO_RX_BUF_SIZE
#define RX_TIMEOUT_S     10
#define RECONNECT_DELAY_MS 5000
/* WiFi can stay associated (no WIFI_EVENT_STA_DISCONNECTED) while the route
 * to the c3po server is dead (e.g. errno 113/EHOSTUNREACH after an ISP/router
 * hiccup); wifi_reconnect_cb()'s backoff/restart, driven by the disconnect
 * event only, never runs then. When this many connect failures have been
 * proven route failures by route_is_dead(), force a WiFi reconnect. A server
 * that is merely down answers with a fast RST while the WiFi path is fine,
 * and bouncing WiFi there only costs a reassociation, so those failures never
 * count. */
#define TCP_FAIL_RESET_THRESHOLD 6

/* The counter above decides when to escalate by diagnosing the cause, and that
 * only works while the cause is knowable. It is not: lwip returns EAI_FAIL for
 * every resolver outcome, so a DNS timeout over a dead route is indistinguishable
 * from a name that genuinely does not exist. Classified as a resolver problem,
 * it resets the counter, and the one failure mode this whole mechanism exists
 * for - associated, no disconnect event, route dead - stops being recovered.
 *
 * So escalation no longer depends on naming the cause. Whatever the reason, if
 * no management connection has succeeded for this long, force the reconnect.
 * The counter above stays as a fast path for when the diagnosis IS confident;
 * this is the guarantee underneath it, and it covers the failure modes nobody
 * has enumerated yet.
 *
 * The cost, stated plainly: a server legitimately down this long now bounces
 * WiFi too, which carries a reassociation penalty for nothing. Five minutes
 * sits well above a server restart or a DNS hiccup, and one bounce every five
 * minutes is cheap next to a board that never comes back without a hand on it. */
#define TCP_NO_SUCCESS_CEILING_MS (5 * 60 * 1000)

typedef enum {
    C2_CONN_OK = 0,        /* connected */
    C2_CONN_REFUSED,       /* server unreachable, link fine - keep WiFi */
    C2_CONN_ROUTE_DEAD,    /* route or network provably unreachable */
    C2_CONN_RESOLVE_FAIL,  /* server name did not resolve - link is fine, keep WiFi */
} c3po_conn_result_t;

static uint8_t s_rx_buf[RX_BUF_SIZE];
static size_t  s_rx_buf_len = 0;
/* Set when an oversized frame (longer than RX_BUF_SIZE) has been seen and we
 * are skipping input until the next newline. Persists across tcp_rx_loop()
 * calls so each call does at most ONE lwip_recv() and then returns, instead of
 * spinning an internal loop that would starve the core-0 idle task and trip
 * the task watchdog. Cleared on resync (newline found) and on reconnection. */
static bool    s_rx_discarding = false;

/*
 * Does this errno prove the ROUTE is dead, as opposed to the server being
 * unreachable over a healthy link?
 *
 * An allow-list, and a short one, because the two mistakes do not cost the
 * same. Calling a healthy link dead bounces the WiFi - deauth, reassociation,
 * a gap of seconds - and it repeats for as long as the server stays down.
 * Calling a dead route "server down" only delays the bounce, because
 * TCP_NO_SUCCESS_CEILING_MS escalates on the OUTCOME regardless of the cause.
 * So the fast path may only fire when the diagnosis is certain; everything
 * doubtful falls through to the ceiling, which is there for exactly that.
 *
 * Never test for ECONNREFUSED here: lwIP does not produce it. Its whole errno
 * mapping is err_to_errno_table in lwip/src/api/err.c, and that entry is not
 * in it. A RST during connect() is ERR_RST, which maps to ECONNRESET (104):
 * with WiFi associated, an IP held and nothing listening on the server port,
 * every connect() fails with 104 while the link is fine.
 *
 * ETIMEDOUT is deliberately NOT here. A SYN that goes unanswered looks the
 * same whether the route is dead or a firewall is dropping it, and an ambiguous
 * case belongs on the slow path.
 */
static inline bool route_is_dead(int e)
{
    return e == EHOSTUNREACH ||   /* 113, ERR_RTE - no route to host  */
           e == ENETUNREACH  ||   /* 101 - no route to the network    */
           e == ENETDOWN     ||   /* 100 - the interface is down      */
           e == EHOSTDOWN;        /* 112 - the host is down           */
}

/* ── Liveness: c3po_task is watched by the task watchdog ─────────────────── */
/*
 * The task watchdog (configs/base: 60 s, panic) used to watch the idle tasks
 * only. A task blocked forever on a lock leaves the idle task running, so a
 * deadlock tripped nothing: on the bench a classic stayed silent for 22 min,
 * no panic, no reset. This task is the one that must always
 * progress - it reads every frame and runs the static commands, mod_stop and
 * mod_purge included - so it subscribes, and feeds at every return from a
 * BOUNDED wait: a recv (SO_RCVTIMEO), a frame handled, a step of the
 * reconnect loop, the resolver, a byte of the handshake, a partial write.
 * It never feeds across a lock that does not move: sock_mutex, which another
 * task may hold for long, is fed across only while its holder writes
 * (sock_lock), and every other lock is a plain portMAX_DELAY take. Sixty
 * seconds without coming back from any of those waits is a lock that will
 * not be given back: the watchdog panics, the panic reboots, and the boot
 * log names the task watchdog (espilon.c).
 *
 * Long work does not run here, and is not watched. Module command handlers
 * run on espm_cmdw (process.c), which is not subscribed: a scan, a ping or a
 * modem exchange is bounded by that worker's own deadline, never by this
 * watchdog. An OTA downloads on ota_task and a module loads on load_task,
 * neither subscribed. The longest legitimate gap between two feeds here is a
 * resolver failure (DNS_MAX_RETRIES 4 on up to 3 servers, about 7 s each) or
 * an unanswered connect (CONFIG_LWIP_TCP_SYNMAXRTX 12 SYNs, 1.5 s apart, no
 * backoff in SYN_SENT), about 21 s each, with a feed between the two.
 */
#if CONFIG_ESP_TASK_WDT_EN
static TaskHandle_t s_watched;   /* c3po_task once subscribed, else NULL */
#endif

static void liveness_subscribe(void)
{
#if CONFIG_ESP_TASK_WDT_EN
    esp_err_t err = esp_task_wdt_add(NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "task watchdog subscription failed (%s): a deadlock here "
                      "will not reset the board", esp_err_to_name(err));
        return;
    }
    __atomic_store_n(&s_watched, xTaskGetCurrentTaskHandle(), __ATOMIC_RELAXED);
    ESP_LOGI(TAG, "c3po_task watched by the task watchdog (%d s)",
             CONFIG_ESP_TASK_WDT_TIMEOUT_S);
#endif
}

/* Shared paths call this too (net_send runs on every task that replies), and
 * only c3po_task may feed: esp_task_wdt_reset() from a task that is not
 * subscribed fails, and logs an error each time. */
static inline void liveness_feed(void)
{
#if CONFIG_ESP_TASK_WDT_EN
    TaskHandle_t w = __atomic_load_n(&s_watched, __ATOMIC_RELAXED);
    if (w && w == xTaskGetCurrentTaskHandle())
        esp_task_wdt_reset();
#endif
}

/*
 * Every lwip_write return in net_send, on any task: proof that whoever holds
 * sock_mutex is alive, even when it holds it for long.
 */
static uint32_t s_sock_moves;

/*
 * Every portMAX_DELAY take of sock_mutex in this file. On any task but
 * c3po_task, exactly that. On c3po_task the wait is cut in one-second slices,
 * and the watchdog is fed between two slices only if a writer moved
 * meanwhile. A module streaming over a saturated link can keep the lock busy
 * for minutes - every writer is a module or work task, below c3po_task
 * (comm_prio.h), yet on a single core a writer that holds the lock across
 * slow writes keeps it busy - and that is contention, not a deadlock:
 * no reset. A holder that never writes again, a task deleted inside
 * net_send, is the deadlock: no feed, and the watchdog fires.
 */
static void sock_lock(void)
{
#if CONFIG_ESP_TASK_WDT_EN
    TaskHandle_t w = __atomic_load_n(&s_watched, __ATOMIC_RELAXED);
    if (w && w == xTaskGetCurrentTaskHandle()) {
        uint32_t seen = __atomic_load_n(&s_sock_moves, __ATOMIC_RELAXED);
        while (xSemaphoreTake(sock_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
            uint32_t now = __atomic_load_n(&s_sock_moves, __ATOMIC_RELAXED);
            if (now != seen) {
                seen = now;
                esp_task_wdt_reset();
            }
        }
        return;
    }
#endif
    xSemaphoreTake(sock_mutex, portMAX_DELAY);
}

/* ── Socket helpers ──────────────────────────────────────────────────────── */

/* True once the socket carries an authenticated session (or, without
 * CONFIG_C2_VERIFY_SERVER, once it is connected and announced). Until then
 * only the handshake line goes out: a frame from any other task would reach
 * a peer that has not proved it holds the key. Under sock_mutex. */
static bool s_session_open = false;

static void close_c3po_socket(int fd)
{
    if (fd < 0) return;
    sock_lock();
    if (sock == fd) {
        lwip_close(fd);
        sock = -1;
        s_session_open = false;
    }
    xSemaphoreGive(sock_mutex);
}

void net_close(void)
{
    sock_lock();
    if (sock >= 0) {
        lwip_shutdown(sock, SHUT_RDWR);
        lwip_close(sock);
        sock = -1;
        s_session_open = false;
    }
    xSemaphoreGive(sock_mutex);
}

static bool net_send_on(const void *buf, size_t len, bool handshake)
{
    sock_lock();

    if (sock < 0) {
        xSemaphoreGive(sock_mutex);
        ESP_LOGE(TAG, "net_send: socket not connected");
        return false;
    }
    if (!s_session_open && !handshake) {
        xSemaphoreGive(sock_mutex);
        ESP_LOGW(TAG, "net_send: no session yet, frame dropped");
        return false;
    }

    const uint8_t *p = (const uint8_t *)buf;
    bool ok = true;
    while (len > 0) {
        int sent = lwip_write(sock, p, len);
        __atomic_add_fetch(&s_sock_moves, 1, __ATOMIC_RELAXED);   /* sock_lock() */
        if (sent <= 0) {
            ESP_LOGE(TAG, "net_send: lwip_write failed");
            lwip_close(sock);
            sock = -1;
            s_session_open = false;
            ok = false;
            break;
        }
        p   += sent;
        len -= sent;
        /* Bytes left: progress, even over a link slow enough to make a burst
         * of replies outlast the watchdog. A no-op on any other task. */
        liveness_feed();
    }

    xSemaphoreGive(sock_mutex);
    return ok;
}

bool net_send(const void *buf, size_t len)
{
    return net_send_on(buf, len, false);
}

/* SO_SNDTIMEO is RX_TIMEOUT_S (tcp_connect): one lwip_write blocked on a full
 * TCP window holds sock_mutex that long at most. Derived here, next to it, so
 * the two cannot drift apart. */
#define NET_SEND_LOCK_WAIT_MS ((RX_TIMEOUT_S + 2) * 1000)

bool net_send_lock(void)
{
    if (!sock_mutex) return false;
    return xSemaphoreTake(sock_mutex, pdMS_TO_TICKS(NET_SEND_LOCK_WAIT_MS)) == pdTRUE;
}

void net_send_unlock(void)
{
    xSemaphoreGive(sock_mutex);
}

/*
 * Seal one application message and write it as one base64 line, all under
 * sock_mutex. The send counter is assigned inside crypto_seal, so holding the
 * lock across seal-and-write is what guarantees the counter order equals the
 * wire order when several tasks reply at once. If no session is open,
 * nothing is sealed and the counter does not advance.
 */
bool net_send_sealed(const void *plain, size_t plain_len)
{
    if (!plain || plain_len == 0) return false;

    /* Worst-case overhead is the v1 random-nonce layout (28); v2 is 24. */
    size_t   cap    = plain_len + SEAL_MAX_OVERHEAD;
    uint8_t *sealed = malloc(cap);
    if (!sealed) { ESP_LOGE(TAG, "net_send_sealed: OOM"); return false; }

    sock_lock();

    if (sock < 0 || !s_session_open) {
        xSemaphoreGive(sock_mutex);
        free(sealed);
        ESP_LOGW(TAG, "net_send_sealed: no session, frame dropped");
        return false;
    }

    int n = crypto_seal((const uint8_t *)plain, plain_len, sealed, cap);
    if (n < 0) {
        xSemaphoreGive(sock_mutex);
        free(sealed);
        ESP_LOGE(TAG, "net_send_sealed: seal failed");
        return false;
    }

    char *b64 = base64_encode(sealed, (size_t)n);
    free(sealed);
    if (!b64) {
        xSemaphoreGive(sock_mutex);
        ESP_LOGE(TAG, "net_send_sealed: base64 failed");
        return false;
    }

    size_t blen  = strlen(b64);
    char  *line  = realloc(b64, blen + 2);
    if (!line) {
        xSemaphoreGive(sock_mutex);
        free(b64);
        return false;
    }
    line[blen]     = '\n';
    line[blen + 1] = '\0';

    const uint8_t *p    = (const uint8_t *)line;
    size_t         left = blen + 1;
    bool           ok   = true;
    while (left > 0) {
        int written = lwip_write(sock, p, left);
        __atomic_add_fetch(&s_sock_moves, 1, __ATOMIC_RELAXED);   /* sock_lock() */
        if (written <= 0) {
            ESP_LOGE(TAG, "net_send_sealed: lwip_write failed");
            lwip_close(sock);
            sock = -1;
            s_session_open = false;
            ok = false;
            break;
        }
        p    += written;
        left -= (size_t)written;
        liveness_feed();
    }

    xSemaphoreGive(sock_mutex);
    free(line);
    return ok;
}

/* ── TCP connect ─────────────────────────────────────────────────────────── */

static c3po_conn_result_t tcp_connect(void)
{
    const nvs_config_t *nvcfg    = nvs_config_get();
    const char         *srv_ip   = nvcfg && nvcfg->c3po_server[0] ? nvcfg->c3po_server : CONFIG_SERVER_IP;
    uint16_t            srv_port = nvcfg && nvcfg->c3po_port       ? nvcfg->c3po_port   : CONFIG_SERVER_PORT;

    /* The configured server may be a dotted quad or a DNS name. inet_addr()
     * only parses the former and answers INADDR_NONE for the latter, so fall
     * back to the resolver. Resolution happens on EVERY attempt on purpose:
     * caching it at boot would pin the first answer, and an A record that
     * changes is the whole reason for allowing a name. */
    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port   = htons(srv_port),
    };

    in_addr_t literal = inet_addr(srv_ip);
    if (literal != INADDR_NONE) {
        server_addr.sin_addr.s_addr = literal;
    } else {
        struct addrinfo  hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
        struct addrinfo *res   = NULL;

        if (getaddrinfo(srv_ip, NULL, &hints, &res) != 0 || res == NULL) {
            /* A resolver failure says nothing reliable about the link: lwIP
             * returns EAI_FAIL for a genuinely bad name and for a timeout on
             * a dead route alike. So it does not drive the fast path, which
             * exists for a diagnosis it is confident about.
             *
             * It does NOT follow that nothing should escalate. An earlier
             * version of this comment argued exactly that, and the code that
             * went with it meant wifi_force_reconnect() was never reached on
             * the scenario the threshold exists for. The escalation now hangs
             * off the outcome instead - see TCP_NO_SUCCESS_CEILING_MS - so
             * this branch holding off the counter costs nothing. */
            ESP_LOGW(TAG, "could not resolve '%s'", srv_ip);
            if (res) freeaddrinfo(res);
            return C2_CONN_RESOLVE_FAIL;
        }
        server_addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
        ESP_LOGI(TAG, "resolved %s -> %s", srv_ip, inet_ntoa(server_addr.sin_addr));
    }
    /* The resolver came back. The connect below is the other long wait. */
    liveness_feed();

    int new_sock = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (new_sock < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return C2_CONN_REFUSED;   /* local error, not a route problem */
    }

    if (lwip_connect(new_sock,
                     (struct sockaddr *)&server_addr,
                     sizeof(server_addr)) != 0) {
        int e = errno;
        lwip_close(new_sock);
        if (route_is_dead(e)) {
            ESP_LOGE(TAG, "connect() failed, no route to %s (errno=%d)", srv_ip, e);
            return C2_CONN_ROUTE_DEAD;
        }
        ESP_LOGW(TAG, "connect() failed, server unreachable (errno=%d) - "
                      "link looks fine, not touching WiFi", e);
        return C2_CONN_REFUSED;
    }

    struct timeval tv = { .tv_sec = RX_TIMEOUT_S, .tv_usec = 0 };
    lwip_setsockopt(new_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(new_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    int keep = 1, keep_idle = 180, keep_intvl = 30, keep_cnt = 4;
    lwip_setsockopt(new_sock, SOL_SOCKET,  SO_KEEPALIVE,  &keep,       sizeof(keep));
    lwip_setsockopt(new_sock, IPPROTO_TCP, TCP_KEEPIDLE,  &keep_idle,  sizeof(keep_idle));
    lwip_setsockopt(new_sock, IPPROTO_TCP, TCP_KEEPINTVL, &keep_intvl, sizeof(keep_intvl));
    lwip_setsockopt(new_sock, IPPROTO_TCP, TCP_KEEPCNT,   &keep_cnt,   sizeof(keep_cnt));

    sock_lock();
    sock = new_sock;
    s_session_open = false;
    xSemaphoreGive(sock_mutex);

    ESP_LOGI(TAG, "Connected to %s:%d", srv_ip, srv_port);
    return C2_CONN_OK;
}

/* ── Silent handshake ────────────────────────────────────────────────────── */

#ifdef CONFIG_C2_VERIFY_SERVER

#define SERVER_NONCE_LEN 32

/* Whole handshake, both lines: a peer that sends one byte per receive
 * timeout cannot hold c3po_task longer than this plus one RX_TIMEOUT_S. */
#define HANDSHAKE_DEADLINE_MS 30000

static bool _recv_line(int s, uint8_t *buf, size_t buf_size, size_t *out_len,
                       TickType_t deadline)
{
    size_t pos = 0;
    while (pos < buf_size - 1) {
        uint8_t c;
        int r = lwip_recv(s, &c, 1, 0);
        if (r <= 0) return false;
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
            ESP_LOGE(TAG, "handshake: deadline passed");
            return false;
        }
        liveness_feed();   /* a byte came: a slow peer is not a deadlock */
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    *out_len = pos;
    return pos > 0;
}

static bool server_verify(void)
{
    sock_lock();
    int s = sock;
    xSemaphoreGive(sock_mutex);
    if (s < 0) return false;

    /* Fresh attempt: never trust a previous session's key to bootstrap this one */
    crypto_session_reset();
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(HANDSHAKE_DEADLINE_MS);

    /* 1. Read server nonce */
    uint8_t rx_buf[256];
    size_t  rx_len = 0;
    if (!_recv_line(s, rx_buf, sizeof(rx_buf), &rx_len, deadline)) {
        ESP_LOGE(TAG, "handshake: no server nonce");
        return false;
    }

    size_t nonce_len = 0;
    char *nonce_raw = base64_decode((char *)rx_buf, &nonce_len);
    if (!nonce_raw || nonce_len != SERVER_NONCE_LEN) {
        ESP_LOGE(TAG, "handshake: bad server nonce (len=%u)", (unsigned)nonce_len);
        free(nonce_raw);
        return false;
    }

    /* Our own challenge: proves to us that whoever answers is live right now,
     * not a captured-and-replayed exchange. */
    uint8_t device_nonce[SERVER_NONCE_LEN];
    esp_fill_random(device_nonce, sizeof(device_nonce));

    /* 2. Build and send identification:
     *   device_id '\0' server_nonce[32] device_nonce[32] || "E2" caps[1]
     * The "E2" || caps trailer advertises protocol v2 and is authenticated by
     * the AEAD, so a man in the middle cannot strip it (no silent downgrade). A
     * v1 server reads only 64 bytes after the NUL and ignores the trailer, so a
     * v2 device still identifies to a v1 server. */
    const char *did     = crypto_device_id();
    size_t      did_len = strlen(did) + 1;
    size_t      pay_len = did_len + SERVER_NONCE_LEN + SERVER_NONCE_LEN + 3;
    uint8_t     payload[64 + 2 * SERVER_NONCE_LEN + 3];

    if (pay_len > sizeof(payload)) {
        ESP_LOGE(TAG, "handshake: device_id too long");
        free(nonce_raw);
        return false;
    }
    memcpy(payload,               did,          did_len);
    memcpy(payload + did_len,     nonce_raw,     SERVER_NONCE_LEN);
    memcpy(payload + did_len + SERVER_NONCE_LEN, device_nonce, SERVER_NONCE_LEN);
    payload[did_len + 2 * SERVER_NONCE_LEN]     = 'E';
    payload[did_len + 2 * SERVER_NONCE_LEN + 1] = '2';
    payload[did_len + 2 * SERVER_NONCE_LEN + 2] = ESPILON_PROTO_CAP_V2;

    /* enc_buf is both the wire frame and the id_blob the v2 ACK commits to:
     * SHA256 over exactly these base64-decoded bytes must match on both sides. */
    uint8_t enc_buf[sizeof(payload) + SEAL_MAX_OVERHEAD];
    int enc_len = crypto_hs_seal(payload, pay_len, enc_buf, sizeof(enc_buf));
    mbedtls_platform_zeroize(payload, sizeof(payload));
    if (enc_len < 0) {
        ESP_LOGE(TAG, "handshake: encrypt failed");
        free(nonce_raw);
        return false;
    }

    char *id_b64 = base64_encode(enc_buf, (size_t)enc_len);
    if (!id_b64) { free(nonce_raw); return false; }

    /* One send for the line, newline included, as for every frame
     * (messages.c): another task's frame cannot land between the halves.
     * Until the session opens, net_send refuses every other frame, so this
     * line is the only one the peer gets before it has proved the key. */
    size_t id_n    = strlen(id_b64);
    char  *id_line = realloc(id_b64, id_n + 2);
    if (!id_line) { free(id_b64); free(nonce_raw); return false; }
    id_line[id_n]     = '\n';
    id_line[id_n + 1] = '\0';

    bool sent = net_send_on(id_line, id_n + 1, true);
    free(id_line);

    if (!sent) {
        ESP_LOGE(TAG, "handshake: send identification failed");
        free(nonce_raw);
        return false;
    }

    /* Derive the v2 session keys now so the v2 ACK (sealed under k_ack) can be
     * opened. No frame flows yet: s_session_open stays false until this
     * function returns true, so a later reset on the v1 fallback is harmless. */
    if (!crypto_session_begin_v2(device_nonce, (const uint8_t *)nonce_raw)) {
        ESP_LOGE(TAG, "handshake: v2 key derivation failed");
        free(nonce_raw);
        return false;
    }

    /* 3. Read and verify ACK. */
    if (!_recv_line(s, rx_buf, sizeof(rx_buf), &rx_len, deadline)) {
        ESP_LOGE(TAG, "handshake: no ACK");
        crypto_session_reset();
        free(nonce_raw);
        return false;
    }

    size_t ack_dec_len = 0;
    char *ack_dec = base64_decode((char *)rx_buf, &ack_dec_len);
    if (!ack_dec || ack_dec_len == 0) {
        ESP_LOGE(TAG, "handshake: bad ACK frame");
        crypto_session_reset();
        free(nonce_raw); free(ack_dec);
        return false;
    }

    /* v2 server: AEAD(k_ack, nonce 0) over "OK2" || SHA256(id_blob). */
    if (crypto_session_ack_verify_v2((const uint8_t *)ack_dec, ack_dec_len,
                                     enc_buf, (size_t)enc_len)) {
        free(ack_dec);
        free(nonce_raw);
        ESP_LOGI(TAG, "handshake: OK - server authenticated (v2)");
        return true;
    }

    /* Not a v2 ACK. The v2 keys staged above are now stale. */
    crypto_session_reset();

#ifdef CONFIG_ESPILON_PROTO_ALLOW_V1
    /* v1 server: ACK is AEAD(derived_key) over "OK:" server_nonce device_nonce.
     * Forgeable only by a holder of the per-device key: an outsider cannot force
     * it, but whoever can redirect this TCP connection can relay it to any
     * reachable v1 server that holds the key, and v1 has no replay protection,
     * one key for both directions and no module tunnel (see the ALLOW_V1 help).
     * A v2-only build (ALLOW_V1=n) rejects it. */
    uint8_t ack_plain[3 + 2 * SERVER_NONCE_LEN];
    int ack_plain_len = crypto_hs_open_v1((const uint8_t *)ack_dec, ack_dec_len,
                                          ack_plain, sizeof(ack_plain));
    free(ack_dec);

    if (ack_plain_len >= (int)(3 + 2 * SERVER_NONCE_LEN)
        && memcmp(ack_plain, "OK:", 3) == 0
        && memcmp(ack_plain + 3, nonce_raw, SERVER_NONCE_LEN) == 0
        && memcmp(ack_plain + 3 + SERVER_NONCE_LEN, device_nonce, SERVER_NONCE_LEN) == 0) {
        mbedtls_platform_zeroize(ack_plain, sizeof(ack_plain));
        if (!crypto_derive_session_key(device_nonce, (const uint8_t *)nonce_raw)) {
            ESP_LOGE(TAG, "handshake: v1 session key derivation failed");
            free(nonce_raw);
            return false;
        }
        free(nonce_raw);
        ESP_LOGW(TAG, "handshake: OK - server authenticated (v1 fallback)");
        return true;
    }
    mbedtls_platform_zeroize(ack_plain, sizeof(ack_plain));
#else
    free(ack_dec);
#endif

    ESP_LOGE(TAG, "handshake: ACK verification FAILED");
    free(nonce_raw);
    return false;
}

#endif /* CONFIG_C2_VERIFY_SERVER */

/* ── Frame dispatch ──────────────────────────────────────────────────────── */

static void handle_frame(const uint8_t *buf, size_t len)
{
    if (len == 0 || len >= RX_BUF_SIZE) {
        ESP_LOGW(TAG, "frame too large or empty (%d bytes), dropping", (int)len);
        return;
    }
    c3po_decode_and_exec((const char *)buf);
}

/* ── RX loop ─────────────────────────────────────────────────────────────── */

static bool tcp_rx_loop(void)
{
    sock_lock();
    int current_sock = sock;
    xSemaphoreGive(sock_mutex);

    if (current_sock < 0) return false;

    size_t space_available = sizeof(s_rx_buf) - s_rx_buf_len - 1;

    if (space_available == 0) {
        /* Buffer full with no complete line: frame exceeds RX_BUF_SIZE.
         * Drop it and skip input until the next newline. Bounded work per
         * call - we return to the caller so the outer vTaskDelay(1) runs and
         * the idle task is never starved. */
        if (!s_rx_discarding) {
            ESP_LOGW(TAG, "RX: oversized frame > %zu bytes dropped, resyncing",
                     sizeof(s_rx_buf) - 1);
            /* The request id is inside the dropped frame: the reply has none,
             * so the server at least sees an error instead of a silence. */
            msg_error(TAG, "frame over the protocol line cap dropped", NULL);
        }
        s_rx_discarding = true;
        s_rx_buf_len = 0;
        space_available = sizeof(s_rx_buf) - 1;   /* recompute: buffer now empty */
    }

    int received = lwip_recv(current_sock,
                             s_rx_buf + s_rx_buf_len,
                             space_available,
                             0);
    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
        ESP_LOGW(TAG, "RX error: errno=%d", errno);
        close_c3po_socket(current_sock);
        s_rx_buf_len = 0;
        return false;
    }
    if (received == 0) {
        /* Peer closed: we only reach here because space_available > 0, so this
         * is a real closure, not a spurious recv(0) return from a full buffer. */
        ESP_LOGW(TAG, "RX: peer closed connection");
        close_c3po_socket(current_sock);
        s_rx_buf_len = 0;
        return false;
    }

    s_rx_buf_len += (size_t)received;

    if (s_rx_discarding) {
        uint8_t *nl = memchr(s_rx_buf, '\n', s_rx_buf_len);
        if (nl) {
            /* Found the end of the oversized frame: keep the bytes AFTER it,
             * leave discard mode, fall through to normal line processing. */
            size_t after = (size_t)((s_rx_buf + s_rx_buf_len) - (nl + 1));
            if (after) memmove(s_rx_buf, nl + 1, after);
            s_rx_buf_len = after;
            s_rx_discarding = false;
        } else {
            /* Still no newline: drop this chunk, stay in discard mode,
             * return to caller (yields). Bounded: at most one recv per call. */
            s_rx_buf_len = 0;
            return true;
        }
    }

    uint8_t *p   = s_rx_buf;
    uint8_t *end = s_rx_buf + s_rx_buf_len;
    uint8_t *nl;

    while ((nl = (uint8_t *)memchr(p, '\n', (size_t)(end - p))) != NULL) {
        size_t line_len = (size_t)(nl - p);
        if (line_len > 0 && p[line_len - 1] == '\r')
            line_len--;
        if (line_len > 0) {
            p[line_len] = '\0';
            handle_frame(p, line_len);
            /* One buffer can hold many frames, each a static command run
             * right here: feed per command, not per recv. */
            liveness_feed();
            /* A frame that failed to authenticate closes the socket
             * (dispatch.c): stop feeding the rest of this buffer into a
             * reset-less channel, let the outer loop reconnect. */
            if (sock < 0) {
                s_rx_buf_len = 0;
                return false;
            }
        }
        p = nl + 1;
    }

    size_t remaining = (size_t)(end - p);
    if (remaining > 0 && p != s_rx_buf)
        memmove(s_rx_buf, p, remaining);
    s_rx_buf_len = remaining;

    return true;
}

/* ── Main c3po task ────────────────────────────────────────────────────────── */

#ifdef CONFIG_NETWORK_WIFI
/* Has anything produced a management session recently?
 *
 * This lives in a function because it must be asked from every path that ends
 * an iteration WITHOUT a session, not only from the connect-failed branch: a
 * peer that completes the TCP handshake and then fails the challenge (a
 * listener that accepts and never answers) must escalate too. */
static inline bool ceiling_expired(TickType_t last_success)
{
    return (xTaskGetTickCount() - last_success) >
           pdMS_TO_TICKS(TCP_NO_SUCCESS_CEILING_MS);
}
#endif

void tcp_client_task(void *pvParameters)
{
    ESP_LOGI(TAG, "tcp_client_task STARTED");
    if (!sock_mutex)
        sock_mutex = xSemaphoreCreateMutex();
    ESP_LOGI(TAG, "tcp_client_task mutex ready");

    /* Started once (wifi.c, gprs.c) and never returns: one subscription. */
    liveness_subscribe();

#ifdef CONFIG_NETWORK_WIFI
    int consecutive_fails = 0;
    TickType_t last_success = xTaskGetTickCount();
#endif

    while (1) {
        liveness_feed();
        c3po_conn_result_t cr = tcp_connect();
        liveness_feed();
        if (cr != C2_CONN_OK) {
#ifdef CONFIG_NETWORK_WIFI
            bool escalate = false;

            if (cr == C2_CONN_ROUTE_DEAD) {
                /* Fast path: the diagnosis is confident, act on it quickly. */
                consecutive_fails++;
                if (consecutive_fails >= TCP_FAIL_RESET_THRESHOLD) {
                    ESP_LOGW(TAG, "%d consecutive route failures - forcing WiFi reconnect",
                             consecutive_fails);
                    escalate = true;
                }
            } else {
                /* Server down (refused), or the name did not resolve. Neither
                 * says anything reliable about the link, so neither drives the
                 * fast path - but neither is allowed to hold off the ceiling
                 * below either. */
                consecutive_fails = 0;
            }

            /* The guarantee: escalate on the outcome, not on the cause. */
            if (!escalate && ceiling_expired(last_success)) {
                ESP_LOGW(TAG, "no connection for %d min - forcing WiFi reconnect",
                         TCP_NO_SUCCESS_CEILING_MS / 60000);
                escalate = true;
            }

            if (escalate) {
                wifi_force_reconnect();
                consecutive_fails = 0;
                last_success = xTaskGetTickCount();   /* give the bounce time to work */
            }
#endif
            vTaskDelay(pdMS_TO_TICKS(RECONNECT_DELAY_MS));
            continue;
        }
#ifdef CONFIG_NETWORK_WIFI
        /* The route works: a TCP handshake completed. That is all this proves,
         * and it is exactly what the fast path measures, so it resets here. */
        consecutive_fails = 0;
#endif

        s_rx_buf_len    = 0;
        s_rx_discarding = false;   /* fresh connection: never resume a stale resync */

#ifdef CONFIG_C2_VERIFY_SERVER
        if (!server_verify()) {
            ESP_LOGE(TAG, "Server verification FAILED");
            close_c3po_socket(sock);
#ifdef CONFIG_NETWORK_WIFI
            /* An iteration that ends here produced a socket and no session,
             * so it must be able to escalate like any other barren one. */
            if (ceiling_expired(last_success)) {
                ESP_LOGW(TAG, "no management session for %d min - forcing WiFi reconnect",
                         TCP_NO_SUCCESS_CEILING_MS / 60000);
                wifi_force_reconnect();
                consecutive_fails = 0;
                last_success      = xTaskGetTickCount();
            }
#endif
            vTaskDelay(pdMS_TO_TICKS(RECONNECT_DELAY_MS));
            continue;
        }
        ESPILON_LOGI_PURPLE(TAG, "Server identity verified (AEAD challenge OK)");
#endif

#ifdef CONFIG_NETWORK_WIFI
        /* Only HERE is there a management session, and the ceiling measures
         * management sessions - TCP_NO_SUCCESS_CEILING_MS, "no connection".
         * Stamped at tcp_connect() instead, anything that answers a SYN held
         * the ceiling off forever: a captive portal or transparent proxy that
         * SYN-ACKs every destination completes the connect, fails the AEAD
         * challenge, loops every 15 s, and never escalates - on exactly the
         * fault where reassociating might have picked a different BSSID.
         *
         * The cost, stated: a device whose key the server has not reloaded
         * also fails here, and will now bounce WiFi every five minutes for a
         * fault WiFi cannot fix. That is noise on an already-broken device,
         * against a permanent hang on a recoverable one. */
        last_success = xTaskGetTickCount();
#endif

        /* A successful connection here proves WiFi/GPRS, TCP, crypto and the
         * c3po stack are all genuinely functional - the strongest available
         * signal that an OTA-updated image actually works. Cancel the
         * pending-verify rollback so the bootloader keeps this image. */
        static bool s_ota_validated = false;
        if (!s_ota_validated) {
            const esp_partition_t *running = esp_ota_get_running_partition();
            esp_ota_img_states_t   state;
            if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
                state == ESP_OTA_IMG_PENDING_VERIFY) {
                esp_ota_mark_app_valid_cancel_rollback();
                ESP_LOGI(TAG, "OTA image marked valid - rollback cancelled");
            }
            s_ota_validated = true;
        }

        /* A new session resumes no upload: what an earlier one left staged
         * would only hold memory and slots. */
        mod_stage_clear();
        sock_lock();
        s_session_open = (sock >= 0);
        xSemaphoreGive(sock_mutex);

        msg_info(TAG, crypto_device_id(), NULL);
        g_c3po_connected = true;

        while (sock >= 0) {
            liveness_feed();   /* tcp_rx_loop returns at least every RX_TIMEOUT_S */
            if (!tcp_rx_loop()) break;
            vTaskDelay(1);
        }
        g_c3po_connected = false;
#ifdef CONFIG_NETWORK_WIFI
        /* A session that has just ended is the strongest evidence the link was
         * healthy a moment ago, so the ceiling must measure from here and not
         * from where the session began. Stamped only at connect, the timestamp
         * carried the whole age of the session: any session longer than the
         * ceiling meant the very next failed connect bounced WiFi with no
         * grace at all - a server restart cost the entire fleet a
         * reassociation. Observed on an ESP32-C6 before this line existed. */
        last_success = xTaskGetTickCount();
#endif

        ESP_LOGW(TAG, "Disconnected, retrying...");
        vTaskDelay(pdMS_TO_TICKS(RECONNECT_DELAY_MS));
    }
}
