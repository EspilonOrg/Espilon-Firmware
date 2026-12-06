/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_seal_race.c - send-counter reservation of crypto_tun_seal and
 * crypto_seal (v2), on the host, against the real crypto.c and the real
 * mbedtls sources.
 *
 * RACE: two threads seal at once, with no lock of their own (net_send_sealed
 * holds sock_mutex in the firmware; a module calling tun_seal from two tasks
 * holds nothing). Every frame carries its counter in clear, and the session
 * key is fixed, so two frames with the same counter are two seals under the
 * same (key, nonce). The test fails on the first duplicate and, for that
 * pair, checks the consequence: ct_a XOR ct_b == pt_a XOR pt_b (keystream
 * reuse). It also requires the counters to be exactly 0..N-1: no gap.
 *
 * CONTRACT (single thread, deterministic):
 *   a refusal before the counter is reserved (buffer too small, frame too
 *   big) consumes nothing: the next frame carries the next counter;
 *   an AEAD failure after the reservation (injected through
 *   --wrap=mbedtls_chachapoly_encrypt_and_tag) consumes the counter, and on
 *   the tunnel it invalidates the session: the next tun_seal is -EPROTO.
 *
 * REKEY: two sealers race a third thread that keeps replacing the key (main
 * channel: crypto_session_reset and crypto_session_begin_v2; tunnel:
 * crypto_tun_begin). The key copy and the counter reservation must sit in the
 * same critical section, or a sealer pairs the old key with a counter the new
 * session restarted at 0, which the old session already sealed under. Every
 * session has its own key, so a (ctr, keystream) pair seen twice is a
 * (key, nonce) reuse.
 *
 * SESSION MOVE: a session reset, a new v2 session or a v1 session lands while
 * crypto_tun_begin derives (injected through --wrap=mbedtls_hkdf_extract).
 * tun_begin must refuse with -EPROTO and leave no tunnel, since its keys come
 * from the session that is gone.
 *
 * LENGTH: crypto_seal and crypto_tun_seal with a plain_len near SIZE_MAX must
 * refuse (no wrap of the length sum, no counter consumed). Each case runs in
 * a child process, so a crash is reported as a failure.
 *
 * Environment: PER_THREAD (default 20000 seals per thread), ROUNDS (default 3),
 * REKEY_PER_THREAD (default 50000 seals per sealer in each rekey round).
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crypto.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/hkdf.h"

#define THREADS   2
#define PLAIN_LEN 512
#define HEAD_LEN  16

/* ---- AEAD fault injection ------------------------------------------- */
static int g_fail_next;

int __real_mbedtls_chachapoly_encrypt_and_tag(mbedtls_chachapoly_context *ctx, size_t length,
                                              const unsigned char nonce[12],
                                              const unsigned char *aad, size_t aad_len,
                                              const unsigned char *input, unsigned char *output,
                                              unsigned char tag[16]);

int __wrap_mbedtls_chachapoly_encrypt_and_tag(mbedtls_chachapoly_context *ctx, size_t length,
                                              const unsigned char nonce[12],
                                              const unsigned char *aad, size_t aad_len,
                                              const unsigned char *input, unsigned char *output,
                                              unsigned char tag[16])
{
    if (__atomic_exchange_n(&g_fail_next, 0, __ATOMIC_SEQ_CST))
        return MBEDTLS_ERR_CHACHAPOLY_BAD_STATE;
    return __real_mbedtls_chachapoly_encrypt_and_tag(ctx, length, nonce, aad, aad_len,
                                                     input, output, tag);
}

/* ---- session change injected inside the next HKDF-Extract ------------ */
/* crypto_tun_begin's first step after copying tun-root is an HKDF-Extract, so
 * arming g_land_next makes a session change land in the middle of it, the way
 * c3po_task resetting on a reconnect would while espm_tun derives. */
enum { LAND_NONE, LAND_RESET, LAND_BEGIN_V2, LAND_DERIVE_V1 };
static int g_land_next, g_landed;

int __real_mbedtls_hkdf_extract(const mbedtls_md_info_t *md, const unsigned char *salt,
                                size_t salt_len, const unsigned char *ikm, size_t ikm_len,
                                unsigned char *prk);

int __wrap_mbedtls_hkdf_extract(const mbedtls_md_info_t *md, const unsigned char *salt,
                                size_t salt_len, const unsigned char *ikm, size_t ikm_len,
                                unsigned char *prk)
{
    int what = __atomic_exchange_n(&g_land_next, LAND_NONE, __ATOMIC_SEQ_CST);
    if (what != LAND_NONE) {
        uint8_t dn[32], sn[32];
        memset(dn, 0xAB, sizeof dn);
        memset(sn, 0xCD, sizeof sn);
        bool ok = true;
        if (what == LAND_RESET)     crypto_session_reset();
        if (what == LAND_BEGIN_V2)  ok = crypto_session_begin_v2(dn, sn);
        if (what == LAND_DERIVE_V1) ok = crypto_derive_session_key(dn, sn);
        if (!ok) { printf("FATAL: injected session change failed\n"); exit(2); }
        __atomic_store_n(&g_landed, what, __ATOMIC_SEQ_CST);
    }
    return __real_mbedtls_hkdf_extract(md, salt, salt_len, ikm, ikm_len, prk);
}

/* ---- helpers --------------------------------------------------------- */
enum chan { TUN, MAIN };
static const char *chan_name(enum chan c) { return c == TUN ? "tun_seal" : "crypto_seal"; }
static size_t ctr_off(enum chan c) { return c == TUN ? 2 : 0; }   /* tun: len[2] first */

static uint64_t be64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

static int seal(enum chan c, const uint8_t *plain, size_t len, uint8_t *out, size_t cap)
{
    return c == TUN ? crypto_tun_seal(plain, len, out, cap)
                    : crypto_seal(plain, len, out, cap);
}

static int g_failures;
#define CHECK(cond, ...) do { if (cond) { printf("  ok   "); } else { printf("  FAIL "); g_failures++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static void fresh_session(enum chan c)
{
    uint8_t dn[32], sn[32];
    memset(dn, 0xD0, sizeof dn);
    memset(sn, 0x5E, sizeof sn);
    crypto_session_reset();
    if (!crypto_session_begin_v2(dn, sn)) { printf("FATAL: session_begin_v2\n"); exit(2); }
    if (c == TUN && crypto_tun_begin(dn, sn) != 0) { printf("FATAL: tun_begin\n"); exit(2); }
}

/* ---- race ------------------------------------------------------------ */
typedef struct {
    enum chan c;
    int       id;
    int       n;
    int       fails;
    uint64_t *ctr;
    uint8_t (*head)[HEAD_LEN];
} worker_t;

static pthread_barrier_t g_bar;

static void *worker(void *arg)
{
    worker_t *w = arg;
    uint8_t plain[PLAIN_LEN], out[PLAIN_LEN + 64];
    memset(plain, 0x41 + w->id, sizeof plain);       /* each thread its own plaintext */
    pthread_barrier_wait(&g_bar);
    for (int i = 0; i < w->n; i++) {
        int n = seal(w->c, plain, sizeof plain, out, sizeof out);
        if (n < 0) { w->fails++; w->ctr[i] = UINT64_MAX; continue; }
        w->ctr[i] = be64(out + ctr_off(w->c));
        memcpy(w->head[i], out + ctr_off(w->c) + 8, HEAD_LEN);
    }
    return NULL;
}

typedef struct { uint64_t ctr; int t, i; } rec_t;
static int rec_cmp(const void *a, const void *b)
{
    const rec_t *x = a, *y = b;
    return (x->ctr > y->ctr) - (x->ctr < y->ctr);
}

static void race(enum chan c, int per_thread, int round)
{
    fresh_session(c);
    worker_t w[THREADS];
    pthread_t th[THREADS];
    pthread_barrier_init(&g_bar, NULL, THREADS);
    for (int t = 0; t < THREADS; t++) {
        w[t] = (worker_t){ .c = c, .id = t, .n = per_thread };
        w[t].ctr  = calloc((size_t)per_thread, sizeof *w[t].ctr);
        w[t].head = calloc((size_t)per_thread, HEAD_LEN);
        if (!w[t].ctr || !w[t].head) { printf("FATAL: OOM\n"); exit(2); }
        pthread_create(&th[t], NULL, worker, &w[t]);
    }
    for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
    pthread_barrier_destroy(&g_bar);

    int total = 0, fails = 0;
    rec_t *r = malloc(sizeof *r * (size_t)per_thread * THREADS);
    for (int t = 0; t < THREADS; t++) {
        fails += w[t].fails;
        for (int i = 0; i < per_thread; i++)
            if (w[t].ctr[i] != UINT64_MAX) r[total++] = (rec_t){ w[t].ctr[i], t, i };
    }
    qsort(r, (size_t)total, sizeof *r, rec_cmp);

    int dups = 0, gaps = 0, reuse_shown = 0, reuse_ok = 0;
    for (int k = 1; k < total; k++) {
        if (r[k].ctr == r[k - 1].ctr) {
            dups++;
            if (!reuse_shown && r[k].t != r[k - 1].t) {
                /* Same key, same nonce, plaintexts 0x41.. and 0x42..: the
                 * ciphertexts must differ by exactly pt_a ^ pt_b = 0x03. */
                const uint8_t *a = w[r[k - 1].t].head[r[k - 1].i];
                const uint8_t *b = w[r[k].t].head[r[k].i];
                uint8_t want = (uint8_t)((0x41 + r[k - 1].t) ^ (0x41 + r[k].t));
                reuse_ok = 1;
                for (int j = 0; j < HEAD_LEN; j++) if ((uint8_t)(a[j] ^ b[j]) != want) reuse_ok = 0;
                reuse_shown = 1;
                printf("  first duplicate: ctr=%llu sealed by thread %d and thread %d; "
                       "ct_a^ct_b == pt_a^pt_b on %d bytes: %s\n",
                       (unsigned long long)r[k].ctr, r[k - 1].t, r[k].t, HEAD_LEN,
                       reuse_ok ? "yes (keystream reused)" : "no");
            }
        } else if (r[k].ctr != r[k - 1].ctr + 1) {
            gaps++;
        }
    }
    int start_ok = total == 0 || r[0].ctr == 0;
    CHECK(dups == 0 && gaps == 0 && start_ok && fails == 0,
          "%s race round %d: %d threads x %d seals, %d sealed, %d refused, "
          "%d duplicate counters, %d gaps, last ctr %llu",
          chan_name(c), round, THREADS, per_thread, total, fails, dups, gaps,
          total ? (unsigned long long)r[total - 1].ctr : 0ULL);

    for (int t = 0; t < THREADS; t++) { free(w[t].ctr); free(w[t].head); }
    free(r);
}

/* ---- rekey race ------------------------------------------------------ */
#define RK_PLAIN 64

/* Main v2 session / tunnel whose nonces carry `tag`: one key per tag. */
static void main_session(uint32_t tag)
{
    uint8_t dn[32], sn[32];
    memset(dn, 0xD0, sizeof dn);
    memset(sn, 0x5E, sizeof sn);
    memcpy(dn, &tag, sizeof tag);
    if (!crypto_session_begin_v2(dn, sn)) { printf("FATAL: session_begin_v2\n"); exit(2); }
}

static void tun_session(uint32_t tag)
{
    uint8_t dn[16], sn[16];
    memset(dn, 0x7D, sizeof dn);
    memset(sn, 0x75, sizeof sn);
    memcpy(dn, &tag, sizeof tag);
    if (crypto_tun_begin(dn, sn) != 0) { printf("FATAL: tun_begin\n"); exit(2); }
}

/* ks = ciphertext ^ plaintext: the keystream, whichever sealer produced it. */
typedef struct { uint64_t ctr; uint8_t ks[HEAD_LEN]; } ks_rec_t;
static int ks_cmp(const void *a, const void *b)
{
    const ks_rec_t *x = a, *y = b;
    if (x->ctr != y->ctr) return x->ctr < y->ctr ? -1 : 1;
    return memcmp(x->ks, y->ks, HEAD_LEN);
}

typedef struct {
    enum chan c;
    int       id, n, got, refused;
    ks_rec_t *rec;
} rk_sealer_t;

static int g_rk_stop, g_rk_count;

static void *rk_sealer(void *arg)
{
    rk_sealer_t *s = arg;
    uint8_t plain[RK_PLAIN], out[RK_PLAIN + 64];
    memset(plain, 0x41 + s->id, sizeof plain);
    pthread_barrier_wait(&g_bar);
    /* n successful seals. A refusal (no session between a reset and the next
     * begin) is fine but does not count, and yields so that on one CPU the
     * rekeyer gets to install the next session. */
    for (long tries = 0; s->got < s->n && tries < 50L * s->n; tries++) {
        int n = seal(s->c, plain, sizeof plain, out, sizeof out);
        if (n < 0) { s->refused++; sched_yield(); continue; }
        const uint8_t *body = out + ctr_off(s->c);
        ks_rec_t *r = &s->rec[s->got++];
        r->ctr = be64(body);
        for (int j = 0; j < HEAD_LEN; j++) r->ks[j] = (uint8_t)(body[8 + j] ^ plain[j]);
    }
    return NULL;
}

static void *rk_rekeyer(void *arg)
{
    enum chan c = *(const enum chan *)arg;
    pthread_barrier_wait(&g_bar);
    for (uint32_t i = 1; !__atomic_load_n(&g_rk_stop, __ATOMIC_SEQ_CST); i++) {
        if (c == TUN) {
            tun_session(i);
        } else {
            /* A reset leaves no session until main_session installs the
             * next one (its HKDF runs in between): one in four, so the
             * sealers still find a session most of the time. */
            if ((i & 3) == 0) crypto_session_reset();
            main_session(i);
        }
        __atomic_add_fetch(&g_rk_count, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

static void rekey_race(enum chan c, int per_thread, int round)
{
    crypto_session_reset();
    main_session(0);
    if (c == TUN) tun_session(0);

    rk_sealer_t s[THREADS];
    pthread_t th[THREADS], rk;
    __atomic_store_n(&g_rk_stop, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_rk_count, 0, __ATOMIC_SEQ_CST);
    pthread_barrier_init(&g_bar, NULL, THREADS + 1);
    for (int t = 0; t < THREADS; t++) {
        s[t] = (rk_sealer_t){ .c = c, .id = t, .n = per_thread };
        s[t].rec = calloc((size_t)per_thread, sizeof *s[t].rec);
        if (!s[t].rec) { printf("FATAL: OOM\n"); exit(2); }
        pthread_create(&th[t], NULL, rk_sealer, &s[t]);
    }
    pthread_create(&rk, NULL, rk_rekeyer, &c);
    for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
    __atomic_store_n(&g_rk_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(rk, NULL);
    pthread_barrier_destroy(&g_bar);
    int rekeys = __atomic_load_n(&g_rk_count, __ATOMIC_SEQ_CST);

    int total = 0, refused = 0;
    ks_rec_t *r = malloc(sizeof *r * (size_t)per_thread * THREADS);
    if (!r) { printf("FATAL: OOM\n"); exit(2); }
    for (int t = 0; t < THREADS; t++) {
        refused += s[t].refused;
        memcpy(r + total, s[t].rec, sizeof *r * (size_t)s[t].got);
        total += s[t].got;
    }
    qsort(r, (size_t)total, sizeof *r, ks_cmp);
    int dups = 0;
    uint64_t first = 0;
    for (int k = 1; k < total; k++)
        if (!ks_cmp(&r[k], &r[k - 1])) { if (!dups) first = r[k].ctr; dups++; }

    char where[64] = "";
    if (dups) snprintf(where, sizeof where, " (first at ctr %llu)", (unsigned long long)first);
    /* rekeys > 1 and total > 0: the sealers did run across key changes. */
    CHECK(dups == 0 && rekeys > 1 && total > 0,
          "%s vs %s loop round %d: %d threads x %d seals wanted, %d sealed, %d refused, %d rekeys, "
          "%d frames repeat an earlier (ctr, keystream)%s",
          chan_name(c), c == TUN ? "crypto_tun_begin" : "session_reset+begin_v2", round,
          THREADS, per_thread, total, refused, rekeys, dups, where);

    for (int t = 0; t < THREADS; t++) free(s[t].rec);
    free(r);
}

/* ---- contract -------------------------------------------------------- */
static void contract(enum chan c)
{
    static uint8_t big[70000];
    uint8_t plain[32] = {0}, out[128];
    int n;
    fresh_session(c);

    n = seal(c, plain, sizeof plain, out, sizeof out);
    uint64_t c0 = n > 0 ? be64(out + ctr_off(c)) : UINT64_MAX;
    CHECK(n > 0 && c0 == 0, "%s: first frame carries ctr 0 (got n=%d ctr=%llu)",
          chan_name(c), n, (unsigned long long)c0);

    n = seal(c, plain, sizeof plain, out, 10);
    CHECK(n < 0, "%s: out_cap too small is refused (n=%d)", chan_name(c), n);
    if (c == TUN) {
        n = seal(c, big, 65512, big, sizeof big);   /* body would be 65536 > 0xFFFF */
        CHECK(n == -EMSGSIZE, "%s: oversize frame is -EMSGSIZE (n=%d)", chan_name(c), n);
    }
    n = seal(c, plain, sizeof plain, out, sizeof out);
    uint64_t c1 = n > 0 ? be64(out + ctr_off(c)) : UINT64_MAX;
    CHECK(n > 0 && c1 == c0 + 1, "%s: a refusal before reservation consumes nothing "
          "(next ctr %llu, want %llu)", chan_name(c), (unsigned long long)c1,
          (unsigned long long)(c0 + 1));

    __atomic_store_n(&g_fail_next, 1, __ATOMIC_SEQ_CST);
    n = seal(c, plain, sizeof plain, out, sizeof out);
    CHECK(n < 0, "%s: injected AEAD failure is refused (n=%d)", chan_name(c), n);

    n = seal(c, plain, sizeof plain, out, sizeof out);
    if (c == TUN) {
        CHECK(n == -EPROTO, "%s: after an AEAD failure the tunnel is invalidated, "
              "next seal is -EPROTO (got n=%d%s)", chan_name(c), n,
              n > 0 ? (be64(out + 2) == c1 + 1 ? ", sealed again with the failed ctr" : ", sealed") : "");
    } else {
        uint64_t c3 = n > 0 ? be64(out) : UINT64_MAX;
        CHECK(n > 0 && c3 == c1 + 2, "%s: the counter reserved by the failed seal is "
              "consumed, never handed out again (next ctr %llu, want %llu)", chan_name(c),
              (unsigned long long)c3, (unsigned long long)(c1 + 2));
    }
}

/* ---- session move during crypto_tun_begin ---------------------------- */
static void tun_begin_vs_session(void)
{
    static const struct { int what; const char *name; } land[] = {
        { LAND_RESET,     "crypto_session_reset" },
        { LAND_BEGIN_V2,  "crypto_session_begin_v2 (a new session)" },
        { LAND_DERIVE_V1, "crypto_derive_session_key (a v1 session)" },
    };
    uint8_t dn[16], sn[16], plain[32] = {0}, out[128];
    memset(dn, 0x11, sizeof dn);
    memset(sn, 0x22, sizeof sn);

    for (size_t k = 0; k < sizeof land / sizeof land[0]; k++) {
        fresh_session(TUN);                     /* a live tunnel under session A */
        __atomic_store_n(&g_landed, LAND_NONE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_land_next, land[k].what, __ATOMIC_SEQ_CST);
        int rc = crypto_tun_begin(dn, sn);      /* session A is gone mid-derivation */
        int landed = __atomic_load_n(&g_landed, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_land_next, LAND_NONE, __ATOMIC_SEQ_CST);
        int n = crypto_tun_seal(plain, sizeof plain, out, sizeof out);
        CHECK(landed == land[k].what && rc == -EPROTO && n == -EPROTO,
              "tun_begin while %s lands mid-derivation: refused (rc=%d, want %d), "
              "no tunnel after it (tun_seal n=%d, want %d)%s", land[k].name, rc, -EPROTO,
              n, -EPROTO, landed == land[k].what ? "" : ", INJECTION DID NOT FIRE");

        if (land[k].what == LAND_BEGIN_V2) {
            /* The refusal is about the move, not a dead path: under the new
             * session a fresh tun_begin opens the tunnel. */
            rc = crypto_tun_begin(dn, sn);
            n  = crypto_tun_seal(plain, sizeof plain, out, sizeof out);
            CHECK(rc == 0 && n > 0, "after that refusal, tun_begin under the new session "
                  "opens the tunnel (rc=%d, tun_seal n=%d)", rc, n);
        }
    }
}

/* ---- length wrap ------------------------------------------------------ */
/* Child exit codes: 0 refused and nothing consumed, 10 accepted, 11 a normal
 * seal around it failed, 12 the refusal consumed a counter. */
static int wrap_child(enum chan c, bool v1, size_t len)
{
    uint8_t dn[32], sn[32], plain[32] = {0}, out[64];
    memset(dn, 0xD0, sizeof dn);
    memset(sn, 0x5E, sizeof sn);
    crypto_session_reset();
    if (v1) { if (!crypto_derive_session_key(dn, sn)) return 11; }
    else    fresh_session(c);

    int n0 = seal(c, plain, sizeof plain, out, sizeof out);         /* ctr 0 */
    int n  = seal(c, plain, len, out, sizeof out);
    if (n >= 0) return 10;
    if (c == TUN && n != -EMSGSIZE) return 10;
    int n1 = seal(c, plain, sizeof plain, out, sizeof out);         /* want ctr 1 */
    if (n0 < 0 || n1 < 0) return 11;
    if (!v1 && be64(out + ctr_off(c)) != 1) return 12;
    return 0;
}

static void length_wrap(void)
{
    static const struct { size_t len; const char *name; } lens[] = {
        { SIZE_MAX,      "SIZE_MAX" },
        { SIZE_MAX - 10, "SIZE_MAX-10" },
        { SIZE_MAX - 27, "SIZE_MAX-27" },
    };
    static const struct { enum chan c; bool v1; const char *name; } chans[] = {
        { MAIN, false, "crypto_seal (v2)" },
        { MAIN, true,  "crypto_seal (v1)" },
        { TUN,  false, "tun_seal" },
    };
    for (size_t ci = 0; ci < sizeof chans / sizeof chans[0]; ci++) {
        for (size_t li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            fflush(stdout);
            pid_t pid = fork();
            if (pid < 0) { printf("FATAL: fork\n"); exit(2); }
            if (pid == 0) _exit(wrap_child(chans[ci].c, chans[ci].v1, lens[li].len));
            int st = 0;
            if (waitpid(pid, &st, 0) != pid) { printf("FATAL: waitpid\n"); exit(2); }

            char outcome[96];
            if (WIFSIGNALED(st))
                snprintf(outcome, sizeof outcome, "killed by signal %d (%s)",
                         WTERMSIG(st), strsignal(WTERMSIG(st)));
            else if (WEXITSTATUS(st) == 0)  snprintf(outcome, sizeof outcome, "%s",
                                                     chans[ci].v1 ? "refused, next frame sealed"
                                                                  : "refused, next frame ctr 1");
            else if (WEXITSTATUS(st) == 10) snprintf(outcome, sizeof outcome, "accepted or wrong error");
            else if (WEXITSTATUS(st) == 12) snprintf(outcome, sizeof outcome, "refused but consumed a counter");
            else snprintf(outcome, sizeof outcome, "exit %d", WEXITSTATUS(st));
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
                  "%s: plain_len=%s, out_cap=64 is refused without wrapping (%s)",
                  chans[ci].name, lens[li].name, outcome);
        }
    }
}

int main(void)
{
    const char *e;
    int per_thread = (e = getenv("PER_THREAD")) ? atoi(e) : 20000;
    int rounds     = (e = getenv("ROUNDS"))     ? atoi(e) : 3;
    int rk_per     = (e = getenv("REKEY_PER_THREAD")) ? atoi(e) : 50000;
    if (!crypto_init()) { printf("FATAL: crypto_init\n"); return 2; }

    printf("[race]\n");
    for (int k = 1; k <= rounds; k++) race(TUN, per_thread, k);
    for (int k = 1; k <= rounds; k++) race(MAIN, per_thread, k);
    printf("[rekey]\n");
    for (int k = 1; k <= rounds; k++) rekey_race(TUN, rk_per, k);
    for (int k = 1; k <= rounds; k++) rekey_race(MAIN, rk_per, k);
    printf("[contract]\n");
    contract(TUN);
    contract(MAIN);
    printf("[session move during tun_begin]\n");
    tun_begin_vs_session();
    printf("[length]\n");
    length_wrap();

    printf("%s: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
