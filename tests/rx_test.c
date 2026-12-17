/*
 * Unit tests for mtp.c's receive parser (rx_stream) over a scripted USB
 * transport. They cover what the socket test (mtp_test.py) cannot reach
 * cheaply: data phases past 4 GiB, whose container headers hosts fill in
 * differently, and exact transfer layouts. Payload bytes of the large
 * phases are never materialised, so a 24 GiB phase takes a fraction of a
 * second.
 *
 * Based on the parser test in PR #3 by AlvaroEPena.
 * SPDX-License-Identifier: ISC
 */
#include "../source/mtp.c"

#include <assert.h>

/* ---- scripted transport ---------------------------------------------------
 * The host side is one data container (12-byte header + payload) cut into
 * USB transfers of the given lengths, with USB bulk semantics: a posted read
 * completes when it is full, or when a transfer ends in a short packet (or
 * is a ZLP). A transfer that ends on a full packet does not end the read.
 * When the script runs out the read times out, like a host that went quiet. */

#define MAX_XFERS 8
static uint32_t g_mps = 512;
static uint64_t g_xfer[MAX_XFERS];
static int      g_nxfer, g_ixfer;
static uint64_t g_xoff;              /* offset in the current transfer */
static uint64_t g_soff;              /* offset in the whole stream     */
static uint8_t  g_hdr[12];
static bool     g_fill;              /* write pattern bytes for the payload */

static void    *g_rbuf;
static uint32_t g_rsize;
static bool     g_rposted;

static uint8_t pattern(uint64_t i) { return (uint8_t)(i * 131u + 7u); }

uint32_t tp_max_packet(void) { return g_mps; }

int tp_read_begin(void *buf, uint32_t size)
{
    assert(!g_rposted && "two reads in flight");
    assert(((uintptr_t)buf & 0xFFF) == 0 && "unaligned read buffer");
    assert(size && size % g_mps == 0 && "OUT post not a multiple of wMaxPacketSize");
    g_rbuf = buf; g_rsize = size; g_rposted = true;
    return TP_OK;
}

int tp_read_end(uint32_t *out, uint32_t timeout_ms)
{
    (void)timeout_ms;
    assert(g_rposted);
    g_rposted = false;
    uint8_t *b = g_rbuf;
    uint32_t n = 0;
    for (;;) {
        if (g_ixfer == g_nxfer) return TP_TIMEOUT;
        uint64_t left = g_xfer[g_ixfer] - g_xoff;
        uint32_t room = g_rsize - n;
        uint32_t k = left < room ? (uint32_t)left : room;
        for (uint32_t i = 0; i < k && g_soff + i < 12; i++) b[n + i] = g_hdr[g_soff + i];
        if (g_fill)
            for (uint32_t i = 0; i < k; i++)
                if (g_soff + i >= 12) b[n + i] = pattern(g_soff + i - 12);
        n += k; g_xoff += k; g_soff += k;
        if (g_xoff == g_xfer[g_ixfer]) {
            uint64_t len = g_xfer[g_ixfer++];
            g_xoff = 0;
            if (len == 0 || len % g_mps != 0) break;     /* short packet / ZLP */
        }
        if (n == g_rsize) break;
    }
    *out = n;
    return TP_OK;
}

int tp_write_begin(const void *buf, uint32_t size) { (void)buf; (void)size; return TP_ERROR; }
int tp_write_end(uint32_t *n, uint32_t timeout_ms) { (void)n; (void)timeout_ms; return TP_ERROR; }
int tp_wait_configured(uint32_t timeout_ms) { (void)timeout_ms; return TP_STOPPED; }
void tp_abort(void) { g_rposted = false; }

/* ---- helpers ----------------------------------------------------------- */

typedef struct { uint64_t got; } check_sink_t;

static int check_sink(void *ctx, const uint8_t *data, uint32_t n)
{
    check_sink_t *c = ctx;
    for (uint32_t i = 0; i < n; i++) assert(data[i] == pattern(c->got + i));
    c->got += n;
    return 0;
}

static void script(uint32_t mps, uint32_t len, uint16_t type, uint16_t code, uint32_t tid,
                   const uint64_t *xfers, int nx)
{
    g_mps = mps;
    wr32(g_hdr, len);
    wr16(g_hdr + 4, type);
    wr16(g_hdr + 6, code);
    wr32(g_hdr + 8, tid);
    assert(nx <= MAX_XFERS);
    memcpy(g_xfer, xfers, (size_t)nx * sizeof(*xfers));
    g_nxfer = nx; g_ixfer = 0; g_xoff = 0; g_soff = 0;
    uint64_t total = 0;
    for (int i = 0; i < nx; i++) total += xfers[i];
    g_fill = total < (64u << 20);
}

static const req_t k_send  = { .code = OP_SendObject, .tid = 123 };
static const req_t k_other = { .code = OP_AndroidSendPartialObject, .tid = 123 };
static int g_cases;

/* Runs one phase. `want_rc` is rx_stream's result; on TP_OK the phase must
 * be complete with `want_got` payload bytes, all of them checked when the
 * stream is small enough to be filled. */
static void run(const char *what, uint64_t hint, const req_t *rq, int want_rc, uint64_t want_got)
{
    rx_result_t res;
    check_sink_t c = { 0 };
    int rc = rx_stream(hint, g_fill ? check_sink : NULL, &c, &res, false, rq);
    if (rc != want_rc || (rc == TP_OK && (!res.complete || res.got != want_got ||
                                          (g_fill && c.got != want_got)))) {
        fprintf(stderr, "FAIL: %s: rc=%d (want %d) complete=%d got=%llu (want %llu)\n", what, rc,
                want_rc, res.complete, (unsigned long long)res.got, (unsigned long long)want_got);
        exit(1);
    }
    g_cases++;
}

#define X(...) (const uint64_t[]){ __VA_ARGS__ }, (int)(sizeof((const uint64_t[]){ __VA_ARGS__ }) / sizeof(uint64_t))
#define GiB (UINT64_C(1) << 30)

int main(void)
{
    g_buf[0] = aligned_alloc(4096, BUF_SZ);
    g_buf[1] = aligned_alloc(4096, BUF_SZ);
    assert(g_buf[0] && g_buf[1]);
    const uint32_t T = k_send.tid;

    /* Windows, >= 4 GiB upload: ObjectInfo size 0xFFFFFFFF, header 11. */
    script(512, 11, CT_DATA, OP_SendObject, T, X(41));
    run("Windows header 11", LEN_UNKNOWN, &k_send, TP_OK, 29);
    script(512, 0xFFFFFFFFu, CT_DATA, OP_SendObject, T, X(41));
    run("spec header 0xFFFFFFFF", LEN_UNKNOWN, &k_send, TP_OK, 29);
    const uint64_t win = 24 * GiB + 375;
    script(512, 11, CT_DATA, OP_SendObject, T, X(12 + win));
    run("Windows header 11, 24 GiB", LEN_UNKNOWN, &k_send, TP_OK, win);

    /* ...but 11 stays malformed everywhere else. */
    script(512, 41, CT_DATA, OP_SendObject, T, X(41));
    run("known size", 29, &k_send, TP_OK, 29);
    script(512, 11, CT_DATA, OP_SendObject, T, X(41));
    run("11 with a known size", 29, &k_send, TP_ERROR, 0);
    script(512, 11, CT_COMMAND, OP_SendObject, T, X(41));
    run("11 in a command container", LEN_UNKNOWN, &k_send, TP_ERROR, 0);
    script(512, 11, CT_DATA, OP_SendObject, T + 1, X(41));
    run("11 with another transaction", LEN_UNKNOWN, &k_send, TP_ERROR, 0);
    script(512, 11, CT_DATA, OP_AndroidSendPartialObject, T, X(41));
    run("11 for another operation", LEN_UNKNOWN, &k_send, TP_ERROR, 0);
    script(512, 11, CT_DATA, OP_AndroidSendPartialObject, T, X(41));
    run("11 for SendPartialObject", LEN_UNKNOWN, &k_other, TP_ERROR, 0);
    script(512, 11, CT_DATA, OP_SendObject, T, X(41));
    run("11 without a request (drain / dataset)", LEN_UNKNOWN, NULL, TP_ERROR, 0);

    /* libmtp, >= 4 GiB upload: header = real size + 12 mod 2^32, the header
     * and first 500 bytes in their own 512-byte transfer. At USB 3 that
     * transfer is a short packet, which must not end the phase. */
    for (uint32_t mps = 512; mps <= 1024; mps *= 2) {
        const uint64_t big = 4 * GiB + 375;
        script(mps, (uint32_t)(big + 12), CT_DATA, OP_SendObject, T, X(512, big - 500));
        run("libmtp wrapped header, 4 GiB + 375", LEN_UNKNOWN, &k_send, TP_OK, big);
        const uint64_t odd = 8 * GiB - 7;      /* header wraps below 12 */
        script(mps, (uint32_t)(odd + 12), CT_DATA, OP_SendObject, T, X(512, odd - 500));
        run("libmtp wrapped header below 12", LEN_UNKNOWN, &k_send, TP_OK, odd);
        /* Ends on a full packet: the ZLP that follows is the end. */
        const uint64_t even = 5 * GiB + 1024 - 12;
        script(mps, (uint32_t)(even + 12), CT_DATA, OP_SendObject, T, X(512, even - 500, 0));
        run("libmtp wrapped header, ZLP end", LEN_UNKNOWN, &k_send, TP_OK, even);
    }
    /* Size unknown but the header is the plain, small length. */
    script(512, 12 + 2000, CT_DATA, OP_SendObject, T, X(12 + 2000));
    run("unknown size, honest small header", LEN_UNKNOWN, &k_send, TP_OK, 2000);
    script(512, 12 + 1012, CT_DATA, OP_SendObject, T, X(12 + 1012, 0));
    run("unknown size, honest header, ZLP end", LEN_UNKNOWN, &k_send, TP_OK, 1012);
    /* A short packet whose count disagrees with the header is not the end. */
    script(512, 12 + 2000, CT_DATA, OP_SendObject, T, X(12 + 700));
    run("unknown size, short of the header", LEN_UNKNOWN, &k_send, TP_TIMEOUT, 0);

    /* Known size so close to 4 GiB that size + 12 wraps below 12. */
    const uint64_t edge = 0xFFFFFFF8u;
    script(512, (uint32_t)(edge + 12), CT_DATA, OP_SendObject, T, X(edge + 12));
    run("known size, wrapped header", edge, &k_send, TP_OK, edge);
    script(512, (uint32_t)(edge + 12), CT_DATA, OP_SendObject, T, X(edge + 12));
    run("known size, wrapped header of another size", edge - 1, &k_send, TP_ERROR, 0);

    /* Known size split into several transfers (libmtp at USB 3, or the
     * header on its own): short packets before the end do not end it. */
    script(1024, 12 + 5000, CT_DATA, OP_SendObject, T, X(512, 4500));
    run("known size, libmtp split at USB 3", 5000, &k_send, TP_OK, 5000);
    script(512, 12 + 29, CT_DATA, OP_SendObject, T, X(12, 29));
    run("known size, header alone", 29, &k_send, TP_OK, 29);
    script(512, 12 + 3000, CT_DATA, OP_SendObject, T, X(12, 1000, 2000));
    run("known size, three transfers", 3000, &k_send, TP_OK, 3000);
    script(512, 12 + 2000, CT_DATA, OP_SendObject, T, X(12 + 700));
    run("known size, host stops early", 2000, &k_send, TP_TIMEOUT, 0);

    /* A phase that ends on a full packet leaves the host's ZLP unread and
     * says so; mtp_run posts the next command read before responding. */
    script(512, 512, CT_DATA, OP_SendObject, T, X(512, 0));
    run("full-packet end", 500, &k_send, TP_OK, 500);
    assert(g_rx_on_boundary && g_ixfer == 1 && "ZLP must be left for the command read");
    script(512, 12 + 501, CT_DATA, OP_SendObject, T, X(12 + 501));
    run("short-packet end", 501, &k_send, TP_OK, 501);
    assert(!g_rx_on_boundary);

    free(g_buf[0]);
    free(g_buf[1]);
    printf("rx_test: %d receive-parser cases passed\n", g_cases);
    return 0;
}
