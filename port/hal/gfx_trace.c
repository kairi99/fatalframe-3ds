/* Trace writer (task 1.4b). Format: gfx_trace.h. HAL layer: game flags, libc allowed.
 * Output path: gfx_trace_open(path) or, with NULL, the ZERO_TRACE environment variable
 * (the Linux platform has no --trace plumbing into the HAL yet; platform.h exposes nothing). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_internal.h"
#include "hal.h"

/* defined by the platform (--trace FILE / --trace-hash FILE); absent on other targets */
extern const char *plat_trace_path(void) __attribute__((weak));
extern const char *plat_trace_hash_path(void) __attribute__((weak));

static FILE *tf;
static int tried;
/* ZERO_TRACE_FROM=N (task 2.1): the trace file only receives chunks from tick N on (the hash still covers everything).
 * Lets a divergence found by the hash be looked at in full without writing the whole run. */
static gu32 file_from;
static int file_on = 1;

/* Hash mode (task 2.1): instead of (or besides) writing chunks, fold every byte the writer would emit into a
 * running 64-bit hash and append one text line per tick boundary: "tick hash bytes". Cheap enough for the 3DS
 * (word-wise FNV-style fold, no disk traffic). The hash covers the exact byte stream of the trace file
 * (without the 16-byte file header), so it is identical on every platform that produces the same trace. */
static FILE *hf;
static gu64 th = 0xcbf29ce484222325ull;
static gu32 th_acc, th_accn;       /* partial little-endian word */
static gu64 th_bytes;              /* bytes folded since start (excluding header) */
static gu64 th_tick_start;         /* th_bytes at the previous tick line */
static gu32 th_lines;
static int th_reset;                /* ZERO_TRACE_HASH_RESET=1 (task 6.0 part B): per-tick independent hash lines */

static void th_word(gu32 w)
{
    th ^= w;
    th *= 0x100000001b3ull;
    th ^= th >> 29;
}

static void th_fold(const void *vp, size_t n)
{
    const gu8 *p = (const gu8 *)vp;

    th_bytes += n;
    while (n && th_accn) {
        th_acc |= (gu32)*p++ << (8 * th_accn);
        n--;
        if (++th_accn == 4) { th_word(th_acc); th_acc = 0; th_accn = 0; }
    }
    while (n >= 4) {
        gu32 w;
        memcpy(&w, p, 4);          /* host is little endian (x86, ARM11 as run by libctru) */
        th_word(w);
        p += 4; n -= 4;
    }
    while (n) {
        th_acc |= (gu32)*p++ << (8 * th_accn);
        th_accn++; n--;
    }
}

static void wr(const void *p, size_t n)
{
    gfx_cnt.trace_bytes += n;
    if (hf)
        th_fold(p, n);
    if (tf && file_on && n && fwrite(p, 1, n, tf) != n)
        plat_fatal("gfx trace: write failed");
}

static void w32(gu32 v)
{
    gu8 b[4];
    b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24;
    wr(b, 4);
}

static void w64(gu64 v)
{
    w32((gu32)v);
    w32((gu32)(v >> 32));
}

void gfx_trace_open(const char *path)
{
    gu8 hdr[16];

    if (tf || hf)
        return;
    tried = 1;
    if (plat_trace_hash_path) {
        const char *hp = plat_trace_hash_path();
        if (hp && *hp) {
            hf = fopen(hp, "w");
            if (!hf)
                plat_fatal("gfx trace: cannot open hash file %s", hp);
            th_reset = getenv("ZERO_TRACE_HASH_RESET") != NULL;
            fprintf(hf, "# tick hash bytes (running FNV-style fold of the trace byte stream, see gfx_trace.c)\n");
            fflush(hf);
            atexit(gfx_trace_close);
        }
    }
    if (!path && plat_trace_path)
        path = plat_trace_path();
    if (!path || !*path)
        path = getenv("ZERO_TRACE");
    if (!path || !*path)
        return;
    tf = fopen(path, "wb");
    if (!tf)
        plat_fatal("gfx trace: cannot open %s", path);
    if (getenv("ZERO_TRACE_FROM")) {
        file_from = (gu32)strtoul(getenv("ZERO_TRACE_FROM"), 0, 0);
        file_on = file_from <= 1;
    }
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, GFXT_MAGIC, 8);
    hdr[8] = GFXT_VERSION;
    if (fwrite(hdr, 1, sizeof hdr, tf) != sizeof hdr)
        plat_fatal("gfx trace: write failed");
    fflush(tf);
    atexit(gfx_trace_close);
}

void gfx_trace_close(void)
{
    if (hf) {
        fclose(hf);
        hf = 0;
    }
    if (tf) {
        fclose(tf);
        tf = 0;
    }
}

int gfx_trace_on(void)
{
    if (!tried)
        gfx_trace_open(0);
    return tf != 0 || hf != 0;
}

static void chunk(gu32 type, gu32 size)
{
    w32(type);
    w32(size);
}

/* flush after every record: plat_fatal / abort must not lose the trace (headless runs are short) */
static void endrec(void)
{
    if (tf)
        fflush(tf);
}

extern void hal_debug_dump_tick(uint32_t tick) __attribute__((weak));   /* debug_dump.c (absent in the standalone gfx test) */

void gfx_trace_tick(gu32 tick, gu32 field)
{
    if (hal_debug_dump_tick)
        hal_debug_dump_tick(tick);
    if (!gfx_trace_on()) return;
    chunk(GFXT_TICK, 8);
    w32(tick);
    w32(field);
    endrec();
    if (!file_on && tick + 1 >= file_from)
        file_on = 1;               /* chunks of tick `file_from` onwards go to the file */
    if (hf) {
        /* hash after the tick chunk: line N covers everything up to and including tick N's marker */
        fprintf(hf, "%u %016llx %llu\n", (unsigned)tick, (unsigned long long)th,
                (unsigned long long)(th_bytes - th_tick_start));
        th_tick_start = th_bytes;
        if (th_reset) { th = 0xcbf29ce484222325ull; th_acc = 0; th_accn = 0; }   /* ZERO_TRACE_HASH_RESET=1: each line hashes only its own tick */
        if ((++th_lines & 15) == 0)
            fflush(hf);
    }
}

void gfx_trace_dma(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const gu8 *data, gu32 nbytes)
{
    static const gu8 zero[4];
    gu32 pad = (4 - (nbytes & 3)) & 3, i;

    if (!gfx_trace_on()) return;
    chunk(GFXT_DMA, 20 + nseg * 4 + nbytes + pad);
    w32(channel); w32(mode); w32(flags); w32(nseg); w32(nbytes);
    for (i = 0; i < nseg; i++)
        w32(seg[i]);
    wr(data, nbytes);
    wr(zero, pad);
    endrec();
}

/* The same record as gfx_trace_dma, the data given as parts in EE memory (task 6.3): the byte stream, so the hash, is identical; nothing is copied. */
void gfx_trace_dma_parts(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const GfxPart *parts, gu32 nparts, gu32 nbytes)
{
    static const gu8 zero[4];
    gu32 pad = (4 - (nbytes & 3)) & 3, i;

    if (!gfx_trace_on()) return;
    chunk(GFXT_DMA, 20 + nseg * 4 + nbytes + pad);
    w32(channel); w32(mode); w32(flags); w32(nseg); w32(nbytes);
    for (i = 0; i < nseg; i++)
        w32(seg[i]);
    for (i = 0; i < nparts; i++)
        wr(parts[i].p, parts[i].n);
    wr(zero, pad);
    endrec();
}

void gfx_trace_gspriv(gu32 addr, gu64 value)
{
    if (!gfx_trace_on()) return;
    chunk(GFXT_GSPRIV, 16);
    w32(addr); w32(0); w64(value);
    endrec();
}

void gfx_trace_xfer(gu32 kind, gu32 flags, const gu32 *f, gu32 nbytes, gu32 dir, gu64 hash)
{
    gu32 i;

    if (!gfx_trace_on()) return;
    chunk(GFXT_XFER, 72);
    w32(kind); w32(flags);
    for (i = 0; i < 12; i++)
        w32(f[i]);          /* sbp sbw spsm ssax ssay dbp dbw dpsm dsax dsay rrw rrh */
    w32(nbytes); w32(dir);
    w64(hash);
    endrec();
}

void gfx_trace_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d)
{
    if (!gfx_trace_on()) return;
    chunk(GFXT_EVENT, 20);
    w32(code); w32(a); w32(b); w32(c); w32(d);
    endrec();
}

gu64 gfx_fnv1a(const gu8 *p, gu32 n)
{
    gu64 h = 0xcbf29ce484222325ull;
    while (n--) {
        h ^= *p++;
        h *= 0x100000001b3ull;
    }
    return h;
}
