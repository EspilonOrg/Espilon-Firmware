/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * t_dispatch - c3po_decode_and_exec: wipe of every buffer (S-9), and the
 * size limits (F-8): the largest Command c3po.options allows goes through
 * whole, a longer line is refused with an error and dispatch does not close
 * the socket itself (the next v2 frame then fails its counter: not tested).
 *
 * dispatch.c is #included (DISPATCH_C) with malloc/free redirected: t_malloc
 * hands out zeroed blocks and t_free checks the block is all zero again when
 * it is freed, so a buffer freed with frame or command bytes still in it is a
 * failure, named by its size. The command struct lives on dispatch.c's stack;
 * the fake process_command records its address and the recording
 * mbedtls_platform_zeroize (stubs/zrec.h) says whether that range was wiped.
 * Real nanopb (pb_decode, c3po.pb.c) decodes; base64 and crypto_open are
 * faked: crypto_open drops a 28-byte "seal" prefix, or fails after writing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zrec.h"

/* ---- allocation tracking ---------------------------------------------- */
#define NALLOC 64
static struct { void *p; size_t n; } s_al[NALLOC];
static int failures;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)
static int s_unwiped;   /* blocks freed with non-zero bytes, this case */
static int s_live;

static void *t_malloc(size_t n)
{
    void *p = calloc(1, n ? n : 1);
    for (int i = 0; i < NALLOC; i++) if (!s_al[i].p) { s_al[i].p = p; s_al[i].n = n; break; }
    s_live++;
    return p;
}
static void t_free(void *p)
{
    if (!p) return;
    for (int i = 0; i < NALLOC; i++) {
        if (s_al[i].p != p) continue;
        const unsigned char *b = p;
        size_t nz = 0;
        for (size_t k = 0; k < s_al[i].n; k++) nz += b[k] != 0;
        if (nz) { printf("     block of %zu bytes freed with %zu non-zero byte(s)\n", s_al[i].n, nz);
                  s_unwiped++; }
        s_al[i].p = NULL;
    }
    s_live--;
    free(p);
}
#define malloc t_malloc
#define free   t_free
#include DISPATCH_C
#undef malloc
#undef free
#include "pb_encode.h"
#include "frame_limits.h"
/* transport.c's line buffer. run.sh passes the old value (TEST_RX_BUF=4096)
 * when it runs against an old tree, whose transport.c used a literal. */
#ifndef TEST_RX_BUF
#define TEST_RX_BUF C3PO_RX_BUF_SIZE
#endif

/* ---- fakes ------------------------------------------------------------- */
static uintptr_t           s_cmd_seen;   /* address only: the frame is dead after */
static c3po_Command        s_cmd_copy;
static int s_msg_error, s_net_close, s_open_calls;
static size_t s_open_in_len;
static int s_open_fail;          /* 1: write 100 bytes of plaintext, return -1 */

void process_command(const c3po_Command *cmd) { s_cmd_seen = (uintptr_t)cmd; s_cmd_copy = *cmd; }
bool msg_error(const char *src, const char *msg, const char *req)
{ (void)src; (void)msg; (void)req; s_msg_error++; return true; }
void net_close(void) { s_net_close++; }

int crypto_open(const uint8_t *in, size_t in_len, uint8_t *out, size_t cap)
{
    s_open_calls++; s_open_in_len = in_len;
    if (s_open_fail) { memset(out, 'P', cap < 100 ? cap : 100); return -1; }
    if (in_len < 28 || in_len - 28 > cap) return -1;
    memcpy(out, in + 28, in_len - 28);
    return (int)(in_len - 28);
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int b64v(char c) { const char *p = c ? strchr(B64, c) : NULL; return p ? (int)(p - B64) : -1; }

char *base64_decode(const char *in, size_t *out_len)
{
    size_t n = strlen(in);
    if (n == 0 || n % 4) return NULL;
    char *out = t_malloc(n / 4 * 3 + 1);
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        int v[4];
        for (int k = 0; k < 4; k++) v[k] = in[i + k] == '=' ? 0 : b64v(in[i + k]);
        if (v[0] < 0 || v[1] < 0 || v[2] < 0 || v[3] < 0) { t_free(out); return NULL; }
        unsigned w = (unsigned)(v[0] << 18 | v[1] << 12 | v[2] << 6 | v[3]);
        out[o++] = (char)(w >> 16);
        if (in[i + 2] != '=') out[o++] = (char)(w >> 8);
        if (in[i + 3] != '=') out[o++] = (char)w;
    }
    *out_len = o;
    return out;
}

static char *b64enc(const uint8_t *in, size_t n)
{
    char *o = calloc(1, 4 * ((n + 2) / 3) + 1), *p = o;
    for (size_t i = 0; i < n; i += 3) {
        unsigned w = (unsigned)in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *p++ = B64[w >> 18 & 63]; *p++ = B64[w >> 12 & 63];
        *p++ = i + 1 < n ? B64[w >> 6 & 63] : '=';
        *p++ = i + 2 < n ? B64[w & 63] : '=';
    }
    return o;
}

/* A sealed frame: 28 bytes of fake seal, then the encoded command. */
static char *frame_of(const c3po_Command *c, size_t *sealed_len)
{
    static uint8_t buf[8192];
    memset(buf, 0xA5, 28);
    pb_ostream_t os = pb_ostream_from_buffer(buf + 28, sizeof(buf) - 28);
    if (!pb_encode(&os, c3po_Command_fields, c)) { printf("encode failed\n"); exit(2); }
    if (sealed_len) *sealed_len = os.bytes_written + 28;
    return b64enc(buf, os.bytes_written + 28);
}

static void reset(void)
{
    s_cmd_seen = 0; s_msg_error = s_net_close = s_open_calls = 0;
    s_open_in_len = 0; s_open_fail = 0; s_unwiped = 0; s_live = 0; zrec_reset();
}

static void small_cmd(c3po_Command *c)
{
    *c = (c3po_Command)c3po_Command_init_zero;
    strcpy(c->command_name, "wifi_join");
    c->argv_count = 2;
    strcpy(c->argv[0], "lab"); strcpy(c->argv[1], "S3cret-Passphrase");
    strcpy(c->request_id, "r1");
}

int main(void)
{
    c3po_Command c;
    char *f;

    /* A. valid frame: dispatched, then every buffer and the struct wiped */
    reset(); small_cmd(&c); f = frame_of(&c, NULL);
    CHECK(c3po_decode_and_exec(f), "valid: dispatched");
    CHECK(s_cmd_seen && strcmp(s_cmd_copy.argv[1], "S3cret-Passphrase") == 0, "valid: argv intact");
    CHECK(s_unwiped == 0 && s_live == 0, "valid: all heap buffers wiped before free");
    CHECK(s_cmd_seen && zrec_covers((const void *)s_cmd_seen, sizeof(c3po_Command)),
          "valid: the c3po_Command (cleartext argv) wiped after process_command");
    free(f);

    /* B. invalid base64 */
    reset();
    CHECK(!c3po_decode_and_exec("!!!!not-base64"), "bad base64: refused");
    CHECK(s_unwiped == 0 && s_live == 0, "bad base64: all heap buffers wiped before free");

    /* C. crypto_open fails after writing plaintext */
    reset(); small_cmd(&c); f = frame_of(&c, NULL); s_open_fail = 1;
    CHECK(!c3po_decode_and_exec(f) && s_net_close == 1, "auth failure: refused, connection closed");
    CHECK(s_unwiped == 0 && s_live == 0, "auth failure: all heap buffers wiped before free");
    free(f);

    /* D. authentic but not a Command: pb_decode fails */
    reset();
    {
        uint8_t junk[28 + 6]; memset(junk, 0xA5, 28);
        memcpy(junk + 28, "\x0a\xff\xff\xff\xff\x0f", 6);
        f = b64enc(junk, sizeof(junk));
    }
    CHECK(!c3po_decode_and_exec(f) && s_msg_error == 1, "pb error: refused, error sent");
    CHECK(s_unwiped == 0 && s_live == 0, "pb error: all heap buffers wiped before free");
    free(f);


    /* E. the largest Command the options allow (every field full) */
    reset();
    memset(&c, 0, sizeof(c));
    memset(c.device_id, 'd', sizeof(c.device_id) - 1);
    memset(c.command_name, 'n', sizeof(c.command_name) - 1);
    c.argv_count = 8;
    for (int i = 0; i < 8; i++) memset(c.argv[i], 'a' + i, sizeof(c.argv[i]) - 1);
    memset(c.request_id, 'r', sizeof(c.request_id) - 1);
    c.binary_data.size = sizeof(c.binary_data.bytes);
    memset(c.binary_data.bytes, 0xB1, sizeof(c.binary_data.bytes));
    {
        size_t sealed = 0;
        f = frame_of(&c, &sealed);
        size_t L = strlen(f);
        printf("     max Command: sealed %zu bytes (limit %u), line %zu chars (limit %u)\n",
               sealed, (unsigned)C3PO_FRAME_SEALED_MAX, L, (unsigned)C3PO_FRAME_B64_MAX);
        CHECK(sealed <= (size_t)C3PO_FRAME_SEALED_MAX, "max: the fully populated Command is within the bound");
        CHECK(L + 2 <= (size_t)TEST_RX_BUF - 1,
              "max: its line with CR LF fits the transport buffer (%zu <= %u)",
              L + 2, (unsigned)TEST_RX_BUF - 1);
        CHECK(c3po_decode_and_exec(f), "max: dispatched");
        CHECK(s_open_in_len == sealed, "max: crypto_open got the whole frame (%zu of %zu)",
              s_open_in_len, sealed);
        CHECK(s_net_close == 0 && s_cmd_seen && s_cmd_copy.argv_count == 8
              && strlen(s_cmd_copy.argv[7]) == 255 && s_cmd_copy.binary_data.size == 1024,
              "max: every field arrived whole");
        CHECK(s_unwiped == 0 && s_live == 0, "max: all heap buffers wiped before free");
        free(f);
    }

    /* E2. a frame exactly at the bound (sealed C3PO_FRAME_SEALED_MAX bytes,
     * C3PO_FRAME_B64_MAX characters): reaches crypto_open uncut. Its content
     * is not a Command, so it ends as a decode error, reported. */
    reset();
    {
        static uint8_t big[C3PO_FRAME_SEALED_MAX];
        memset(big, 0xA5, sizeof(big));
        f = b64enc(big, sizeof(big));
        CHECK(strlen(f) == (size_t)C3PO_FRAME_B64_MAX, "bound: line is %zu chars", strlen(f));
        (void)c3po_decode_and_exec(f);
        CHECK(s_open_in_len == sizeof(big), "bound: crypto_open got all %zu bytes (%zu)",
              sizeof(big), s_open_in_len);
        CHECK(s_net_close == 0 && s_msg_error == 1, "bound: decode error reported, net_close not called");
        CHECK(s_unwiped == 0 && s_live == 0, "bound: all heap buffers wiped before free");
        free(f);
    }

    /* F. a line longer than the longest legal one: refused cleanly */
    reset();
    {
        size_t L = (size_t)C3PO_LINE_MAX + 64;
        L -= L % 4;
        f = malloc(L + 1); memset(f, 'A', L); f[L] = 0;
        CHECK(!c3po_decode_and_exec(f), "oversize (%zu chars): refused", L);
        CHECK(s_open_calls == 0, "oversize: no cut frame handed to crypto_open");
        CHECK(s_msg_error == 1 && s_net_close == 0, "oversize: error sent, net_close not called");
        CHECK(s_unwiped == 0 && s_live == 0, "oversize: no buffer left unwiped");
        free(f);
    }

    printf(failures ? "FAIL: %d failure(s)\n" : "PASS: 0 failure(s)\n", failures);
    return failures ? 1 : 0;
}
