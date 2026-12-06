/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_len_wrap.c - length bound of the two random-nonce seals that take a
 * caller-chosen plain_len: crypto_encrypt (the ESPM crypto_encrypt syscall, a
 * module picks the length) and crypto_hs_seal (handshake message 2). Host
 * only, against the real crypto.c and the real mbedtls sources.
 *
 * Both compute plain_len + 28 and compare it with out_cap. A plain_len above
 * SIZE_MAX - 28 makes that sum wrap to a small value, the check passes, and
 * the AEAD reads and writes plain_len bytes off a 32-byte input and a 64-byte
 * output. Such a length must be refused, with nothing written to out, and the
 * function must still seal a normal frame afterwards.
 *
 * Each case runs in a child process, so a crash is reported as a failure.
 * crypto_encrypt is tried under a v2 session (module key) and a v1 session
 * (session key): with no session it refuses before the sum matters.
 * SIZE_MAX - 28 is the largest value that does not wrap: the out_cap check
 * alone refuses it, on any version of crypto.c.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crypto.h"

#define OUT_CAP 64
#define CANARY  0xA5

enum fn { ENC_V2, ENC_V1, HS_SEAL };

static const char *fn_name(enum fn f)
{
    return f == ENC_V2 ? "crypto_encrypt (v2 session)"
         : f == ENC_V1 ? "crypto_encrypt (v1 session)"
         :               "crypto_hs_seal";
}

static int g_failures;
#define CHECK(cond, ...) do { if (cond) { printf("  ok   "); } else { printf("  FAIL "); g_failures++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static int call(enum fn f, const uint8_t *plain, size_t len, uint8_t *out, size_t cap)
{
    return f == HS_SEAL ? crypto_hs_seal(plain, len, out, cap)
                        : crypto_encrypt(plain, len, out, cap);
}

/* Child exit codes: 0 refused, nothing written, next frame sealed; 10 accepted;
 * 11 setup or a normal frame around it failed; 13 the refusal wrote to out. */
static int child(enum fn f, size_t len)
{
    uint8_t dn[32], sn[32], plain[32], out[OUT_CAP];
    memset(dn, 0xD0, sizeof dn);
    memset(sn, 0x5E, sizeof sn);
    memset(plain, 0x3C, sizeof plain);
    crypto_session_reset();
    if (f == ENC_V2 && !crypto_session_begin_v2(dn, sn)) return 11;
    if (f == ENC_V1 && !crypto_derive_session_key(dn, sn)) return 11;

    memset(out, CANARY, sizeof out);
    if (call(f, plain, len, out, sizeof out) >= 0) return 10;
    for (size_t i = 0; i < sizeof out; i++)
        if (out[i] != CANARY) return 13;

    /* Still a working seal: a normal frame, and for crypto_encrypt its
     * round trip through crypto_decrypt. */
    int n = call(f, plain, sizeof plain, out, sizeof out);
    if (n != (int)sizeof plain + 28) return 11;
    if (f != HS_SEAL) {
        uint8_t back[sizeof plain];
        if (crypto_decrypt(out, (size_t)n, back, sizeof back) != (int)sizeof plain) return 11;
        if (memcmp(back, plain, sizeof plain) != 0) return 11;
    }
    return 0;
}

int main(void)
{
    if (!crypto_init()) { printf("FATAL: crypto_init\n"); return 2; }

    static const struct { size_t len; const char *name; } lens[] = {
        { SIZE_MAX,      "SIZE_MAX" },
        { SIZE_MAX - 10, "SIZE_MAX-10" },
        { SIZE_MAX - 27, "SIZE_MAX-27" },   /* sum wraps to exactly 0 */
        { SIZE_MAX - 28, "SIZE_MAX-28" },   /* largest non-wrapping value */
    };
    static const enum fn fns[] = { ENC_V2, ENC_V1, HS_SEAL };

    printf("[length]\n");
    for (size_t fi = 0; fi < sizeof fns / sizeof fns[0]; fi++) {
        for (size_t li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            fflush(stdout);
            pid_t pid = fork();
            if (pid < 0) { printf("FATAL: fork\n"); return 2; }
            if (pid == 0) _exit(child(fns[fi], lens[li].len));
            int st = 0;
            if (waitpid(pid, &st, 0) != pid) { printf("FATAL: waitpid\n"); return 2; }

            char outcome[96];
            if (WIFSIGNALED(st))
                snprintf(outcome, sizeof outcome, "killed by signal %d (%s)",
                         WTERMSIG(st), strsignal(WTERMSIG(st)));
            else if (WEXITSTATUS(st) == 0)  snprintf(outcome, sizeof outcome, "refused, next frame sealed");
            else if (WEXITSTATUS(st) == 10) snprintf(outcome, sizeof outcome, "accepted");
            else if (WEXITSTATUS(st) == 13) snprintf(outcome, sizeof outcome, "refused but wrote to out");
            else snprintf(outcome, sizeof outcome, "exit %d", WEXITSTATUS(st));
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
                  "%s: plain_len=%s, out_cap=%d is refused without wrapping (%s)",
                  fn_name(fns[fi]), lens[li].name, OUT_CAP, outcome);
        }
    }

    printf("%s: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
