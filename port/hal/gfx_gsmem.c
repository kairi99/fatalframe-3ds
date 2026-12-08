/* GS local memory model (task 1.4b): 4 MB, addressed in 32-bit words, with the GS block / column
 * swizzle for every pixel storage mode a transfer can use. It holds only what transfers wrote
 * (host->local uploads, local->local copies); rendering is not modelled. A parallel bitmap records
 * which words were written so readbacks of never-written (= rendered-only) areas can be flagged.
 *
 * Tables are written from the GS memory-layout description (GS manual ch. "Local memory
 * organisation"), NOT checked against hardware or a GS dump: see the unverified list in
 * docs/phase1/1.4b-gfx-capture.md. The 8-bit and 4-bit column tables are generated from their
 * regular structure and checked to be permutations in port/tests/gfx. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "gfx_internal.h"
#include "upool.h"
#include "platform.h"
#include <stdarg.h>
/* Unit tests link this file without a platform layer: weak fallback, the platform's plat_log wins when present. */
__attribute__((weak)) void plat_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
#include "mprof.h"      /* task 6.24: clocks of the upload path (mprof=1) */
#include "stall.h"      /* task 6.26 */

#ifdef PORT_EE_HEAP
extern void *port_big_alloc(unsigned long bytes, unsigned long align);
static gu32 *mem;                 /* 4 MiB, allocated by gsmem_reset (task 2.1b heap variant) */
#define MEM_BYTES (GS_WORDS * 4u)
#else
static gu32 mem[GS_WORDS];
#define MEM_BYTES sizeof mem
#endif
static gu32 wr_bits[GS_WORDS / 32];
static gu32 memo_rst = 1;                 /* task 6.48: bumped when the generations are cleared (gsmem_reset): the digest memo is void */
static gu32 gen[GSM_PAGES];         /* task 2.3: per 8 KiB page, incremented per changed word */
gu32 gsmem_epoch;
GfxRec gfx_rec;
GfxCnt gfx_cnt;                     /* task 6.3: work counters (gfx_internal.h); here so that test programs linking only the model have them */

/* [page-local block row][block col] -> block number 0..31 */
static const gu8 blk32[4][8]   = {{0,1,4,5,16,17,20,21},{2,3,6,7,18,19,22,23},{8,9,12,13,24,25,28,29},{10,11,14,15,26,27,30,31}};
static const gu8 blk32z[4][8]  = {{24,25,28,29,8,9,12,13},{26,27,30,31,10,11,14,15},{16,17,20,21,0,1,4,5},{18,19,22,23,2,3,6,7}};
static const gu8 blk16[8][4]   = {{0,2,8,10},{1,3,9,11},{4,6,12,14},{5,7,13,15},{16,18,24,26},{17,19,25,27},{20,22,28,30},{21,23,29,31}};
static const gu8 blk16s[8][4]  = {{0,2,16,18},{1,3,17,19},{8,10,24,26},{9,11,25,27},{4,6,20,22},{5,7,21,23},{12,14,28,30},{13,15,29,31}};
static const gu8 blk16z[8][4]  = {{24,26,16,18},{25,27,17,19},{28,30,20,22},{29,31,21,23},{8,10,0,2},{9,11,1,3},{12,14,4,6},{13,15,5,7}};
static const gu8 blk16sz[8][4] = {{24,26,8,10},{25,27,9,11},{16,18,0,2},{17,19,1,3},{28,30,12,14},{29,31,13,15},{20,22,4,6},{21,23,5,7}};
/* 8-bit block table equals the 32-bit one, 4-bit equals the 16-bit one */

static const gu8 col32[8][8] = {
    {0,1,4,5,8,9,12,13},{2,3,6,7,10,11,14,15},{16,17,20,21,24,25,28,29},{18,19,22,23,26,27,30,31},
    {32,33,36,37,40,41,44,45},{34,35,38,39,42,43,46,47},{48,49,52,53,56,57,60,61},{50,51,54,55,58,59,62,63}};

static gu8 col16[8][16];   /* halfword index in block */
static gu8 col8[16][16];   /* byte index in block (0..255) */
static gu16 col4[16][32];  /* nibble index in block (0..511) */
static int tables_ready;
/* task 6.68: inverse of col8 / col4 for the T8 / T4 block kernels (blk_8n, blk_4n): for destination word k of a block, which source pixel (row, column in the block) feeds byte / nibble j.
 * pair_ok: for every even k, word k+1 takes the pixels one column to the right (T8) / the other nibble of the same bytes (T4); verified in make_tables, the kernels work on word pairs. */
static gu8 inv8[64][4];            /* row << 4 | column */
static gu16 inv4[64][8];           /* row << 5 | column */
static int pair_ok;
static gu32 off8[32][4], off4[32][8];     /* per word pair: T8 r * w + c of the four bytes of word 2p; T4 r * (w / 2) + c / 2 of the eight source bytes (nibble slots 0..7 of word 2p) */
static gu32 off8_w = ~0u, off4_w = ~0u;   /* the stride the tables above were built for */

static void make_tables(void)
{
    int y, x;
    static const gu8 r8[8] = {0,4,16,20,32,36,48,52};
    static const gu8 r4[8] = {0,8,32,40,64,72,96,104};
    gu8 b8[4][16];
    gu16 b4[4][32];

    /* 16-bit: column = 16 px x 2 rows (32 halfwords); rows 2k,2k+1 form column k, no swap */
    {
        static const gu8 r0[16] = {0,2,8,10,16,18,24,26,1,3,9,11,17,19,25,27};
        for (y = 0; y < 8; y++)
            for (x = 0; x < 16; x++)
                col16[y][x] = r0[x] + ((y & 1) ? 4 : 0) + (y >> 1) * 32;
    }
    /* 8-bit: column = 16 px x 4 rows (64 bytes). base rows from the 4-row column pattern;
     * odd columns are the even pattern with halves swapped (xor 32) plus the column offset */
    for (x = 0; x < 16; x++) {
        b8[0][x] = r8[x & 7] + (x >> 3) * 2;
        b8[1][x] = b8[0][x] + 8;
        b8[2][x] = b8[0][x] ^ 33;
        b8[3][x] = b8[2][x] + 8;
    }
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            int c = y >> 2, r = y & 3;
            col8[y][x] = (c & 1) ? ((b8[r][x] ^ 32) + c * 64) : (b8[r][x] + c * 64);
        }
    /* 4-bit: column = 32 px x 4 rows (128 nibbles); same construction, swap = xor 64 */
    for (x = 0; x < 32; x++) {
        b4[0][x] = r4[x & 7] + (x >> 3) * 2;
        b4[1][x] = b4[0][x] + 16;
        b4[2][x] = b4[0][x] ^ 65;
        b4[3][x] = b4[2][x] + 16;
    }
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            int c = y >> 2, r = y & 3;
            col4[y][x] = (c & 1) ? ((b4[r][x] ^ 64) + c * 128) : (b4[r][x] + c * 128);
        }
    pair_ok = 1;
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) inv8[col8[y][x] >> 2][col8[y][x] & 3] = (gu8)(y << 4 | x);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) inv4[col4[y][x] >> 3][col4[y][x] & 7] = (gu16)(y << 5 | x);
    for (y = 0; y < 64; y += 2) {
        int j;
        for (j = 0; j < 4; j++) if ((inv8[y][j] & 15) & 1 || inv8[y + 1][j] != inv8[y][j] + 1) pair_ok = 0;
        for (j = 0; j < 8; j++) if ((inv4[y][j] & 31) & 1 || inv4[y + 1][j] != inv4[y][j] + 1) pair_ok = 0;
    }
    off8_w = off4_w = ~0u;
    tables_ready = 1;
}

static void upskip_clear(void);

void gsmem_reset(void)
{
#ifdef PORT_EE_HEAP
    if (!mem) mem = port_big_alloc(MEM_BYTES, 64);
#endif
    memset(mem, 0, MEM_BYTES);
    memset(wr_bits, 0, sizeof wr_bits);
    memset(gen, 0, sizeof gen);
    gsmem_epoch++;
    memo_rst++;
    upskip_clear();
    if (!tables_ready)
        make_tables();
}

gu32 gsmem_psm_bits(gu32 psm)
{
    switch (psm) {
    case 0: case 48: return 32;
    case 1: case 49: return 24;
    case 2: case 10: case 50: case 58: return 16;
    case 19: case 27: return 8;
    case 20: case 36: case 44: return 4;
    }
    return 0;
}

int gsmem_psm_ok(gu32 psm)
{
    return gsmem_psm_bits(psm) != 0;
}

static gu32 pgw_of(gu32 bw)
{
    return bw ? bw : 1;
}

/* word index of the 32-bit word holding pixel (x,y) for 32-bit-family modes */
static gu32 word32(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y)
{
    gu32 page = (y >> 5) * pgw_of(bw) + (x >> 6);
    gu32 blk = (psm == 48 || psm == 49) ? blk32z[(y >> 3) & 3][(x >> 3) & 7] : blk32[(y >> 3) & 3][(x >> 3) & 7];
    return ((bp + page * 32 + blk) * 64 + col32[y & 7][x & 7]) & (GS_WORDS - 1);
}

/* halfword index for 16-bit modes */
static gu32 half16(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y)
{
    gu32 page = (y >> 6) * pgw_of(bw) + (x >> 6);
    gu32 blk;
    switch (psm) {
    case 10: blk = blk16s[(y >> 3) & 7][(x >> 4) & 3]; break;
    case 50: blk = blk16z[(y >> 3) & 7][(x >> 4) & 3]; break;
    case 58: blk = blk16sz[(y >> 3) & 7][(x >> 4) & 3]; break;
    default: blk = blk16[(y >> 3) & 7][(x >> 4) & 3]; break;
    }
    return (((bp + page * 32 + blk) * 128) + col16[y & 7][x & 15]) & (GS_WORDS * 2 - 1);
}

static gu32 byte8(gu32 bp, gu32 bw, gu32 x, gu32 y)
{
    gu32 pw = pgw_of(bw >> 1);
    gu32 page = (y >> 6) * pw + (x >> 7);
    gu32 blk = blk32[(y >> 4) & 3][(x >> 4) & 7];
    return (((bp + page * 32 + blk) * 256) + col8[y & 15][x & 15]) & (GS_WORDS * 4 - 1);
}

static gu32 nib4(gu32 bp, gu32 bw, gu32 x, gu32 y)
{
    gu32 pw = pgw_of(bw >> 1);
    gu32 page = (y >> 7) * pw + (x >> 7);
    gu32 blk = blk16[(y >> 4) & 7][(x >> 5) & 3];
    return (((bp + page * 32 + blk) * 512) + col4[y & 15][x & 31]) & (GS_WORDS * 8 - 1);
}

static int mark_on = 1;
static void mark(gu32 w)
{
    if (!mark_on) return;
    wr_bits[w >> 5] |= 1u << (w & 31);
}

static int marked(gu32 w)
{
    return (wr_bits[w >> 5] >> (w & 31)) & 1;
}

/* every model write goes through here: a word that does not change value changes neither its page generation nor the epoch */
static void store(gu32 w, gu32 nv)
{
    if (mem[w] != nv) {
        mem[w] = nv;
        gen[w >> 11]++;
        gsmem_epoch++;
    }
    mark(w);
}

static void put_raw(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 v, int known)
{
    gu32 w, i;

    if (!tables_ready)
        make_tables();
    mark_on = known;
    switch (psm) {
    case 0: case 48:
        w = word32(psm, bp, bw, x, y); store(w, v); break;
    case 1: case 49:
        w = word32(psm, bp, bw, x, y); store(w, (mem[w] & 0xff000000u) | (v & 0xffffff)); break;
    case 27:  /* T8H: bits 24..31 of the 32-bit layout */
        w = word32(0, bp, bw, x, y); store(w, (mem[w] & 0x00ffffffu) | ((v & 0xff) << 24)); break;
    case 36:  /* T4HL: bits 24..27 */
        w = word32(0, bp, bw, x, y); store(w, (mem[w] & 0xf0ffffffu) | ((v & 0xf) << 24)); break;
    case 44:  /* T4HH: bits 28..31 */
        w = word32(0, bp, bw, x, y); store(w, (mem[w] & 0x0fffffffu) | ((v & 0xf) << 28)); break;
    case 2: case 10: case 50: case 58:
        i = half16(psm, bp, bw, x, y); w = i >> 1;
        store(w, (mem[w] & ~(0xffffu << ((i & 1) * 16))) | ((v & 0xffff) << ((i & 1) * 16))); break;
    case 19:
        i = byte8(bp, bw, x, y); w = i >> 2;
        store(w, (mem[w] & ~(0xffu << ((i & 3) * 8))) | ((v & 0xff) << ((i & 3) * 8))); break;
    case 20:
        i = nib4(bp, bw, x, y); w = i >> 3;
        store(w, (mem[w] & ~(0xfu << ((i & 7) * 4))) | ((v & 0xf) << ((i & 7) * 4))); break;
    default:
        break;
    }
}

static gu32 get_raw(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, int *known)
{
    gu32 w = 0, i, v = 0;

    if (!tables_ready)
        make_tables();
    switch (psm) {
    case 0: case 48:
        w = word32(psm, bp, bw, x, y); v = mem[w]; break;
    case 1: case 49:
        w = word32(psm, bp, bw, x, y); v = mem[w] & 0xffffff; break;
    case 27:
        w = word32(0, bp, bw, x, y); v = mem[w] >> 24; break;
    case 36:
        w = word32(0, bp, bw, x, y); v = (mem[w] >> 24) & 0xf; break;
    case 44:
        w = word32(0, bp, bw, x, y); v = mem[w] >> 28; break;
    case 2: case 10: case 50: case 58:
        i = half16(psm, bp, bw, x, y); w = i >> 1; v = (mem[w] >> ((i & 1) * 16)) & 0xffff; break;
    case 19:
        i = byte8(bp, bw, x, y); w = i >> 2; v = (mem[w] >> ((i & 3) * 8)) & 0xff; break;
    case 20:
        i = nib4(bp, bw, x, y); w = i >> 3; v = (mem[w] >> ((i & 7) * 4)) & 0xf; break;
    default:
        if (known) *known = 0;
        return 0;
    }
    if (known && !marked(w))
        *known = 0;
    return v;
}

/* Public single-pixel access. A write is not an upload: it ends the deferred-upload regime (gfx_gsmem.c, "deferred uploads"), a read first
 * applies the uploads that were deferred, so every read sees the state a model without skipping would have. */
static void up_materialize(void);
static int upcopy_mode(void);
static void up_ev(const char *what, gu32 a, gu32 b);
static FILE *tr_log; static int tr_init; static gu32 tr_tick;
static void up_disturb(void);
static int up_active;           /* nonzero while deferred state exists (reads / writes must look at it) */

void gsmem_put(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 v, int known)
{
    if (up_active) {
        up_ev("disturb-put", psm, bp); up_ev("  put-xy", x, y);
        up_disturb();
    }
    put_raw(psm, bp, bw, x, y, v, known);
}

gu32 gsmem_get(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, int *known)
{
    if (up_active) {
        up_materialize();
    }
    return get_raw(psm, bp, bw, x, y, known);
}

/* bit address of pixel (x,y) (word*32 + bit offset), for the bijection test in port/tests/gfx */
gu64 gsmem_bitaddr(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y)
{
    if (!tables_ready)
        make_tables();
    switch (psm) {
    case 0: case 1: case 48: case 49: return (gu64)word32(psm, bp, bw, x, y) * 32;
    case 27: return (gu64)word32(0, bp, bw, x, y) * 32 + 24;
    case 36: return (gu64)word32(0, bp, bw, x, y) * 32 + 24;
    case 44: return (gu64)word32(0, bp, bw, x, y) * 32 + 28;
    case 2: case 10: case 50: case 58: return (gu64)half16(psm, bp, bw, x, y) * 16;
    case 19: return (gu64)byte8(bp, bw, x, y) * 8;
    case 20: return (gu64)nib4(bp, bw, x, y) * 4;
    }
    return 0;
}

/* ------------------------------------------------------------ page generations, bulk reads (task 2.3) */
gu32 gsmem_page_gen(gu32 page)
{
    return gen[page & (GSM_PAGES - 1)];
}

static gu64 range_sum(gu32 b0, gu32 b1)
{
    gu32 p0 = b0 >> 5, p1 = b1 >> 5, p;
    gu64 s = 0;

    if (p1 - p0 >= GSM_PAGES) {
        p0 = 0; p1 = GSM_PAGES - 1;
    }
    for (p = p0; p <= p1; p++)
        s += gen[p & (GSM_PAGES - 1)];
    return s;
}

gu64 gsmem_blocks_gen_sum(gu32 b0, gu32 b1)
{
    return range_sum(b0, b1);
}

/* page size in pixels (log2) and page row stride for a buffer width of `bw` (units of 64 pixels) */
static void geom(gu32 psm, gu32 bw, gu32 *lw, gu32 *lh, gu32 *pgw)
{
    switch (psm) {
    case 2: case 10: case 50: case 58: *lw = 6; *lh = 6; *pgw = pgw_of(bw); break;
    case 19: *lw = 7; *lh = 6; *pgw = pgw_of(bw >> 1); break;
    case 20: *lw = 7; *lh = 7; *pgw = pgw_of(bw >> 1); break;
    default: *lw = 6; *lh = 5; *pgw = pgw_of(bw); break;    /* 32-bit family, T8H / T4HL / T4HH use the 32-bit layout */
    }
}

void gsmem_rect_blocks(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, gu32 *b0, gu32 *b1)
{
    gu32 lw, lh, pgw, px0, px1, py0, py1, lo, hi;

    geom(psm, bw, &lw, &lh, &pgw);
    if (!w || !h) { *b0 = *b1 = bp; return; }
    px0 = x >> lw; px1 = (x + w - 1) >> lw; py0 = y >> lh; py1 = (y + h - 1) >> lh;
    lo = bp + (py0 * pgw + px0) * 32;
    hi = bp + (py1 * pgw + px1) * 32 + 31;
    *b0 = lo; *b1 = hi;
}


/* ------------------------------------------------------------ task 6.56: dead-write statistics and the dropped-tick knobs (diagnostic, off by default)
 * ZERO_DEADSTAT=<file>: for every write the model sees (upload, local copy destination) the 256-byte blocks it covers are followed until a later write covers the block completely before
 * any read (the write was DEAD there), a read touches it (CONSUMED), or the run ends. Writes of the interval after tick marker T are filed under T with the drawn / dropped phase of T.
 * Meaningful with ZERO_UPLOAD_SKIP=0 (with skipping the texture cache's stamps hide the reads from the model). Output: one line per tick at exit.
 * ZERO_DROPUP=1|2 (behaviour, a test knob that is NOT sound on its own): uploads (1) and also local copies (2) of a dropped tick are not applied to the model at all (gsmem_drop_wanted()). */
static int dd_on = -1, drop_mode = -1, gm_drawn = 1;
static int *dd_own;        /* [DD_BLK][512] op + 1 of the write that owns the pixel, 0 = none; exact for writes, block-wide for reads (conservative) */
static gu32 gm_tick;
extern int render_tick_drawn_t(gu32 tick, gu32 field) __attribute__((weak));
#define DD_BLK 16384u
#define DD_MAXT 20000u
static struct DdOp { gu32 nblk, dead, cons, part, psm, bp, w, h, src; } *dd_ops;
static FILE *dd_live;
static gu32 dd_nops, dd_capops;
typedef struct DdTick { gu32 drawn; gu32 nw[2]; gu64 blk[2], dead[2], cons[2], part[2]; gu64 bytes[2]; gu32 nr; } DdTick;   /* blk = pixels written, dead / cons = of those, killed / read before the run ended */
static DdTick dd_t[DD_MAXT];
static gu32 *dd_op_tick; static gu8 *dd_op_kind;
static FILE *dd_f;
static void dd_report(void)
{
    gu32 t, o;
    for (o = 0; o < dd_nops; o++) {
        DdTick *d = &dd_t[dd_op_tick[o]];
        int k = dd_op_kind[o];
        if (dd_live && !d->drawn && dd_ops[o].cons) fprintf(dd_live, "%u %u %x %u %u %u %u %u %u %u\n", (unsigned)dd_op_tick[o], k, (unsigned)dd_ops[o].src, dd_ops[o].psm, dd_ops[o].bp, dd_ops[o].w, dd_ops[o].h, dd_ops[o].nblk, dd_ops[o].dead, dd_ops[o].cons);
        d->blk[k] += dd_ops[o].nblk; d->dead[k] += dd_ops[o].dead; d->cons[k] += dd_ops[o].cons; d->part[k] += dd_ops[o].part;
    }
    for (t = 0; t < DD_MAXT; t++) {
        DdTick *d = &dd_t[t];
        if (!d->nw[0] && !d->nw[1]) continue;
        fprintf(dd_f, "%u %u | up %u %llu %llu %llu %llu %llu | cp %u %llu %llu %llu %llu %llu\n", (unsigned)t, (unsigned)d->drawn,
                (unsigned)d->nw[0], (unsigned long long)d->blk[0], (unsigned long long)d->dead[0], (unsigned long long)d->cons[0], (unsigned long long)d->part[0], (unsigned long long)d->bytes[0],
                (unsigned)d->nw[1], (unsigned long long)d->blk[1], (unsigned long long)d->dead[1], (unsigned long long)d->cons[1], (unsigned long long)d->part[1], (unsigned long long)d->bytes[1]);
    }
    fclose(dd_f); if (dd_live) fclose(dd_live);
}
static int dd_enabled(void)
{
    if (dd_on < 0) {
        const char *e = getenv("ZERO_DEADSTAT");
        dd_on = 0;
        if (e && *e && (dd_f = fopen(e, "w"))) { const char *l = getenv("ZERO_DEADSTAT_LIVE"); if (l && *l) dd_live = fopen(l, "w"); dd_on = 1; dd_own = (int *)calloc((size_t)DD_BLK * 512, sizeof(int)); if (!dd_own) ALLOC_DIE("gfx_gsmem.deadstat_own", (size_t)DD_BLK * 512 * sizeof(int)); atexit(dd_report); }
    }
    return dd_on;
}
static int *dd_own_unused;        /* [DD_BLK][512] op + 1 of the write that owns the pixel, 0 = none; exact for writes, block-wide for reads (conservative: a read consumes every owner in the blocks it touches) */
static void dd_walk(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, int write, gu32 op)
{
    gu32 bxs, bys, x0, y0, x1, y1, bx, by, i;
    switch (psm) {
    case 2: case 10: case 50: case 58: bxs = 16; bys = 8; break;
    case 19: bxs = 16; bys = 16; break;
    case 20: bxs = 32; bys = 16; break;
    default: bxs = 8; bys = 8; break;
    }
    if (!w || !h) return;
    x0 = x / bxs; x1 = (x + w - 1) / bxs; y0 = y / bys; y1 = (y + h - 1) / bys;
    for (by = y0; by <= y1; by++)
        for (bx = x0; bx <= x1; bx++) {
            gu32 b = (gu32)((gsmem_bitaddr(psm, bp, bw, bx * bxs, by * bys) >> 11) & (DD_BLK - 1));
            int *o = dd_own + (size_t)b * 512;
            if (!write) {
                for (i = 0; i < 512; i++)
                    if (o[i]) {
                        struct DdOp *q = &dd_ops[o[i] - 1];
                        gu32 sx = i % bxs, sy = i / bxs, px = bx * bxs + sx, py = by * bys + sy;
                        if (q->psm == psm && !(px >= x && px < x + w && py >= y && py < y + h)) continue;    /* same layout: only the pixels read; another layout (aliasing): the whole block */
                        q->cons++; o[i] = 0;
                    }
                continue;
            }
            {
                gu32 px0 = bx * bxs > x ? bx * bxs : x, px1 = (bx + 1) * bxs < x + w ? (bx + 1) * bxs : x + w;
                gu32 py0 = by * bys > y ? by * bys : y, py1 = (by + 1) * bys < y + h ? (by + 1) * bys : y + h, yy, xx;
                for (yy = py0; yy < py1; yy++)
                    for (xx = px0; xx < px1; xx++) {
                        int *q = &o[(yy - by * bys) * bxs + (xx - bx * bxs)];
                        if (*q) dd_ops[*q - 1].dead++;
                        *q = (int)op + 1;
                        dd_ops[op].nblk++;
                    }
                if (px1 - px0 == bxs && py1 - py0 == bys)          /* the whole 256-byte block is replaced: owners of the slots another layout would use die too */
                    for (i = bxs * bys; i < 512; i++) { if (o[i]) dd_ops[o[i] - 1].dead++; o[i] = 0; }
            }
        }
}
static void dd_write(int copy, gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, gu32 src)
{
    gu32 op;
    if (dd_capops <= dd_nops) {
        dd_capops = dd_capops ? dd_capops * 2 : 1u << 20;
        dd_ops = (struct DdOp *)realloc(dd_ops, dd_capops * sizeof *dd_ops);
        dd_op_tick = (gu32 *)realloc(dd_op_tick, dd_capops * sizeof *dd_op_tick);
        dd_op_kind = (gu8 *)realloc(dd_op_kind, dd_capops);
        if (!dd_ops || !dd_op_tick || !dd_op_kind) ALLOC_DIE("gfx_gsmem.deadstat_ops", dd_capops * (sizeof *dd_ops + 5));   /* ZERO_DEADSTAT only */
    }
    op = dd_nops++;
    memset(&dd_ops[op], 0, sizeof dd_ops[op]);
    dd_ops[op].psm = psm; dd_ops[op].bp = bp; dd_ops[op].w = w; dd_ops[op].h = h; dd_ops[op].src = src;
    dd_op_tick[op] = gm_tick < DD_MAXT ? gm_tick : DD_MAXT - 1; dd_op_kind[op] = (gu8)copy;
    dd_walk(psm, bp, bw, x, y, w, h, 1, op);
    { DdTick *d = &dd_t[dd_op_tick[op]]; d->drawn = (gu32)gm_drawn; d->nw[copy]++; d->bytes[copy] += (gu64)w * h; }
}
/* resolve the per-op counters into the per-tick sums (called when the report is written: ops finished) */
void gsmem_dead_write(int copy, gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, gu32 src) { if (dd_enabled()) dd_write(copy, psm, bp, bw, x, y, w, h, src); }
static int dd_ctx_copy, dd_skipcopy = -1;
void gsmem_dead_ctx(int copy) { dd_ctx_copy = copy; }
void gsmem_dead_read(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    if (dd_on <= 0) return;
    if (dd_skipcopy < 0) { const char *e = getenv("ZERO_DEADSTAT_SKIPCOPY"); dd_skipcopy = e && atoi(e); }   /* the read of a local copy of a dropped tick does not count: the copy is assumed skipped too */
    if (dd_skipcopy && dd_ctx_copy && !gm_drawn) return;
    dd_walk(psm, bp, bw, x, y, w, h, 0, 0);
}
void gsmem_set_phase(gu32 tick, int drawn) { gm_tick = tick; gm_drawn = drawn; }
int gsmem_phase_drawn(void) { return gm_drawn; }
int gsmem_drop_wanted(int copy)
{
    if (drop_mode < 0) { const char *e = getenv("ZERO_DROPUP"); drop_mode = e && *e ? atoi(e) : 0; }
    static int lo = -1, hi = -1;
    if (lo < 0) { const char *a = getenv("ZERO_DROPUP_FROM"), *b = getenv("ZERO_DROPUP_TO"); lo = a ? atoi(a) : 0; hi = b ? atoi(b) : 0x7fffffff; }
    return drop_mode && !gm_drawn && (!copy || drop_mode >= 2) && (int)gm_tick >= lo && (int)gm_tick <= hi;
}

gu64 gsmem_rect_gen_sum(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu32 lw, lh, pgw, px0, px1, py0, py1, py;
    gu64 s = 0;

    geom(psm, bw, &lw, &lh, &pgw);
    if (!w || !h)
        return 0;
    px0 = x >> lw; px1 = (x + w - 1) >> lw; py0 = y >> lh; py1 = (y + h - 1) >> lh;
    for (py = py0; py <= py1; py++)
        s += range_sum(bp + (py * pgw + px0) * 32, bp + (py * pgw + px1) * 32 + 31);
    return s;
}

/* Hash of the words of the pages a rectangle touches (physical model: the caller has materialized deferred uploads). Equal hashes: the same words, so the same
 * texels, whatever the generations did. Costs a pass over the pages instead of an unswizzle + convert. */
static int rpfast_gs(void)                           /* task 6.97 rpfast=0|1 (ZERO_RPFAST, default 1): two 32 bit lanes instead of a 64 bit multiply per word (both sides of every compare use this function) */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_RPFAST"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}
gu64 gsmem_rect_hash(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu32 lw, lh, pgw, px0, px1, py0, py1, py, p, p0, p1, i;
    gu64 hsh = 0xcbf29ce484222325ull;
    gu32 h1 = 0x9e3779b9u, h2 = 0x7f4a7c15u, nw = 0;
    const int fast = rpfast_gs();

    geom(psm, bw, &lw, &lh, &pgw);
    if (!w || !h)
        return 0;
    px0 = x >> lw; px1 = (x + w - 1) >> lw; py0 = y >> lh; py1 = (y + h - 1) >> lh;
    for (py = py0; py <= py1; py++) {
        p0 = (bp + (py * pgw + px0) * 32) >> 5;
        p1 = (bp + (py * pgw + px1) * 32 + 31) >> 5;
        if (p1 - p0 >= GSM_PAGES) { p0 = 0; p1 = GSM_PAGES - 1; }
        for (p = p0; p <= p1; p++) {
            const gu32 *pg = mem + (size_t)(p & (GSM_PAGES - 1)) * 2048;
            gfx_cnt.tex_hash_bytes += 8192;
            if (fast) {
#define RG_PAIR(a, c) { h1 = ((h1 >> 13 | h1 << 19) ^ (a)) * 0x85ebca6bu + (c) * 0xc2b2ae35u; h2 = (((h2 >> 19 | h2 << 13) ^ (a)) * 0x27d4eb2fu) ^ (c); }
                for (i = 0; i < 2048; i += 8) {
                    __builtin_prefetch(pg + i + 24);
                    RG_PAIR(pg[i], pg[i + 1]) RG_PAIR(pg[i + 2], pg[i + 3]) RG_PAIR(pg[i + 4], pg[i + 5]) RG_PAIR(pg[i + 6], pg[i + 7])
                }
#undef RG_PAIR
                nw += 2048;
                continue;
            }
            for (i = 0; i < 2048; i++)
                hsh = (hsh ^ pg[i]) * 0x100000001b3ull;
        }
    }
    if (fast) {
        h1 ^= nw; h2 += nw * 0x2545f491u;
        h1 ^= h1 >> 16; h1 *= 0x7feb352du; h1 ^= h1 >> 15; h1 *= 0x846ca68bu; h1 ^= h1 >> 16;
        h2 += h1; h2 ^= h2 >> 16; h2 *= 0x7feb352du; h2 ^= h2 >> 15; h2 *= 0x846ca68bu; h2 ^= h2 >> 16;
        return (gu64)h2 << 32 | h1;
    }
    return hsh;
}

static void fam_log(gu32 psm, gu32 *bwl, gu32 *bhl);
static gu32 blk_base(gu32 psm, gu32 bp, gu32 pg, gu32 lw, gu32 lh, gu32 X0, gu32 Y0);

/* Unswizzle of a rectangle into row-major `out` (CT32 / CT24 / CT16: one element per pixel, T8 / T4 / T8H / T4HL / T4HH: one byte). Task 6.13: the blocks the rectangle covers completely are
 * read as 64 words through the column tables (the byte, halfword or nibble index of a pixel inside its block is the table value; the model is little endian), the others pixel by pixel as before. */
static gu32 rd_es(gu32 psm)
{
    switch (psm) {
    case 0: case 48: case 1: case 49: return 4;
    case 2: case 10: case 50: case 58: return 2;
    case 19: case 20: case 27: case 36: case 44: return 1;
    }
    return 0;
}

static void rd_blk(gu32 psm, gu32 base, void *out, gu32 ob, gu32 w)
{
    const gu32 *m = mem + base;
    gu32 r, c;

    switch (psm) {
    case 0: case 48: {
        gu32 *o = (gu32 *)out + ob;
        for (r = 0; r < 8; r++, o += w)
            for (c = 0; c < 8; c++)
                o[c] = m[col32[r][c]];
        break;
    }
    case 1: case 49: {
        gu32 *o = (gu32 *)out + ob;
        for (r = 0; r < 8; r++, o += w)
            for (c = 0; c < 8; c++)
                o[c] = m[col32[r][c]] & 0xffffffu;
        break;
    }
    case 27: case 36: case 44: {
        gu8 *o = (gu8 *)out + ob;
        gu32 sh = psm == 44 ? 28 : 24, mk = psm == 27 ? 0xff : 0xf;
        for (r = 0; r < 8; r++, o += w)
            for (c = 0; c < 8; c++)
                o[c] = (gu8)((m[col32[r][c]] >> sh) & mk);
        break;
    }
    case 19: {
        const gu8 *bp8 = (const gu8 *)m;
        gu8 *o = (gu8 *)out + ob;
        for (r = 0; r < 16; r++, o += w)
            for (c = 0; c < 16; c++)
                o[c] = bp8[col8[r][c]];
        break;
    }
    case 20: {
        const gu8 *bp8 = (const gu8 *)m;
        gu8 *o = (gu8 *)out + ob;
        for (r = 0; r < 16; r++, o += w)
            for (c = 0; c < 32; c++) {
                gu32 i = col4[r][c];
                o[c] = (gu8)((bp8[i >> 1] >> ((i & 1) * 4)) & 15);
            }
        break;
    }
    default: {                                   /* 16-bit */
        const gu16 *hw = (const gu16 *)m;
        gu16 *o = (gu16 *)out + ob;
        for (r = 0; r < 8; r++, o += w)
            for (c = 0; c < 16; c++)
                o[c] = hw[col16[r][c]];
        break;
    }
    }
}

void gsmem_dead_read(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h);
int gsmem_read_rect(gu32 psm, gu32 bp, gu32 bw, gu32 x0, gu32 y0, gu32 w, gu32 h, void *out)
{
    gsmem_dead_read(psm, bp, bw, x0, y0, w, h);
    gu32 es = rd_es(psm), lw, lh, pg, bwl, bhl, bx, by, bx1, by1;

    if (up_active) {
        if (upcopy_mode() && w && h)
            gsmem_sync_rect(psm, bp, bw, x0, y0, w, h);
        else {
            up_materialize();
        }
    }
    if (!tables_ready)
        make_tables();
    gfx_cnt.tex_read_px += (gu64)w * h;
    if (!es)
        return 0;
    if (!w || !h)
        return 1;
    geom(psm, bw, &lw, &lh, &pg);
    fam_log(psm, &bwl, &bhl);
    bx1 = (x0 + w - 1) >> bwl; by1 = (y0 + h - 1) >> bhl;
    for (by = y0 >> bhl; by <= by1; by++)
        for (bx = x0 >> bwl; bx <= bx1; bx++) {
            gu32 X0 = bx << bwl, Y0 = by << bhl;
            if (X0 >= x0 && X0 + (1u << bwl) <= x0 + w && Y0 >= y0 && Y0 + (1u << bhl) <= y0 + h)
                rd_blk(psm, blk_base(psm, bp, pg, lw, lh, X0, Y0), out, (Y0 - y0) * w + (X0 - x0), w);
            else {
                gu32 ya = Y0 > y0 ? Y0 : y0, yb = Y0 + (1u << bhl), xa = X0 > x0 ? X0 : x0, xb = X0 + (1u << bwl), Y, X;
                if (yb > y0 + h) yb = y0 + h;
                if (xb > x0 + w) xb = x0 + w;
                for (Y = ya; Y < yb; Y++)
                    for (X = xa; X < xb; X++) {
                        gu32 v = get_raw(psm, bp, bw, X, Y, 0), o = (Y - y0) * w + (X - x0);
                        if (es == 4) ((gu32 *)out)[o] = v;
                        else if (es == 2) ((gu16 *)out)[o] = (gu16)v;
                        else ((gu8 *)out)[o] = (gu8)v;
                    }
            }
        }
    return 1;
}

const gu32 *gsmem_words(void)
{
    return mem;
}

gu64 gsmem_hash(void)
{
    const gu8 *p = (const gu8 *)mem;
    gu64 h = 0xcbf29ce484222325ull;
    gu32 i;
    for (i = 0; i < GS_WORDS * 4u; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* ------------------------------------------------------------ host -> local writes (task 6.13)
 *
 * The result of the pixel loop that this replaces (kept as the oracle in port/tests/gfx/test_gsmem_fast.c): pixel p = 0 .. n-1 of the w x h rectangle, row-major, is put_raw()ed
 * with known = 1 until the first pixel whose source bytes are not all inside `have`. The model words, the written bits, and the generation counters (gen[page], gsmem_epoch,
 * which grow by one per pixel write that changes its word) are what the callers depend on.
 *
 * Fast path: the pixels of a block (8x8 CT32 / CT24 / T8H / T4HL / T4HH, 16x8 CT16, 16x16 T8, 32x16 T4) that lies completely inside the rectangle are written block by block: a
 * block is 64 contiguous words, all of which are written, so the written bits are two whole bitmap words, the page is one, and the swizzle inside the block is a fixed table
 * (col32 / col16 / col8 / col4 place the pixels of the block in a buffer that is compared with the 64 words) Per word: new value against old value, one counter step per changed
 * word. That is the count the pixel loop produces when no two pixels of the rectangle share a field of a word (each field is then written once, and a word step happens exactly
 * for each field whose value differs, in whatever order): guaranteed by `no_alias` below; if it does not hold, or for the blocks the rectangle covers only partly, the pixels are
 * written one at a time by put_raw like before (counters for x / y instead of a division per pixel). */
static gu32 ld_pix(const gu8 *buf, gu32 bits, gu32 p, int al)
{
    gu32 bo;
    switch (bits) {
    case 32: bo = p * 4; return al ? *(const gu32 *)(buf + bo) : (gu32)(buf[bo] | buf[bo+1] << 8 | buf[bo+2] << 16 | (gu32)buf[bo+3] << 24);
    case 24: bo = p * 3; return buf[bo] | buf[bo+1] << 8 | buf[bo+2] << 16;
    case 16: bo = p * 2; return al ? *(const gu16 *)(buf + bo) : (gu32)(buf[bo] | buf[bo+1] << 8);
    case 8: return buf[p];
    default: return (p & 1) ? buf[p >> 1] >> 4 : buf[p >> 1] & 15;
    }
}

/* the pixels p0 .. p1-1 (row-major in the rectangle) one at a time, exactly as the original loop */
static void write_px(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, const gu8 *buf, gu32 bits, gu32 p0, gu32 p1)
{
    gu32 p = p0, row = p0 / w, col = p0 - row * w;
    int al = !((uintptr_t)buf & 3);

    for (; p < p1; p++) {
        put_raw(psm, bp, bw, x + col, y + row, ld_pix(buf, bits, p, al), 1);
        if (++col == w) { col = 0; row++; }
    }
}

/* log2 of the block size in pixels (8x8 for the 32-bit layouts, 16x8 CT16, 16x16 T8, 32x16 T4) */
static void fam_log(gu32 psm, gu32 *bwl, gu32 *bhl)
{
    switch (psm) {
    case 2: case 10: case 50: case 58: *bwl = 4; *bhl = 3; break;
    case 19: *bwl = 4; *bhl = 4; break;
    case 20: *bwl = 5; *bhl = 4; break;
    default: *bwl = 3; *bhl = 3; break;
    }
}

/* first word of the 64-word block that holds pixel (X0, Y0), a block corner; lw / lh / pg from geom() */
static gu32 blk_base(gu32 psm, gu32 bp, gu32 pg, gu32 lw, gu32 lh, gu32 X0, gu32 Y0)
{
    gu32 page = (Y0 >> lh) * pg + (X0 >> lw), blk;
    switch (psm) {
    case 2: blk = blk16[(Y0 >> 3) & 7][(X0 >> 4) & 3]; break;
    case 10: blk = blk16s[(Y0 >> 3) & 7][(X0 >> 4) & 3]; break;
    case 50: blk = blk16z[(Y0 >> 3) & 7][(X0 >> 4) & 3]; break;
    case 58: blk = blk16sz[(Y0 >> 3) & 7][(X0 >> 4) & 3]; break;
    case 19: blk = blk32[(Y0 >> 4) & 3][(X0 >> 4) & 7]; break;
    case 20: blk = blk16[(Y0 >> 4) & 7][(X0 >> 5) & 3]; break;
    case 48: case 49: blk = blk32z[(Y0 >> 3) & 3][(X0 >> 3) & 7]; break;
    default: blk = blk32[(Y0 >> 3) & 3][(X0 >> 3) & 7]; break;
    }
    return ((bp + page * 32 + blk) * 64) & (GS_WORDS - 1);
}

/* CT32 / CT24 / T8H / T4HL / T4HH: block of 8x8 pixels whose words start at `base`, first pixel at p = pb, row stride w */
#define BLK32(NAME, LD, MERGE) \
static void NAME(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al) \
{ \
    gu32 *m = mem + base, ch = 0, r, c; \
    (void)al; \
    for (r = 0; r < 8; r++) { \
        gu32 p = pb + r * w; \
        for (c = 0; c < 8; c++, p++) { \
            gu32 *o = m + col32[r][c], old = *o, nv; \
            nv = MERGE(old, LD); \
            if (nv != old) { *o = nv; ch++; } \
        } \
    } \
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; } \
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u; \
}
#define M_ALL(old, v) (v)
#define M_24(old, v) (((old) & 0xff000000u) | (v))
#define M_T8H(old, v) (((old) & 0x00ffffffu) | ((v) << 24))
#define M_T4HL(old, v) (((old) & 0xf0ffffffu) | ((v) << 24))
#define M_T4HH(old, v) (((old) & 0x0fffffffu) | ((v) << 28))
BLK32(blk_ct32u, ld_pix(buf, 32, p, 0), M_ALL)
static void blk_ct32(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)     /* word-aligned source: the common case */
{
    gu32 *m = mem + base, ch = 0, r;
    const gu32 *s0 = (const gu32 *)buf + pb;
    (void)al;
    for (r = 0; r < 8; r++, s0 += w) {
        const gu8 *ct = col32[r];
        gu32 *o;
#define ONE32(c) o = m + ct[c]; if (s0[c] != *o) { *o = s0[c]; ch++; }
        ONE32(0) ONE32(1) ONE32(2) ONE32(3) ONE32(4) ONE32(5) ONE32(6) ONE32(7)
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}
BLK32(blk_ct24, ld_pix(buf, 24, p, 0), M_24)
BLK32(blk_t8h, buf[p], M_T8H)
BLK32(blk_t4hl, ld_pix(buf, 4, p, 0), M_T4HL)
BLK32(blk_t4hh, ld_pix(buf, 4, p, 0), M_T4HH)

/* CT16 (16x8), T8 (16x16), T4 (32x16): the block image is built in a 256-byte buffer (little-endian: the byte / halfword / nibble index of col16 / col8 / col4 is the
 * position in the block's 64 words), then compared word by word with the model */
static void blk_16(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)
{
    gu32 *m = mem + base, ch = 0, k, r, c;
    gu16 img[128];
    for (r = 0; r < 8; r++) {
        gu32 p = pb + r * w;
        for (c = 0; c < 16; c++)
            img[col16[r][c]] = (gu16)ld_pix(buf, 16, p + c, al);
    }
    for (k = 0; k < 64; k++) {
        gu32 old = m[k], nv = img[2 * k] | (gu32)img[2 * k + 1] << 16, x = nv ^ old;
        if (x) { m[k] = nv; ch += ((x & 0xffff) != 0) + ((x >> 16) != 0); }
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}

static void blk_8(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)
{
    gu32 *m = mem + base, ch = 0, k, r, c;
    gu8 img[256];
    (void)al;
    for (r = 0; r < 16; r++) {
        const gu8 *s = buf + pb + r * w;
        for (c = 0; c < 16; c++)
            img[col8[r][c]] = s[c];
    }
    for (k = 0; k < 64; k++) {
        gu32 old = m[k], nv = img[4 * k] | img[4 * k + 1] << 8 | img[4 * k + 2] << 16 | (gu32)img[4 * k + 3] << 24, x = nv ^ old;
        if (x) {
            m[k] = nv;
            x = (x | x >> 1 | x >> 2 | x >> 3 | x >> 4 | x >> 5 | x >> 6 | x >> 7) & 0x01010101u;       /* one bit per byte that differs */
            ch += (x * 0x01010101u) >> 24;
        }
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}

static void blk_4(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)
{
    gu32 *m = mem + base, ch = 0, k, r, c;
    gu8 img[256];
    (void)al;
    memset(img, 0, sizeof img);
    for (r = 0; r < 16; r++) {
        gu32 p = pb + r * w;
        for (c = 0; c < 32; c++, p++) {
            gu32 i = col4[r][c], v = (p & 1) ? buf[p >> 1] >> 4 : buf[p >> 1] & 15;
            img[i >> 1] |= (gu8)(v << ((i & 1) * 4));
        }
    }
    for (k = 0; k < 64; k++) {
        gu32 old = m[k], nv = img[4 * k] | img[4 * k + 1] << 8 | img[4 * k + 2] << 16 | (gu32)img[4 * k + 3] << 24, x = nv ^ old;
        if (x) {
            m[k] = nv;
            x = (x | x >> 1 | x >> 2 | x >> 3) & 0x11111111u;                                           /* one bit per nibble that differs */
            ch += (x * 0x11111111u) >> 28;
        }
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}


/* ------------------------------------------------------------ task 6.68: block kernels of the 8-bit and 4-bit formats, partial blocks, prefetch switches
 * The old kernels above (blk_8, blk_4) scatter every source byte / nibble into a 256-byte image through col8 / col4 (6 and 16 ARM instructions per byte / nibble) and compare the image
 * with the model afterwards. The new ones gather: every destination word is built from its source bytes through a table of source offsets for the row stride of the upload (off8 / off4,
 * rebuilt when the stride changes) and compared at once; the number of changed fields is counted with the same arithmetic on the xor of old and new word, so every result (words, counters
 * of the page generations, epoch, written bits) is equal to the old kernels'. Word 2p + 1 reads the bytes next to those of word 2p (T8) or the other nibbles of the same bytes (T4): a pair
 * of words per step, 8 source bytes loaded for two words of T4. */
#ifdef GSMEM_KC
static gu64 gsmem_kc[6];     /* unit test only: blocks by kernel (blk_8n, blk_4n, blk_4, blk_8, other) and partial blocks */
#endif
static gu32 nzb(gu32 x)          /* number of non-zero bytes of x */
{
    x = (((x & 0x7f7f7f7fu) + 0x7f7f7f7fu) | x) & 0x80808080u;
    return ((x >> 7) * 0x01010101u) >> 24;
}
static gu32 nzn(gu32 x)          /* number of non-zero nibbles of x */
{
    x = (((x & 0x77777777u) + 0x77777777u) | x) & 0x88888888u;
    return ((x >> 3) * 0x11111111u) >> 28;
}

static void blk_8n(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)
{
    gu32 *m = mem + base, ch = 0, p;
    const gu8 *s = buf + pb;
    (void)al;
    if (off8_w != w) {
        for (p = 0; p < 32; p++) {
            gu32 j;
            for (j = 0; j < 4; j++) off8[p][j] = (gu32)(inv8[2 * p][j] >> 4) * w + (inv8[2 * p][j] & 15);
        }
        off8_w = w;
    }
    for (p = 0; p < 32; p++) {
        const gu32 *o = off8[p];
        const gu8 *a = s + o[0], *b = s + o[1], *c = s + o[2], *d = s + o[3];
        gu32 n0 = a[0] | b[0] << 8 | c[0] << 16 | (gu32)d[0] << 24;
        gu32 n1 = a[1] | b[1] << 8 | c[1] << 16 | (gu32)d[1] << 24;
        gu32 x0 = n0 ^ m[2 * p], x1 = n1 ^ m[2 * p + 1];
        if (x0) { m[2 * p] = n0; ch += nzb(x0); }
        if (x1) { m[2 * p + 1] = n1; ch += nzb(x1); }
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}

/* w even and pb (the first pixel of the block in the source) even: the source nibble of every pixel sits in the byte r * (w / 2) + c / 2, the nibble is the low one for an even column */
static void blk_4n(const gu8 *buf, gu32 pb, gu32 w, gu32 base, int al)
{
    gu32 *m = mem + base, ch = 0, p;
    const gu8 *s = buf + (pb >> 1);
    (void)al;
    if (off4_w != w) {
        for (p = 0; p < 32; p++) {
            gu32 j;
            for (j = 0; j < 8; j++) off4[p][j] = (gu32)(inv4[2 * p][j] >> 5) * (w >> 1) + ((inv4[2 * p][j] & 31) >> 1);
        }
        off4_w = w;
    }
    for (p = 0; p < 32; p++) {
        const gu32 *o = off4[p];
        gu32 qe = s[o[0]] | s[o[2]] << 8 | s[o[4]] << 16 | (gu32)s[o[6]] << 24;      /* the source bytes of nibble slots 0, 2, 4, 6 */
        gu32 qo = s[o[1]] | s[o[3]] << 8 | s[o[5]] << 16 | (gu32)s[o[7]] << 24;      /* and 1, 3, 5, 7 */
        gu32 n0 = (qe & 0x0f0f0f0fu) | (qo & 0x0f0f0f0fu) << 4;                       /* even word: low nibbles */
        gu32 n1 = (qe >> 4 & 0x0f0f0f0fu) | (qo & 0xf0f0f0f0u);                       /* odd word: high nibbles */
        gu32 x0 = n0 ^ m[2 * p], x1 = n1 ^ m[2 * p + 1];
        if (x0) { m[2 * p] = n0; ch += nzn(x0); }
        if (x1) { m[2 * p + 1] = n1; ch += nzn(x1); }
    }
    if (ch) { gen[base >> 11] += ch; gsmem_epoch += ch; }
    wr_bits[base >> 5] = ~0u; wr_bits[(base >> 5) + 1] = ~0u;
}

/* A block the rectangle covers only partly: the covered pixels, one at a time, at their place in the block (what put_raw does, minus the page / block address arithmetic of every pixel). */
static void part_blk(gu32 psm, gu32 base, const gu8 *buf, gu32 bits, int al, gu32 w, gu32 nreal, gu32 x, gu32 y, gu32 X0, gu32 Y0, gu32 xa, gu32 xb, gu32 ya, gu32 yb)
{
    gu32 Y, X;
    for (Y = ya; Y < yb; Y++) {
        gu32 p = (Y - y) * w + (xa - x), ly = Y - Y0;
        for (X = xa; X < xb; X++, p++) {
            gu32 lx = X - X0, v, i, wd;
            if (p >= nreal) break;
            v = ld_pix(buf, bits, p, al);
            mark_on = 1;
            switch (psm) {
            case 0: case 48: store(base + col32[ly][lx], v); break;
            case 1: case 49: wd = base + col32[ly][lx]; store(wd, (mem[wd] & 0xff000000u) | (v & 0xffffff)); break;
            case 27: wd = base + col32[ly][lx]; store(wd, (mem[wd] & 0x00ffffffu) | ((v & 0xff) << 24)); break;
            case 36: wd = base + col32[ly][lx]; store(wd, (mem[wd] & 0xf0ffffffu) | ((v & 0xf) << 24)); break;
            case 44: wd = base + col32[ly][lx]; store(wd, (mem[wd] & 0x0fffffffu) | ((v & 0xf) << 28)); break;
            case 2: case 10: case 50: case 58:
                i = col16[ly][lx]; wd = base + (i >> 1);
                store(wd, (mem[wd] & ~(0xffffu << ((i & 1) * 16))) | ((v & 0xffff) << ((i & 1) * 16))); break;
            case 19:
                i = col8[ly][lx]; wd = base + (i >> 2);
                store(wd, (mem[wd] & ~(0xffu << ((i & 3) * 8))) | ((v & 0xff) << ((i & 3) * 8))); break;
            default:
                i = col4[ly][lx]; wd = base + (i >> 3);
                store(wd, (mem[wd] & ~(0xfu << ((i & 7) * 4))) | ((v & 0xf) << ((i & 7) * 4))); break;
            }
        }
    }
}

/* task 6.68 key uppld (ZERO_UPPLD, default 0 = no prefetch hint anywhere): bit 0 = while a block is written, the source rows of the next block of the rectangle are prefetched; bit 1 = also its
 * 256 bytes of the model; bit 2 = the compare of a contiguous range (mem_eq, n >= 512) prefetches 128 bytes ahead. Timing only, never a result. Default off: the console's hobench (6.38) found
 * prefetch slower on short cold runs; upbench=1 measures each bit and the numbers decide. */
static int uppld_v = -1;
static int uppld(void)
{
    if (uppld_v < 0) { const char *e = getenv("ZERO_UPPLD"); uppld_v = e && *e ? atoi(e) & 7 : 0; }
    return uppld_v;
}
void gsmem_set_uppld(int v) { uppld_v = v & 7; }
static void blk_pld(int pl, const gu8 *buf, gu32 bits, gu32 pb, gu32 w, gu32 rows, gu32 base)
{
    gu32 r, k;
    if (pl & 1)
        for (r = 0; r < rows; r++) __builtin_prefetch(buf + (((gu64)(pb + r * w) * bits) >> 3));
    if (pl & 2)
        for (k = 0; k < 64; k += 8) __builtin_prefetch(mem + base + k);
}

static void gsmem_write_host_body(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, const gu8 *buf, gu32 have, int nk);
void gsmem_write_host(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, const gu8 *buf, gu32 have)      /* task 6.24: the GS-model write of an upload, clocked under mprof */
{
    MPT_BEGIN(t0);
    int _s = st_in(ST_R_GSWRITE, -1);
    SP_V(SPR_WR, gsmem_write_host_body(psm, bp, bw, x, y, w, h, buf, have, 1));
    st_out(_s);
    if (t0) { MPT_END(MPRV_UP + MPU_WR, t0); mp_r[MPRV_UP + MPU_WRB] += have; }
}
void gsmem_write_host_old(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, const gu8 *buf, gu32 have)     /* the write path as it was before task 6.68 (unit test, upbench) */
{
    gsmem_write_host_body(psm, bp, bw, x, y, w, h, buf, have, 0);
}
/* nk = 0: the kernels and the partial-block loop of before task 6.68; nk = 1: blk_8n, blk_4n (w even), part_blk, the prefetch switches. Same model, counters and written bits either way. */
static void gsmem_write_host_body(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, const gu8 *buf, gu32 have, int nk)
{
    gu32 n = w * h, bits = gsmem_psm_bits(psm), nreal, hr, rem, nrows, lw, lh, pg, bwl, bhl, bx, by, bx1, by1;
    void (*fn)(const gu8 *, gu32, gu32, gu32, int) = 0;
    int al = !((uintptr_t)buf & 3), pl = nk ? uppld() : 0;

    gfx_cnt.up_write_bytes += have;
    if (!w || !h || !bits)
        return;
    if (!tables_ready)
        make_tables();

    /* pixels the loop reaches: those whose source bytes (p * bits / 8 up to the end of the pixel) are inside `have` */
    switch (bits) {
    case 32: nreal = have / 4; break;
    case 24: nreal = have / 3; break;
    case 16: nreal = have / 2; break;
    case 8: nreal = have; break;
    default: nreal = have > 0x7fffffffu ? n : have * 2; break;
    }
    if (nreal > n)
        nreal = n;
    if (!nreal)
        return;
    hr = nreal / w; rem = nreal - hr * w; nrows = hr + (rem != 0);

    switch (psm) {
    case 0: case 48: fn = al ? blk_ct32 : blk_ct32u; break;
    case 1: case 49: fn = blk_ct24; break;
    case 27: fn = blk_t8h; break;
    case 36: fn = blk_t4hl; break;
    case 44: fn = blk_t4hh; break;
    case 2: case 10: case 50: case 58: fn = blk_16; break;
    case 19: fn = nk && pair_ok ? blk_8n : blk_8; break;
    default: fn = nk && pair_ok && !(w & 1) ? blk_4n : blk_4; break;
    }
    geom(psm, bw, &lw, &lh, &pg);
    fam_log(psm, &bwl, &bhl);
    {   /* no two pixels share a field: x stays inside the page row, and the pages of the rectangle fit the 512 page slots of the model without wrapping into each other */
        gu32 pmin = (y >> lh) * pg + (x >> lw), pmax = ((y + nrows - 1) >> lh) * pg + ((x + w - 1) >> lw);
        if (((x + w - 1) >> lw) >= pg || pmax - pmin >= GSM_PAGES) {
            write_px(psm, bp, bw, x, y, w, buf, bits, 0, nreal);
            return;
        }
    }
    bx1 = (x + w - 1) >> bwl; by1 = (y + nrows - 1) >> bhl;
    for (by = y >> bhl; by <= by1; by++)
        for (bx = x >> bwl; bx <= bx1; bx++) {
            gu32 X0 = bx << bwl, Y0 = by << bhl, base = blk_base(psm, bp, pg, lw, lh, X0, Y0);
            if (X0 >= x && X0 + (1u << bwl) <= x + w && Y0 >= y && Y0 + (1u << bhl) <= y + hr) {
                if (pl && X0 + (2u << bwl) <= x + w)      /* the next block of the row, if it is a whole one too */
                    blk_pld(pl, buf, bits, (Y0 - y) * w + (X0 + (1u << bwl) - x), w, 1u << bhl, blk_base(psm, bp, pg, lw, lh, X0 + (1u << bwl), Y0));
                { gu32 pbv = (Y0 - y) * w + (X0 - x);
#ifdef GSMEM_KC
                  gsmem_kc[fn == blk_8n ? 0 : fn == blk_4n && !(pbv & 1) ? 1 : fn == blk_4 || fn == blk_4n ? 2 : fn == blk_8 ? 3 : 4]++;
#endif
                  (fn == blk_4n && (pbv & 1) ? blk_4 : fn)(buf, pbv, w, base, al); }          /* blk_4n needs an even first pixel (the rectangle starts at an odd x: the old kernel) */
            } else {                                                /* the rectangle covers the block only partly: its pixels one by one */
                gu32 ya = Y0 > y ? Y0 : y, yb = Y0 + (1u << bhl), xa = X0 > x ? X0 : x, xb = X0 + (1u << bwl), Y, X;
                if (yb > y + nrows) yb = y + nrows;
                if (xb > x + w) xb = x + w;
                if (nk) {
#ifdef GSMEM_KC
                    gsmem_kc[5]++;
#endif
                    part_blk(psm, base, buf, bits, al, w, nreal, x, y, X0, Y0, xa, xb, ya, yb);
                    continue;
                }
                for (Y = ya; Y < yb; Y++)
                    for (X = xa; X < xb; X++) {
                        gu32 p = (Y - y) * w + (X - x);
                        if (p < nreal) {
                            put_raw(psm, bp, bw, X, Y, ld_pix(buf, bits, p, al), 1);
                        }
                    }
            }
        }
}

/* ------------------------------------------------------------ deferred uploads (design decision 8, task 2.3)
 *
 * What the game does: every tick it re-uploads the same set of textures and CLUTs (room 1: 75 uploads, 867 KB, byte-identical tick to
 * tick, same EE source addresses), in a few groups with draws in between. The uploads overlap each other (CLUTs are packed 4 blocks apart
 * but occupy 6; a 516 KB CT32 upload covers the area of later T8 uploads), so a page is written with different data several times per
 * tick and "no other write to those pages since the last identical upload" (the rule as first written in decision 8) is never true in
 * room 1 (measured: 0 of 75 uploads skipped, doc section 5). What does hold: the SEQUENCE of uploads repeats, and applying a sequence of
 * rectangle writes twice equals applying it once (each word ends with the value of the last upload that covers it, whatever the
 * start state was). So after one complete tick has been applied (the reference sequence `ref`), the model is at the fixed point of the
 * sequence at every tick boundary, and a tick whose uploads are the same as `ref` (same destination rectangle, same EE source address,
 * same size, compare equal) changes nothing at its end.
 *
 * Mid-tick the logical state is the fixed point plus the prefix of the sequence uploaded so far. The write is therefore DEFERRED:
 * a matching upload is logged (`cur`, the buffer is kept) and not written. The deferred uploads are written, in order, as soon as
 * anything could look at the model:
 *   - any read of the model (gsmem_get, gsmem_read_rect, readback, local copy): exact by construction, the log holds the real data
 *     of the new uploads, not the reference data;
 *   - any write that is not an upload (gsmem_put, local copy): the regime ends;
 *   - an upload that differs from the reference at its position (or has no known source address): everything deferred so far is written,
 *     the tick continues like a model without skipping, and the tick's own sequence becomes the new reference at the tick end;
 *   - the end of a tick that was shorter than the reference.
 * What is not exact: a texture-cache entry validated by position stamp (gsmem_stamp, below) instead of by re-reading the model. A skip
 * decision rests on a compare of a sparse sample of the data (mode 1) or all of it (mode 2); in mode 1 one deferred upload per tick is
 * compared in full against the reference (rotation, gsmem_tick) and a difference ends the regime and invalidates every stamp. */
#define NLOG 1024
#ifdef PORT_GFX_DIAG
#include "gfx_src.h"
#define GSRC_STAMP(u) ((u)->src = (unsigned short)gfx_src_cur)
#define GSRC_BOOK_BEGIN(u) unsigned _gs_o = gfx_src_on ? gfx_src_swap((u)->src) : 0
#define GSRC_BOOK_END() do { if (gfx_src_on) gfx_src_set(_gs_o); } while (0)
#else
#define GSRC_STAMP(u) ((void)0)
#define GSRC_BOOK_BEGIN(u) ((void)0)
#define GSRC_BOOK_END() ((void)0)
#endif
typedef struct Up {
    GsUpDesc d;
    gu32 nbytes, b0, b1;       /* b0..b1: block extent of the destination rectangle */
    gu8 *data;                 /* host-layout data of the upload: malloc'ed and owned, or (borrowed) a pointer into EE memory */
    gu8 *shadow;               /* ZERO_UPSKIP_SHADOW=1 (test): copy of a borrowed upload taken at its DMA, compared with the source whenever the pointer is read */
    gu32 samp_ep, full_ep;     /* task 6.95: the identity epoch of an upload whose sample compare (samp_ep) / rotating full compare (full_ep) against this (reference) entry passed; 0 = none. Meaningful on the reference entries only */
    unsigned borrowed:1;       /* task 6.3: data is not a copy. Only entries deferred while `lazy` are borrowed; see up_materialize() for how long the pointer is read */
    unsigned kind:1;           /* task 6.45 (upcopy): 0 = upload, 1 = local copy (data = CopyEnt, nbytes 0); bit fields: sizeof(Up) is unchanged */
    unsigned done:1;           /* task 6.45: the entry is already in the model (a written upload, a copy): up_materialize skips it */
#ifdef PORT_GFX_DIAG
    unsigned short src;        /* task 6.65: the source that sent it; a deferred write is booked to it */
#endif
} Up;

#define NDIRTY 256
static gu32 dirt[NDIRTY][2], ndirty;       /* task 6.45 (upcopy): extents the tick's real operations wrote while the log is lazy */
static int dirty_full;
static Up ref[NLOG], cur[NLOG];
static gu32 nref, ncur, retained, regime = 1, rot_pos;
static int matching;           /* ref is valid and the uploads of this tick so far equal ref[0..ncur) */
static int lazy;               /* matching and cur[] has not been written to the model */
static gu32 up_mode = 99, cap_bytes = 24u << 20;
static int shadow_on;
static GsUpStats stt;
static gu64 tx_skipped, tx_skipped_bytes, tx_claims, tx_bad;       /* task 6.24 (texid) */
static gu64 tx_samp, tx_samp_claims, tx_samp_bad;      /* task 6.95: compares answered from the epoch memo / claims checked by texid=2 / claims refuted */
static int texid_mode(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_TEXID"); v = e && *e ? atoi(e) : 0; if (v < 0 || v > 2) v = 0; }
    return v;
}
void gsmem_texid_stats(gu64 *skipped, gu64 *skipped_bytes, gu64 *claims, gu64 *bad) { *skipped = tx_skipped; *skipped_bytes = tx_skipped_bytes; *claims = tx_claims + tx_samp_claims; *bad = tx_bad + tx_samp_bad; }   /* task 6.95: the compares answered from the epoch memo count as identity skips, their checks as claims */
static FILE *up_log, *hash_log;
static int up_log_init, up_atexit, hash_init;
/* task 6.53: the environment is read once. It was read for every upload while ZERO_UPSKIP_STATS was unset (the console default): getenv walks the whole environment, 2 x 32 k ARM instructions in a fight tick (strlen + strncmp). */
static void upskip_report(void);
static void up_stats_arm(void)
{
    static int checked;
    if (checked) return;
    checked = 1;
    if (getenv("ZERO_UPSKIP_STATS")) { up_atexit = 1; atexit(upskip_report); }
}
static gu32 hash_every = 100;

static gu32 mode_of(void)
{
    if (up_mode == 99) {
        const char *e = getenv("ZERO_UPLOAD_SKIP"), *c = getenv("ZERO_UPSKIP_MB");
        up_mode = e && *e ? (gu32)atoi(e) : 1;
        if (up_mode > 2)
            up_mode = 1;
        if (c && *c)
            cap_bytes = (gu32)atoi(c) << 20;
        shadow_on = getenv("ZERO_UPSKIP_SHADOW") != 0;
    }
    return up_mode;
}

void gsmem_set_upskip(gu32 m)
{
    mode_of();
    up_mode = m > 2 ? 1 : m;
}

gu32 gsmem_get_upskip(void)
{
    return mode_of();
}

/* Task 6.27: the two allocations of the upload-skipping machinery (a reference copy and the copy that makes a deferred upload owned, 256 to 504 KB each, several in a burst at a screen change) used to end the
 * process with fprintf(stderr) + abort() when malloc returned NULL, which on the 3DS leaves no trace in any log (docs/phase6/6.27-native3-loss.md: the heap is within 0.3 to 1.7 MiB of its end there with
 * native=3 skinkb=1024). Upload skipping is an optimisation: when the copy cannot be made the log is voided exactly as when the retained-bytes cap is reached (up_reject), and the upload is written from its source.
 * Test knobs, off by default: ZERO_TEST_UPLOAD_OOM=n makes every n-th of these allocations fail; ZERO_TEST_UPLOAD_OOM_LEGACY=1 makes a failure end the process the old way (negative control). */
static gu32 oom_every = 0xffffffffu, oom_count, oom_total, oom_first, oom_last;
static uint64_t oom_bytes;
static int oom_legacy;
extern unsigned gfx_build_tick __attribute__((weak));       /* not linked into every test program */
#ifdef __3DS__
/* plat_3ds.c: heap state in KiB (heap area, in use, free blocks inside the arena, largest free block, linear free); the answer to "exhaustion or fragmentation" */
extern void plat_heap_state(unsigned *v) __attribute__((weak));
#endif
static void *up_alloc(gu32 n, const char *what)
{
    void *p;
    if (oom_every == 0xffffffffu) {
        const char *e = getenv("ZERO_TEST_UPLOAD_OOM");
        oom_every = e && atoi(e) > 0 ? (gu32)atoi(e) : 0;
        oom_legacy = getenv("ZERO_TEST_UPLOAD_OOM_LEGACY") && atoi(getenv("ZERO_TEST_UPLOAD_OOM_LEGACY"));
    }
    p = (oom_every && ++oom_count % oom_every == 0) || ALLOC_INJ(what) ? 0 : up_big_alloc(n);
    if (!p) {
        ALLOC_FAIL(what, n);
        if (oom_legacy) { fprintf(stderr, "gfx: out of memory (%s)\n", what); abort(); }
        gu32 t = &gfx_build_tick ? gfx_build_tick : 0;
        if (!oom_total) oom_first = t;
        oom_last = t; oom_bytes += n;
        if (oom_total++ < 8) {
            { unsigned q[5]; up_pool_state(q); plat_log("gfx:   upload arena (task 6.82) %u KiB, live %u, peak %u, largest free %u, %u asks fell back to malloc\n", q[0], q[1], q[2], q[3], q[4]); }
            plat_log("gfx: out of memory (%s, %u bytes): upload skipping is voided for this tick, the run continues (failure %u, tick %u)\n", what, (unsigned)n, (unsigned)oom_total, (unsigned)t);
#ifdef __3DS__
            if (plat_heap_state) { unsigned v[5]; plat_heap_state(v); plat_log("gfx:   heap area %u KiB, in use %u KiB, free blocks %u KiB, largest free block %u KiB, linear free %u KiB\n", v[0], v[1], v[2], v[3], v[4]); }
#endif
        }
    }
    return p;
}
static void up_reject(void);

static void log_free(Up *l, gu32 *n)
{
    gu32 i;
    for (i = 0; i < *n; i++) {
        if (!l[i].borrowed) {
            retained -= l[i].nbytes;
            up_big_free(l[i].data);
        }
        up_big_free(l[i].shadow);
        l[i].shadow = 0;
    }
    *n = 0;
}

static void upskip_clear(void)
{
    log_free(ref, &nref);
    log_free(cur, &ncur);
    retained = 0;
    matching = lazy = up_active = 0;
    ndirty = 0; dirty_full = 0;
    regime++;
}

static int sample_same(const gu8 *a, const gu8 *b, gu32 need);
static gu64 shadow_checked, shadow_bad;
static void shadow_check(const Up *c)      /* the borrowed source must still equal what the DMA delivered */
{
    if (!c->shadow)
        return;
    shadow_checked++;
    if (memcmp(c->shadow, c->data, c->nbytes)) {
        shadow_bad++;
        fprintf(stderr, "gfx: borrowed upload source changed between its DMA and its use (dst bp=%u psm=%u %ux%u)\n", (unsigned)c->d.bp, (unsigned)c->d.psm,
                (unsigned)c->d.w, (unsigned)c->d.h);
    }
}

/* memcmp(a, b, n) == 0. The libc memcmp of the console toolchain is a byte loop (about 10 instructions per byte, measured in task 6.3); word-aligned data, which is
 * all the upload compares see (EE data is 16-byte aligned, copies come from malloc), is compared four words per iteration. */
static int mem_eq_body(const gu8 *a, const gu8 *b, gu32 n);
static int mem_eq(const gu8 *a, const gu8 *b, gu32 n)
{
    int r;
    r = mem_eq_body(a, b, n);
    return r;
}
static int mem_eq_body(const gu8 *a, const gu8 *b, gu32 n)
{
    if (!(((uintptr_t)a | (uintptr_t)b | n) & 3)) {
        const gu32 *x = (const gu32 *)a, *y = (const gu32 *)b;
        n >>= 2;
        if (n >= 128 && (uppld() & 4)) {                 /* task 6.68 uppld bit 2: a line (8 words) per step, both sides prefetched 128 bytes ahead */
            while (n >= 8) {
                __builtin_prefetch(x + 32); __builtin_prefetch(y + 32);
                if ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) | (x[4] ^ y[4]) | (x[5] ^ y[5]) | (x[6] ^ y[6]) | (x[7] ^ y[7]))
                    return 0;
                x += 8; y += 8; n -= 8;
            }
        }
        while (n >= 4) {
            if ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]))
                return 0;
            x += 4; y += 4; n -= 4;
        }
        while (n--)
            if (*x++ != *y++)
                return 0;
        return 1;
    }
    return memcmp(a, b, n) == 0;
}

/* Write the deferred uploads of this tick into the model, in order.
 * Task 6.3: a deferred upload is BORROWED, its data is not copied: `data` points into EE memory (the DMA source, gfx_stream.c upload_feed) and is read
 * only at these instants: (1) here, (2) the rotating full compare in gsmem_tick, (3) when `ref` adopts it, which happens only after this function made
 * every entry owned. All three happen before the tick that deferred it ends (log_free at the tick end drops the pointers unread). The assumption is that
 * the game does not rewrite a source buffer between its DMA and the end of that tick while its content still equals the reference; the sample of the
 * upload is re-compared with the reference here, so a rewrite that touches a sampled byte is detected and the reference data is written instead
 * (stt.stale), which is what the model held at the DMA (equal to the reference at every sampled byte). Unsampled bytes of a source rewritten after its DMA
 * are not detected: port/tests/render/run_tex.sh verifies on the 10,000-tick script (GsUpStats.stale == 0, and a full compare of every borrowed upload
 * against a copy taken at the DMA, ZERO_UPSKIP_SHADOW=1). */
static void dirty_add(gu32 b0, gu32 b1);
#define NPW ((GSM_PAGES + 63) / 64)
typedef struct CopyEnt { gu32 spsm, sbp, sbw, sx, sy; gu64 hash; int allknown; gu64 sp[NPW], dp[NPW]; } CopyEnt;     /* sp, dp: pages the source is read from / the destination is written to (task 6.48) */
static gu64 cl_deferred, cl_flushed, cl_dropped;
static int copy_rect_exec(gu32 spsm, gu32 sbp, gu32 sbw, gu32 sx, gu32 sy, gu32 dpsm, gu32 dbp, gu32 dbw, gu32 dx, gu32 dy, gu32 w, gu32 h);
static void up_flush(const unsigned char *sel)    /* sel = 0: every pending entry (the log ends being lazy); else only the entries with sel[i] (task 6.45, upcopy: the log stays lazy) */
{
    gu32 i;
    int oom = 0;
    gu64 fl_b0 = stt.late_bytes;

    if (!lazy || !ncur)
        return;
    for (i = 0; i < ncur; i++) {
        Up *c = &cur[i];
        const GsUpDesc *d = &c->d;
        const gu8 *wr = c->data;
        if (c->done || (sel && !sel[i]))
            continue;
        if (c->kind) {                                     /* task 6.48 (copylazy): a deferred local copy, executed now from the model's current source words */
            const CopyEnt *ce = (const CopyEnt *)c->data;
            { GSRC_BOOK_BEGIN(c); copy_rect_exec(ce->spsm, ce->sbp, ce->sbw, ce->sx, ce->sy, d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h); GSRC_BOOK_END(); }
            cl_flushed++;
            if (sel) { c->done = 1; dirty_add(c->b0, c->b1); }
            continue;
        }
        if (c->borrowed) {
            gu8 *own = (gu8 *)up_alloc(c->nbytes, "deferred upload");
            shadow_check(c);
            const gu8 *src = c->data;
            if (i < nref && !(texid_mode() == 1 && c->d.epoch && c->d.epoch == ref[i].d.epoch && c->d.src == ref[i].d.src) && !sample_same(ref[i].data, c->data, c->nbytes)) {
                src = ref[i].data;
                stt.stale++;
            }
            if (own) {
                memcpy(own, src, c->nbytes);
                c->data = own; c->borrowed = 0;
                retained += c->nbytes;
                wr = own;
            } else {
                wr = src;                                  /* no copy to keep: write from the source now, and void the log below (the entry stays borrowed, it must not be adopted as a reference) */
                oom = 1;
            }
        }
        { GSRC_BOOK_BEGIN(c); gsmem_write_host(d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h, wr, c->nbytes); GSRC_BOOK_END(); }
        stt.late++;
        stt.late_bytes += c->nbytes;
        if (sel && !oom) { c->done = 1; dirty_add(c->b0, c->b1); }
    }
    stt.flushes++;
    if (tr_log) { up_ev(sel ? "flush-sel" : "flush-all", ncur, (gu32)(stt.late_bytes - fl_b0)); }
    if (!sel)
        lazy = 0;
    if (oom)
        up_reject();
}
static void up_materialize(void)
{
    up_flush(0);
}

static void up_break(void)               /* the tick no longer equals the reference */
{
    up_materialize();
    if (matching) {
        matching = 0;
        stt.breaks++;
        regime++;
    }
    lazy = 0;
}

static void up_disturb(void)             /* a write that is not an upload */
{
    up_ev("disturb", 0, 0);
    up_materialize();
    upskip_clear();
    stt.disturbs++;
}

void gsmem_materialize(void)
{
    up_materialize();
}

gu32 gsmem_sync_all(void)
{
    gu32 n = lazy ? ncur : 0;
    if (n) up_ev("sync-all", n, 0);
    up_materialize();
    return n;
}

/* extents are [b0, b1] in block numbers, possibly unwrapped; they live on a circle of 16384 blocks */
static int ext_overlap(gu32 a0, gu32 a1, gu32 c0, gu32 c1)
{
    gu32 al = a1 - a0 + 1, cl = c1 - c0 + 1;

    if (al >= 16384 || cl >= 16384)
        return 1;
    return ((c0 - a0) & 16383) < al || ((a0 - c0) & 16383) < cl;
}


/* ------------------------------------------------------------ task 6.48 (copylazy): footprints of deferred copies
 * An upload's footprint is its block extent [b0, b1] (a write). A deferred copy has two exact page sets (bit p of word p / 64 = page p mod GSM_PAGES): `dp` the pages it writes, `sp` the
 * pages it reads. Two entries conflict (their order matters) iff write/write, read/write or write/read footprints meet. For two uploads this is ext_overlap, as before. */
static int copylazy_test(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_TEST_COPYLAZY"); v = e ? atoi(e) : 0; }
    return v;
}
static int copylazy_test_off(void) { return copylazy_test() == 1; }     /* negative control 1: the read footprint of a deferred copy is ignored, and a deferred copy may overlap a dirty extent; 2 (copy_seq): the source digest is not compared; 3: observers do not see pending copies (up_sync_sel) */
static void rect_pages(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h, gu64 *out)
{
    gu32 lw, lh, pgw, px0, px1, py0, py1, py, p, p0, p1;
    memset(out, 0, NPW * sizeof *out);
    geom(psm, bw, &lw, &lh, &pgw);
    if (!w || !h)
        return;
    px0 = x >> lw; px1 = (x + w - 1) >> lw; py0 = y >> lh; py1 = (y + h - 1) >> lh;
    for (py = py0; py <= py1; py++) {
        p0 = (bp + (py * pgw + px0) * 32) >> 5;
        p1 = (bp + (py * pgw + px1) * 32 + 31) >> 5;
        if (p1 - p0 >= GSM_PAGES) { memset(out, 0xff, NPW * sizeof *out); return; }
        for (p = p0; p <= p1; p++)
            out[(p & (GSM_PAGES - 1)) >> 6] |= 1ull << (p & 63);
    }
}
static int bm_and(const gu64 *a, const gu64 *b)
{
    gu32 i;
    for (i = 0; i < NPW; i++)
        if (a[i] & b[i])
            return 1;
    return 0;
}
static int bm_range(const gu64 *bm, gu32 b0, gu32 b1)      /* a page of bm lies in the page range of the block extent [b0, b1] (possibly unwrapped) */
{
    gu32 p0 = b0 >> 5, p1 = b1 >> 5, p;
    if (p1 - p0 + 1 >= GSM_PAGES)
        p0 = 0, p1 = GSM_PAGES - 1;
    for (p = p0; ; p++) {                                  /* at most GSM_PAGES steps; the bit test is cheap and a deferred copy has seven pages per strip */
        if (bm[(p & (GSM_PAGES - 1)) >> 6] >> (p & 63) & 1)
            return 1;
        if (p == p1)
            return 0;
    }
}
static int w_hit(const Up *e, gu32 b0, gu32 b1, const gu64 *bm)      /* the write footprint of e meets the extent (and, if known, the exact pages) of an access */
{
    if (e->kind) {
        const CopyEnt *c = (const CopyEnt *)e->data;
        return bm ? bm_and(c->dp, bm) : bm_range(c->dp, b0, b1);
    }
    return ext_overlap(e->b0, e->b1, b0, b1);
}
static int r_hit(const Up *e, gu32 b0, gu32 b1, const gu64 *bm)
{
    const CopyEnt *c;
    if (!e->kind || copylazy_test_off())
        return 0;
    c = (const CopyEnt *)e->data;
    return bm ? bm_and(c->sp, bm) : bm_range(c->sp, b0, b1);
}
static int conflict(const Up *a, const Up *b)
{
    if (!a->kind && !b->kind)
        return ext_overlap(a->b0, a->b1, b->b0, b->b1);
    if (a->kind && b->kind) {
        const CopyEnt *x = (const CopyEnt *)a->data, *y = (const CopyEnt *)b->data;
        return bm_and(x->dp, y->dp) || (!copylazy_test_off() && (bm_and(x->sp, y->dp) || bm_and(x->dp, y->sp)));
    }
    if (a->kind) {
        const CopyEnt *x = (const CopyEnt *)a->data;
        return bm_range(x->dp, b->b0, b->b1) || r_hit(a, b->b0, b->b1, 0);
    } else {
        const CopyEnt *y = (const CopyEnt *)b->data;
        return bm_range(y->dp, a->b0, a->b1) || r_hit(b, a->b0, a->b1, 0);
    }
}
static int has_pending_copy(void)
{
    gu32 i;
    if (!lazy)
        return 0;
    for (i = 0; i < ncur; i++)
        if (cur[i].kind && !cur[i].done)
            return 1;
    return 0;
}

static int upcopy_mode(void);
/* Task 6.45: write the pending entries that overlap [b0, b1] and, transitively, every pending entry that overlaps one of those (so no pending entry overlaps a written one: on those
 * words the model holds the value of the last writer of the sequence, which is also what the sequence would leave). The written extents become dirty: an upload that comes later in
 * the sequence and overlaps them is written for real (see "local copies" below). The others stay pending. */
static void up_sync_sel(gu32 b0, gu32 b1, const gu64 *bm, int write)
{
    static unsigned char sel[NLOG];
    static gu32 q[NLOG];                              /* static: no 4 KB on the render thread's stack */
    gu32 i, j, qh = 0, qt = 0;

    for (i = 0; i < ncur; i++) {
        sel[i] = 0;
        if (!cur[i].done && !(cur[i].kind && copylazy_test() == 3) && (w_hit(&cur[i], b0, b1, bm) || (write && r_hit(&cur[i], b0, b1, bm)))) { sel[i] = 1; q[qt++] = i; if (tr_log) fprintf(tr_log, "# %u sel-hit %u [%u,%u] nbytes %u kind %u\n", (unsigned)tr_tick, (unsigned)i, (unsigned)cur[i].b0, (unsigned)cur[i].b1, (unsigned)cur[i].nbytes, (unsigned)cur[i].kind); }
    }
    if (!qt)
        return;
    if (tr_log) up_ev("sel-direct", qt, (gu32)b0);
    while (qh < qt) {
        j = q[qh++];
        for (i = 0; i < ncur; i++)
            if (!sel[i] && !cur[i].done && !(cur[i].kind && copylazy_test() == 3) && conflict(&cur[i], &cur[j])) { sel[i] = 1; q[qt++] = i; }
    }
    if (tr_log) { gu32 nb = 0; for (i = 0; i < ncur; i++) if (sel[i] && !cur[i].done) nb += cur[i].nbytes; up_ev("sel-closure", qt, nb); }
    up_flush(sel);
}

/* Reads of pages no deferred upload touches see the same words either way: only an overlap makes the deferred uploads real. */
void gsmem_sync_rect(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu32 b0, b1, i;

    if (dd_on) gsmem_dead_read(psm, bp, bw, x, y, w, h);
    if (tr_log) { gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &b0, &b1); up_ev("sync-rect", b0, b1); }   /* diagnostic: every observation of the model */
    if (!lazy || !ncur)
        return;
    gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &b0, &b1);
    if (upcopy_mode()) {
        gu64 bm[NPW];
        int pc = has_pending_copy();
        if (pc)
            rect_pages(psm, bp, bw, x, y, w, h, bm);
        up_sync_sel(b0, b1, pc ? bm : 0, 0);
        return;
    }
    for (i = 0; i < ncur; i++)
        if (!cur[i].done && ext_overlap(cur[i].b0, cur[i].b1, b0, b1)) {
            up_materialize();
            return;
        }
}

static int copylazy_mode(void);
void gsmem_sync_rect_dst(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    if (copylazy_mode())
        return;
    gsmem_sync_rect(psm, bp, bw, x, y, w, h);
}

/* ------------------------------------------------------------ local -> local copy (task 6.13)
 *
 * Result to keep (the pixel loop of gfx_stream.c's trxdir, oracle in port/tests/gfx/test_gsmem_fast.c): for j, i in row-major order, v = get(source pixel, &k) with k cleared if the
 * source word was never written, then gsmem_put(destination pixel, v, k): the first put ends the deferred-upload regime, the destination field takes v (a step of the page
 * generation and the epoch if the word changes), the destination word is marked written iff k. Returns the AND of all k.
 * Fast path, taken when source and destination have the same format, the same position inside their blocks (so that source block b is destination block b word for word), source
 * and destination block ranges are disjoint (no later source read can see an earlier destination write) and no two destination pixels share a field (as for gsmem_write_host):
 * the blocks the rectangle covers completely are copied as 64 words (mask M of the format's bits per word, one counter step per changed field, destination marks |= source marks);
 * everything else is the pixel loop. Without aliasing the order of the writes cannot change a result, so block order equals row-major order. */
static void blk_copy(gu32 psm, gu32 sbase, gu32 dbase, int *allknown)
{
    const gu32 *sp = mem + sbase;
    gu32 *dp = mem + dbase, k, ch = 0, M = 0xffffffffu, mode = 0;       /* mode 0: one field per word, 1: two, 2: four, 3: eight */

    switch (psm) {
    case 1: case 49: M = 0x00ffffffu; break;
    case 27: M = 0xff000000u; break;
    case 36: M = 0x0f000000u; break;
    case 44: M = 0xf0000000u; break;
    case 2: case 10: case 50: case 58: mode = 1; break;
    case 19: mode = 2; break;
    case 20: mode = 3; break;
    default: break;
    }
    for (k = 0; k < 64; k++) {
        gu32 old = dp[k], nv = (old & ~M) | (sp[k] & M), x = nv ^ old;
        if (!x)
            continue;
        dp[k] = nv;
        switch (mode) {
        case 0: ch++; break;
        case 1: ch += ((x & 0xffff) != 0) + ((x >> 16) != 0); break;
        case 2: x = (x | x >> 1 | x >> 2 | x >> 3 | x >> 4 | x >> 5 | x >> 6 | x >> 7) & 0x01010101u; ch += (x * 0x01010101u) >> 24; break;
        default: x = (x | x >> 1 | x >> 2 | x >> 3) & 0x11111111u; ch += (x * 0x11111111u) >> 28; break;
        }
    }
    if (ch) { gen[dbase >> 11] += ch; gsmem_epoch += ch; }
    if (wr_bits[sbase >> 5] != ~0u || wr_bits[(sbase >> 5) + 1] != ~0u)
        *allknown = 0;
    wr_bits[dbase >> 5] |= wr_bits[sbase >> 5];
    wr_bits[(dbase >> 5) + 1] |= wr_bits[(sbase >> 5) + 1];
}

/* ------------------------------------------------------------ task 6.45 (upcopy=1, ZERO_UPCOPY, default 0): local copies inside the upload sequence
 *
 * What the game does in the fight of `ghost6k` (docs/phase6/6.45-fight-uploads.md): every tick it uploads 70 textures, copies the display buffer (10 strips of 64x224 CT32, source
 * bp 0 or 2240 alternating from tick to tick) into the texture area 6720..8959 and then uploads 114 more textures, 46 of which land on that area. The old rule (up_disturb) voided
 * both logs at the copy, so the reference held only the 114 uploads after it and the next tick (which starts with the 70) never matched: one break per tick, nothing skipped.
 *
 * Rule: a local copy is an entry of the sequence (kind 1) with the parameters of its destination and a hash of the source words it read. It is EXECUTED at once, in order (never
 * deferred), and the tick still matches the reference iff the destination rectangle equals the reference entry's and the source words hash equal (the source rectangle itself may
 * differ: the display buffer alternates). Source and destination must not overlap a deferred upload that is still pending, otherwise (as before) everything pending is written
 * first. Why the rest stays exact: the model at a tick boundary is the fixed point F of the sequence (every word holds the value of its last writer in the sequence; the copy writes
 * the same words as in the reference tick, with the same values because its source words are equal). Mid-tick a word that a real operation (a copy, or an upload written for real)
 * touched no longer equals F, so an upload that is later in the sequence and overlaps such a word must be written for real as well (the "dirty" extents below), after any pending
 * deferred upload that overlaps it; an upload that touches no dirty extent keeps the old rule. A word nobody wrote this tick is F; a word a real operation wrote last holds its
 * value; a word whose last writer is a deferred upload is, by the dirty rule, never preceded by a real writer. Extents are the conservative min..max block ranges of ext_overlap.
 * ZERO_TEST_UPCOPY=1 (test only, negative control): the dirty rule is not applied. */
static int upcopy_mode(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_UPCOPY"); v = e && *e ? atoi(e) != 0 : 0; }
    return v;
}
static int upcopy_nodirty(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_TEST_UPCOPY"); v = e && atoi(e) == 1; }
    return v;
}
static gu64 uc_copies, uc_same, uc_diff, uc_real, uc_real_bytes, uc_mat;

static int pend_overlap(gu32 b0, gu32 b1, const gu64 *bm, int write)       /* a deferred entry that is not in the model yet writes (or, for write = 1, also reads) what the access [b0, b1] touches */
{
    gu32 i;
    if (!lazy)
        return 0;
    for (i = 0; i < ncur; i++)
        if (!cur[i].done && (w_hit(&cur[i], b0, b1, bm) || (write && r_hit(&cur[i], b0, b1, bm))))
            return 1;
    return 0;
}
static int dirty_overlap(gu32 b0, gu32 b1)
{
    gu32 i;
    if (dirty_full)
        return 1;
    for (i = 0; i < ndirty; i++)
        if (ext_overlap(dirt[i][0], dirt[i][1], b0, b1))
            return 1;
    return 0;
}
static void dirty_add(gu32 b0, gu32 b1)
{
    if (ndirty < NDIRTY) { dirt[ndirty][0] = b0; dirt[ndirty][1] = b1; ndirty++; }
    else dirty_full = 1;
}

static int copylazy_mode(void)           /* task 6.48 copylazy=1 (ZERO_COPYLAZY, default 0; needs upcopy=1): a matching copy is deferred like an upload, see the comment above copy_seq */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_COPYLAZY"); v = e && *e ? atoi(e) != 0 && upcopy_mode() : 0; }
    return v;
}
/* A deferred copy is dropped if it cannot change the model. Its words equal the reference's (the digest below), so the destination words are what F holds; the written bits are the other
 * thing a copy writes (destination |= source, the AND of the source's is its return value) and they are not part of the digest (they differ between the two display buffers). This
 * is the check that the bits would not change: every source block is a whole block of the destination (the fast path of copy_rect_exec: same format and position inside the block,
 * disjoint extents) and its bits are a subset of the destination block's. *allknown = the return value of the copy. 0: not decidable here, the copy is made for real. */
static int copy_marks_covered(gu32 spsm, gu32 sbp, gu32 sbw, gu32 sx, gu32 sy, gu32 dpsm, gu32 dbp, gu32 dbw, gu32 dx, gu32 dy, gu32 w, gu32 h, int *allknown)
{
    gu32 bwl, bhl, slw, slh, spg, dlw, dlh, dpg, s0, s1, d0, d1, pmin, pmax, bx, by, bx1, by1;
    int ak = 1;

    if (spsm != dpsm)
        return 0;
    fam_log(dpsm, &bwl, &bhl);
    geom(spsm, sbw, &slw, &slh, &spg);
    geom(dpsm, dbw, &dlw, &dlh, &dpg);
    gsmem_rect_blocks(spsm, sbp, sbw, sx, sy, w, h, &s0, &s1);
    gsmem_rect_blocks(dpsm, dbp, dbw, dx, dy, w, h, &d0, &d1);
    pmin = (dy >> dlh) * dpg + (dx >> dlw); pmax = ((dy + h - 1) >> dlh) * dpg + ((dx + w - 1) >> dlw);
    if (!((((sx - dx) & ((1u << bwl) - 1)) | ((sy - dy) & ((1u << bhl) - 1))) == 0 && ((dx + w - 1) >> dlw) < dpg && pmax - pmin < GSM_PAGES && !ext_overlap(s0, s1, d0, d1)))
        return 0;
    if (!(((sbp | dbp) & 31) | ((sx | dx | w) & ((1u << dlw) - 1)) | ((sy | dy | h) & ((1u << dlh) - 1)))) {      /* whole pages on both sides, same format: page k of the source is page k of the destination word for word */
        gu32 npx = w >> dlw, npy = h >> dlh, px, py;
        for (py = 0; py < npy; py++)
            for (px = 0; px < npx; px++) {
                const gu32 *sb = wr_bits + (size_t)((((sbp >> 5) + ((sy >> slh) + py) * spg + (sx >> slw) + px)) & (GSM_PAGES - 1)) * 64;
                const gu32 *db = wr_bits + (size_t)((((dbp >> 5) + ((dy >> dlh) + py) * dpg + (dx >> dlw) + px)) & (GSM_PAGES - 1)) * 64;
                gu32 i, sub = 0, all = ~0u;
                for (i = 0; i < 64; i++) { sub |= sb[i] & ~db[i]; all &= sb[i]; }
                if (sub)
                    return 0;
                if (all != ~0u)
                    ak = 0;
            }
        *allknown = ak;
        return 1;
    }
    bx1 = (dx + w - 1) >> bwl; by1 = (dy + h - 1) >> bhl;
    for (by = dy >> bhl; by <= by1; by++)
        for (bx = dx >> bwl; bx <= bx1; bx++) {
            gu32 X0 = bx << bwl, Y0 = by << bhl, sb, db;
            if (!(X0 >= dx && X0 + (1u << bwl) <= dx + w && Y0 >= dy && Y0 + (1u << bhl) <= dy + h))
                return 0;
            sb = blk_base(spsm, sbp, spg, slw, slh, X0 - dx + sx, Y0 - dy + sy) >> 5; db = blk_base(dpsm, dbp, dpg, dlw, dlh, X0, Y0) >> 5;
            if ((wr_bits[sb] & ~wr_bits[db]) | (wr_bits[sb + 1] & ~wr_bits[db + 1]))
                return 0;
            if (wr_bits[sb] != ~0u || wr_bits[sb + 1] != ~0u)
                ak = 0;
        }
    *allknown = ak;
    return 1;
}
static gu64 cl_bad, cl_why[4];
static int cl_verify(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_UPLAZY_VERIFY"); v = e && atoi(e) != 0; }
    return v;
}
/* The digest is memoised by the page generations (every write of a changed word steps the generation of its page, gsmem_reset clears them and bumps memo_rst): the same rectangle with
 * the same sum of generations over its pages holds the same words, so the hash of the previous tick is the hash now. ZERO_UPLAZY_VERIFY=1 compares every memo hit with a fresh hash. */
#define NMEMO 256
static struct { gu32 psm, bp, bw, x, y, w, h, rst; gu64 gsum, hash; } hmemo[NMEMO];
static gu64 memo_hits, memo_miss;
static gu64 copy_digest(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu64 g = gsmem_rect_gen_sum(psm, bp, bw, x, y, w, h), hv;
    gu32 i = ((bp * 0x9e3779b1u) ^ (x * 0x85ebca6bu) ^ (y * 0xc2b2ae35u) ^ ((w * 31u + h * 17u + psm * 7u + bw) * 0x27d4eb2fu)) >> 24;       /* NMEMO = 256 */
    if (!copylazy_mode())
        return gsmem_rect_hash(psm, bp, bw, x, y, w, h);
    if (hmemo[i].rst == memo_rst && hmemo[i].gsum == g && hmemo[i].psm == psm && hmemo[i].bp == bp && hmemo[i].bw == bw && hmemo[i].x == x && hmemo[i].y == y && hmemo[i].w == w && hmemo[i].h == h) {
        memo_hits++;
        if (cl_verify() && hmemo[i].hash != gsmem_rect_hash(psm, bp, bw, x, y, w, h)) { cl_bad++; fprintf(stderr, "gfx: copylazy VERIFY: digest memo differs from the hash (bp %u)\n", (unsigned)bp); }
        return hmemo[i].hash;
    }
    memo_miss++;
    hv = gsmem_rect_hash(psm, bp, bw, x, y, w, h);
    hmemo[i].rst = memo_rst; hmemo[i].gsum = g; hmemo[i].psm = psm; hmemo[i].bp = bp; hmemo[i].bw = bw; hmemo[i].x = x; hmemo[i].y = y; hmemo[i].w = w; hmemo[i].h = h; hmemo[i].hash = hv;
    return hv;
}

/* Task 6.48 (copylazy=1, ZERO_COPYLAZY, default 0, needs upcopy=1): a copy that matches the reference entry is DEFERRED like an upload (done = 0): nothing is written, the entry is logged
 * with the pages it reads and the pages it writes. Why it may be dropped at the tick end: the model at the boundary is the fixed point F of the sequence; the copy of the reference tick
 * wrote its destination from source words that hash equal to this tick's (copy_digest), so it writes the same values again, F already holds them; the written bits it would add are
 * already there (copy_marks_covered).
 * Why order is kept when something looks: a pending entry is written, in sequence order, when an access touches its written pages (gsmem_sync_rect: texture lookups, copies, read-backs,
 * gsmem_read_rect) together with every pending entry it conflicts with, transitively (conflict(): write/write, read/write, write/read on pages; uploads by block extent as before); a real
 * write (an upload written for real) that touches the pages of a pending entry first writes everything pending (pend_overlap with write = 1), a copy that is made for real writes the pending
 * entries on its destination first (gsmem_sync_rect_dst does nothing with copylazy: a deferred copy that overwrites pending entries leaves them pending, the order is kept by conflict()); a deferred copy must not
 * overlap its own source, and not a dirty extent (a real write of this tick before it in the sequence: the dropped copy would leave that write standing where F holds the copy's data).
 * The source of a deferred copy is read when the copy is written; nothing writes those pages in between (the rule above), so it is read at the same logical instant.
 * ZERO_UPLAZY_VERIFY=1: at every tick end that drops pending entries, the model hash is taken, the entries are written, the hash is taken again; a difference is counted (cl_bad) and printed.
 * ZERO_TEST_COPYLAZY=1 (test only, negative control): the read footprint of a deferred copy is ignored and the dirty rule is not applied to it. */
void gsmem_copylazy_stats(gu64 *deferred, gu64 *written, gu64 *dropped, gu64 *verify_bad) { *deferred = cl_deferred; *written = cl_flushed; *dropped = cl_dropped; *verify_bad = cl_bad; }
static int copy_seq(gu32 spsm, gu32 sbp, gu32 sbw, gu32 sx, gu32 sy, gu32 dpsm, gu32 dbp, gu32 dbw, gu32 dx, gu32 dy, gu32 w, gu32 h)
{
    gu32 s0, s1, d0, d1, k = ncur;
    gu64 hs = 0, sp[NPW], dp[NPW];
    int same = 0, have_hs = 0, allknown, cl = copylazy_mode();
    CopyEnt *ce;

    if (!tables_ready)
        make_tables();
    gsmem_rect_blocks(spsm, sbp, sbw, sx, sy, w, h, &s0, &s1);
    gsmem_rect_blocks(dpsm, dbp, dbw, dx, dy, w, h, &d0, &d1);
    if (cl) {
        rect_pages(spsm, sbp, sbw, sx, sy, w, h, sp);
        rect_pages(dpsm, dbp, dbw, dx, dy, w, h, dp);
    }
    uc_copies++;
    if (matching && k < nref && k < NLOG && ref[k].kind == 1 && !pend_overlap(s0, s1, cl ? sp : 0, 0) && (cl || !pend_overlap(d0, d1, 0, 1))) {
        const GsUpDesc *r = &ref[k].d;
        const CopyEnt *re = (const CopyEnt *)ref[k].data;
        /* "Same" must mean: the copy reads the same pixel values and writes them to the same places. The digest hashes whole pages, so it only says something about the pixels read if the
         * rectangle sits in the pages the same way: same source format, width, x, y (and w, h as the destination's) and a source address that differs from the reference's by whole pages
         * (the game alternates bp 0 / 2240; a shift by a multiple of 32 blocks keeps every block at its place inside its page). Then equal words in the covered pages are equal words
         * in the rectangle. Destination: every field compared. Anything else makes the copy a different one (break, as before). Also used without copylazy: gsmem_stamp / the texture
         * cache take a matching tick for equal memory. */
        if (r->psm == dpsm && r->bp == dbp && r->bw == dbw && r->x == dx && r->y == dy && r->w == w && r->h == h &&
            re->spsm == spsm && re->sbw == sbw && re->sx == sx && re->sy == sy && ((re->sbp - sbp) & 31) == 0) {
            hs = copy_digest(spsm, sbp, sbw, sx, sy, w, h);    /* the source words are in the model: nothing pending overlaps them */
            have_hs = 1;
            same = hs == ((const CopyEnt *)ref[k].data)->hash || (cl && copylazy_test() == 2);
        }
    }
    if (!same && tr_log) {
        if (!matching) up_ev("copy-nomatching", k, 0);
        else if (k >= nref) up_ev("copy-beyond-ref", k, nref);
        else if (ref[k].kind != 1) up_ev("copy-ref-not-copy", k, ref[k].kind);
        else if (pend_overlap(s0, s1, cl ? sp : 0, 0)) up_ev("copy-src-pending", s0, s1);
        else if (!cl && pend_overlap(d0, d1, 0, 1)) up_ev("copy-dst-pending", d0, d1);
        else if (!have_hs) up_ev("copy-params", k, 0);
        else up_ev("copy-srchash", k, 0);
    }
    if (!same) {
        up_break();                                  /* writes whatever is pending; the tick no longer repeats the reference */
        uc_diff++;
        if (!have_hs)
            hs = copy_digest(spsm, sbp, sbw, sx, sy, w, h);
    } else
        uc_same++;
    ce = ncur < NLOG ? (CopyEnt *)up_alloc(sizeof *ce, "copy entry") : 0;
    if (!ce) {
        up_reject();                                 /* no entry: the copy is made without a log, the reference is void */
        return copy_rect_exec(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h);
    }
    memset(ce, 0, sizeof *ce);
    ce->spsm = spsm; ce->sbp = sbp; ce->sbw = sbw; ce->sx = sx; ce->sy = sy; ce->hash = hs;
    memset(&cur[ncur].d, 0, sizeof cur[ncur].d);
    cur[ncur].d.psm = dpsm; cur[ncur].d.bp = dbp; cur[ncur].d.bw = dbw; cur[ncur].d.x = dx; cur[ncur].d.y = dy; cur[ncur].d.w = w; cur[ncur].d.h = h;
    cur[ncur].nbytes = 0; cur[ncur].data = (gu8 *)ce; cur[ncur].borrowed = 0; cur[ncur].shadow = 0; cur[ncur].kind = 1; cur[ncur].samp_ep = cur[ncur].full_ep = 0;
    GSRC_STAMP(&cur[ncur]);
    cur[ncur].b0 = d0; cur[ncur].b1 = d1;
    if (same && cl) {                                /* why a matching copy is not deferred (statistics) */
        if (!lazy) { cl_why[0]++; up_ev("copy-real-notlazy", d0, d1); }
        else if (bm_and(sp, dp)) { cl_why[1]++; up_ev("copy-real-selfoverlap", d0, d1); }
        else if (!copylazy_test_off() && dirty_overlap(d0, d1)) { cl_why[2]++; up_ev("copy-dirty", d0, d1); }
        else if (!copy_marks_covered(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h, &allknown)) { cl_why[3]++; up_ev("copy-real-marks", d0, d1); }
    }
    if (same && cl && lazy && !bm_and(sp, dp) && (copylazy_test_off() || !dirty_overlap(d0, d1)) && copy_marks_covered(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h, &allknown)) {
        memcpy(ce->sp, sp, sizeof ce->sp); memcpy(ce->dp, dp, sizeof ce->dp);
        ce->allknown = allknown;
        cur[ncur].done = 0;                          /* pending: written when something looks at its pages, dropped at the tick end otherwise */
        cl_deferred++;
        ncur++;
        up_active = 1;
        return allknown;
    }
    if (cl && same && lazy)
        up_sync_sel(d0, d1, dp, 1);                  /* made for real: what is pending on the destination (it writes or reads there) reaches the model first, in order */
    allknown = copy_rect_exec(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h);
    ce->allknown = allknown;
    cur[ncur].done = 1;
    ncur++;
    up_active = 1;
    if (same && lazy && !upcopy_nodirty())
        dirty_add(d0, d1);
    return allknown;
}

static int copy_rect_exec(gu32 spsm, gu32 sbp, gu32 sbw, gu32 sx, gu32 sy, gu32 dpsm, gu32 dbp, gu32 dbw, gu32 dx, gu32 dy, gu32 w, gu32 h)
{
    int allknown = 1;
    gu32 i, j;

    if (!tables_ready)
        make_tables();
    if (spsm == dpsm) {
        gu32 bwl, bhl, slw, slh, spg, dlw, dlh, dpg, s0, s1, d0, d1, pmin, pmax, bx, by, bx1, by1;
        fam_log(dpsm, &bwl, &bhl);
        geom(spsm, sbw, &slw, &slh, &spg);
        geom(dpsm, dbw, &dlw, &dlh, &dpg);
        gsmem_rect_blocks(spsm, sbp, sbw, sx, sy, w, h, &s0, &s1);
        gsmem_rect_blocks(dpsm, dbp, dbw, dx, dy, w, h, &d0, &d1);
        pmin = (dy >> dlh) * dpg + (dx >> dlw); pmax = ((dy + h - 1) >> dlh) * dpg + ((dx + w - 1) >> dlw);
        if ((((sx - dx) & ((1u << bwl) - 1)) | ((sy - dy) & ((1u << bhl) - 1))) == 0 && ((dx + w - 1) >> dlw) < dpg && pmax - pmin < GSM_PAGES && !ext_overlap(s0, s1, d0, d1)) {
            bx1 = (dx + w - 1) >> bwl; by1 = (dy + h - 1) >> bhl;
            for (by = dy >> bhl; by <= by1; by++)
                for (bx = dx >> bwl; bx <= bx1; bx++) {
                    gu32 X0 = bx << bwl, Y0 = by << bhl;
                    if (X0 >= dx && X0 + (1u << bwl) <= dx + w && Y0 >= dy && Y0 + (1u << bhl) <= dy + h)
                        blk_copy(dpsm, blk_base(spsm, sbp, spg, slw, slh, X0 - dx + sx, Y0 - dy + sy), blk_base(dpsm, dbp, dpg, dlw, dlh, X0, Y0), &allknown);
                    else {
                        gu32 ya = Y0 > dy ? Y0 : dy, yb = Y0 + (1u << bhl), xa = X0 > dx ? X0 : dx, xb = X0 + (1u << bwl), Y, X;
                        if (yb > dy + h) yb = dy + h;
                        if (xb > dx + w) xb = dx + w;
                        for (Y = ya; Y < yb; Y++)
                            for (X = xa; X < xb; X++) {
                                int k = 1;
                                gu32 v = get_raw(spsm, sbp, sbw, sx + (X - dx), sy + (Y - dy), &k);
                                put_raw(dpsm, dbp, dbw, X, Y, v, k);
                                allknown &= k;
                            }
                    }
                }
            return allknown;
        }
    }
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++) {
            int k = 1;
            gu32 v = get_raw(spsm, sbp, sbw, sx + i, sy + j, &k);
            put_raw(dpsm, dbp, dbw, dx + i, dy + j, v, k);
            allknown &= k;
        }
    return allknown;
}


int gsmem_copy_rect(gu32 spsm, gu32 sbp, gu32 sbw, gu32 sx, gu32 sy, gu32 dpsm, gu32 dbp, gu32 dbw, gu32 dx, gu32 dy, gu32 w, gu32 h)
{
    if (!w || !h)
        return 1;
    if (up_active) {
        if (upcopy_mode())
            return copy_seq(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h);
        up_ev("disturb-copy-src", spsm, sbp); up_ev("  copy-dst", dpsm, dbp); up_ev("  copy-wh", w, h);
        up_disturb();
    }
    return copy_rect_exec(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h);
}

gu32 gsmem_get_nosync(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, int *known)
{
    return get_raw(psm, bp, bw, x, y, known);
}

gu32 gsmem_epoch_now(void)
{
    return (lazy && ncur) ? 0 : gsmem_epoch;
}

gu64 gsmem_stamp(void)
{
    if (!matching || !nref || mode_of() == 0)
        return 0;
    return (1ull << 63) | ((gu64)regime << 32) | ncur;
}

static int sample_same_body(const gu8 *a, const gu8 *b, gu32 need);
static int sample_same(const gu8 *a, const gu8 *b, gu32 need) { MPT_BEGIN(t0); int r; SP_V(SPR_CMP, r = sample_same_body(a, b, need)); MPT_END(MPRV_UP + MPU_CMP, t0); return r; }
static int sample_same_body(const gu8 *a, const gu8 *b, gu32 need)   /* mode 2 and small uploads: all bytes, else a sample (32 bytes per KiB and the last 64) */
{
    gu32 o;
    if (mode_of() == 2 || need <= 4096)
        return mem_eq(a, b, need);
    for (o = 0; o + 32 <= need; o += 1024)
        if (!mem_eq(a + o, b + o, 32))
            return 0;
    return mem_eq(a + need - 64, b + need - 64, 64);
}

static int pld_on(void)                              /* task 6.16 pld=0|1 (ZERO_PLD, default 1) */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_PLD"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}

static int up_samp_on(void)                          /* task 6.95 upsamp=0|1 (ZERO_UPSAMP, default 1) */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_UPSAMP"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}
/* the answer of a compare that ran: remembered on the reference entry when it passed (a reference entry is only ever compared through up_same) */
static int up_samp_note(const Up *r, const GsUpDesc *d, int eq)
{
    if (eq) ((Up *)r)->samp_ep = d->epoch;
    else if (r->samp_ep && r->samp_ep == d->epoch && texid_mode() == 2 && up_samp_on()) { tx_samp_bad++; fprintf(stderr, "gfx: upsamp VERIFY: a compare remembered as passed fails now (dst bp=%u psm=%u %ux%u src 0x%x epoch %u)\n", (unsigned)d->bp, (unsigned)d->psm, (unsigned)d->w, (unsigned)d->h, (unsigned)d->src, (unsigned)d->epoch); }
    return eq;
}
static int up_same_body(const Up *r, const GsUpDesc *d, const gu8 *buf, gu32 need);
static int up_same(const Up *r, const GsUpDesc *d, const gu8 *buf, gu32 need)       /* task 6.24: the compare of an upload against the reference, clocked under mprof */
{
    MPT_BEGIN(t0);
    gu64 b0 = stt.compared_bytes;
    int _s = st_in(ST_R_UPCMP, -1);
    int rv;
    ST_INJECT(ST_INJ_UPCMP);
    SP_V(SPR_CMP, rv = up_same_body(r, d, buf, need));
    st_out(_s);
    if (t0) { MPT_END(MPRV_UP + MPU_CMP, t0); mp_r[MPRV_UP + MPU_CMPB] += stt.compared_bytes - b0; }
    return rv;
}
static int up_same_body(const Up *r, const GsUpDesc *d, const gu8 *buf, gu32 need)
{
    gu32 o;
    if (r->nbytes != need || r->d.src != d->src || r->d.psm != d->psm || r->d.bp != d->bp || r->d.bw != d->bw || r->d.x != d->x ||
        r->d.y != d->y || r->d.w != d->w || r->d.h != d->h)
        return 0;
    if (r->d.epoch && r->d.epoch == d->epoch && texid_mode()) {     /* task 6.24: the same source in the same identity epoch holds the same bytes (the rule of 6.14); texid=2 checks the claim with a full compare and goes on the old way */
        if (texid_mode() == 1) {
            tx_skipped++; tx_skipped_bytes += need;
            return 1;
        }
        tx_claims++;
        if (!mem_eq(r->data, buf, need)) { tx_bad++; fprintf(stderr, "gfx: texid VERIFY: an upload claimed identical to the reference differs (dst bp=%u psm=%u %ux%u src 0x%x epoch %u)\n", (unsigned)d->bp, (unsigned)d->psm, (unsigned)d->w, (unsigned)d->h, (unsigned)d->src, (unsigned)d->epoch); }
    }
    /* task 6.95: the compare of an upload of this source in this identity epoch against this reference entry already passed. A kept reference keeps the epoch it was made in, so
     * after a HAL write the identity rule above no longer applies to it, and every later tick compared again. Same source and epoch = the same bytes (the rule above), so
     * the compare would pass again. texid=2 does the compare and checks that it passes. */
    if (d->epoch && r->samp_ep == d->epoch && texid_mode() && up_samp_on()) {
        if (texid_mode() == 1) {
            tx_skipped++; tx_skipped_bytes += need; tx_samp++;
            return 1;
        }
        tx_samp_claims++;
    }
    if (mode_of() == 2 || need <= 4096) {
        int eq;
        stt.compared_bytes += need;
        gfx_cnt.up_full_cmp_bytes += need;
        eq = mem_eq(r->data, buf, need);
        return up_samp_note(r, d, eq);
    }
    if (pld_on()) {                                     /* task 6.16: the first samples of both sides are fetched before the first compare, then two ahead */
        __builtin_prefetch(r->data); __builtin_prefetch(buf); __builtin_prefetch(r->data + 1024); __builtin_prefetch(buf + 1024);
    }
    for (o = 0; o + 32 <= need; o += 1024) {            /* sample: 32 bytes at every KiB, and the last 64 */
        if (pld_on()) { __builtin_prefetch(r->data + o + 2048); __builtin_prefetch(buf + o + 2048); }
        stt.compared_bytes += 32;
        gfx_cnt.up_sample_bytes += 32;
        if (!mem_eq(r->data + o, buf + o, 32))
            return up_samp_note(r, d, 0);
    }
    stt.compared_bytes += 64;
    gfx_cnt.up_sample_bytes += 64;
    return up_samp_note(r, d, mem_eq(r->data + need - 64, buf + need - 64, 64));
}

static void upskip_report(void)
{
    GsUpStats s;
    gu64 h0, h1;
    gu32 applied;

    h0 = gsmem_hash();
    applied = gsmem_sync_all();
    h1 = gsmem_hash();
    gsmem_upskip_stats(&s);
    fprintf(stderr, "upskip: mode=%u uploads=%llu (%llu bytes) deferred=%llu (%llu bytes) written_late=%llu (%llu bytes) => skipped=%llu (%llu bytes) "
            "compared=%llu bytes flushes=%llu breaks=%llu disturbs=%llu rotation=%llu bad=%llu stale=%llu shadow=%llu/%llu | exit: model hash %016llx, after sync_all %016llx, applied=%u\n",
            (unsigned)up_mode, (unsigned long long)s.uploads, (unsigned long long)s.bytes, (unsigned long long)s.deferred,
            (unsigned long long)s.deferred_bytes, (unsigned long long)s.late, (unsigned long long)s.late_bytes, (unsigned long long)s.skipped,
            (unsigned long long)s.skipped_bytes, (unsigned long long)s.compared_bytes, (unsigned long long)s.flushes, (unsigned long long)s.breaks,
            (unsigned long long)s.disturbs, (unsigned long long)s.rot_checked, (unsigned long long)s.rot_bad, (unsigned long long)s.stale,
            (unsigned long long)shadow_bad, (unsigned long long)shadow_checked, (unsigned long long)h0,
            (unsigned long long)h1, (unsigned)applied);
    if (upcopy_mode())
        fprintf(stderr, "upcopy: copies=%llu same=%llu differ=%llu real_while_lazy=%llu (%llu bytes) dirty_materialize=%llu\n", (unsigned long long)uc_copies, (unsigned long long)uc_same, (unsigned long long)uc_diff,
                (unsigned long long)uc_real, (unsigned long long)uc_real_bytes, (unsigned long long)uc_mat);
    if (copylazy_mode())
        fprintf(stderr, "copylazy: deferred=%llu written=%llu dropped=%llu verify_bad=%llu not deferred: !lazy %llu overlap %llu dirty %llu marks %llu; digest memo hits %llu misses %llu\n", (unsigned long long)cl_deferred, (unsigned long long)cl_flushed, (unsigned long long)cl_dropped, (unsigned long long)cl_bad, (unsigned long long)cl_why[0], (unsigned long long)cl_why[1], (unsigned long long)cl_why[2], (unsigned long long)cl_why[3], (unsigned long long)memo_hits, (unsigned long long)memo_miss);
}

/* Offer an upload that is about to be written. 1 = deferred (the log owns `buf`; with `borrowed` the log keeps the pointer only, see up_materialize).
 * 0 = write it, then call gsmem_upload_written(). */
static void up_trace(const GsUpDesc *d, const gu8 *buf, gu32 have, gu32 need)   /* ZERO_UPSKIP_TRACE=<file> (diagnostic, task 6.45): one line per upload offered */
{
    gu64 h = 1469598103934665603ull; gu32 i, n = have < need ? have : need;
    if (!tr_init) { const char *e = getenv("ZERO_UPSKIP_TRACE"); tr_init = 1; if (e && *e) tr_log = fopen(e, "w"); }
    if (!tr_log) return;
    for (i = 0; i < n; i++) h = (h ^ buf[i]) * 1099511628211ull;
    fprintf(tr_log, "%u %x %u %u %u %u %u %u %u %u %u %016llx %u\n", (unsigned)tr_tick, (unsigned)d->src, (unsigned)d->psm, (unsigned)d->bp, (unsigned)d->bw, (unsigned)d->x, (unsigned)d->y, (unsigned)d->w, (unsigned)d->h, (unsigned)have, (unsigned)need, (unsigned long long)h, (unsigned)d->epoch);
}

static void up_ev(const char *what, gu32 a, gu32 b)   /* diagnostic events into the same file */
{
    if (tr_log) fprintf(tr_log, "# %u %s %u %u (ncur %u nref %u matching %d lazy %d)\n", (unsigned)tr_tick, what, (unsigned)a, (unsigned)b, (unsigned)ncur, (unsigned)nref, matching, lazy);
}
static int offer(const GsUpDesc *d, gu8 *buf, gu32 have, gu32 need, int borrowed)
{
    up_trace(d, buf, have, need);

    gu32 m = mode_of(), k = ncur;

    up_stats_arm();
    stt.uploads++;
    stt.bytes += have;
    if (m == 0) {
        return 0;
    }
    if (d->src && have == need && need && matching && k < nref && k < NLOG && (borrowed || retained + need <= cap_bytes) && up_same(&ref[k], d, buf, need)) {
        if (lazy && (ndirty || dirty_full)) {            /* task 6.45: a real operation of this tick touched words this upload also writes: it must be written after it */
            gu32 b0, b1;
            gsmem_rect_blocks(d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h, &b0, &b1);
            if (dirty_overlap(b0, b1)) {
                if (dirty_full || pend_overlap(b0, b1, 0, 1)) {
                    uc_mat++;
                    up_ev(dirty_full ? "dirty-mat-full" : "dirty-mat-pend", b0, b1);
                    up_materialize();                /* pending uploads first, in order; the rest of the tick is written like a model without skipping */
                    return 0;
                }
                dirty_add(b0, b1);
                up_ev("upl-real", d->bp, need);
                uc_real++; uc_real_bytes += need;
                return 0;                            /* written now, logged by gsmem_upload_written (done), the log stays lazy */
            }
        }
        if (lazy) {                                      /* same as the reference: no write now, maybe never */
            cur[ncur].kind = 0; cur[ncur].done = 0; GSRC_STAMP(&cur[ncur]);
            cur[ncur].d = *d; cur[ncur].nbytes = need; cur[ncur].data = buf; cur[ncur].borrowed = borrowed; cur[ncur].shadow = 0; cur[ncur].samp_ep = cur[ncur].full_ep = 0;
            if (borrowed && shadow_on) {
                cur[ncur].shadow = (gu8 *)(ALLOC_INJ("gfx_gsmem.shadow") ? 0 : up_big_alloc(need));
                if (cur[ncur].shadow) memcpy(cur[ncur].shadow, buf, need);
                else ALLOC_FAIL("gfx_gsmem.shadow", need);   /* the stale-source check of this upload is not made (test knob) */
            }
            gsmem_rect_blocks(d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h, &cur[ncur].b0, &cur[ncur].b1);
            ncur++;
            if (!borrowed)
                retained += need;
            up_active = 1;
            stt.deferred++;
            stt.deferred_bytes += need;
            return 1;
        }
        return 0;                                        /* matching, but the model is being updated this tick: write it (logged by gsmem_upload_written) */
    }
    if (matching && !(d->src && have == need && need))
        stt.nosrc++;
    if (matching) up_ev(!(d->src && have == need && need) ? "break-nosrc" : k >= nref ? "break-beyond-ref" : k >= NLOG ? "break-nlog" : !(borrowed || retained + need <= cap_bytes) ? "break-cap" : "break-differs", k, need);
    up_break();
    return 0;
}

int gsmem_upload_offer(const GsUpDesc *d, gu8 *buf, gu32 have, gu32 need)
{
    return offer(d, buf, have, need, 0);
}

/* Task 6.3: the same for data that stays in EE memory (`src`, `need` bytes). Returns 1: deferred, the log keeps the pointer until the end of the tick.
 * Returns 0: the caller writes the model from `src` and calls gsmem_upload_written_ref(). */
int gsmem_upload_offer_ref(const GsUpDesc *d, const gu8 *src, gu32 need)
{
    return offer(d, (gu8 *)src, need, need, 1);
}

/* Task 6.16 (upalias): `src` is a transient copy (it dies with the transfer). If the upload is small enough to have been compared in full and equals the reference entry at its position
 * while the log is lazy, the log entry aliases the reference data (a borrowed entry: not freed, made owned by up_materialize before anything frees the reference), so nothing is copied.
 * The bytes are the ones the copy would hold (full compare); 0 = do what the copying path does. */
int gsmem_upload_offer_alias(const GsUpDesc *d, const gu8 *src, gu32 need)
{
    gu32 k = ncur;
    if (mode_of() != 1 || shadow_on || !lazy || ndirty || dirty_full || !need || need > 4096 || !d->src || !matching || k >= nref || k >= NLOG || retained + need > cap_bytes || !up_same(&ref[k], d, src, need))
        return 0;
    up_stats_arm();
    up_trace(d, src, need, need);
    stt.uploads++;
    stt.bytes += need;
    cur[k].kind = 0; cur[k].done = 0; GSRC_STAMP(&cur[k]);
    cur[k].d = *d; cur[k].nbytes = need; cur[k].data = ref[k].data; cur[k].borrowed = 1; cur[k].shadow = 0; cur[k].samp_ep = cur[k].full_ep = 0;
    gsmem_rect_blocks(d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h, &cur[k].b0, &cur[k].b1);
    ncur++;
    up_active = 1;
    stt.deferred++;
    stt.deferred_bytes += need;
    return 1;
}

static void up_reject(void)
{
    up_ev("reject", 0, 0);
    up_break();
    log_free(cur, &ncur);
    log_free(ref, &nref);
    up_active = 0;
    regime++;
    stt.overflow++;
}

void gsmem_upload_written_ref(const GsUpDesc *d, const gu8 *src, gu32 have, gu32 need)
{
    gu8 *copy;

    if (mode_of() == 0)
        return;
    if (!d->src || have != need || !need || ncur >= NLOG || retained + need > cap_bytes) {
        gsmem_upload_written(d, 0, have, need);          /* the rejection path only: voids the log */
        return;
    }
    copy = (gu8 *)up_alloc(need, "upload reference copy");
    if (!copy) {
        up_reject();                                     /* as when the cap is reached: this upload is written (by the caller) without a reference */
        return;
    }
    memcpy(copy, src, need);
    gfx_cnt.up_copy_bytes += need;
    gfx_cnt.up_malloc_bytes += need;
    if (!gsmem_upload_written(d, copy, have, need))
        up_big_free(copy);
}

int gsmem_upload_written(const GsUpDesc *d, gu8 *buf, gu32 have, gu32 need)
{
    if (mode_of() == 0)
        return 0;
    if (!d->src || have != need || !need || ncur >= NLOG || retained + need > cap_bytes) {
        up_reject();                                     /* cannot be part of a sequence: the tick has no usable log, the reference is void */
        return 0;
    }
    cur[ncur].d = *d; cur[ncur].nbytes = need; cur[ncur].data = buf; cur[ncur].borrowed = 0; cur[ncur].shadow = 0; cur[ncur].samp_ep = cur[ncur].full_ep = 0; cur[ncur].kind = 0; cur[ncur].done = 1; GSRC_STAMP(&cur[ncur]);
    if (upcopy_mode())                                   /* the extent of a written entry is only needed by upcopy_clear */
        gsmem_rect_blocks(d->psm, d->bp, d->bw, d->x, d->y, d->w, d->h, &cur[ncur].b0, &cur[ncur].b1);
    ncur++;
    retained += need;
    up_active = 1;
    return 1;
}

void gsmem_upskip_stats(GsUpStats *o)
{
    *o = stt;
    o->skipped = stt.deferred - stt.late;
    o->skipped_bytes = stt.deferred_bytes - stt.late_bytes;
    o->slots = nref;
    o->pending = 0;
    if (lazy) {                                          /* entries the model has not seen (task 6.45: written entries stay in the log while it is lazy) */
        gu32 i;
        for (i = 0; i < ncur; i++)
            o->pending += !cur[i].done;
    }
    o->retained_bytes = retained;
    o->oom_n = oom_total; o->oom_first_tick = oom_first; o->oom_last_tick = oom_last; o->oom_bytes = oom_bytes;   /* whole run, not cleared by the reset */
}

void gsmem_upskip_reset_stats(void)
{
    memset(&stt, 0, sizeof stt);
}

/* end of a tick */
void gsmem_tick(gu32 tick)
{
    if (tr_log) fprintf(tr_log, "$ %u late %llu late_bytes %llu flushes %llu breaks %llu\n", (unsigned)tick, (unsigned long long)stt.late, (unsigned long long)stt.late_bytes, (unsigned long long)stt.flushes, (unsigned long long)stt.breaks);
    tr_tick = tick + 1;
    ndirty = 0; dirty_full = 0;
    static GsUpStats last;
    gu32 i;

    if (mode_of() != 0 && ncur) {
        if (matching && ncur == nref) {                   /* the sequence repeated */
            gu32 r = rot_pos++ % ncur;
            int bad = 0;
            if (lazy) {
                gu32 np = 0;
                for (i = 0; i < ncur; i++)
                    np += cur[i].kind && !cur[i].done;
                cl_dropped += np;
                if (np && cl_verify()) {                  /* task 6.48 check: writing what is pending must change nothing (the model is at the fixed point) */
                    gu64 h0 = gsmem_hash(), h1;
                    up_materialize();
                    h1 = gsmem_hash();
                    if (h0 != h1) { cl_bad++; fprintf(stderr, "gfx: copylazy VERIFY: pending entries changed the model at the end of tick %u (%016llx -> %016llx)\n", (unsigned)tick, (unsigned long long)h0, (unsigned long long)h1); }
                }
            }
            while (cur[r].kind && ++r < ncur) ;            /* task 6.45: a copy has no data to compare */
            if (mode_of() == 1 && r < ncur) {                         /* rotation: one upload per tick compared in full */
                stt.rot_checked++;
                /* task 6.95: the full compare of this reference entry passed for an upload of the same source in this identity epoch (full_ep): same source and epoch = the same bytes, it would pass again */
                int memo = cur[r].d.epoch && cur[r].d.src == ref[r].d.src && ref[r].full_ep == cur[r].d.epoch && texid_mode() && up_samp_on();
                if (texid_mode() == 1 && cur[r].d.epoch && cur[r].d.epoch == ref[r].d.epoch && cur[r].d.src == ref[r].d.src) { tx_skipped++; tx_skipped_bytes += ref[r].nbytes; }       /* task 6.24: identity instead of the rotating compare */
                else if (texid_mode() == 1 && memo) { tx_skipped++; tx_skipped_bytes += ref[r].nbytes; tx_samp++; }
                else { MPT_BEGIN(tq); int eq;
                  stt.compared_bytes += ref[r].nbytes;
                  gfx_cnt.up_full_cmp_bytes += ref[r].nbytes;
                  SP_V(SPR_CMP, eq = mem_eq(cur[r].data, ref[r].data, ref[r].nbytes));
                  if (tq) { MPT_END(MPRV_UP + MPU_CMP, tq); mp_r[MPRV_UP + MPU_CMPB] += ref[r].nbytes; }
                  if (eq && up_samp_on() && cur[r].d.epoch && cur[r].d.src == ref[r].d.src) ref[r].full_ep = cur[r].d.epoch;
                  if (memo) { tx_samp_claims++; if (!eq) { tx_samp_bad++; fprintf(stderr, "gfx: upsamp VERIFY: a rotating compare remembered as passed fails now (dst bp=%u psm=%u %ux%u epoch %u)\n", (unsigned)cur[r].d.bp, (unsigned)cur[r].d.psm, (unsigned)cur[r].d.w, (unsigned)cur[r].d.h, (unsigned)cur[r].d.epoch); } }
                  if (!eq) {
                    bad = 1;
                    stt.rot_bad++;
                    fprintf(stderr, "gfx: deferred upload differs from the reference in full compare (dst bp=%u psm=%u %ux%u, tick %u): sample missed a change\n",
                            (unsigned)cur[r].d.bp, (unsigned)cur[r].d.psm, (unsigned)cur[r].d.w, (unsigned)cur[r].d.h, (unsigned)tick);
                  } }
            }
            if (bad) {                                    /* everything this tick holds is the truth: write it, adopt it, forget the stamps */
                up_materialize();
                log_free(ref, &nref);
                memcpy(ref, cur, ncur * sizeof(Up));
                nref = ncur;
                ncur = 0;
                regime++;
            } else {
                for (i = 0; i < ncur; i++)
                    if (cur[i].borrowed)
                        shadow_check(&cur[i]);
                log_free(cur, &ncur);
            }
        } else {                                          /* the sequence changed (or this is the first one): adopt it */
            up_materialize();
            log_free(ref, &nref);
            memcpy(ref, cur, ncur * sizeof(Up));
            nref = ncur;
            ncur = 0;
            regime++;
            stt.regimes++;
        }
        matching = nref != 0;
        lazy = matching;
        up_active = nref != 0;
    } else if (mode_of() != 0 && !ncur && nref) {
        matching = lazy = 1;                              /* no uploads this tick: nothing changed */
    }
    if (!hash_init) {                                      /* ZERO_UPSKIP_HASH=<file>: hash of the whole model (as it is, nothing materialized) every 100 ticks */
        const char *e = getenv("ZERO_UPSKIP_HASH");
        hash_init = 1;
        if (e && *e)
            hash_log = fopen(e, "w");
        if (getenv("ZERO_UPSKIP_HASH_EVERY") && atoi(getenv("ZERO_UPSKIP_HASH_EVERY")) > 0)
            hash_every = (gu32)atoi(getenv("ZERO_UPSKIP_HASH_EVERY"));
    }
    if (hash_log && tick % hash_every == 0)
        fprintf(hash_log, "%u %016llx\n", (unsigned)tick, (unsigned long long)gsmem_hash());
    if (!up_log_init) {
        const char *e = getenv("ZERO_UPSKIP_LOG");
        up_log_init = 1;
        if (e && *e)
            up_log = fopen(e, "w");
    }
    if (up_log) {                                         /* tick uploads bytes skipped skipped_bytes (cumulative deltas) */
        GsUpStats now;
        gsmem_upskip_stats(&now);
        fprintf(up_log, "%u %llu %llu %llu %llu\n", (unsigned)tick, (unsigned long long)(now.uploads - last.uploads),
                (unsigned long long)(now.bytes - last.bytes), (unsigned long long)(now.skipped - last.skipped),
                (unsigned long long)(now.skipped_bytes - last.skipped_bytes));
        last = now;
    }
}

#include "gfx_upbench.inc"
