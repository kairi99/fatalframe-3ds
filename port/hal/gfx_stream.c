/* DMA channels, VIF1 / GIF stream parsers and GS transfer state (task 1.4b).
 *
 * Semantics sources: EE User's Manual (DMAC chapter: normal mode, source chain, tag IDs, ASR stack,
 * TTE, TIE/IRQ), VIF chapter (command encoding, UNPACK data sizes), GIF chapter (tag layout, PACKED /
 * REGLIST / IMAGE), and the original libdma/libgraph machine code in SLUS_203.88 (see gfx_capture.c).
 *
 * Addresses: this HAL runs with host pointers as DMA addresses (EE_PHYS_MASK identity, see
 * port/compat/port_addr.h), so a tag/MADR/TADR value is converted with GFX_ADDR(). A later 3DS task that
 * changes the address model only has to change this macro.
 *
 * Everything completes instantly: channels never stay busy, status registers read as idle. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_internal.h"
#include "upool.h"
#include "gfx_src.h"
#include "hal.h"
#include "gt_prof.h"   /* task 6.18 */
#include "mprof.h"    /* task 6.22 */
#include "stall.h"    /* task 6.26 */
#include "port_native2.h"   /* task 6.23 */

#define GFX_ADDR(a) ((const gu8 *)(uintptr_t)((a) & ~15u))

gu32 gfx_walk_limit_tags = 1u << 20;
/* Task 2.1 diagnostics (3DS benchmark): what gfx_dma_start does with a transfer.
 * 0 = full (flatten, trace/hash, run the VIF/GIF/GS-memory model); 1 = walk only (flatten the chain, then discard);
 * 2 = skip (acknowledge the kick without reading the chain). 1 and 2 change what the game reads back from the GS
 * (uploads never reach the GS memory model), so they are for timing only, never for correctness runs.
 * hal_prof_gfx_us accumulates the wall time spent inside gfx_dma_start (plat_time_us). */
int hal_gfx_mode;
#ifdef PORT_RENDER_TIMING
uint64_t gp_acc[GP_N], gp_last;
uint32_t gp_cat = GP_OUT, gp_calls, gp_en;
#endif
uint64_t hal_prof_gfx_us;
#define WALK_LIMIT_BYTES (64u << 20)

/* ------------------------------------------------------------ register file */
static gu8 hw_io[0x10000] __attribute__((aligned(16)));   /* 0x10000000.. */
static gu8 hw_vu[0x10000] __attribute__((aligned(16)));   /* 0x11000000.. (VU micro/data: plain memory) */
static gu8 hw_gs[0x10000] __attribute__((aligned(16)));   /* 0x12000000.. */
static int inited;

void *gfx_hw_ptr(gu32 addr)
{
    switch (addr >> 24) {
    case 0x10: return &hw_io[addr & 0xffff];
    case 0x11: return &hw_vu[addr & 0xffff];
    case 0x12: return &hw_gs[addr & 0xffff];
    }
    plat_fatal("gfx: hardware register address 0x%08x outside the mapped windows", (unsigned)addr);
}

static gu32 *R32(gu32 addr)
{
    return (gu32 *)gfx_hw_ptr(addr);
}

static const gu32 ch_base[10] = {
    0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
    0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400
};

/* task 6.5: the parser (render thread) must not write the game-side register file: FINISH is passed through an atomic flag the game thread folds in */
static volatile gu32 csr_finish_pend;
static void csr_fold(void)
{
    if (csr_finish_pend && __atomic_exchange_n(&csr_finish_pend, 0, __ATOMIC_ACQUIRE))
        *(gu64 *)&hw_gs[0x1000] |= 2;
}
static void gfx_csr_finish(void)
{
    if (gfxq_mode == 1)
        __atomic_store_n(&csr_finish_pend, 1, __ATOMIC_RELEASE);
    else
        gfx_set_csr_bits(2, 0);
}

gu64 gfx_get_csr(void)
{
    csr_fold();
    return *(gu64 *)&hw_gs[0x1000];
}

void gfx_set_csr_bits(gu32 set, gu32 clear)
{
    gu64 *c = (gu64 *)&hw_gs[0x1000];
    csr_fold();
    *c = (*c & ~(gu64)clear) | set;
}

gu64 gfx_gs_priv_read(gu32 off)
{
    return *(gu64 *)&hw_gs[off & 0xffff];
}

void gfx_gs_priv_write(gu32 off, gu64 value)
{
    *(gu64 *)&hw_gs[off & 0xffff] = value;
    if (gfx_rec.priv)
        gfx_rec.priv(off & 0xffff, value);
    gfxq_gspriv(0x12000000u + off, value);
}

/* ------------------------------------------------------------ GS transfer state */
typedef struct {
    gu32 psm, bp, bw, x, y, w, h, dir;
    gu8 *buf; gu32 have, need;
    const gu8 *zsrc;                 /* task 6.3: the whole upload arrived as one run in EE memory: not copied, `buf` stays NULL */
    int alias;                       /* task 6.16: zsrc lies in a copy of the render queue (valid for this transfer only): upload_apply defers it as an alias of the reference or copies it */
    int armed;                       /* a host->local transfer is waiting for / receiving data (buf is allocated at the first run, unless zsrc) */
    gu32 src;                        /* task 2.3: EE address of the first data byte, 0 = unknown */
    GfxXfer xf;                      /* the TRXDIR-time description handed to image sinks */
} Upload;

static struct {
    gu64 bitbltbuf, trxpos, trxreg;
    Upload up;
    struct { int armed; gu32 psm, bp, bw, x, y, w, h; gu32 f[12]; gu32 dir; } rb;
} gs;

/* Task 6.5: GS pages (8 KB, 512) that any host->local upload or local->local copy ever targeted. Written by the parser (render thread), read by the game thread
 * to decide whether a GS readback can be answered without waiting (see gfxq_readback). Never cleared except by a model reset. */
static volatile gu32 gs_wr_pages[16];
void gfx_gs_pages_mark(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu32 b0, b1, p, n;
    gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &b0, &b1);
    n = (b1 >> 5) - (b0 >> 5) + 1;
    if (n > 512) n = 512;
    for (p = b0 >> 5; n; n--, p++)
        __atomic_fetch_or(&gs_wr_pages[(p & 511) >> 5], 1u << (p & 31), __ATOMIC_RELAXED);
}
int gfx_gs_pages_clear(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    gu32 b0, b1, p, n;
    gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &b0, &b1);
    n = (b1 >> 5) - (b0 >> 5) + 1;
    if (n > 512) return 0;
    for (p = b0 >> 5; n; n--, p++)
        if (__atomic_load_n(&gs_wr_pages[(p & 511) >> 5], __ATOMIC_RELAXED) & (1u << (p & 31)))
            return 0;
    return 1;
}

static gu32 F(gu64 v, int lo, int n)
{
    return (gu32)((v >> lo) & ((1ull << n) - 1));
}

static gu32 bytes_of(gu32 psm, gu32 w, gu32 h)
{
    return (gu32)(((gu64)w * h * gsmem_psm_bits(psm) + 7) / 8);
}

/* Source address map (task 2.3, reworked in task 6.3): a DMA transfer is not copied into a flat buffer any more. It is a list of parts, each
 * (pointer into EE memory, length, EE address of the first byte; address 0 = a TTE tag half, not data). The first data byte of a host->local
 * upload is looked up here, which gives upload skipping the EE source address of decision 8. The parts and the memory they point to are
 * valid until gfx_dma_start returns (the transfer is synchronous, the game does not run meanwhile). */
static struct { GfxPart *seg; gu32 n, cap, hint, cur; } smap;   /* cur: the part being fed (set by the feeding loops: lookups are almost always inside it) */

/* task 6.5: what the parser sees of the transfer it is running (the walker's list in inline mode, the record's copy of it on the render thread) */
static struct { const GfxPart *seg; gu32 n, hint, cur; } px;

gu32 gfx_up_ident;                       /* task 6.24 */
int port_n2_batch(void) __attribute__((weak));   /* devskip.c has the real ones; the unit tests that link gfx_stream.c without it run with both settings 0 */
int port_n2_batch(void) { return 0; }
int port_texid(void) __attribute__((weak));
int port_texid(void) { return 0; }
gu64 gfx_texid_cnt[8];
static uint64_t mph_items;               /* task 6.24: ticks the hand-off items of the chain being handed over have booked (gfx_rthread.inc mph_end) */
static uint64_t mph_w(void);
static gu32 part_kb;                    /* task 6.22 (mprof): the packet kind byte of the tag being walked, bits 8.. of GfxPart.tte (0 = mprof off) */
static gu32 part_idc;                   /* task 6.5 measurement: 0 REF-type tag, 1 inline data, 2 normal mode (bits 4.. of GfxPart.tte; bit 0 is TTE) */

/* the part being parsed is a copy owned by the render queue (bit 3 of GfxPart.tte): nothing may keep a pointer into it after the transfer */
static inline int px_copied(void) { return px.cur < px.n && (px.seg[px.cur].tte & 8u); }

/* EE address of a byte of the transfer being parsed (task 6.5: the parts may be copies; the address is the identity vu1hle keys its caches on) */
static inline gu32 px_src(const gu8 *p)
{
    const GfxPart *s = px.cur < px.n ? &px.seg[px.cur] : 0;
    if (s && s->addr && p >= s->p && (gu32)(p - s->p) < s->n)
        return (s->addr & ~15u) + (gu32)(p - s->p);
    return (gu32)(uintptr_t)p;
}

static void smap_grow(void)
{
    smap.cap = smap.cap ? smap.cap * 2 : 256;
    smap.seg = (GfxPart *)realloc(smap.seg, smap.cap * sizeof(GfxPart));
    if (!smap.seg)
        plat_fatal("gfx: out of memory (transfer parts)");
}

static void smap_add(const gu8 *p, gu32 len, gu32 addr, int tte)
{
    if (smap.n == smap.cap)
        smap_grow();
    smap.seg[smap.n].p = p; smap.seg[smap.n].n = len; smap.seg[smap.n].addr = addr; smap.seg[smap.n].tte = (gu32)tte | (part_idc << 4);
    smap.n++;
}

static gu32 smap_lookup(const gu8 *p)
{
    gu32 i, k;
    if (px.cur < px.n && p >= px.seg[px.cur].p && (gu32)(p - px.seg[px.cur].p) < px.seg[px.cur].n) {
        i = px.cur;
        return px.seg[i].addr ? px.seg[i].addr + (gu32)(p - px.seg[i].p) : 0;
    }
    for (k = 0; k < px.n; k++) {                    /* not in the part being fed (a partial qword assembled from two parts is in none): search, starting where the last hit was */
        i = px.hint + k;
        if (i >= px.n)
            i -= px.n;
        if (p >= px.seg[i].p && (gu32)(p - px.seg[i].p) < px.seg[i].n) {
            px.hint = i;
            return px.seg[i].addr ? px.seg[i].addr + (gu32)(p - px.seg[i].p) : 0;
        }
    }
    return 0;
}

static gu32 *px_imgn;                  /* task 6.11: per part of the transfer being parsed, image bytes consumed; NULL unless a part was flagged "read in place" (bit 2 of GfxPart.tte) */
static gu32 px_imgn_cap;
static int px_chk;

static void upload_apply_body(void);
static void upload_apply(void)            /* task 6.24: the end of an upload (sinks, compare, model write), clocked under mprof */
{
    MPT_BEGIN(t0);
#ifdef PORT_RENDER_TIMING
    uint64_t x0 = rt_acc[1];
#endif
    { int _s = st_in(ST_R_UPAPPLY, -1);              /* task 6.97: own part of the apply, apart from the REC_* region the transfer runs in */
      SP_V(SPR_UAPP, upload_apply_body());
      st_out(_s); }
    if (t0) {
        MPT_END(MPRV_UP + MPU_APPLY, t0);
#ifdef PORT_RENDER_TIMING
        mp_r[MPRV_UP + MPU_TEXC] += rt_acc[1] - x0;
#endif
    }
}
static void upload_apply_body(void)
{
    Upload *u = &gs.up;
    GsUpDesc d;
    int sink_skip;
    const gu8 *data;

    if (!u->armed)
        return;
    ST_COUNT(ST_C_UPLOAD, 1); ST_COUNT(ST_C_UPLOAD_KB, u->need / 1024u);
    if (!u->zsrc && !u->buf) {                   /* cut short before any data arrived: the sinks still see an (empty) transfer, as before */
        u->buf = (gu8 *)(ALLOC_INJ("gfx_stream.upload_empty") ? 0 : up_big_alloc(u->need));
        if (!u->buf) ALLOC_DIE("gfx_stream.upload_empty", u->need);
    }
    data = u->zsrc ? u->zsrc : u->buf;
    d.psm = u->psm; d.bp = u->bp; d.bw = u->bw; d.x = u->x; d.y = u->y; d.w = u->w; d.h = u->h; d.src = u->src;
    d.epoch = gfx_up_ident;                        /* task 6.24: the identity epoch of the source data (set by the transfer being parsed), 0 = unknown */
    u->xf.src_addr = u->src;
    u->armed = 0;
    gsmem_dead_write(0, d.psm, d.bp, d.bw, d.x, d.y, d.w, d.h, (uint32_t)u->src);
    { MPT_BEGIN(ts);
      { int _s = st_in(ST_R_UPSINK, -1);
        SP_V(SPR_USINK, sink_skip = (gfx_sink_want & GFX_WANT_IMAGE) && gfx_sink_image(&u->xf, data, u->have));   /* a sink knows the content is already in the model */
        st_out(_s); }
      MPT_END(MPRV_UP + MPU_SINK, ts); }
    if (!sink_skip && !gsmem_drop_wanted(0)) {     /* task 6.56 test knob ZERO_DROPUP (not sound on its own): the sinks saw the upload, the model does not get it */
        if (u->zsrc && u->alias) {               /* task 6.16: small upload equal to the reference: nothing to copy; otherwise the copy the old path made */
            if (gsmem_upload_offer_alias(&d, u->zsrc, u->need)) {
                if (mp_on) mp_r[MPRV_UP + MPU_SKIPPED]++;
                goto done;
            }
            u->buf = (gu8 *)(ALLOC_INJ("gfx_stream.upload_alias") ? 0 : up_big_alloc(u->need));
            if (!u->buf) ALLOC_DIE("gfx_stream.upload_alias", u->need);
            gfx_cnt.up_malloc_bytes += u->need;
            memcpy(u->buf, u->zsrc, u->have);
            gfx_cnt.up_copy_bytes += u->have;
            u->zsrc = 0;
        }
        if (u->zsrc) {                           /* task 6.3: data still in EE memory */
            if (gsmem_upload_offer_ref(&d, u->zsrc, u->need)) {  /* deferred: gsmem keeps the pointer until the tick ends */
                if (mp_on) mp_r[MPRV_UP + MPU_SKIPPED]++;
                goto done;
            }
            gsmem_write_host(u->psm, u->bp, u->bw, u->x, u->y, u->w, u->h, u->zsrc, u->have);
            gsmem_upload_written_ref(&d, u->zsrc, u->have, u->need);   /* copies it if it becomes part of the reference sequence */
            goto done;
        }
        if (gsmem_upload_offer(&d, u->buf, u->have, u->need)) {      /* skipped (deferred): gsmem owns the buffer now */
            if (mp_on) mp_r[MPRV_UP + MPU_SKIPPED]++;
            u->buf = 0;
            goto done;
        }
        gsmem_write_host(u->psm, u->bp, u->bw, u->x, u->y, u->w, u->h, u->buf, u->have);
        if (gsmem_upload_written(&d, u->buf, u->have, u->need))     /* kept as the slot's reference copy */
            u->buf = 0;
    }
done:
    up_big_free(u->buf);
    u->buf = 0;
    u->zsrc = 0;
    u->alias = 0;
    u->have = u->need = 0;
}

static int up_alias_on(void)               /* task 6.16 upalias=0|1 (ZERO_UPALIAS, default 1) */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_UPALIAS"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}

static void upload_feed_body(const gu8 *q, gu32 n);
static void upload_feed(const gu8 *q, gu32 n)       /* task 6.24: image data arriving (without the apply it may trigger), clocked under mprof */
{
    MPT_BEGIN(t0);
    uint64_t a0 = mp_on ? mp_r[MPRV_UP + MPU_APPLY] : 0;
    upload_feed_body(q, n);
    if (t0) { uint64_t d = plat_clock() - t0, a = mp_r[MPRV_UP + MPU_APPLY] - a0; mp_r[MPRV_UP + MPU_FEED] += d > a ? d - a : 0; mp_r[MPRV_UP + MPU_BYTES] += 0; }
}
static void upload_feed_body(const gu8 *q, gu32 n)
{
    Upload *u = &gs.up;
    uint32_t go;

    if (px_chk && px.cur < px.n && q >= px.seg[px.cur].p && q + n <= px.seg[px.cur].p + px.seg[px.cur].n)
        px_imgn[px.cur] += n;        /* task 6.11: bytes of this part consumed as IMAGE data (checks the walker's classifier) */
    if (!u->armed)
        return;                      /* no armed host->local transfer: GS ignores the data */
    GP_ENTER(go, GP_IMG);
    if (u->have + n > u->need)
        n = u->need - u->have;
    if (!u->have) {
        u->src = smap_lookup(q);
        if (n >= u->need && n && gsmem_get_upskip() == 1 && !px_copied()) {     /* task 6.5: not from a copy the render queue frees after the transfer */
            LT_NOTE(q, n, LT_IMG_BORROWED);     /* whole upload in this run: keep the pointer, no copy (mode 1 only: 0 and 2 keep their buffers) */
            u->zsrc = q;
            u->have = n;
            upload_apply();
            GP_LEAVE(go);
            return;
        }
        if (n >= u->need && n && px_copied() && gsmem_get_upskip() == 1 && up_alias_on()) {   /* task 6.16: read in place during this transfer, copied only if it cannot be an alias */
            LT_NOTE(q, n, LT_IMG_COPIED);
            u->zsrc = q;
            u->alias = 1;
            u->have = n;
            upload_apply();
            GP_LEAVE(go);
            return;
        }
    }
    if (!u->buf) {
        u->buf = (gu8 *)(ALLOC_INJ("gfx_stream.upload_buf") ? 0 : up_big_alloc(u->need));
        if (!u->buf) ALLOC_DIE("gfx_stream.upload_buf", u->need);
        gfx_cnt.up_malloc_bytes += u->need;
    }
    LT_NOTE(q, n, LT_IMG_COPIED);
    memcpy(u->buf + u->have, q, n);
    gfx_cnt.up_copy_bytes += n;
    u->have += n;
    if (u->have >= u->need)
        upload_apply();
    GP_LEAVE(go);
}

static void warn_once(int *flag, const char *msg, gu32 a)
{
    if (!*flag) {
        *flag = 1;
        plat_log("gfx: %s (%u)", msg, (unsigned)a);
    }
}

/* task 6.62: not inlined: its frame and prologue would be paid by every register write */
static __attribute__((noinline)) void trxdir(gu32 dir)
{
    gu32 f[12], sbp, sbw, spsm, dbp, dbw, dpsm, sx, sy, dx, dy, w, h, i, j;
    static int w_dir, w_psm;

    sbp = F(gs.bitbltbuf, 0, 14); sbw = F(gs.bitbltbuf, 16, 6); spsm = F(gs.bitbltbuf, 24, 6);
    dbp = F(gs.bitbltbuf, 32, 14); dbw = F(gs.bitbltbuf, 48, 6); dpsm = F(gs.bitbltbuf, 56, 6);
    sx = F(gs.trxpos, 0, 11); sy = F(gs.trxpos, 16, 11);
    dx = F(gs.trxpos, 32, 11); dy = F(gs.trxpos, 48, 11);
    w = F(gs.trxreg, 0, 12); h = F(gs.trxreg, 32, 12);
    f[0] = sbp; f[1] = sbw; f[2] = spsm; f[3] = sx; f[4] = sy;
    f[5] = dbp; f[6] = dbw; f[7] = dpsm; f[8] = dx; f[9] = dy; f[10] = w; f[11] = h;
    i = F(gs.trxpos, 59, 2);                      /* DIR */
    if (i)
        warn_once(&w_dir, "TRXPOS.DIR != 0 (non upper-left to lower-right) treated as 0", i);

    if (dir == 0) {                               /* host -> local */
        MPT_BEGIN(tr);
        uint64_t ra0 = mp_on ? mp_r[MPRV_UP + MPU_APPLY] : 0;
        if (gs.up.armed)
            upload_apply();                       /* previous upload was cut short */
        if (!gsmem_psm_ok(dpsm)) {
            warn_once(&w_psm, "upload with unsupported DPSM, data dropped", dpsm);
            gfx_sink_xfer(0, 0, f, 0, i, 0);
            return;
        }
        gs.up.psm = dpsm; gs.up.bp = dbp; gs.up.bw = dbw; gs.up.x = dx; gs.up.y = dy;
        gs.up.w = w; gs.up.h = h; gs.up.dir = i;
        gfx_gs_pages_mark(dpsm, dbp, dbw, dx, dy, w, h);
        gs.up.need = bytes_of(dpsm, w, h);
        gs.up.have = 0;
        gs.up.xf.kind = 0; gs.up.xf.flags = 0; memcpy(gs.up.xf.f, f, sizeof f);
        gs.up.xf.nbytes = gs.up.need; gs.up.xf.dir = i; gs.up.xf.hash = 0; gs.up.xf.src_addr = 0; gs.up.src = 0;
        gs.up.buf = 0; gs.up.zsrc = 0;
        gs.up.armed = gs.up.need != 0;            /* the buffer is allocated when the first run arrives (and not at all when the data is kept in place) */
        gfx_cnt.up_n++; gfx_cnt.up_bytes += gs.up.need;
        gfx_sink_xfer(0, 0, f, bytes_of(dpsm, w, h), i, 0);
        if (tr) { uint64_t d = plat_clock() - tr, a = mp_r[MPRV_UP + MPU_APPLY] - ra0; mp_r[MPRV_UP + MPU_REG] += d > a ? d - a : 0; mp_r[MPRV_UP + MPU_N]++; mp_r[MPRV_UP + MPU_BYTES] += gs.up.need; }
    } else if (dir == 1) {                        /* local -> host: armed, data pulled by gfx_gs_readback */
        gs.rb.armed = 1;
        gs.rb.psm = spsm; gs.rb.bp = sbp; gs.rb.bw = sbw; gs.rb.x = sx; gs.rb.y = sy; gs.rb.w = w; gs.rb.h = h;
        memcpy(gs.rb.f, f, sizeof f);
        gs.rb.dir = i;
    } else if (dir == 2) {                        /* local -> local */
        int allknown = 1;
        if (!gsmem_psm_ok(spsm) || !gsmem_psm_ok(dpsm)) {
            warn_once(&w_psm, "local copy with unsupported SPSM/DPSM, ignored", spsm * 100 + dpsm);
            gfx_sink_xfer(2, 0, f, 0, i, 0);
            return;
        }
        gfx_gs_pages_mark(dpsm, dbp, dbw, dx, dy, w, h);
        GFX_SRC_X(0, 1); GFX_SRC_X(1, (gu64)w * h);
        if (gsmem_drop_wanted(1)) {                         /* task 6.56 test knob: the sink sees the copy, the model does not */
            gfx_sink_xfer(2, 1, f, bytes_of(spsm, w, h), F(gs.trxpos, 59, 2), 0);
            return;
        }
        gsmem_dead_ctx(1);
        gsmem_sync_rect(spsm, sbp, sbw, sx, sy, w, h);      /* deferred (skipped) uploads must reach the model before it is read or overwritten */
        gsmem_dead_ctx(0);
        gsmem_sync_rect_dst(dpsm, dbp, dbw, dx, dy, w, h);
        gsmem_dead_write(1, dpsm, dbp, dbw, dx, dy, w, h, 0);
        allknown = gsmem_copy_rect(spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h);
        gfx_sink_xfer(2, allknown, f, bytes_of(spsm, w, h), F(gs.trxpos, 59, 2), 0);
    }
}

/* Latched vertex-attribute registers (GS internal state, only maintained while a sink wants vertices, task 2.2). */
static struct { gu32 prim, rgba; gu32 qbits; float s, t; gu16 u, v; gu8 fog; } cur = { 0, 0, 0x3f800000u, 0, 0, 0, 0, 0 };

static float f32_of(gu32 b)
{
    float f;
    memcpy(&f, &b, 4);
    return f;
}

/* task 6.62: the HAL is built with -ftrivial-auto-var-init=zero; a local that is written whole before use must not be zeroed first (vertex_kick: 40 bytes per vertex, gif_tag: the descriptor list) */
#if defined(__has_attribute)
#if __has_attribute(uninitialized)
#define GFX_NOINIT __attribute__((uninitialized))
#endif
#endif
#ifndef GFX_NOINIT
#define GFX_NOINIT
#endif

static void vertex_kick(gu32 x, gu32 y, gu32 z, gu32 fog, int has_f, int kick)
{
    GfxVertex v GFX_NOINIT;

    if (gfx_sink_vertex_idle) { gfx_cnt.s_vertex++; return; }   /* task 6.53 */
    v.prim = cur.prim; v.x = (int32_t)x; v.y = (int32_t)y; v.z = z; v.rgba = cur.rgba;
    v.q = f32_of(cur.qbits); v.s = cur.s; v.t = cur.t; v.u = cur.u; v.v = cur.v;
    v.fog = (gu8)(has_f ? fog : cur.fog); v.kick = (gu8)kick; v.has_f = (gu8)has_f; v.pad = 0;
    SP_V(SPR_VERT, gfx_sink_vertex(&v));
}

/* task 6.60 diagnostics (ZERO_HOSTAT=1, default off): histogram of what a tick that is not drawn (hand-off by the render side) carries; [0] dropped, [1] drawn */
#ifdef PORT_GFX_DIAG                           /* task 6.62: the 6.60 / 6.62 counters are compiled in only with -DPORT_GFX_DIAG; the product build has no flag test in the GIF / VIF loops */
int gfx_hostat_on, gfx_hostat_ph = 1;
#else
#define gfx_hostat_on 0
#define gfx_hostat_ph 1
#endif
static gu64 hs_qw[2][8];
static gu32 hs_ubits, hs_uqw; static int hs_uopen;
static gu64 hs_unit[2][8], hs_unit_qw[2][8];     /* DIRECT units by class bits: 1 vertex data, 2 A+D state, 4 transfer (A+D 50..53 or image) */
static void hs_unit_end(void) { if (hs_uopen) { hs_unit[gfx_hostat_ph][hs_ubits & 7]++; hs_unit_qw[gfx_hostat_ph][hs_ubits & 7] += hs_uqw; } hs_uopen = 0; hs_ubits = hs_uqw = 0; }
static gu64 hs_vif[2][128], hs_reg[2][256], hs_gtag[2][4], hs_parts[2], hs_ticks[2], hs_bytes[2];
static unsigned hs_from, hs_to = ~0u;
static int hs_en;
#ifdef PORT_GFX_DIAG
void gfx_hostat_tick(int drawn, unsigned tick) { if (hs_en) { gfx_hostat_ph = drawn != 0; gfx_hostat_on = tick >= hs_from && tick <= hs_to; if (gfx_hostat_on) hs_ticks[gfx_hostat_ph]++; } }
static void hostat_report(void)
{
    int ph, i;
    { extern gu64 gk_tags[2][4], gk_qw[2][4]; extern void gp_report(void); int p; gp_report();
      for (p = 0; p < 2; p++) plat_log("gifskip %s: per tick: skipped %.1f tags %.1f qwords; walked-after-test: register not in set %.1f tags %.1f qwords, tag not whole in run %.1f tags %.1f qwords, FLG 2/3 or NLOOP 0 %.1f tags\n", p ? "drawn" : "dropped",
          (double)gk_tags[p][0] / (double)(hs_ticks[p] + !hs_ticks[p]), (double)gk_qw[p][0] / (double)(hs_ticks[p] + !hs_ticks[p]), (double)gk_tags[p][1] / (double)(hs_ticks[p] + !hs_ticks[p]), (double)gk_qw[p][1] / (double)(hs_ticks[p] + !hs_ticks[p]),
          (double)gk_tags[p][2] / (double)(hs_ticks[p] + !hs_ticks[p]), (double)gk_qw[p][2] / (double)(hs_ticks[p] + !hs_ticks[p]), (double)gk_tags[p][3] / (double)(hs_ticks[p] + !hs_ticks[p])); }
    for (ph = 0; ph < 2; ph++) {
        plat_log("hostat %s: %llu ticks, %.1f parts, %.0f bytes per tick; gif tags flg 0/1/2/3 per tick %.1f %.1f %.1f %.1f\n", ph ? "drawn" : "dropped", (unsigned long long)hs_ticks[ph], (double)hs_parts[ph] / (double)(hs_ticks[ph] + !hs_ticks[ph]),
                 (double)hs_bytes[ph] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_gtag[ph][0] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_gtag[ph][1] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_gtag[ph][2] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_gtag[ph][3] / (double)(hs_ticks[ph] + !hs_ticks[ph]));
        { int u; for (u = 1; u < 8; u++) if (hs_unit[ph][u]) plat_log("hostat %s: DIRECT units with class bits %d (1 vertex, 2 A+D state, 4 transfer/image): %.1f per tick, %.1f qwords per tick\n", ph ? "drawn" : "dropped", u, (double)hs_unit[ph][u] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_unit_qw[ph][u] / (double)(hs_ticks[ph] + !hs_ticks[ph])); }
        plat_log("hostat %s: qwords per tick: image %.1f, reglist %.1f, A+D transfer regs (50..53) %.1f, A+D other %.1f, A+D PRIM(00)/0c %.1f, packed non-A+D %.1f\n", ph ? "drawn" : "dropped", (double)hs_qw[ph][0] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_qw[ph][1] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_qw[ph][2] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_qw[ph][3] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_qw[ph][4] / (double)(hs_ticks[ph] + !hs_ticks[ph]), (double)hs_qw[ph][5] / (double)(hs_ticks[ph] + !hs_ticks[ph]));
        for (i = 0; i < 128; i++) if (hs_vif[ph][i]) plat_log("hostat %s: vif cmd %02x: %.2f per tick\n", ph ? "drawn" : "dropped", i, (double)hs_vif[ph][i] / (double)(hs_ticks[ph] + !hs_ticks[ph]));
        for (i = 0; i < 256; i++) if (hs_reg[ph][i]) plat_log("hostat %s: gs reg %02x: %.2f per tick\n", ph ? "drawn" : "dropped", i, (double)hs_reg[ph][i] / (double)(hs_ticks[ph] + !hs_ticks[ph]));
    }
}
void gfx_hostat_init(void) { const char *e = getenv("ZERO_HOSTAT"); if (e && atoi(e)) { const char *f = getenv("ZERO_HOSTAT_FROM"), *t = getenv("ZERO_HOSTAT_TO"); hs_en = 1; if (f) hs_from = (unsigned)atoi(f); if (t) hs_to = (unsigned)atoi(t); atexit(hostat_report); } }
#else
void gfx_hostat_tick(int drawn, unsigned tick) { (void)drawn; (void)tick; }
void gfx_hostat_init(void) { }
#endif
/* One GS register write in the general form. Task 6.62: gs_reg_write_nc is the body without the gfx_cnt.gif_regs count (the tag walker adds the count once per tag); gs_reg_write counts and calls it. */
static void gs_reg_write_nc(gu32 reg, gu64 data)
{
    gu32 want = gfx_sink_want;

#ifdef PORT_GFX_DIAG
    if (gfx_hostat_on) hs_reg[gfx_hostat_ph][reg & 255]++;
    { static int dr = -1;                           /* task 6.56 test knob ZERO_DROPREG=1 (not sound on its own): a dropped tick keeps only the registers that start a transfer, FINISH and FRAME; task 6.62: diagnostic build only */
      if (dr < 0) { const char *e = getenv("ZERO_DROPREG"); dr = e && atoi(e); }
      if (dr && !gsmem_phase_drawn() && !(reg >= 0x50 && reg <= 0x53) && !(reg >= 0x60 && reg <= 0x62) && reg != 0x4c && reg != 0x4d) return; }
#endif
    if ((want & GFX_WANT_VERTEX) && reg <= 0x0d) {   /* vertex registers: general (A+D / REGLIST) form */
        switch (reg) {
        case 0x00: cur.prim = (gu32)(data & 0x7ff); break;
        case 0x01: cur.rgba = (gu32)data; cur.qbits = (gu32)(data >> 32); return;
        case 0x02: cur.s = f32_of((gu32)data); cur.t = f32_of((gu32)(data >> 32)); return;
        case 0x03: cur.u = (gu16)(data & 0x3fff); cur.v = (gu16)((data >> 16) & 0x3fff); return;   /* general form: U 0..13, V 16..29 */
        case 0x04: case 0x0c: vertex_kick((gu32)(data & 0xffff), (gu32)((data >> 16) & 0xffff), (gu32)((data >> 32) & 0xffffff),
                                          (gu32)(data >> 56), 1, reg == 0x04); return;
        case 0x05: case 0x0d: vertex_kick((gu32)(data & 0xffff), (gu32)((data >> 16) & 0xffff), (gu32)(data >> 32), 0, 0, reg == 0x05); return;
        case 0x0a: cur.fog = (gu8)(data >> 56); return;
        default: break;
        }
    }
    switch (reg) {
    case 0x50: gs.bitbltbuf = data; break;
    case 0x51: gs.trxpos = data; break;
    case 0x52: gs.trxreg = data; break;
    case 0x53: SP_V((data & 3) == 2 ? SPR_COPY : SPR_TRX, trxdir((gu32)(data & 3))); break;
    case 0x61: gfx_csr_finish(); break;            /* FINISH event -> CSR.FINISH */
    default: break;                                /* drawing state: not modelled, visible in the trace */
    }
    if ((want & GFX_WANT_REG) && !(reg >= 1 && reg <= 5) && reg != 0x0a && reg != 0x0c && reg != 0x0d)
        gfx_sink_reg(reg, data);
}

static void gs_reg_write(gu32 reg, gu64 data)
{
    gfx_cnt.gif_regs++;
    gs_reg_write_nc(reg, data);
}

/* PACKED-mode descriptor `d` (0..13) with its 128-bit data converted to the general form. Only called while a sink wants
 * vertices or registers. */
static void gs_packed(gu32 d, gu64 lo, gu64 hi)
{
    switch (d) {
    case 1:
        cur.rgba = (gu32)((lo & 0xff) | ((lo >> 32) & 0xff) << 8 | (hi & 0xff) << 16 | ((hi >> 32) & 0xff) << 24);
        return;
    case 2:
        cur.s = f32_of((gu32)lo); cur.t = f32_of((gu32)(lo >> 32)); cur.qbits = (gu32)hi;
        return;
    case 3: cur.u = (gu16)(lo & 0x3fff); cur.v = (gu16)((lo >> 32) & 0x3fff); return;
    case 4: case 0x0c:
        if (gfx_sink_want & GFX_WANT_VERTEX)
            vertex_kick((gu32)(lo & 0xffff), (gu32)((lo >> 32) & 0xffff), (gu32)((hi >> 4) & 0xffffff), (gu32)((hi >> 36) & 0xff),
                        1, d == 4 && !((hi >> 47) & 1));
        return;
    case 5: case 0x0d:
        if (gfx_sink_want & GFX_WANT_VERTEX)
            vertex_kick((gu32)(lo & 0xffff), (gu32)((lo >> 32) & 0xffff), (gu32)hi, 0, 0, d == 5 && !((hi >> 47) & 1));
        return;
    case 0x0a: cur.fog = (gu8)((hi >> 36) & 0xff); return;
    case 0: gs_reg_write(0, lo & 0x7ff); return;
    case 6: case 7: case 8: case 9: gs_reg_write(d, lo); return;
    default: return;                                /* 0x0b reserved, 0x0f NOP */
    }
}

int gfx_gs_readback(gu8 *dst, gu32 nbytes, const void *site)
{
    return gfxq_readback(dst, nbytes, site);          /* a synchronisation point in thread mode: everything queued runs first */
}

/* Task 8.4: the game marks the colour reads whose pixels it uses as data (CopyScreenToBuffer, pht_make.c, under TARGET_NATIVE); every other read of a display field only feeds a picture that is
 * uploaded again, so it is answered with zeros at once and the render side realises the picture (snapshot + alias). */
static gu32 gfx_rb_data_flag, gfx_rb_log_n;           /* the read-back log lines (task 8.4) are printed with c3d_trace=1 only: the session checks count every new log line */
static gu32 q_game_tick;                        /* gfx_rthread.inc: last tick submitted by the game (0 in the one-thread mode) */

#ifdef PORT_HOSTUDY
/* task 6.72 (study, host only, compile-time define; not in the product): per hand-off of the ticks ZERO_HOSTUDY_LO..HI the walk, the classifier and the copy are logged to ZERO_HOSTUDY=file */
static FILE *hs_f; static int hs_on = -1; static unsigned hs_lo = 0, hs_hi = 0xffffffffu;
static gu32 hs_lastl, hs_cl_lines, hs_cl_gtags, hs_w_tags, hs_w_lines, hs_w_lastl, hs_run_n, hs_run_lines, hs_run_bytes;
static int hs_act(void)
{
    if (hs_on < 0) {
        const char *e = getenv("ZERO_HOSTUDY");
        hs_on = 0;
        if (e && *e) { hs_f = fopen(e, "w"); hs_on = hs_f != 0; }
        if (getenv("ZERO_HOSTUDY_LO")) hs_lo = (unsigned)atoi(getenv("ZERO_HOSTUDY_LO"));
        if (getenv("ZERO_HOSTUDY_HI")) hs_hi = (unsigned)atoi(getenv("ZERO_HOSTUDY_HI"));
    }
    return hs_on && q_game_tick + 1 >= hs_lo && q_game_tick + 1 <= hs_hi;
}
#define HS_T(a) do { gu32 _l = (gu32)((uintptr_t)(a) >> 5); if (_l != hs_lastl) { hs_cl_lines++; hs_lastl = _l; } } while (0)
#endif
extern void hal_debug_photo_dump(gu32 n) __attribute__((weak));          /* debug_dump.c (absent in the standalone gfx tests) */
void port_gfx_readback_data(int on)
{
    static gu32 ncalls;
    gfx_rb_data_flag = on ? 1u : 0u;
    if (on && ++ncalls >= 2 && hal_debug_photo_dump)
        hal_debug_photo_dump(ncalls);
}
gu32 gfx_rb_defer;
int (*gfx_depth_hook)(gu32 gx, gu32 gy, gu32 *z24);

/* The game side of sceGsExecStoreImage (task 6.5): the rectangle is known from the call, so a readback of Z-buffer memory that no transfer ever wrote
 * (the lens-flare depth probe: 8,701 of them in the 10,000 tick script) is answered with zeros at once and checked on the render thread. */
int gfx_gs_readback_rect(gu8 *dst, gu32 nbytes, const void *site, gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h)
{
    if (gfx_depth_hook && gfxq_readback_zero_ok && (psm == 0x30 || psm == 0x31 || psm == 0x32 || psm == 0x3a) && w && h && w * h <= 1024u) {      /* task 8.4: depth probe answered from the last frame, no synchronisation */
        gu32 i, bytes = psm == 0x30 ? 4u : psm == 0x31 ? 3u : 2u, k;
        if (w * h * bytes <= nbytes) {
            memset(dst, 0, nbytes);
            for (i = 0; i < w * h; i++) {
                gu32 z = 0;
                if (!gfx_depth_hook(x + i % w, y + i / w, &z)) z = 0;
                if (psm == 0x32 || psm == 0x3a) z >>= 8;
                for (k = 0; k < bytes; k++) dst[i * bytes + k] = (gu8)(z >> (8 * k));
            }
            gfxq_readback_nodata(nbytes, site);
            return 0;
        }
    }
    if (gfx_rb_defer && gfxq_readback_zero_ok && psm == 0 && bw == 10 && w == 640 && !gfx_rb_data_flag) {      /* task 8.4: a display-only copy of the picture */
        if (getenv("ZERO_C3D_TRACE") && gfx_rb_log_n++ < 40)
            plat_log("gfx: tick %u: readback of a display field answered at once (display-only), %ux%u at y %u, bp %u\n", (unsigned)q_game_tick, (unsigned)w, (unsigned)h, (unsigned)y, (unsigned)bp);
        memset(dst, 0, nbytes);
        gfxq_readback_nodata(nbytes, site);
        return 0;
    }
    if (psm == 0 && bw == 10 && w == 640 && getenv("ZERO_C3D_TRACE") && gfx_rb_log_n++ < 40)
        plat_log("gfx: tick %u: readback of a display field waited for (pixels are data), %ux%u at y %u, bp %u\n", (unsigned)q_game_tick, (unsigned)w, (unsigned)h, (unsigned)y, (unsigned)bp);
    if (gfxq_mode && gfxq_readback_zero_ok && (psm == 0x30 || psm == 0x31 || psm == 0x32 || psm == 0x3a) && nbytes <= 4096 &&
        gfx_gs_pages_clear(psm, bp, bw, x, y, w, h))
        return gfxq_readback_zero(dst, nbytes, site);
    return gfxq_readback(dst, nbytes, site);
}

int gfx_readback_exec(gu8 *dst, gu32 nbytes, const void *site)
{
    gu32 p, n, bits, f[12], known_flag;
    int known = 1;
    static const void *seen[32];
    static int nseen;

    if (gfx_rec.readback)
        gfx_rec.readback(nbytes);
    if (!gs.rb.armed && hal_gfx_mode) {                /* walk/skip timing modes: the arming packets were never interpreted */
        memset(dst, 0, nbytes);
        return 0;
    }
    if (!gs.rb.armed)
        plat_fatal("gfx: readback requested but no TRXDIR=1 transfer is armed");
    gs.rb.armed = 0;
    /* Task 6.46: a read-back into game memory (not the scratch buffers of the nodata / check paths) is a writer like the HAL loaders: a deferred upload may still point into the memory it is about to
     * overwrite (a room's texture file, rebuilt in place by RebuildTRI2Files), so the deferred uploads reach the model first. */
    if (!gfx_rb_nodata && (uintptr_t)dst - (uintptr_t)&port_ee_ram[0] < PORT_EE_RAM_SIZE) {
        static int off = -1;
        if (off < 0) off = getenv("ZERO_RT_NORBSYNC") != 0;     /* test only: the behaviour of task 6.45 and before */
        if (!off) gsmem_sync_all();
    }
    bits = gsmem_psm_bits(gs.rb.psm);
    n = gs.rb.w * gs.rb.h;
    memset(dst, 0, nbytes);
    if (gfx_sink_want & GFX_WANT_IMAGE) {              /* a sink that holds rendered content may serve the read (2.2 hook) */
        GfxXfer x;
        x.kind = 1; x.flags = 0; memcpy(x.f, gs.rb.f, sizeof x.f); x.nbytes = nbytes; x.dir = gs.rb.dir; x.hash = 0; x.src_addr = 0; x.pad = 0;
        if (gfx_sink_readback(&x, dst, nbytes)) {
            memcpy(f, gs.rb.f, sizeof f);
            gfx_sink_xfer(1, 1, f, nbytes, gs.rb.dir, gfx_fnv1a(dst, nbytes));
            return 1;
        }
    }
    gsmem_sync_rect(gs.rb.psm, gs.rb.bp, gs.rb.bw, gs.rb.x, gs.rb.y, gs.rb.w, gs.rb.h);   /* task 2.3: skipped uploads are verified before a readback */
    for (p = 0; bits && p < n; p++) {
        gu32 bo = (gu32)(((gu64)p * bits) >> 3);
        gu32 v = gsmem_get_nosync(gs.rb.psm, gs.rb.bp, gs.rb.bw, gs.rb.x + p % gs.rb.w, gs.rb.y + p / gs.rb.w, &known);
        if (bo >= nbytes)
            break;
        if (bits == 32) { gu32 k; for (k = 0; k < 4 && bo + k < nbytes; k++) dst[bo + k] = v >> (8 * k); }
        else if (bits == 24) { gu32 k; for (k = 0; k < 3 && bo + k < nbytes; k++) dst[bo + k] = v >> (8 * k); }
        else if (bits == 16) { dst[bo] = v; if (bo + 1 < nbytes) dst[bo + 1] = v >> 8; }
        else if (bits == 8) dst[bo] = v;
        else dst[bo] |= (p & 1) ? (v & 15) << 4 : (v & 15);
    }
    if (!bits)
        known = 0;
    if (!known) {
        int i, dup = 0;
        for (i = 0; i < nseen; i++)
            if (seen[i] == site)
                dup = 1;
        if (!dup) {
            if (nseen < 32)
                seen[nseen++] = site;
            plat_log("gfx: GS readback of memory never written by a transfer (rendered content is not modelled): "
                     "bp=%u bw=%u psm=%u %ux%u, returns zeros there (logged once per call site)",
                     (unsigned)gs.rb.bp, (unsigned)gs.rb.bw, (unsigned)gs.rb.psm, (unsigned)gs.rb.w, (unsigned)gs.rb.h);
        }
    }
    memcpy(f, gs.rb.f, sizeof f);
    known_flag = known ? 1 : 0;
    gfx_sink_xfer(1, known_flag, f, nbytes, gs.rb.dir, gfx_fnv1a(dst, nbytes));
    return known;
}

/* ------------------------------------------------------------ GIF parser */
typedef struct {
    int state;                 /* 0 expecting tag, 1 packed, 2 reglist, 3 image */
    gu32 nloop, nreg, flg, ri;
    gu64 regs;
    gu64 vals_left;
    gu8 part[16];
    gu32 partn;
} Gif;

static Gif gif_p2, gif_p3;

void gfx_gif_reset(void) { gfxq_gif_reset(); }

void gfx_gif_reset_exec(void)
{
    memset(&gif_p2, 0, sizeof gif_p2);
    memset(&gif_p3, 0, sizeof gif_p3);
    up_big_free(gs.up.buf);
    gs.up.buf = 0; gs.up.zsrc = 0; gs.up.armed = 0;
    gfx_sink_event(GFXT_EV_GIFCTRL, 0, 0, 0, 0);
}

static gu64 rd64(const gu8 *p)
{
    return (gu64)(p[0] | p[1] << 8 | p[2] << 16 | (gu32)p[3] << 24) |
           ((gu64)(p[4] | p[5] << 8 | p[6] << 16 | (gu32)p[7] << 24) << 32);
}

#ifdef PORT_GFX_DIAG
/* task 6.62: tag pattern histogram (flg, nreg, descriptor list) per phase: tags and qwords */
static struct { gu64 regs; gu32 flg, nreg; gu64 tags[2], qw[2]; } gp_h[96]; static int gp_n;
static void gp_note(gu32 flg, gu32 nreg, gu64 regs, gu32 nloop)
{
    int i; gu64 m = nreg >= 16 ? ~0ull : ((1ull << (nreg * 4)) - 1);
    regs &= m;
    for (i = 0; i < gp_n; i++) if (gp_h[i].regs == regs && gp_h[i].flg == flg && gp_h[i].nreg == nreg) break;
    if (i == gp_n) { if (gp_n == 96) return; gp_n++; gp_h[i].regs = regs; gp_h[i].flg = flg; gp_h[i].nreg = nreg; }
    gp_h[i].tags[gfx_hostat_ph]++; gp_h[i].qw[gfx_hostat_ph] += flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
}
void gp_report(void)
{
    int i, ph;
    for (ph = 0; ph < 2; ph++) {
        int done[96] = { 0 }, r;
        for (r = 0; r < 12; r++) {
            int b = -1;
            for (i = 0; i < gp_n; i++) if (!done[i] && (b < 0 || gp_h[i].qw[ph] > gp_h[b].qw[ph])) b = i;
            if (b < 0 || !gp_h[b].qw[ph]) break;
            done[b] = 1;
            plat_log("gifpat %s: flg %u nreg %u regs %016llx: %llu tags %llu qwords (walked + skipped, whole run)\n", ph ? "drawn" : "dropped", gp_h[b].flg, gp_h[b].nreg, (unsigned long long)gp_h[b].regs, (unsigned long long)gp_h[b].tags[ph], (unsigned long long)gp_h[b].qw[ph]);
        }
    }
}
#define GP_NOTE(f, n, r, l) do { if (gfx_hostat_on) gp_note(f, n, r, l); } while (0)
#else
#define GP_NOTE(f, n, r, l) do { } while (0)
#endif

static void gif_qword(Gif *g, const gu8 *q)
{
    gu64 lo = rd64(q), hi = rd64(q + 8);

    if (g->state != 0 && gfx_hostat_on) {
        int k = g->state == 3 ? 0 : g->state == 2 ? 1 : (g->nreg == 1 && (g->regs & 15) == 14) ? ((hi & 0xff) >= 0x50 && (hi & 0xff) <= 0x53 ? 2 : (hi & 0xff) == 0x00 || (hi & 0xff) == 0x0c ? 4 : 3) : 5;
        hs_qw[gfx_hostat_ph][k]++;
        hs_uqw++; hs_ubits |= k == 0 ? 4u : k == 1 || k == 5 ? 1u : k == 2 ? 4u : 2u;                      /* 0 image, 1 reglist, 2 A+D transfer registers, 3 A+D other (state), 4 A+D PRIM / SCISSOR-ish (see report), 5 packed non-A+D */
    }
    if (g->state == 0) {
        gfx_cnt.gif_tags++;
        if (gfx_hostat_on) hs_gtag[gfx_hostat_ph][(lo >> 58) & 3]++;
        if (gfx_hostat_on && ((lo >> 58) & 3) >= 2) hs_ubits |= 4u;
        g->nloop = lo & 0x7fff;
        g->flg = (lo >> 58) & 3;
        g->nreg = (lo >> 60) & 15;
        if (!g->nreg)
            g->nreg = 16;
        g->regs = hi;
        g->ri = 0;
        GP_NOTE(g->flg, g->nreg, hi, g->nloop);
        if (((lo >> 46) & 1) && g->flg == 0)
            gs_reg_write(0x00, (lo >> 47) & 0x7ff);   /* PRE: PRIM */
        if (!g->nloop)
            return;
        if (g->flg == 0) g->state = 1;
        else if (g->flg == 1) { g->state = 2; g->vals_left = (gu64)g->nloop * g->nreg; }
        else { g->state = 3; g->vals_left = g->nloop; }
        if (g->state == 1) g->vals_left = g->nloop;   /* loops left */
        return;
    }
    gfx_cnt.gif_qw_regs += g->state != 3;
    if (g->state == 1) {                              /* PACKED: one qword per register entry */
        gu32 d = (gu32)((g->regs >> (g->ri * 4)) & 15);
        if (d == 14)
            gs_reg_write((gu32)(hi & 0xff), lo);       /* A+D */
        else if (gfx_sink_want & (GFX_WANT_REG | GFX_WANT_VERTEX))
            gs_packed(d, lo, hi);
        if (++g->ri == g->nreg) {
            g->ri = 0;
            if (--g->vals_left == 0)
                g->state = 0;
        }
    } else if (g->state == 2) {                       /* REGLIST: two 64-bit values per qword */
        int k;
        for (k = 0; k < 2 && g->vals_left; k++) {
            if (gfx_sink_want & (GFX_WANT_REG | GFX_WANT_VERTEX)) {   /* general-form values, descriptors 0..13 (14/15: nothing) */
                gu32 d = (gu32)((g->regs >> (g->ri * 4)) & 15);
                if (d <= 13)
                    gs_reg_write(d, k ? hi : lo);
            }
            if (++g->ri == g->nreg)
                g->ri = 0;
            g->vals_left--;
        }
        if (!g->vals_left)
            g->state = 0;
    } else {                                          /* IMAGE (and FLG=3) */
        gfx_cnt.gif_img_qw++;
        upload_feed(q, 16);
        if (--g->vals_left == 0)
            g->state = 0;
    }
}

/* Task 6.62 (key gifskip, gfx_sink_gifskip): a PACKED / REGLIST tag of a tick that is not drawn, whose register list holds only vertex kicks and latch registers, is not walked.
 * What a walk of such a tag changes, checked against gif_qword / gs_packed / gs_reg_write / vertex_kick above:
 *   kicks   PACKED 4 5 c d, REGLIST 4 5 c d: vertex_kick only counts (gfx_cnt.s_vertex) while the render sink is the only vertex sink and the tick is not drawn (the sink's on_vertex returns at once
 *           with R.drawing 0, R.nq / R.strip_odd are reset at the tick start and by every PRIM write, which is never skipped); cur is only read.
 *   latches 1 RGBAQ, 2 ST (+ Q in PACKED), 3 UV, 0xa FOG: write cur only, the sink is not told (gs_reg_write returns before gfx_sink_reg). Each tag repeats its register list NLOOP times, so the last
 *           loop holds the last write of every latch present; its entries are applied in list order, with the same functions as the walk.
 *   no-ops  PACKED b f, REGLIST e f. PACKED 0 (PRIM), 6..9, 0xe (A+D) and REGLIST 0 6..9 b are not in the set: the tag is walked.
 * Also kept equal: gif_tags, gif_qw_regs, gif_regs (REGLIST values), s_vertex, the PRE-field PRIM write, the Gif fields a finished walk leaves. Not skipped (walked): FLG 2/3, NLOOP 0, a tag whose data is
 * not whole in this run (also a tag that starts in the part buffer). The decision is one loop over the at most 16 register descriptors, never over NLOOP. */
#define GS_OK_PACKED 0xbc3eu         /* descriptors 1 2 3 4 5 a b c d f */
#define GS_OK_REGLIST 0xf43eu        /* descriptors 1 2 3 4 5 a c d e f */
#define GS_KICKS 0x3030u             /* 4 5 c d */
#define GS_LATCHES 0x040eu           /* 1 2 3 a */
#ifdef PORT_GFX_DIAG
gu64 gk_tags[2][4], gk_qw[2][4];     /* per phase (0 dropped, 1 drawn): [0] skipped, [1] walked: register not in the set, [2] walked: tag not whole in the run, [3] walked: FLG 2/3 or NLOOP 0 */
#define GK_COUNT(i, qw) do { if (gfx_hostat_on) { gk_tags[gfx_hostat_ph][i]++; gk_qw[gfx_hostat_ph][i] += (qw); } } while (0)
#else
#define GK_COUNT(i, qw) do { } while (0)
#endif

/* Task 6.62: nibble-parallel tests of eight register descriptors in one 32-bit word (lane k = bit 4k), all lanes at once. */
#define GL 0x11111111u
/* lanes (within mask m) holding a descriptor that is not in the part A set: 0, 6..9, and e (PACKED, A+D) or b (REGLIST, reserved) */
static inline gu32 gif_bad_lanes(gu32 w, gu32 m, gu32 reglist)
{
    gu32 a = w & GL, b = (w >> 1) & GL, c = (w >> 2) & GL, d = (w >> 3) & GL;
    gu32 t = (~a & ~b & ~c & ~d) | (~d & c & b) | (d & ~c & ~b) | (reglist ? d & ~c & b & a : d & c & b & ~a);
    return t & m;
}
/* lane masks of the classes: kicks 4 5 c d; latches 1 2 3 a; descriptors 0..13 (REGLIST gs_reg_write calls) */
static inline gu32 gif_kick_lanes(gu32 w, gu32 m) { return ~(w >> 1) & (w >> 2) & m; }
static inline gu32 gif_latch_lanes(gu32 w, gu32 m) { gu32 a = w & GL, b = (w >> 1) & GL, c = (w >> 2) & GL, d = (w >> 3) & GL; return ((~d & ~c & (a | b)) | (d & ~c & b & ~a)) & m; }
static inline gu32 gif_nv_lanes(gu32 w, gu32 m) { return ~((w >> 1) & (w >> 2) & (w >> 3)) & m; }
#define GL_COUNT(x) (((x) * GL) >> 28)

/* Task 6.62, part B: a PACKED / REGLIST tag whose data lies whole in the run is interpreted here, in one pass over its loops, instead of one gif_qword call per quadword. Same writes in the same order as
 * the walk (gif_qword is the reference and still handles every other case: tag split over runs or starting in the part buffer, FLG 2/3, NLOOP 0) and the same counters (added once per tag). The Gif fields
 * nloop/flg/nreg/regs/ri/vals_left are not written: they are read only while state is not 0 and the header of the next walked tag sets them. Returns the bytes used, 0 = walk this tag with gif_qword. */
static gu32 gif_tag(Gif *g, const gu8 *d, gu32 n)
{
    gu64 lo = rd64(d), hi = rd64(d + 8);
    gu32 nloop = (gu32)lo & 0x7fff, flg = (gu32)(lo >> 58) & 3, nreg = (gu32)(lo >> 60) & 15, i, qw, want = gfx_sink_want, w;
    const gu8 *q;
    gu8 ds[16] GFX_NOINIT;

    if (flg >= 2 || !nloop) { GK_COUNT(3, 0); return 0; }
    if (!nreg) nreg = 16;
    qw = flg == 0 ? nloop * nreg : (nloop * nreg + 1) >> 1;
    if (gfx_sink_gifskip && (want & GFX_WANT_VERTEX)) {      /* part A: only kicks, latches and no-ops in the list: one mask test per tag */
        gu32 w0 = (gu32)hi, w1 = (gu32)(hi >> 32), reglist = flg, ok = reglist ? GS_OK_REGLIST : GS_OK_PACKED;
        gu32 m0 = nreg >= 8 ? GL : GL & ((1u << (4 * nreg)) - 1), m1 = nreg <= 8 ? 0 : nreg >= 16 ? GL : GL & ((1u << (4 * (nreg - 8))) - 1), lm, pos, nl;
        if (!((ok >> (w0 & 15)) & 1) || gif_bad_lanes(w0, m0, reglist) || (m1 && gif_bad_lanes(w1, m1, reglist))) { GK_COUNT(1, qw); goto walk; }
        if (qw > (n >> 4) - 1) { GK_COUNT(2, qw); return 0; }
        GP_NOTE(flg, nreg, hi, nloop);                       /* (a tag that is walked is counted by gif_qword) */
        gfx_cnt.gif_tags++;
        if (flg == 0 && ((lo >> 46) & 1))
            gs_reg_write(0x00, (lo >> 47) & 0x7ff);          /* PRE: PRIM */
        gfx_cnt.gif_qw_regs += qw;
        gfx_cnt.s_vertex += nloop * (GL_COUNT(gif_kick_lanes(w0, m0)) + (m1 ? GL_COUNT(gif_kick_lanes(w1, m1)) : 0));
        /* the last loop holds the last write of every latch: apply those entries in list order (position order, the same functions as the walk) */
        if (flg == 0) q = d + 16 + (nloop - 1) * nreg * 16;
        else {
            nl = GL_COUNT(gif_latch_lanes(w0, m0)) + (m1 ? GL_COUNT(gif_latch_lanes(w1, m1)) : 0);
            gfx_cnt.gif_regs += nloop * (GL_COUNT(gif_nv_lanes(w0, m0)) + (m1 ? GL_COUNT(gif_nv_lanes(w1, m1)) : 0)) - nl;   /* gs_reg_write counts the latch writes below itself */
        }
        for (lm = gif_latch_lanes(w0, m0); lm; lm &= lm - 1) {
            pos = __builtin_ctz(lm) >> 2;
            w = (w0 >> (pos * 4)) & 15;
            if (flg == 0) gs_packed(w, rd64(q + pos * 16), rd64(q + pos * 16 + 8));
            else { gu32 idx = (nloop - 1) * nreg + pos; gs_reg_write(w, rd64(d + 16 + (idx >> 1) * 16 + (idx & 1) * 8)); }
        }
        if (m1)
            for (lm = gif_latch_lanes(w1, m1); lm; lm &= lm - 1) {
                pos = (__builtin_ctz(lm) >> 2) + 8;
                w = (w1 >> ((pos - 8) * 4)) & 15;
                if (flg == 0) gs_packed(w, rd64(q + pos * 16), rd64(q + pos * 16 + 8));
                else { gu32 idx = (nloop - 1) * nreg + pos; gs_reg_write(w, rd64(d + 16 + (idx >> 1) * 16 + (idx & 1) * 8)); }
            }
        GK_COUNT(0, qw);
        return (qw + 1) << 4;
    }
walk:
    if (qw > (n >> 4) - 1) return 0;
#ifdef PORT_GFX_DIAG
    if (gfx_hostat_on) return 0;                             /* the per-quadword counters of 6.60 live in gif_qword */
#endif
    gfx_cnt.gif_tags++;
    if (flg == 0 && ((lo >> 46) & 1))
        gs_reg_write(0x00, (lo >> 47) & 0x7ff);              /* PRE: PRIM */
    gfx_cnt.gif_qw_regs += qw;
    for (i = 0, w = (gu32)hi; i < nreg; i++) { if (i == 8) w = (gu32)(hi >> 32); ds[i] = (gu8)(w & 15); w >>= 4; }
    q = d + 16;
    if (!(want & (GFX_WANT_REG | GFX_WANT_VERTEX)) && flg == 0) {      /* PACKED: only A+D reaches the model without a vertex or register sink */
        gu32 k = 0;
        for (i = 0; i < qw; i++) { if (ds[k] == 14) gs_reg_write((gu32)(rd64(q + i * 16 + 8) & 0xff), rd64(q + i * 16)); if (++k == nreg) k = 0; }
    } else if (flg == 0) {
        if (nreg == 1 && ds[0] == 14) {                      /* pattern 1: one A+D register per loop (the most frequent tag) */
            for (i = 0; i < nloop; i++, q += 16) gs_reg_write_nc((gu32)(rd64(q + 8) & 0xff), rd64(q));
            gfx_cnt.gif_regs += nloop;
        } else {
            gu32 j, nad = 0;
            for (j = 0; j < nloop; j++)
                for (i = 0; i < nreg; i++, q += 16) {
                    gu32 x = ds[i];
                    if (x == 14) { gs_reg_write_nc((gu32)(rd64(q + 8) & 0xff), rd64(q)); nad++; }
                    else gs_packed(x, rd64(q), rd64(q + 8));
                }
            gfx_cnt.gif_regs += nad;
        }
    } else if (want & (GFX_WANT_REG | GFX_WANT_VERTEX)) {    /* REGLIST: two 64-bit values per quadword, descriptors 0..13 (14/15: nothing) */
        gu32 total = nloop * nreg, v, k = 0, nv = 0;
        for (v = 0; v < total; v++) {
            gu32 x = ds[k];
            if (x <= 13) { gs_reg_write_nc(x, rd64(q + (v >> 1) * 16 + (v & 1) * 8)); nv++; }
            if (++k == nreg) k = 0;
        }
        gfx_cnt.gif_regs += nv;
    }
    return (qw + 1) << 4;
}

static void gif_feed(Gif *g, const gu8 *d, gu32 n)
{
    uint32_t go;

    GP_ENTER(go, GP_GIF);
    LT_NOTE(d, n, LT_GIF);
    if (g->partn) {
        gu32 t = 16 - g->partn;
        if (t > n) t = n;
        memcpy(g->part + g->partn, d, t);
        g->partn += t; d += t; n -= t;
        if (g->partn < 16) {
            GP_LEAVE(go);
            return;
        }
        gif_qword(g, g->part);
        g->partn = 0;
    }
    while (n >= 16) {
        if (g->state == 3) {                              /* task 2.3: IMAGE data in bulk, one copy per run instead of one call per quadword */
            gu32 q = n >> 4;
            if (q > g->vals_left)
                q = (gu32)g->vals_left;
            gfx_cnt.gif_img_qw += q;
            upload_feed(d, q * 16);
            g->vals_left -= q;
            if (g->vals_left == 0)
                g->state = 0;
            d += q * 16; n -= q * 16;
            continue;
        }
        if (g->state == 0) {                              /* task 6.62: a tag that starts here and lies whole in this run is done in one call */
            gu32 sk = gif_tag(g, d, n);
            if (sk) { d += sk; n -= sk; continue; }
        }
        gif_qword(g, d);
        d += 16; n -= 16;
    }
    if (n) {
        memcpy(g->part, d, n);
        g->partn = n;
    }
    GP_LEAVE(go);
}

/* ------------------------------------------------------------ VIF1 parser */
static struct {
    int state;                 /* 0 code, 1 skip words, 2 DIRECT payload, 3 UNPACK payload (collected, task 2.2) */
    gu32 pend;                  /* words left in current payload */
    gu32 cl, wl;
    gu8 part[4]; gu32 partn;
    /* task 2.2, tracked only while a sink wants MSCAL (the UNPACK part: VUMEM): double-buffer registers and the UNPACK being collected (state 3) */
    gu32 base, ofst, itops, tops, dbf, mode, mask;
    gu32 u_addr, u_num, u_vn, u_vl, u_usn, u_m, u_fill;
    gu8 *u_direct;             /* V4-32 contiguous: the payload is copied straight into VU memory (one copy) */
    /* task 3.2 (GFX_WANT_UNPACK): STROW/STCOL/STMASK values, register capture (state 4), descriptor collection (state 6) */
    gu32 row[4], col[4], cap[4], cap_n, cap_got, cap_kind;
    gu32 nu, nu_lost;          /* FLG descriptors collected since the last MSCAL, descriptors dropped (list or arena full) */
    GfxUnpack tmpl;            /* task 6.3: the part of a descriptor that only changes with STCYCL / STMOD / STMASK / STROW / STCOL (valid when tvalid) */
    gu32 tvalid, fill;         /* fill: CL < WL, the vector count of an UNPACK needs the division */
    gu32 ud_cur;               /* task 6.9: bytes 16..63 of vif.ud are the current template (the in-place descriptor is refilled only when the template or the generic path changed it) */
    gu32 c_codes, c_unp;       /* task 6.3: codes / UNPACKs since the last vif_detach (folded into gfx_cnt there, 32-bit adds in the hot loop) */
    GfxUnpack ud;              /* descriptor being filled (state 6) */
    gu32 ud_fill;              /* bytes of ud already copied into the arena (0: payload still pointing into the run) */
    gu8 *ud_dst;
} vif;

#define UD_MAX 768
#define UD_ARENA (96u * 1024u)
static GfxUnpack ud_list[UD_MAX];
static gu8 ud_arena[UD_ARENA] __attribute__((aligned(16)));
static gu32 ud_arena_n;

/* VU1 data memory model (1024 quadwords) written by UNPACK; only touched while a sink wants VUMEM. The zero-copy view. */
static gu8 vu1_mem[16384] __attribute__((aligned(16)));
static gu8 vu1_ubuf[4096 + 16];

void gfx_vif1_reset(void) { gfxq_vif1_reset(); }

void gfx_vif1_reset_exec(void)
{
    memset(&vif, 0, sizeof vif);
}

/* Write the collected UNPACK data into vu1_mem. Formats: S/V2/V3/V4 x 32/16/8 bit and V4-5. Components a format does not
 * carry are 0 (S replicates). Write cycle: CL >= WL (skip) and CL == WL; CL < WL (fill) and the STMASK / STMOD paths
 * are not modelled (logged once): the rows are then written contiguously, unmasked. */
static void vif_unpack_commit(void)
{
    gu32 n = vif.u_num, i, c, ncomp = vif.u_vn + 1, wbits = (vif.u_vl == 0) ? 32 : (vif.u_vl == 1) ? 16 : 8;
    gu32 bitpos = 0, cl = vif.cl, wl = vif.wl;
    static int w_fill, w_mask;

    if ((cl < wl && wl) && !w_fill) { w_fill = 1; plat_log("gfx: VIF1 UNPACK with CL < WL (fill write) not modelled, written contiguously"); }
    if ((vif.mode || (vif.u_m && vif.mask)) && !w_mask) { w_mask = 1; plat_log("gfx: VIF1 UNPACK with STMOD/STMASK not modelled, written unmasked"); }
    for (i = 0; i < n; i++) {
        gu32 row, dst, comp[4] = { 0, 0, 0, 0 };
        gu8 *p;

        if (vif.u_vl == 3) {                                  /* V4-5: RGBA5551 */
            gu32 o = bitpos >> 3, px = vu1_ubuf[o] | (gu32)vu1_ubuf[o + 1] << 8;
            comp[0] = (px & 31) << 3; comp[1] = ((px >> 5) & 31) << 3; comp[2] = ((px >> 10) & 31) << 3; comp[3] = (px >> 15) << 7;
            bitpos += 16;
        } else {
            for (c = 0; c < ncomp; c++) {
                gu32 o = bitpos >> 3, v;
                if (wbits == 32) v = vu1_ubuf[o] | vu1_ubuf[o + 1] << 8 | vu1_ubuf[o + 2] << 16 | (gu32)vu1_ubuf[o + 3] << 24;
                else if (wbits == 16) { v = vu1_ubuf[o] | vu1_ubuf[o + 1] << 8; if (!vif.u_usn) v = (gu32)(int32_t)(int16_t)v; }
                else { v = vu1_ubuf[o]; if (!vif.u_usn) v = (gu32)(int32_t)(int8_t)v; }
                comp[c] = v;
                bitpos += wbits;
            }
            if (ncomp == 1)
                comp[1] = comp[2] = comp[3] = comp[0];        /* S */
        }
        row = (wl > 0 && wl < cl) ? (i / wl) * cl + (i % wl) : i;
        dst = (vif.u_addr + row) & 0x3ff;
        p = vu1_mem + dst * 16;
        for (c = 0; c < 4; c++) {
            p[c * 4] = (gu8)comp[c]; p[c * 4 + 1] = (gu8)(comp[c] >> 8); p[c * 4 + 2] = (gu8)(comp[c] >> 16); p[c * 4 + 3] = (gu8)(comp[c] >> 24);
        }
    }
}

static void vif_mscal(gu32 cmd, gu32 imm)
{
    GfxMscal m;

    gfx_cnt.vif_mscals++;

    m.cmd = cmd; m.addr = cmd == 0x17 ? 0 : imm * 8; m.base = vif.base; m.offset = vif.ofst; m.itop = vif.itops;
    m.tops = vif.tops; m.dbf = vif.dbf;
    m.vumem = (gfx_sink_want & GFX_WANT_VUMEM) ? vu1_mem : 0; m.vumem_bytes = m.vumem ? sizeof vu1_mem : 0;
    m.unp = ud_list; m.nunp = vif.nu; m.unp_lost = vif.nu_lost;

    gfx_sink_mscal(&m);
    vif.nu = 0; vif.nu_lost = 0; ud_arena_n = 0;
    vif.dbf ^= 1;
    vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
}

/* Descriptor complete (state 6): persistent writes go to the sink now, TOPS relative ones are queued for the next MSCAL. */
static void vif_unpack_done(void)
{
    vif.c_unp++;
    if (!vif.ud.flg) {
        gfx_sink_unpack(&vif.ud);
        if (!vif.nu)
            ud_arena_n = 0;
        return;
    }
    if (!gfx_sink_unpack_flg)
        return;
    if (vif.nu >= UD_MAX) { vif.nu_lost++; return; }
    ud_list[vif.nu++] = vif.ud;
}

/* End of a DMA transfer or FIFO write: queued descriptors that still point into the transfer buffer (an MSCAL that arrives
 * in a later transfer) are moved into the arena so they stay valid. */
static void vif_detach(void)
{
    gu32 i;
    gfx_cnt.vif_codes += vif.c_codes; gfx_cnt.vif_unpacks += vif.c_unp;
    vif.c_codes = vif.c_unp = 0;
    if (!vif.nu)
        return;
    for (i = 0; i < vif.nu; i++) {
        GfxUnpack *u = &ud_list[i];
        if (u->data >= ud_arena && u->data < ud_arena + UD_ARENA)
            continue;
        if (ud_arena_n + u->nbytes > UD_ARENA) { u->nbytes = 0; u->nsrc = 0; vif.nu_lost++; continue; }
        memcpy(ud_arena + ud_arena_n, u->data, u->nbytes);
        u->data = ud_arena + ud_arena_n;
        u->src = (gu32)(uintptr_t)u->data;
        ud_arena_n += (u->nbytes + 15u) & ~15u;
    }
}

/* bits per vector of an UNPACK format, index = cmd & 15 (vn << 2 | vl); 0 = not a valid format (V2/V3/V4 with the 5:5:5:1 length code) */
static const gu8 unp_bits[16] = { 32, 16, 8, 0,  64, 32, 16, 0,  96, 48, 24, 0,  128, 64, 32, 16 };

/* The UNPACK descriptor of command `cmd` / `imm`, filled into *d (everything but d->data). Returns the payload size in words, 0 when the transfer
 * is empty. Shared by the in-place path (vif_unpack_fast) and the collecting path (vif_code, state 6). The vector count of a fill write (CL < WL) needs a
 * division: the last result is remembered (the game repeats the same few shapes). */
static inline gu32 vif_unpack_desc(GfxUnpack *d, gu32 cmd, gu32 num, gu32 imm)
{
    static gu32 m_n, m_cl, m_wl, m_src;
    gu32 n = num ? num : 256, src;

    if (vif.wl == 0 || vif.wl <= vif.cl)
        src = n;
    else if (n == m_n && vif.cl == m_cl && vif.wl == m_wl)
        src = m_src;
    else {
        src = vif.cl * (n / vif.wl) + ((n % vif.wl) < vif.cl ? (n % vif.wl) : vif.cl);
        m_n = n; m_cl = vif.cl; m_wl = vif.wl; m_src = src;
    }
    d->vn = (uint8_t)((cmd >> 2) & 3); d->vl = (uint8_t)(cmd & 3); d->usn = (imm >> 14) & 1; d->masked = (cmd >> 4) & 1; d->flg = (imm >> 15) & 1;
    d->mode = (uint8_t)vif.mode; d->num = (uint16_t)n; d->nsrc = (uint16_t)src; d->cl = (uint16_t)vif.cl; d->wl = (uint16_t)(vif.wl ? vif.wl : 256);
    d->addr = (imm & 0x3ff) + (d->flg ? vif.tops : 0);
    d->mask = vif.mask;
    memcpy(d->row, vif.row, 16); memcpy(d->col, vif.col, 16);
    src = (src * unp_bits[cmd & 15] + 31) >> 5;         /* src <= 256, bits <= 128: no overflow */
    d->nbytes = src * 4;
    return src;
}

/* Task 6.3: an UNPACK (GFX_WANT_UNPACK) whose whole payload lies in the current run is described in place: no state 6, no second pass through the run loop, and a
 * queued (FLG) descriptor is built directly in its slot of ud_list. The result is the one of the generic path (vif_code + state 6 + vif_unpack_done).
 * Returns 0 (nothing consumed or changed) when the payload continues in a later run or the command is not a valid UNPACK: the caller then takes the generic path. */
static void vif_tmpl_refresh(void)
{
    GfxUnpack *t = &vif.tmpl;

    t->mode = (uint8_t)vif.mode; t->cl = (uint16_t)vif.cl; t->wl = (uint16_t)(vif.wl ? vif.wl : 256); t->mask = vif.mask;
    memcpy(t->row, vif.row, 16); memcpy(t->col, vif.col, 16);
    vif.fill = vif.wl && vif.wl > vif.cl;
    vif.tvalid = 1;
    vif.ud_cur = 0;
}

typedef char gfx_unpack_copy_check[(offsetof(GfxUnpack, flg) == 16 && offsetof(GfxUnpack, mode) == 17 && offsetof(GfxUnpack, src) == 64 && sizeof(GfxUnpack) == 68 &&
                                    offsetof(GfxUnpack, cl) >= 16 && offsetof(GfxUnpack, col) + 16 == 64) ? 1 : -1];

/* Kept out of line: inlined into the run loop its working set spills to the stack (measured: 195 against about 70 instructions per UNPACK). */
__attribute__((noinline)) static int vif_unpack_fast(gu32 w, const gu8 *d, gu32 *op, gu32 n)
{
    gu32 cmd = (w >> 24) & 0x7f, nn = (w >> 16) & 0xff, bits = unp_bits[cmd & 15], src, bytes, flg = (w >> 15) & 1;
    GfxUnpack *u;

    if (!bits)
        return 0;
    if (!vif.tvalid)
        vif_tmpl_refresh();
    if (!nn)
        nn = 256;
    if (!vif.fill)
        src = nn;
    else {
        static gu32 m_n, m_cl, m_wl, m_src;                 /* the last fill-write shape: the game repeats the same few */
        if (nn == m_n && vif.cl == m_cl && vif.wl == m_wl)
            src = m_src;
        else {
            src = vif.cl * (nn / vif.wl) + ((nn % vif.wl) < vif.cl ? (nn % vif.wl) : vif.cl);
            m_n = nn; m_cl = vif.cl; m_wl = vif.wl; m_src = src;
        }
    }
    bytes = ((src * bits + 31) >> 5) << 2;               /* src <= 256, bits <= 128: no overflow */
    if (!bytes)
        return 1;
    if (bytes > n - *op)
        return 0;                                         /* spans runs: nothing consumed, the generic path (vif_code, state 6) collects it */
    vif.c_unp++;
    if (flg && !gfx_sink_unpack_flg) {                   /* task 6.4: the sink does not want TOPS relative descriptors now */
        LT_NOTE(d + *op, bytes, LT_UNP_SKIP);
        *op += bytes;
        return 1;
    }
    if (!flg)
        u = &vif.ud;
    else if (vif.nu < UD_MAX)
        u = &ud_list[vif.nu];
    else {
        vif.nu_lost++;                                    /* list full: the descriptor is dropped, as in vif_unpack_done */
        *op += bytes;
        return 1;
    }
    /* Task 6.9: bytes 16..63 of the template (flg, mode, num, nsrc, cl, wl, padding, mask, row, col) as inline LDM / STM; the 68 byte struct copy was a libc memcpy call (90 instructions).
     * Bytes 0..15 (data, nbytes, addr, vn, vl, usn, masked) and 64..67 (src) are all set below, flg / num / nsrc are overwritten: the descriptor is byte for byte the old one. */
    if (flg || !vif.ud_cur) {
        memcpy((gu8 *)u + 16, (const gu8 *)&vif.tmpl + 16, 48);
        if (!flg)
            vif.ud_cur = 1;
    }
    u->vn = (uint8_t)((cmd >> 2) & 3); u->vl = (uint8_t)(cmd & 3); u->usn = (w >> 14) & 1; u->masked = (cmd >> 4) & 1; u->flg = (uint8_t)flg;
    u->num = (uint16_t)nn; u->nsrc = (uint16_t)src;
    u->addr = (w & 0x3ff) + (flg ? vif.tops : 0);
    u->nbytes = bytes;
    u->data = d + *op;
    u->src = px_src(u->data);
    LT_NOTE(u->data, bytes, flg ? LT_UNP_FLG : LT_UNP_PERSIST);
    *op += bytes;
    if (flg)
        vif.nu++;
    else {
        gfx_sink_unpack(u);
        if (!vif.nu)
            ud_arena_n = 0;
    }
    return 1;
}

static void vif_code(gu32 w)
{
    gu32 cmd = (w >> 24) & 0x7f, num = (w >> 16) & 0xff, imm = w & 0xffff;
    int track = (gfx_sink_want & (GFX_WANT_MSCAL | GFX_WANT_VUMEM | GFX_WANT_UNPACK)) != 0;   /* double-buffer registers are only tracked for a sink that uses them */

    switch (cmd) {
    case 0x00: case 0x06: case 0x07: case 0x10: case 0x11: case 0x13:
        return;
    case 0x01:
        vif.cl = imm & 0xff; vif.wl = imm >> 8; vif.tvalid = 0;
        return;
    case 0x02:
        if (track) { vif.ofst = imm & 0x3ff; vif.dbf = 0; vif.tops = vif.base; }
        return;
    case 0x03: if (track) vif.base = imm & 0x3ff; return;
    case 0x04: if (track) vif.itops = imm & 0x3ff; return;
    case 0x05: if (track) { vif.mode = imm & 3; vif.tvalid = 0; } return;
    case 0x14: case 0x15: case 0x17:
        if (track) vif_mscal(cmd, imm);
        return;
    case 0x20: case 0x30: case 0x31:
        if (cmd == 0x20 && track) {
            vif.mask = 1;                                 /* mask word is skipped, only "a mask was set" is known */
            vif.tvalid = 0;
        }
        if (gfx_sink_want & GFX_WANT_UNPACK) {              /* capture the STMASK / STROW / STCOL words */
            vif.state = 4; vif.cap_kind = cmd; vif.cap_n = cmd == 0x20 ? 1 : 4; vif.cap_got = 0; vif.pend = vif.cap_n;
        } else {
            vif.state = 1; vif.pend = cmd == 0x20 ? 1 : 4;
        }
        return;
    case 0x4a:
        if (track && (gfx_sink_want & GFX_WANT_UNPACK))
            gfx_sink_mpg(imm * 8 & 0x3fff, num ? num : 256);
        vif.state = 1; vif.pend = (num ? num : 256) * 2; return;
    case 0x50: case 0x51:
        if (gfx_hostat_on) { hs_unit_end(); hs_uopen = 1; }
        vif.state = 2; vif.pend = (imm ? imm : 65536u) * 4;
        return;
    default:
        if ((cmd & 0x60) == 0x60) {
            gu32 vn = (cmd >> 2) & 3, vl = cmd & 3;
            if (!unp_bits[cmd & 15]) {
                gfx_sink_event(GFXT_EV_BADVIF, w, 0, 0, 0);
                return;
            }
            if (gfx_sink_want & GFX_WANT_UNPACK) {            /* descriptor (zero copy), no memory image */
                vif.pend = vif_unpack_desc(&vif.ud, cmd, num, imm);
                vif.ud_cur = 0;
                vif.state = vif.pend ? 6 : 0;
                vif.ud_fill = 0;
                return;
            }
            {   /* no descriptor sink: the older paths (VUMEM unpacks into vu1_mem, or skipped) */
                gu32 n = num ? num : 256, src, bits;
                bits = (vl == 3) ? 16 : (32 >> vl) * (vn + 1);
                if (vif.wl == 0 || vif.wl <= vif.cl)
                    src = n;
                else
                    src = vif.cl * (n / vif.wl) + ((n % vif.wl) < vif.cl ? (n % vif.wl) : vif.cl);
                vif.state = 1;
                vif.pend = (gu32)(((gu64)src * bits + 31) / 32);
                if (!vif.pend)
                    vif.state = 0;
                else if (gfx_sink_want & GFX_WANT_VUMEM) {       /* collect the data and unpack it into vu1_mem */
                    vif.u_addr = (imm & 0x3ff) + (((imm >> 15) & 1) ? vif.tops : 0);
                    vif.u_num = src; vif.u_vn = vn; vif.u_vl = vl; vif.u_usn = (imm >> 14) & 1; vif.u_m = (cmd >> 4) & 1;
                    vif.u_fill = 0;
                    vif.u_direct = (vl == 0 && vn == 3 && (vif.wl == 0 || vif.wl >= vif.cl) && ((vif.u_addr & 0x3ff) + src) <= 1024)
                                   ? vu1_mem + (vif.u_addr & 0x3ff) * 16 : 0;     /* V4-32 contiguous (the common case): copy once */
                    vif.state = 3;
                }
            }
            return;
        }
        gfx_sink_event(GFXT_EV_BADVIF, w, 0, 0, 0);
    }
}

/* One "run" = bytes that arrive together as 128-bit FIFO entries: the 8 bytes of a TTE tag half (one
 * 64-bit entry), or the QWC*16 bytes of a segment, or one VIF1_FIFO write. The data of DIRECT/DIRECTHL
 * starts at the next entry: words left in the entry after the code word are dropped. This is what the
 * game relies on in LocalCopyLtoL (effect_sub.c: TTE half {DIRECT(2), FLUSH}); see the doc. */

static void vif_run(const gu8 *d, gu32 n, int tte_half)
{
    gu32 o = 0;

    if (n & 3)
        plat_fatal("gfx: VIF1 run of %u bytes is not word aligned", (unsigned)n);
    while (o < n) {
        if (vif.state == 0) {
            gu32 w;
            memcpy(&w, d + o, 4);                      /* little endian host */
            o += 4;
            vif.c_codes++;
            if (gfx_hostat_on) hs_vif[gfx_hostat_ph][(w >> 24) & 0x7f]++;
            if (w == 0)                                /* NOP: a third of the codes of a room tick (qword padding) */
                continue;
            if ((w >> 24) == 0x01) {                   /* STCYCL (no interrupt bit) */
                vif.cl = w & 0xff; vif.wl = (w >> 8) & 0xff; vif.tvalid = 0;
                continue;
            }
            if ((w & 0x60000000u) == 0x60000000u && (gfx_sink_want & GFX_WANT_UNPACK) && vif_unpack_fast(w, d, &o, n))
                continue;
            vif_code(w);
            if (vif.state == 2) {                      /* DIRECT payload begins at the next entry */
                gu32 next = tte_half ? n : ((o + 15) & ~15u);
                o = next < n ? next : n;
            }
        } else {
            gu32 words = (n - o) / 4;
            if (words > vif.pend)
                words = vif.pend;
            if (vif.state == 4) {                      /* STMASK / STROW / STCOL words */
                gu32 i;
                for (i = 0; i < words; i++) {
                    const gu8 *q = d + o + i * 4;
                    vif.cap[vif.cap_got++] = q[0] | q[1] << 8 | q[2] << 16 | (gu32)q[3] << 24;
                }
                if (vif.pend == words) {
                    if (vif.cap_kind == 0x20) vif.mask = vif.cap[0];
                    else memcpy(vif.cap_kind == 0x30 ? vif.row : vif.col, vif.cap, 16);
                    vif.tvalid = 0;
                }
            } else if (vif.state == 6) {               /* UNPACK descriptor: zero copy when the payload is whole inside this run */
                if (!vif.ud_fill && words == vif.pend) {
                    vif.ud.data = d + o;
                    vif.ud.src = px_src(vif.ud.data);
                    LT_NOTE(d + o, words * 4, vif.ud.flg ? LT_UNP_FLG : LT_UNP_PERSIST);
                } else {
                    LT_NOTE(d + o, words * 4, LT_UNP_COPIED);
                    if (!vif.ud_fill) {                /* payload spans runs: collect it in the arena */
                        if (ud_arena_n + vif.ud.nbytes > UD_ARENA) { vif.nu_lost++; vif.ud_dst = 0; }
                        else { vif.ud_dst = ud_arena + ud_arena_n; ud_arena_n += vif.ud.nbytes; }
                    }
                    if (vif.ud_dst) memcpy(vif.ud_dst + vif.ud_fill, d + o, words * 4);
                    vif.ud_fill += words * 4;
                    vif.ud.data = vif.ud_dst;
                    vif.ud.src = (gu32)(uintptr_t)vif.ud_dst;
                }
            } else if (vif.state == 2) {
                gfx_cnt.vif_direct_bytes += words * 4;
                gif_feed(&gif_p2, d + o, words * 4);
            } else if (vif.state == 3) {
                LT_NOTE(d + o, words * 4, LT_UNP_COPIED);
                memcpy((vif.u_direct ? vif.u_direct : vu1_ubuf) + vif.u_fill, d + o, words * 4);
                vif.u_fill += words * 4;
            } else {
                LT_NOTE(d + o, words * 4, LT_SKIPW);
            }
            o += words * 4;
            vif.pend -= words;
            if (!vif.pend) {
                if (vif.state == 3 && !vif.u_direct)
                    vif_unpack_commit();
                else if (vif.state == 6 && vif.ud.data)
                    vif_unpack_done();
                vif.state = 0;
            }
        }
    }
}

void gfx_vif1_fifo_write(const void *qwords, gu32 nqw)
{
    if (gfx_rec.fifo)
        gfx_rec.fifo(qwords, nqw);
    gfxq_fifo(qwords, nqw);
}

void gfx_fifo_exec(const void *qwords, gu32 nqw, gu32 addr)
{
    gu32 seg = nqw;
    uint32_t go;
    GfxPart one;
    one.p = (const gu8 *)qwords; one.n = nqw * 16; one.addr = addr; one.tte = 0;
    px.seg = &one; px.n = 1; px.hint = 0; px.cur = 0;
    gfx_sink_dma_parts(GFXT_CH_FIFO1, GFXT_MODE_FIFO, 0, 1, &seg, &one, 1, nqw * 16);
    GP_ENTER(go, GP_VIF);
    vif_run((const gu8 *)qwords, nqw * 16, 0);
    GP_LEAVE(go);
    px.n = 0; px.seg = 0;
    vif_detach();
}

/* ------------------------------------------------------------ DMA */
/* a part of the transfer (task 6.3: pointer + length, no copy) */
static void part_add(gu32 *total, const gu8 *src, gu32 n, gu32 start_addr, gu32 addr, int tte)
{
    if (*total + n > WALK_LIMIT_BYTES)
        plat_fatal("gfx: DMA transfer started at 0x%08x exceeded %u MB (runaway chain?)",
                   (unsigned)start_addr, WALK_LIMIT_BYTES >> 20);
    if (smap.n == smap.cap)
        smap_grow();
    smap.seg[smap.n].p = src; smap.seg[smap.n].n = n; smap.seg[smap.n].addr = addr; smap.seg[smap.n].tte = (gu32)tte | (part_idc << 4) | part_kb;
    smap.n++;
    *total += n;
}

static void need_addr(gu32 a, gu32 start, const char *what)
{
    if (!a)
        plat_fatal("gfx: DMA transfer started at 0x%08x reads %s address 0 (NULL)", (unsigned)start, what);
}

/* Task 2.1: real DMA ignores the low 4 bits of MADR/TADR, so the original game only ever hands it 16-byte aligned
 * data. On the host an array the game did not align itself (stack/static `u_char buf[..]`; the EE compiler aligned
 * large arrays to 16) can land on any address, and the transfer then starts up to 12 bytes early. Log each such source
 * once (address, size, tag id) so it can be fixed at the source (aligned(16) under TARGET_NATIVE). */
static void gfx_note_unaligned(gu32 addr, gu32 qwc, gu32 id, const char *what)
{
    static gu32 seen[64];
    static unsigned nseen;
    unsigned i;

    for (i = 0; i < nseen; i++)
        if (seen[i] == addr)
            return;
    if (nseen < 64)
        seen[nseen++] = addr;
    plat_log("gfx: UNALIGNED DMA %s %p (offset %u in 16 bytes), %u qwords, tag id %u, tick %u\n", what, (void *)(uintptr_t)addr,
             (unsigned)(addr & 15), (unsigned)qwc, (unsigned)id, (unsigned)hal_vblank_count());
}

#define GPW_ENTER(o, c) do { if (gfxq_mode == 1) (o) = 0; else GP_ENTER(o, c); } while (0)   /* the GP timers are single-thread state: the walker leaves them to the render thread */
#define GPW_LEAVE(o) do { if (gfxq_mode != 1) GP_LEAVE(o); } while (0)
/* task 6.22 (mprof): one part parsed on the render side. Counts the part by family; one part in mp_rmask+1 is timed (wall time minus the time the categories texture cache / VU1 HLE / backend took inside it). */
#ifdef PORT_RENDER_TIMING
#define MP_RPART(pt, call) do { \
    if (mp_on) { \
        static uint32_t _n; \
        gu32 _tb = ((pt)->tte >> 8) & 0x1ffu, _f = _tb ? mp_fam_row(_tb) : MPR_OTHER; \
        mp_r[MPRV_PB + _f] += (pt)->n; mp_r[MPRV_PN + _f]++; mp_rcur = _tb; \
        if (!(_n++ & mp_rmask)) { \
            uint64_t _t0 = plat_clock(), _a0 = rt_acc[1] + rt_acc[2] + rt_acc[3], _dt, _da; \
            call; \
            _dt = plat_clock() - _t0; _da = rt_acc[1] + rt_acc[2] + rt_acc[3] - _a0; \
            mp_r[MPRV_PT + _f] += _dt > _da ? _dt - _da : 0; mp_r[MPRV_PSB + _f] += (pt)->n; mp_r[MPRV_PSN + _f]++; mp_r[MPRV_PAIR]++; \
        } else { call; } \
        mp_rcur = 0; \
    } else { call; } \
} while (0)
#else
#define MP_RPART(pt, call) do { call; } while (0)
#endif

void gfx_dma_start(gu32 ch)
{
    gu32 *r, chcr, mod, asp, tte, tie, start, tadr, madr, qwc, nseg = 0, nsegcap = 0;
    gu32 *segs = 0, tags = 0, lastw0 = 0;
    gu32 total = 0, ctags = 0, nnative = 0, ctb = 0, ntex = 0;
    uint64_t mp_t0 = 0;
    uint32_t go;
    int end = 0;
    uint64_t t_start, kw0;
    int gw;

    static int mode_init;

    if (!mode_init) {                                  /* ZERO_GFX_MODE=1|2 for profiling the Linux build the same way (3DS: run.txt gfx=) */
        const char *e = getenv("ZERO_GFX_MODE");
        mode_init = 1;
        if (e && !hal_gfx_mode)
            hal_gfx_mode = atoi(e);
    }
    if (ch > 9)
        plat_fatal("gfx: bad DMA channel %u", (unsigned)ch);
    r = (gu32 *)gfx_hw_ptr(ch_base[ch]);
    chcr = r[0];
    if (!(chcr & 0x100))
        return;
    if (ch != 1 && ch != 2)
        plat_fatal("gfx: DMA channel %u started (CHCR=0x%08x): only VIF1 (1) and GIF (2) are implemented "
                   "(IPU/SIF/SPR channels belong to later tasks)", (unsigned)ch, (unsigned)chcr);
    if (!(chcr & 1))
        plat_fatal("gfx: DMA channel %u started in the from-peripheral direction (CHCR=0x%08x): not implemented; "
                   "GS readback goes through sceGsExecStoreImage", (unsigned)ch, (unsigned)chcr);
    gfx_cnt.dma_calls++;
    if (gfx_rec.dma)
        gfx_rec.dma(ch);
    mod = (chcr >> 2) & 3; asp = (chcr >> 4) & 3; tte = (chcr >> 6) & 1; tie = (chcr >> 7) & 1;
    smap.n = 0; smap.hint = 0; smap.cur = 0;
    if (hal_gfx_mode == 2) {                          /* skip: acknowledge only */
        r[0] = chcr & ~0x100u;
        r[8] = 0;
        hal_dmac_raise((int)ch);
        return;
    }
    t_start = plat_time_us();
#ifdef PORT_HOSTUDY
    hs_w_tags = hs_w_lines = hs_w_lastl = 0;
#endif
    gw = gt_enter(GT_HO_WALK);
    kw0 = mp_on ? plat_clock() : 0;
    GPW_ENTER(go, GP_REST);
    if (mp_on) ctb = 0x100u | (((gw == GT_G2D || gw == GT_EFFECT) ? (MPF_G2D << 4) | MPK_G2D : 0u));   /* task 6.22: a chain that is not the model chain: 2D / effects, or other */

    if (mod == 0) {                                   /* normal */
        madr = r[4]; qwc = r[8] & 0xffff; start = madr;
        if (qwc) {
            need_addr(madr, start, "MADR");
            if (madr & 15)
                gfx_note_unaligned(madr, qwc, 8, "MADR");
            part_idc = 2;
            if (mp_on) part_kb = ctb << 8;
            part_add(&total, GFX_ADDR(madr), qwc * 16, start, madr, 0);
            part_kb = 0;
        }
        segs = (gu32 *)malloc(4);
        if (!segs) ALLOC_DIE("gfx_stream.dma_segs", 4);
        segs[0] = qwc; nseg = 1;
        r[4] = madr + qwc * 16; r[8] = 0;
    } else if (mod == 1) {                            /* source chain */
        tadr = r[12]; start = tadr;
        madr = r[4];
        while (!end) {
            const gu32 *t;
            gu32 w0, w1, id, data = 0, q, irq;

            need_addr(tadr, start, "tag");
#ifdef PORT_GFX_DIAG
            if (gfx_src_on) part_kb = gfx_src_lookup(tadr) << 8;      /* task 6.65: the source id of this tag (mprof is off in a diagnostic run) */
#endif
            if (mp_on) {                                          /* task 6.22: kind of this tag, tag count, 1 tag in mp_wmask+1 timed */
                gu32 tb = mp_tag_lookup(tadr);
                if (!tb) tb = ctb;
                part_kb = tb << 8;
                mp_v[MPV_HM_M + (tb & 15)]++; mp_v[MPV_HW_TAG + (tb & 15)]++;
                mp_t0 = !(tags & mp_wmask) ? plat_clock() : 0;
            }
            if (++tags > gfx_walk_limit_tags)
                plat_fatal("gfx: DMA chain started at 0x%08x exceeded %u tags (runaway or looping chain?)",
                           (unsigned)start, (unsigned)gfx_walk_limit_tags);
            t = (const gu32 *)GFX_ADDR(tadr);
            w0 = t[0]; w1 = t[1];
#ifdef PORT_HOSTUDY
            { gu32 l = (gu32)((uintptr_t)t >> 5); hs_w_tags++; if (l != hs_w_lastl) { hs_w_lines++; hs_w_lastl = l; } }
#endif
            q = w0 & 0xffff; id = (w0 >> 28) & 7; irq = w0 >> 31;
            lastw0 = w0;
            if (nseg == nsegcap) {
                nsegcap = nsegcap ? nsegcap * 2 : 64;
                segs = (gu32 *)realloc(segs, nsegcap * 4);
                if (!segs) ALLOC_DIE("gfx_stream.dma_segs", nsegcap * 4);
            }
            segs[nseg++] = w0;
            ctags++;
#ifdef PORT_GFX_DIAG
            if (gfx_src_on) gfx_src_walk(part_kb >> 8, (w0 & 0xffffu) * 16u);
#endif
            if (tte && !(w0 & GFX_TAG_NATIVE) && !((w0 & GFX_TAG_TEXID) && id == 3 && q && port_texid()))        /* a native record's tag carries no VIF words (task 6.23); nor does a texture tag of texid (6.24: two NOPs, the hand-off supplies them) */
                part_add(&total, (const gu8 *)(t + 2), 8, start, 0, 1);
            switch (id) {
            case 0:  data = w1; tadr += 16; end = 1; break;               /* refe */
            case 1:  data = tadr + 16; tadr = data + q * 16; break;       /* cnt */
            case 2:  data = tadr + 16; tadr = w1; break;                  /* next */
            case 3: case 4: data = w1; tadr += ((w0 & GFX_TAG_NATIVE) && t[2] ? t[2] : 1u) * 16u; break;   /* ref, refs (task 6.24: a run of native records stands for t[2] tag slots) */
            case 5:                                                       /* call */
                data = tadr + 16;
                if (asp >= 2)
                    plat_fatal("gfx: DMA chain started at 0x%08x: call with full ASR stack", (unsigned)start);
                r[16 + asp * 4] = data + q * 16;
                asp++;
                tadr = w1;
                break;
            case 6:                                                       /* ret */
                data = tadr + 16;
                if (asp == 0) { end = 1; tadr = data + q * 16; }
                else { asp--; tadr = r[16 + asp * 4]; }
                break;
            default: data = tadr + 16; tadr = data + q * 16; end = 1; break;  /* end */
            }
            if (q) {
                need_addr(data, start, "data");
                if (data & 15)
                    gfx_note_unaligned(data, q, id, "data");
                part_idc = (id == 0 || id == 3 || id == 4) ? 0 : 1;
                if ((w0 & GFX_TAG_NATIVE) && (id == 1 || id == 3)) { part_add(&total, GFX_ADDR(data), q * 16, start, data, GFXP_NATIVE); nnative++; }   /* task 6.21: a native draw record, not VIF data */
                else if ((w0 & GFX_TAG_TEXID) && id == 3 && port_texid()) { part_add(&total, GFX_ADDR(data), q * 16, start, data, GFXP_TEX); ntex++; }   /* task 6.24: a texture upload packet */
                else
                part_add(&total, GFX_ADDR(data), q * 16, start, data, 0);
            }
            madr = data + q * 16;
            if (irq && tie)
                end = 1;
            if (mp_on) {
                gu32 k = (part_kb >> 8) & 15;
                mp_v[MPV_HW_BYT + k] += (gu64)q * 16;
                if (mp_t0) { mp_v[MPV_HS_T + k] += plat_clock() - mp_t0; mp_v[MPV_HS_M + k]++; mp_v[MPV_HS_N + k]++; mp_v[MPV_HPAIR]++; mp_t0 = 0; }
            }
        }
        part_kb = 0;
        r[4] = madr; r[8] = 0; r[12] = tadr;
        r[16] = r[16]; r[20] = r[20];
        chcr = (chcr & 0xffffu & ~0x30u) | (asp << 4) | (lastw0 & 0xffff0000u);
    } else {
        plat_fatal("gfx: DMA channel %u interleave mode not implemented", (unsigned)ch);
    }
    r[0] = chcr & ~0x100u;

    if (hal_gfx_mode == 1) {                          /* walk only: the transfer is not interpreted (it is no longer copied either, task 6.3) */
        free(segs);
        hal_dmac_raise((int)ch);
        GPW_LEAVE(go);
        gt_leave(gw);
        hal_prof_gfx_us += plat_time_us() - t_start;
        return;
    }
    gfx_cnt.dma_tags += ctags; gfx_cnt.dma_segs += smap.n; gfx_cnt.dma_bytes += total;
    {
        GfxDma dm;
        dm.ch = ch; dm.mod = mod; dm.tte = mod == 1 ? tte : 0; dm.nseg = nseg; dm.nparts = smap.n; dm.total = total; dm.start = start;
#ifdef PORT_HOSTUDY
        if (hs_act()) fprintf(hs_f, "W %u %u %u %u %u %u %u %u %u\n", (unsigned)q_game_tick + 1, (unsigned)ch, (unsigned)mod, (unsigned)ctags, (unsigned)hs_w_lines, (unsigned)total, (unsigned)smap.n, (unsigned)nnative, (unsigned)ntex);
#endif
        dm.segs = segs; dm.parts = smap.seg; dm.nnative = nnative; dm.ntex = ntex; dm.ident = 0;
        if (kw0) {                                     /* task 6.24: the walk loop ends here; the hand-off call is metered item by item (gfx_rthread.inc) */
            uint64_t t = plat_clock(), w0 = mph_w();
            mp_v[MPV_HX_WALK] += t - kw0; mp_v[MPV_HX_KICK]++; mp_v[MPV_HX_TAGS] += ctags; mp_v[MPV_HX_PAIR]++;
            mph_items = 0;
            gfxq_dma(&dm);                             /* inline: parse now; render thread: queued (the parts are copied into the record) */
            { uint64_t t2 = plat_clock(), w = mph_w() - w0, call = t2 - t; call = call > w ? call - w : 0; mp_v[MPV_HX_TAIL] += call > mph_items ? call - mph_items : 0; kw0 = t2; }
        } else
        gfxq_dma(&dm);                                 /* inline: parse now; render thread: queued (the parts are copied into the record) */
    }
    smap.n = 0;
    free(segs);
    hal_dmac_raise((int)ch);          /* DMAC completion interrupt (movie.c AddDmacHandler(DMAC_GIF)) */
    GPW_LEAVE(go);
    if (kw0) mp_v[MPV_HX_TAIL] += plat_clock() - kw0;
    gt_leave(gw);
    hal_prof_gfx_us += plat_time_us() - t_start;
}

/* The parser half of a DMA transfer (task 6.5: split from gfx_dma_start). Runs on the game thread (inline) or the render thread. */
void gfx_dma_exec(const GfxDma *d)
{
    uint32_t go;
    gu32 i;

    px.seg = d->parts; px.n = d->nparts; px.hint = 0; px.cur = 0;
    gfx_up_ident = d->ident;                           /* task 6.24 */
    for (i = 0; i < d->nparts && !(d->parts[i].tte & 4u); i++) {}
    px_chk = i < d->nparts;
    if (px_chk) {                                      /* some part is read in place: it must be image data in full, as the game thread's classifier said */
        if (d->nparts > px_imgn_cap) {
            px_imgn_cap = d->nparts * 2;
            px_imgn = (gu32 *)realloc(px_imgn, px_imgn_cap * sizeof *px_imgn);
            if (!px_imgn) plat_fatal("gfx: out of memory (image check)");
        }
        memset(px_imgn, 0, d->nparts * sizeof *px_imgn);
    }
    if (gfx_hostat_on) { hs_parts[gfx_hostat_ph] += d->nparts; hs_bytes[gfx_hostat_ph] += d->total; }
    GP_ENTER(go, GP_REST);
    gfx_sink_dma_parts(d->ch, d->mod, d->tte, d->nseg, d->segs, d->parts, d->nparts, d->total);
    if (d->ch == 1) {
        uint32_t gv;
        GP_ENTER(gv, GP_VIF);
        for (i = 0; i < d->nparts; i++) {              /* feed part by part: entry boundaries matter (a TTE half is one 64-bit entry, a segment its QWC*16 bytes) */
            const GfxPart *pt = &d->parts[i];
            px.cur = i;
            GFX_SRC_PART(pt);
            MP_RPART(pt, vif_run(pt->p, pt->n, (int)(pt->tte & 1)));
        }
        vif_detach();
        GP_LEAVE(gv);
    } else {
        for (i = 0; i < d->nparts; i++) {              /* the GIF is a stream: parts are fed in order, partial qwords carry over */
            px.cur = i;
            GFX_SRC_PART(&d->parts[i]);
            MP_RPART(&d->parts[i], gif_feed(&gif_p3, d->parts[i].p, d->parts[i].n));
        }
    }
    if (px_chk) {
        px_chk = 0;
        for (i = 0; i < d->nparts; i++)
            if ((d->parts[i].tte & 4u) && px_imgn[i] != d->parts[i].n) {
                static gu32 nrep;
                gfxq_stats.class_bad++;
                if (nrep++ < 8) plat_log("rthread: part at EE 0x%08x (%u bytes) was read in place but only %u of its bytes were consumed as image data\n", (unsigned)d->parts[i].addr, (unsigned)d->parts[i].n, (unsigned)px_imgn[i]);
            }
    }
    px.n = 0; px.seg = 0;
    gfx_up_ident = 0;
    GP_LEAVE(go);
}

/* Task 6.98 (idfast): the render side of an identity record (a texture upload packet of static data, task 6.24) without reading the packet header. The texture packets of the game have one
 * form: VIF [NOP NOP (NOP|FLUSH) DIRECT n], then one or two transfers, each GIF tag (A+D, NLOOP 1, NREG 4), A+D BITBLTBUF TRXPOS TRXREG TRXDIR(0), GIF IMAGE tag, the image (a texture,
 * then its palette). The first time a (EE address, bytes, identity epoch) is seen the header (the 7 quadwords of each transfer, 2 to 4 cache lines of the game's memory each) is checked
 * against that form and the register values are kept (about 100 bytes). A later record of the same source in the same identity epoch holds the same bytes (the rule of 6.24 / 6.14: the
 * epoch moves whenever that memory can change), so its parse result is the remembered one: the same register writes (gs_reg_write_nc, the function the tag walk calls, in the same order),
 * the same TRXDIR handler, the same image feed; what is left out is the VIF / GIF decode and reading the headers. Anything that does not match the form, a parser that is not idle, a
 * sink that wants the raw transfer, the lifetime check: the old path. ZERO_IDFAST=2 re-reads the live header on every hit and counts a memo that differs (REFUTED);
 * ZERO_IDFAST_NEG=1 (negative test) damages every 9th remembered BITBLTBUF so that the upload lands one block off. */
#define IDM_N 256u
#define IDM_SEG 2u
typedef struct { gu64 bb, tp, tr, ihi; gu32 nimg, off; } IdSeg;                       /* off: byte offset of the transfer's GIF tag in the packet */
typedef struct { gu32 addr, n, ep, st, nseg, tail; IdSeg seg[IDM_SEG]; } IdMemo;        /* st: 0 empty, 1 canonical (fast), 2 not canonical (old path); 104 bytes. ihi: the high half of the IMAGE tag (a register list nobody reads, kept as the walk keeps it) */
static IdMemo id_memo[IDM_N];
static gu32 id_flip;
gu64 gfx_idfast_cnt[6];                 /* [0] fast, [1] memo built, [2] not canonical, [3] verify compares, [4] verify REFUTED, [5] other fallbacks (parser busy, sink wants the transfer) */
int port_idfast(void)                   /* run setting idfast (ZERO_IDFAST), default 1; 0 = off, 2 = verify */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_IDFAST"); v = e && *e ? atoi(e) : 1; if (v < 0 || v > 2) v = 0; }
    return v;
}
static int id_neg(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_IDFAST_NEG"); v = e ? atoi(e) : 0; }
    return v;
}
/* the header of the packet at p (n bytes) in the canonical form? fills the memo fields (all but addr, n, ep, st) */
static int id_parse(const gu8 *p, gu32 n, IdMemo *m)
{
    gu32 w[4], g[24], off = 16, k = 0;
    if (n < 16u * 8u || (n & 15u)) return 0;
    memcpy(w, p, 16);
    if (w[0] || w[1] || (w[2] && w[2] != 0x11000000u) || (w[3] >> 16) != 0x5000u || ((w[3] & 0xffffu) + 1u) * 16u != n) return 0;      /* NOP NOP (NOP | FLUSH) DIRECT imm */
    for (; off < n; k++) {
        gu32 nl;
        IdSeg *s = &m->seg[k];
        if (k && n - off >= 16u && n - off < 96u) {                                                                                 /* the end: GIF tags with NLOOP 0 (0x8000: EOP) that the game pads the packet with; the walk leaves the tag fields of the last one */
            const gu8 *q = p + off;
            for (; off < n; off += 16, q += 16) { memcpy(g, q, 16); if ((g[0] != 0x8000u && g[0]) || g[1] || g[2] || g[3]) return 0; }
            m->tail = 1;
            break;
        }
        if (k == IDM_SEG || n - off < 96u) return 0;
        memcpy(g, p + off, 96);
        if ((g[0] & ~0x8000u) != 1u || g[1] != 0x40000000u || (g[2] & 0xffffu) != 0xeeeeu) return 0;                              /* GIF tag: PACKED, NLOOP 1 (EOP free: nothing reads it), NREG 4, regs A+D x 4 (the list beyond NREG is not read), no PRE */
        if (g[7] || g[11] || g[15] || g[6] != 0x50u || g[10] != 0x51u || g[14] != 0x52u || g[18] != 0x53u || g[19]) return 0;   /* register addresses 50 51 52 53, their high words 0 */
        if (g[16] || g[17]) return 0;                                                                                              /* TRXDIR = 0: host -> local */
        nl = g[20] & 0x7fffu;
        if (g[21] != 0x08000000u || (g[20] & 0xffff0000u) || nl > (n - off - 96u) / 16u) return 0;                                 /* IMAGE tag (FLG 2, NREG 0, no PRE) and its data inside the packet */
        s->bb = (gu64)g[4] | (gu64)g[5] << 32; s->tp = (gu64)g[8] | (gu64)g[9] << 32; s->tr = (gu64)g[12] | (gu64)g[13] << 32;
        s->nimg = nl; s->ihi = (gu64)g[22] | (gu64)g[23] << 32; s->off = off;
        off += 96u + nl * 16u;
    }
    m->nseg = k;
    return k != 0 && off == n;
}
/* returns 1 if the record was executed */
int gfx_texid_fast(const gu32 *w)
{
    static gu32 nneg;
    IdMemo *m;
    GfxPart one;
    const gu8 *pk;
    gu32 h, k;
    int mode = port_idfast();
    if (!mode || gfxq_lt || gfx_sink_dma_any() || gif_p2.state || vif.state || gif_p2.partn || vif.partn) { if (mode) gfx_idfast_cnt[5]++; return 0; }
    pk = GFX_ADDR(w[0]);
    h = (((w[0] >> 4) * 0x9e3779b1u) >> 20) & (IDM_N - 1u);                                    /* two ways: slot h and its neighbour */
    m = &id_memo[h];
    if (!(m->st && m->addr == w[0] && m->n == w[1] && m->ep == w[2])) {
        IdMemo *m2 = &id_memo[h ^ 1u];
        if (m2->st && m2->addr == w[0] && m2->n == w[1] && m2->ep == w[2]) m = m2;
        else if (m->st && !m2->st) m = m2;                                                         /* the other way is free */
        else if (m->st && ++id_flip & 1u) m = m2;                                                  /* both taken: alternate the victim */
    }
    if (!(m->st && m->addr == w[0] && m->n == w[1] && m->ep == w[2])) {
        IdMemo t;
        memset(&t, 0, sizeof t);
        t.addr = w[0]; t.n = w[1]; t.ep = w[2];
        t.st = id_parse(pk, w[1], &t) ? 1u : 2u;
        if (t.st == 1 && id_neg() == 1 && ++nneg % 9u == 0) t.seg[0].bb ^= 1ull << 32;      /* negative test: every 9th remembered destination is one block off */
        *m = t;
        gfx_idfast_cnt[t.st == 1 ? 1 : 2]++;
    } else if (mode == 2) {
        IdMemo t;
        memset(&t, 0, sizeof t);
        gfx_idfast_cnt[3]++;
        if (m->st == 1 ? (!id_parse(pk, w[1], &t) || t.nseg != m->nseg || t.tail != m->tail || memcmp(t.seg, m->seg, sizeof t.seg)) : id_parse(pk, w[1], &t)) {
            static gu32 nrep;
            gfx_idfast_cnt[4]++;
            if (nrep++ < 8) fprintf(stderr, "gfx: idfast VERIFY: the remembered header of the packet at 0x%08x (%u bytes, epoch %u) differs from the live one\n", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2]);
        }
    }
    if (m->st != 1) return 0;
    px.seg = &one; px.n = 1; px.hint = 0; px.cur = 0; one.p = pk; one.n = w[1]; one.addr = w[0]; one.tte = w[3] & 0x1ff00u;
    gfx_up_ident = w[2];
    for (k = 0; k < m->nseg; k++) {
        const IdSeg *s = &m->seg[k];
        gs_reg_write_nc(0x50, s->bb);
        gs_reg_write_nc(0x51, s->tp);
        gs_reg_write_nc(0x52, s->tr);
        gs_reg_write_nc(0x53, 0);
        gif_p2.nloop = s->nimg; gif_p2.flg = 2; gif_p2.nreg = 16; gif_p2.regs = s->ihi; gif_p2.ri = 0; gif_p2.vals_left = 0; gif_p2.state = 0;     /* what the walk of the IMAGE tag leaves behind (gif_qword: nreg 0 stands for 16) */
        upload_feed(pk + s->off + 96u, s->nimg * 16u);
    }
    if (m->tail) { gif_p2.nloop = 0; gif_p2.flg = 0; gif_p2.nreg = 16; gif_p2.regs = 0; gif_p2.ri = 0; }                          /* the last NLOOP 0 tag of the padding (gif_qword: it changes the tag fields, not the state) */
    px.n = 0; px.seg = 0;
    gfx_up_ident = 0;
    gfx_idfast_cnt[0]++;
    return 1;
}
/* Task 6.21: the render side of a native draw record. The three parts are exactly the bytes the game's packet carried (see gfx_internal.h), so the VIF1 parser, the UNPACK
 * descriptors and the MSCAL the sinks get are those of the DMA path. The mesh and the vertex list are read in place (static data of a load area, or a copy the hand-off made). */
gu32 gfx_native_epoch = 1;
unsigned gfx_n2_gen;                             /* task 6.24: bumped by the game thread side of a render reset: the mirrors on both sides start again */
unsigned port_n2_gen(void) { return gfx_n2_gen; }
uint32_t gfx_native_now;
gu64 gfx_native_cnt[12];                         /* [8] peak bytes of remembered descriptor lists, [9] times they were all dropped (epoch change) */
int gfx_native_neg(void)                        /* ZERO_NATIVE_NEG, negative tests of port/tests/render/run_native.sh: 1 = every 50th record is dropped, 2 = every 7th remembered list reads its first payload one word late */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_NATIVE_NEG"); v = e ? atoi(e) : 0; }
    return v;
}
void gfx_native_parts(const gu32 *w, GfxPart out[3])
{
    GfxPart mesh, vn, code;
    mesh.p = GFX_ADDR(w[4]); mesh.n = w[5] * 16; mesh.addr = w[4]; mesh.tte = 0;
    vn.p = GFX_ADDR(w[6]); vn.n = w[7] * 16; vn.addr = w[6]; vn.tte = 0;
    code.p = (const gu8 *)(w + 8); code.n = 16; code.addr = (gu32)(uintptr_t)(w + 8); code.tte = 0;
    if (w[0] == GFX_NATIVE_MESH_FIRST) { out[0] = mesh; out[1] = vn; } else { out[0] = vn; out[1] = mesh; }
    out[2] = code;
}

/* The UNPACK descriptors a static mesh packet and its vertex list produce are a function of their bytes and of the VIF state they start in (STCYCL, STMODE, STMASK, STROW, STCOL), so they are
 * remembered per (mesh, vertex list): a record that finds its entry valid (same epoch, same start state) gets the descriptors without the VIF1 parser running over the data. The epoch is
 * bumped by every HAL writer drain; the game thread stamps it into the record (0 = the data is not static, never use an entry). Only meshes whose descriptors are all FLG ones inside the two parts and
 * that leave STROW / STCOL alone are remembered (the others are parsed as before). ZERO_NATIVE_TMPL=0 switches the entries off, ZERO_NATIVE_TMPL_KB=n is the memory for the descriptor lists, ZERO_NATIVE_VERIFY=1
 * runs the parser on every record and compares it with the entry (a difference is counted as stale and the entry is replaced). Counters gfx_native_cnt[3..7]. */
typedef struct { gu32 cl, wl, mode, mask; } NSt;
typedef struct { const gu8 *data; gu32 nbytes, src, mask; gu16 addr, num, nsrc, cl, wl; gu8 vn, vl, usn, masked, mode; } NDesc;   /* a GfxUnpack without the parts that are constant per entry */
typedef struct { gu32 key[4], kind, epoch, valid, n, cap; NSt in, out; gu32 row[4], col[4]; NDesc *d; } NTmpl;
#define NT_N 2048u
#define NT_MAXD 160u
static NTmpl *nt;
static int nt_cfg = -1, nt_verify;
static gu32 nt_budget = 1024u * 1024u, nt_used, nt_epoch;     /* the lists are cut from ONE arena of nt_budget bytes taken at start-up (the console's heap fragments), all of it is given back at an epoch change */
static gu8 *nt_arena;
void gfx_native_prealloc(void)                              /* once: the switches, the table and the arena (gfxq_setup calls it when native is on, so it happens before the game's heap has churned) */
{
    const char *e;
    if (nt_cfg >= 0)
        return;
    e = getenv("ZERO_NATIVE_TMPL");
    nt_cfg = e ? atoi(e) != 0 : 1;
    nt_verify = getenv("ZERO_NATIVE_VERIFY") && atoi(getenv("ZERO_NATIVE_VERIFY"));
    if ((e = getenv("ZERO_NATIVE_TMPL_KB")) && atoi(e) > 0) nt_budget = (gu32)atoi(e) * 1024u;
    if (nt_cfg) { nt = (NTmpl *)calloc(NT_N, sizeof *nt); nt_arena = (gu8 *)malloc(nt_budget); }
    if (!nt || !nt_arena) { ALLOC_FAIL("gfx_stream.native_templates", nt_budget); nt_cfg = 0; }
}

static void nst_get(NSt *s) { s->cl = vif.cl; s->wl = vif.wl; s->mode = vif.mode; s->mask = vif.mask; }
static void nst_set(const NSt *s) { vif.cl = s->cl; vif.wl = s->wl; vif.mode = s->mode; vif.mask = s->mask; vif.tvalid = 0; vif.ud_cur = 0; }
static int nst_eq(const NSt *a, const NSt *b) { return !memcmp(a, b, sizeof *a); }
static void nd_expand(GfxUnpack *u, const NDesc *d, const NTmpl *t)     /* the descriptor as the parser made it, with TOPS added to the address */
{
    u->data = d->data; u->nbytes = d->nbytes; u->addr = d->addr + vif.tops; u->vn = d->vn; u->vl = d->vl; u->usn = d->usn; u->masked = d->masked; u->flg = 1; u->mode = d->mode; u->num = d->num;
    u->nsrc = d->nsrc; u->cl = d->cl; u->wl = d->wl; u->mask = d->mask; memcpy(u->row, t->row, 16); memcpy(u->col, t->col, 16); u->src = d->src;
}

void gfx_native_exec(const GfxPart *parts, gu32 epoch, gu32 kind)
{
    uint32_t go, gv;
    gu32 i, h;
    NTmpl *t = 0;
    NSt in;
    if (nt_cfg < 0)
        gfx_native_prealloc();
    px.seg = parts; px.n = 3; px.hint = 0; px.cur = 0;
    px_chk = 0;
    gfx_native_now = 1;
    if (mp_on) mp_rcur = 0x100u | (MPF_PRESET << 4) | MPK_MESHP;   /* task 6.22 */
    GP_ENTER(go, GP_REST);
    GP_ENTER(gv, GP_VIF);
    if (epoch && nt_cfg && epoch != nt_epoch) {          /* a writer has drained since the lists were made: they are all dead, give their memory back */
        for (i = 0; i < NT_N; i++) { nt[i].d = 0; nt[i].cap = 0; nt[i].valid = 0; nt[i].n = 0; }
        nt_used = 0; nt_epoch = epoch; gfx_native_cnt[9]++;
    }
    if (epoch && nt_cfg && (gfx_sink_want & GFX_WANT_UNPACK) && vif.state == 0) {
        h = (parts[0].addr * 0x9e3779b1u ^ parts[1].addr * 0x85ebca6bu ^ (parts[0].n + parts[1].n) * 0xc2b2ae35u) >> 8;
        t = &nt[h & (NT_N - 1)];
        nst_get(&in);
        if (t->valid && t->epoch == epoch && t->kind == kind && t->key[0] == parts[0].addr && t->key[1] == parts[0].n && t->key[2] == parts[1].addr && t->key[3] == parts[1].n &&
            nst_eq(&t->in, &in) && !memcmp(t->row, vif.row, 16) && !memcmp(t->col, vif.col, 16) && (!gfx_sink_unpack_flg || vif.nu + t->n <= UD_MAX) && !nt_verify) {
            if (gfx_sink_unpack_flg)
                for (i = 0; i < t->n; i++)
                    nd_expand(&ud_list[vif.nu++], &t->d[i], t);
            nst_set(&t->out);
            gfx_native_cnt[3]++;
            goto code;
        }
    }
    {
        gu32 nu0 = vif.nu, cu0 = vif.c_unp, lost0 = vif.nu_lost, arena0 = ud_arena_n, b0 = vif.base, o0 = vif.ofst, i0 = vif.itops, t0 = vif.tops, d0 = vif.dbf, row0[4], col0[4];
        int flg0 = gfx_sink_unpack_flg != 0;
        memcpy(row0, vif.row, 16); memcpy(col0, vif.col, 16);
        for (i = 0; i < 2; i++) {
            px.cur = i;
            vif_run(parts[i].p, parts[i].n, 0);
        }
        if (t && flg0) {                                 /* remember it (or, in verify mode, compare it); a tick the sink does not draw makes no descriptors: nothing to remember, the entry stays */
            gu32 n = vif.nu - nu0, k;
            int ok = vif.state == 0 && n <= NT_MAXD && vif.nu >= nu0 && vif.c_unp - cu0 == n && vif.nu_lost == lost0 && ud_arena_n == arena0 && vif.base == b0 && vif.ofst == o0 &&
                     vif.itops == i0 && vif.tops == t0 && vif.dbf == d0 && !memcmp(row0, vif.row, 16) && !memcmp(col0, vif.col, 16);
            for (k = 0; ok && k < n; k++) {
                const GfxUnpack *u = &ud_list[nu0 + k];
                int in_a = u->data >= parts[0].p && u->data + u->nbytes <= parts[0].p + parts[0].n, in_b = u->data >= parts[1].p && u->data + u->nbytes <= parts[1].p + parts[1].n;
                ok = u->flg && (in_a || in_b) && u->addr - t0 < 0x10000u && u->num < 0x10000u && u->nsrc < 0x10000u && u->cl < 0x10000u && u->wl < 0x10000u &&
                     !memcmp(u->row, row0, 16) && !memcmp(u->col, col0, 16);
            }
            if (!ok) {
                t->valid = 0;
                gfx_native_cnt[7]++;
            } else {
                NSt out;
                int same = 0;
                nst_get(&out);
                if (nt_verify && t->valid && t->epoch == epoch && t->kind == kind && t->key[0] == parts[0].addr && t->key[1] == parts[0].n && t->key[2] == parts[1].addr && t->key[3] == parts[1].n &&
                    nst_eq(&t->in, &in) && !memcmp(t->row, row0, 16) && !memcmp(t->col, col0, 16) && t->n == n && nst_eq(&t->out, &out)) {
                    same = 1;
                    for (k = 0; same && k < n; k++) {               /* field by field (the padding of a descriptor is not defined); TOPS is the same now as when the list was parsed */
                        const GfxUnpack *u = &ud_list[nu0 + k];
                        const NDesc *d = &t->d[k];
                        same = u->data == d->data && u->nbytes == d->nbytes && u->addr == d->addr + t0 && u->vn == d->vn && u->vl == d->vl && u->usn == d->usn && u->masked == d->masked && u->flg == 1 &&
                               u->mode == d->mode && u->num == d->num && u->nsrc == d->nsrc && u->cl == d->cl && u->wl == d->wl && u->mask == d->mask && u->src == d->src;
                    }
                    gfx_native_cnt[same ? 3 : 5]++;     /* verified hit / stale */
                }
                if (!same) {
                    gu32 need = (n * (gu32)sizeof(NDesc) + 7u) & ~7u;
                    if (t->d && t->cap < need) t->d = 0;                       /* too small: a new piece of the arena (the old one is given back at the next epoch change) */
                    if (!t->d && need && nt_used + need <= nt_budget) { t->d = (NDesc *)(nt_arena + nt_used); t->cap = need; nt_used += need; if (nt_used > gfx_native_cnt[8]) gfx_native_cnt[8] = nt_used; }
                    if (need && !t->d) {
                        t->valid = 0;
                        gfx_native_cnt[7]++;
                    } else {
                        t->valid = 1; t->epoch = epoch; t->kind = kind; t->n = n; t->in = in; t->out = out;
                        memcpy(t->row, row0, 16); memcpy(t->col, col0, 16);
                        t->key[0] = parts[0].addr; t->key[1] = parts[0].n; t->key[2] = parts[1].addr; t->key[3] = parts[1].n;
                        for (k = 0; k < n; k++) {
                            const GfxUnpack *u = &ud_list[nu0 + k];
                            NDesc *d = &t->d[k];
                            d->data = u->data; d->nbytes = u->nbytes; d->src = u->src; d->mask = u->mask; d->addr = (gu16)(u->addr - t0); d->num = (gu16)u->num; d->nsrc = (gu16)u->nsrc; d->cl = (gu16)u->cl; d->wl = (gu16)u->wl;
                            d->vn = u->vn; d->vl = u->vl; d->usn = u->usn; d->masked = u->masked; d->mode = u->mode;
                        }
                        if (!(nt_verify && same)) gfx_native_cnt[4]++;
                        if (gfx_native_neg() == 2 && n && gfx_native_cnt[4] % 7 == 3) t->d[0].data += 4;
                    }
                }
            }
        }
    }
code:
    px.cur = 2;
    vif_run(parts[2].p, parts[2].n, 0);
    vif_detach();
    mp_rcur = 0;
    gfx_native_now = 0;
    GP_LEAVE(gv);
    px.n = 0; px.seg = 0;
    GP_LEAVE(go);
}


/* ------------------------------------------------------------ task 6.23: native batch records (native=2), render side
 * What the VIF parser and the VU1 HLE would have done with the header, material and batch packets the game did not build (docs/phase6/6.23-native-static-batches.md):
 *  N2_HDR / N2_MAT: the qwords go straight into the HLE's image of VU memory (GfxNativeOps), and the VIF state those packets leave behind (STCYCL 4,4) is set.
 *  N2_DRAW: identity -> handle -> the HLE draws from its cached conversion, no parser, no descriptors, no hash, no interpretation; the VIF state the packets would have left (STCYCL, the
 *  parity of the TOPS flips of the MSCAL / MSCNT codes) is applied from what the first parse of this identity left. A miss (first sight of the identity in this epoch, a stale handle, a VIF
 *  state other than the one the entry was made in) builds the packets the game would have built (mesh packet and vertex list read in place, or the vertex packet gathered from its pointer
 *  table), runs the old parser over them with the HLE armed, and remembers the handle. */
gu64 gfx_n2_cnt[24];   /* [0] hdr, [1] mat, [2] draw records, [3] hits, [4] misses (parsed), [5] stale handle, [6] VIF state differed, [7] record bytes seen by the render side, [8] verify: handle changed
                        * (stale identity), [9] verify: draws compared, [10] vif state not clean, [11] gather size mismatch */
typedef struct { gu32 key[5], epoch, valid, flips; NSt in, out; gu32 base, ofst, itops, rc; gu64 handle; } N2Ent;       /* rc: index + 1 of the (STROW, STCOL) pair in n2_rc */
static gu32 n2_rc[16][8], n2_nrc;
static gu32 n2_rc_find(int add)               /* index + 1 of the current STROW / STCOL pair among the (few) distinct ones, 0 = not there (and not added) */
{
    gu32 i;
    for (i = 0; i < n2_nrc; i++)
        if (!memcmp(n2_rc[i], vif.row, 16) && !memcmp(n2_rc[i] + 4, vif.col, 16)) return i + 1;
    if (!add || n2_nrc == 16) return 0;
    memcpy(n2_rc[n2_nrc], vif.row, 16); memcpy(n2_rc[n2_nrc] + 4, vif.col, 16);
    return ++n2_nrc;
}
#define N2_N 4096u               /* 2 ways: set = h & (N2_N / 2 - 1) */
static N2Ent *n2t;
static int n2_cfg = -1, n2_verify;
static gu8 *n2_mmir, *n2_mval;                                /* task 6.24 mirrors (nbatch=1): the game's material store as the render side holds it, and the qwords of the last header record */
static gu32 n2_hmir[46][4], n2_hvlo, n2_hvhi;
static gu8 n2_gbuf[(255u + 4u) * 16u] __attribute__((aligned(16)));          /* the vertex packet of one gathered batch (at most 255 qwords: the size is one byte of the vertex prim) */

static void n2_code(const gu32 *w, gu32 code[4])
{
    gu32 imm = N2D_IMM(w);
    if (N2D_EDGE(w)) { code[0] = 0x11000000u; code[1] = 0x14000000u | imm; code[2] = 0x11000000u; code[3] = 0x17000000u; }
    else      { code[0] = 0x14000000u | imm; code[1] = 0x17000000u; code[2] = 0x11000000u; code[3] = 0x17000000u; }
}

/* the vertex packet SetVUVNData builds: 2 qwords copied from the vertex prim (+16, +32), then the vertex and normal qword of every pointer pair of the table at word 12, then the program start qword */
gu32 gfx_n2_gather(const gu32 *w, gu8 *out)
{
    const gu32 *vp = (const gu32 *)GFX_ADDR(w[3]);
    gu32 i, vnum = N2D_VNUM(w), code[4];
    memcpy(out, (const gu8 *)vp + 16, 32);
    for (i = 0; i < vnum; i++) {
        memcpy(out + (2 + 2 * i) * 16, GFX_ADDR(vp[12 + 2 * i]), 16);
        memcpy(out + (3 + 2 * i) * 16, GFX_ADDR(vp[13 + 2 * i]), 16);
    }
    code[0] = 0x14000000u | N2D_IMM(w); code[1] = 0x17000000u; code[2] = 0x11000000u; code[3] = 0x17000000u;
    memcpy(out + (2 + 2 * vnum) * 16, code, 16);
    return (2 + 2 * vnum + 1) * 16;
}

/* the parts the old path would have sent for a draw record, in stream order. `code` and `gbuf` are the caller's storage (valid while the parts are used). Returns the part count. */
gu32 gfx_n2_parts(const gu32 *w, GfxPart out[3], gu32 code[4], gu8 *gbuf)
{
    GfxPart mesh, vn;
    mesh.p = GFX_ADDR(w[1]); mesh.n = N2D_MESHQ(w) * 16; mesh.addr = w[1]; mesh.tte = 0;
    if (N2D_FORM(w) == N2_F_SKIN) {                                           /* task 6.25: the vertex packet is in the skin arena (program start qword included); addr 0: not game memory, always copied if it has to travel */
        vn.p = GFX_ADDR(w[3]); vn.n = N2D_VNQ(w) * 16; vn.addr = 0; vn.tte = 0;
        out[0] = mesh; out[1] = vn;
        return 2;
    }
    if (N2D_FORM(w) == N2_F_GATHER) {
        gu32 nb = gfx_n2_gather(w, gbuf);
        if (nb != N2D_VNQ(w) * 16u)
            gfx_n2_cnt[11]++;
        vn.p = gbuf; vn.n = nb; vn.addr = w[3]; vn.tte = 0;                    /* addr: the identity of the data (the pointers it was gathered from), p: the copy */
        out[0] = mesh; out[1] = vn;
        return 2;
    }
    n2_code(w, code);
    vn.p = GFX_ADDR(w[3]); vn.n = N2D_VNQ(w) * 16; vn.addr = w[3]; vn.tte = 0;
    if (N2D_ORDER(w)) { out[0] = vn; out[1] = mesh; } else { out[0] = mesh; out[1] = vn; }
    out[2].p = (const gu8 *)code; out[2].n = 16; out[2].addr = (gu32)(uintptr_t)code; out[2].tte = 0;
    return 3;
}

static int n2_state_is(const N2Ent *t)
{
    NSt in;
    nst_get(&in);
    return vif.state == 0 && nst_eq(&t->in, &in) && t->rc == n2_rc_find(0) && t->base == vif.base && t->ofst == vif.ofst && t->itops == vif.itops;
}

/* run the old parser over the parts of a draw (no remembered descriptor lists: those are stage 1's) */
static void n2_parse(const GfxPart *parts, gu32 np)
{
    uint32_t go, gv;
    gu32 i;
    px.seg = parts; px.n = np; px.hint = 0; px.cur = 0;
    px_chk = 0;
    gfx_native_now = 2;
    if (mp_on) mp_rcur = 0x100u | (MPF_PRESET << 4) | MPK_MESHP;
    GP_ENTER(go, GP_REST);
    GP_ENTER(gv, GP_VIF);
    for (i = 0; i < np; i++) {
        px.cur = i;
        vif_run(parts[i].p, parts[i].n, 0);
    }
    vif_detach();
    mp_rcur = 0;
    gfx_native_now = 0;
    GP_LEAVE(gv);
    px.n = 0; px.seg = 0;
    GP_LEAVE(go);
}

/* ---- task 6.25 (native=3): skin records, render side. A record names the mesh packet (static data, in place) and the vertex packet in the skin arena (the game produced it once per generation). The descriptor list the
 * parser makes for such a pair is a function of the mesh packet's bytes and of the structure of the vertex packet (its header qwords, which come from the static vertex prim), not of the vertices, so it is
 * remembered per (mesh packet, vertex prim, sizes, epoch) like the stage-1 lists of 6.21, with the descriptors that point into the vertex packet kept as offsets. A record whose entry of this generation exists is
 * drawn at once (the mirror pass); else the descriptors are expanded over the arena and the HLE converts (one conversion per generation); the VIF parser runs over the mesh packet and the vertex packet only the
 * first time a key is seen in an epoch (or in verify mode, or when the VIF state differs), and over the 16 byte program start qword every time. */
gu64 gfx_n3_cnt[16];   /* [0] records, [1] hits (the entry of the generation drawn, nothing converted), [2] converted from the remembered descriptors (no parser over the data), [3] parsed (first sight of the key in an epoch,
                        * VIF state differed, not static, verify), [4] lists remembered, [5] lists refused (too long / arena full / not clean), [6] verify: lists compared with a fresh parse and different, [7] verify: lists compared,
                        * [8] VIF state differed, [9] not drawn (bookkeeping only), [10] peak bytes of descriptor lists */
typedef struct { NDesc d; gu32 voff; gu8 rel; } SkDesc;
typedef struct { gu32 key[4], epoch, valid, n, cap, base, ofst, itops, rc, flips; NSt in, out; gu32 row[4], col[4]; SkDesc *d; } SkTmpl;
#define SKT_N 512u                 /* 2 ways: set = h & (SKT_N / 2 - 1) */
#define SKT_MAXD 128u
static SkTmpl *skt;
static gu8 *skt_arena;
static gu32 skt_used, skt_budget = 96u * 1024u, skt_epoch;

void gfx_native2_prealloc(void)                              /* once, at start-up (the console's heap fragments): the identity table and the switch */
{
    const char *e;
    if (n2_cfg >= 0)
        return;
    e = getenv("ZERO_NATIVE_VERIFY");
    n2_cfg = 1;
    n2_verify = e && atoi(e);
    n2t = (N2Ent *)calloc(N2_N, sizeof *n2t);
    if (!n2t) plat_fatal("native=2: out of memory (identity table)");
    if ((e = getenv("ZERO_NATIVE")) && atoi(e) == 3) {           /* task 6.25: the remembered descriptor lists of the skin records */
        skt = (SkTmpl *)calloc(SKT_N, sizeof *skt); skt_arena = (gu8 *)malloc(skt_budget);
        if (!skt || !skt_arena) plat_fatal("native=3: out of memory (skin templates)");
    }
    if (port_n2_batch()) {                                      /* task 6.24: the mirrors of the material store (256 KiB + 16 KiB of valid flags, heap) */
        n2_mmir = (gu8 *)calloc(1, N2M_ARENA); n2_mval = (gu8 *)calloc(1, N2M_ARENA / 16);
        if (!n2_mmir || !n2_mval) plat_fatal("native=2: out of memory (material mirror)");
    }
}

static void n2_exec_one(const gu32 *w, int *kind);
static void n2_skin(const GfxNativeOps *ops, const gu32 *w, int *kind);
void gfxq_skin_check(const gu32 *w, int phase);          /* task 6.27 (gfx_rthread.inc): test knob ZERO_SKIN_SUM */
/* task 6.24: one record, clocked under mprof: wall time minus the time of the texture cache / VU1 HLE / backend categories that ran inside it, by kind (header, material, draw hit, draw miss ...) */
void gfx_native2_exec(const gu32 *w)
{
#ifdef PORT_RENDER_TIMING
    if (mp_on) {
        uint64_t t0 = plat_clock(), a0 = rt_acc[1] + rt_acc[2] + rt_acc[3], d, a;
        int kind = MPX_DMISS;
        n2_exec_one(w, &kind);
        d = plat_clock() - t0; a = rt_acc[1] + rt_acc[2] + rt_acc[3] - a0;
        mp_r[MPRV_RX_T + kind] += d > a ? d - a : 0; mp_r[MPRV_RX_N + kind]++; mp_r[MPRV_PAIR]++;
        return;
    }
#endif
    { int kind; n2_exec_one(w, &kind); }
}
/* task 6.24 mirrors (nbatch=1): the game's material store as the render side holds it (a full N2_MAT record carries its arena offset), and the qwords of the last header record */
static void n2_mirror_clear(void)
{
    if (n2_mval) memset(n2_mval, 0, N2M_ARENA / 16);
    n2_hvlo = n2_hvhi = 0;
}
/* a header record, plain or delta: the full qwords go to the HLE, the mirror takes the ones it carries (or all of a plain record) */
static void n2_header(const GfxNativeOps *ops, const gu32 *w)
{
    gu32 hb[4 + 4 * 46], q, *o = hb + 4;
    const gu32 *src = w + ((w[0] & N2_HDR_DELTA) ? 8 : 4);
    gu32 mlo = w[1], mhi = w[2], dlo = (w[0] & N2_HDR_DELTA) ? w[4] : mlo, dhi = (w[0] & N2_HDR_DELTA) ? w[5] : mhi;
    for (q = 0; q < 46; q++) {
        gu32 bit = q < 32 ? (mlo >> q) & 1u : (mhi >> (q - 32)) & 1u, car = q < 32 ? (dlo >> q) & 1u : (dhi >> (q - 32)) & 1u, val;
        if (!bit) continue;
        if (car) { memcpy(n2_hmir[q], src, 16); src += 4; if (q < 32) n2_hvlo |= 1u << q; else n2_hvhi |= 1u << (q - 32); }
        val = q < 32 ? (n2_hvlo >> q) & 1u : (n2_hvhi >> (q - 32)) & 1u;
        if (!val) { gfx_n2_cnt[19]++; memset(n2_hmir[q], 0, 16); }      /* a delta against a qword the render side never had: the game and the mirror disagree */
        memcpy(o, n2_hmir[q], 16); o += 4;
    }
    hb[0] = N2_HDR; hb[1] = mlo; hb[2] = mhi; hb[3] = w[3];
    if (w[0] & N2_HDR_DELTA) gfx_n2_cnt[21]++;
    ops->hdr(hb);
}
static void n2_exec_one(const gu32 *w, int *kind)
{
    const GfxNativeOps *ops = gfx_sink_native_ops();
    gu32 type = w[0] & 0xffu;
    NSt s;
    if (n2_cfg < 0)
        gfx_native2_prealloc();
    if (!ops)
        plat_fatal("native=2 needs the render sink (ZERO_SINKS=render)");
    if (vif.state != 0)
        gfx_n2_cnt[10]++;
    if (type == N2_HDR || type == N2_MAT || type == N2_MATREF) {
        if (type == N2_HDR) {
            gfx_n2_cnt[0]++;
            *kind = MPX_HDR;
            if (n2_mval) n2_header(ops, w); else ops->hdr(w);
        } else if (type == N2_MAT) {
            gfx_n2_cnt[1]++;
            *kind = MPX_MAT;
            if (n2_mmir) {
                gu32 nb = N2_REC_BYTES(w);
                if (w[2] + nb <= N2M_ARENA) { memcpy(n2_mmir + w[2], w, nb); n2_mval[w[2] >> 4] = 1; }
            }
            ops->mat(w);
        } else {
            gfx_n2_cnt[1]++; gfx_n2_cnt[20]++;
            *kind = MPX_REF;
            if (n2_mval && w[1] + w[2] <= N2M_ARENA && n2_mval[w[1] >> 4])
                ops->mat((const gu32 *)(n2_mmir + w[1]));
            else {
                gfx_n2_cnt[18]++;                           /* a reference to a material the mirror does not hold: the game and the mirror disagree (the draw that follows is wrong) */
                return;
            }
        }
        nst_get(&s); s.cl = 4; s.wl = 4; nst_set(&s);
        return;
    }
    if (N2D_FORM(w) == N2_F_SKIN) {
        n2_skin(ops, w, kind);
        return;
    }
    {
        gu32 np, code[4], h, tag = 0;
        GfxPart parts[3];
        N2Ent *t = 0;
        gu32 epoch = N2D_EPOCH(w);
        gfx_n2_cnt[2]++;
        *kind = epoch && (gfx_sink_want & GFX_WANT_UNPACK) ? MPX_DMISS : MPX_DOTHER;
        h = (w[1] * 0x9e3779b1u ^ w[3] * 0x85ebca6bu ^ (w[2] + w[4] * 977u) * 0xc2b2ae35u ^ w[0] * 0x27d4eb2fu) >> 7;
        if (epoch && (gfx_sink_want & GFX_WANT_UNPACK)) {
            N2Ent *set = &n2t[(h & (N2_N / 2 - 1)) * 2], *hit = 0;
            gu32 wi;
            for (wi = 0; wi < 2; wi++) {
                N2Ent *c = &set[wi];
                if (c->valid && c->key[0] == w[0] && c->key[1] == w[1] && c->key[2] == w[2] && c->key[3] == w[3] && c->key[4] == w[4]) { hit = c; break; }
            }
            t = hit ? hit : (set[0].valid && (!set[1].valid || (h & 0x8000u)) ? &set[1] : &set[0]);       /* the entry, or the way to replace: the free one, else alternately */
            if (hit && t->epoch == epoch && !n2_verify) {
                if (gfx_native_neg() == 2) { static gu32 nh; if (++nh % 13 == 0) return; }       /* negative test: a draw is lost */
                if (!n2_state_is(t)) {
                    gfx_n2_cnt[6]++;
                } else if (ops->draw(t->handle, N2D_NCODES(w))) {
                    nst_set(&t->out);
                    vif.dbf ^= t->flips; vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
                    gfx_n2_cnt[3]++;
                    *kind = MPX_DHIT;
                    return;
                } else
                    gfx_n2_cnt[5]++;
            }
        }
        (void)tag;
        if (t) {                                                  /* why it is a miss (counters 12..14) */
            if (!t->valid) gfx_n2_cnt[12]++;
            else if (t->key[0] != w[0] || t->key[1] != w[1] || t->key[2] != w[2] || t->key[3] != w[3] || t->key[4] != w[4]) gfx_n2_cnt[13]++;
            else if (t->epoch != epoch) gfx_n2_cnt[14]++;
        } else
            gfx_n2_cnt[15]++;
        {   /* miss: the old way */
            gu64 hnd;
            gu32 b0 = vif.base, o0 = vif.ofst, i0 = vif.itops, d0 = vif.dbf, rc0 = n2_rc_find(1), m0 = (gu32)gfx_cnt.vif_mscals;
            NSt in;
            int clean;
            nst_get(&in);
            np = gfx_n2_parts(w, parts, code, n2_gbuf);
            gfx_n2_cnt[4]++;
            ops->arm();
            n2_parse(parts, np);
            hnd = ops->last();
            clean = vif.state == 0 && vif.base == b0 && vif.ofst == o0 && vif.itops == i0 && rc0 && rc0 == n2_rc_find(0) &&
                    (((vif.dbf ^ d0) & 1u) == (((gu32)gfx_cnt.vif_mscals - m0) & 1u));
            if (n2_verify && t && t->valid && t->epoch == epoch && t->key[0] == w[0] && t->key[1] == w[1] && t->key[2] == w[2] && t->key[3] == w[3] && t->key[4] == w[4]) {
                if (!hnd) gfx_n2_cnt[16]++;                             /* the HLE treats the batch as volatile (6.10 tracker) or the tick is not drawn: no handle to compare */
                else { gfx_n2_cnt[9]++; if (hnd != t->handle) gfx_n2_cnt[ops->valid(t->handle) ? 8 : 17]++; }       /* the old entry is still alive but the packets now convert to another one: the identity is stale; if the old one is gone (evicted) the handle only has to be made again */
            }
            if (t && hnd && clean) {
                t->valid = 1; t->epoch = epoch; t->key[0] = w[0]; t->key[1] = w[1]; t->key[2] = w[2]; t->key[3] = w[3]; t->key[4] = w[4];
                t->in = in; nst_get(&t->out); t->base = b0; t->ofst = o0; t->itops = i0; t->rc = rc0;
                t->flips = (vif.dbf ^ d0) & 1u; t->handle = hnd;
            } else if (t && gfx_sink_unpack_flg)                   /* a drawn tick whose parse gave no handle (volatile batch, state not clean): forget the identity; in a tick that is not drawn nothing can be learnt, nothing is forgotten */
                t->valid = 0;
        }
    }
}


/* ------------------------------------------------------------ task 6.25: skin records */
static void sk_expand(GfxUnpack *u, const SkDesc *k, const SkTmpl *t, const gu8 *vbase)
{
    const NDesc *d = &k->d;
    u->data = k->rel ? vbase + k->voff : d->data; u->nbytes = d->nbytes; u->addr = d->addr + vif.tops; u->vn = d->vn; u->vl = d->vl; u->usn = d->usn; u->masked = d->masked; u->flg = 1; u->mode = d->mode; u->num = d->num;
    u->nsrc = d->nsrc; u->cl = d->cl; u->wl = d->wl; u->mask = d->mask; memcpy(u->row, t->row, 16); memcpy(u->col, t->col, 16); u->src = k->rel ? 0 : d->src;
}
static void n2_skin_run(const GfxNativeOps *ops, const gu32 *w, int *kind);
static void n2_skin(const GfxNativeOps *ops, const gu32 *w, int *kind)       /* task 6.27: the checksum test knob brackets the record (no-op without ZERO_SKIN_SUM) */
{
    gfxq_skin_check(w, 0);
    n2_skin_run(ops, w, kind);
    gfxq_skin_check(w, 1);
}
static void n2_skin_run(const GfxNativeOps *ops, const gu32 *w, int *kind)
{
    gu32 epoch = N2D_EPOCH(w), gen = N2S_GEN(w), vnb = N2D_VNQ(w) * 16u, code[4], h, i, k;
    gu64 key = (gu64)gen << 32 | w[1];
    const gu8 *vn = (const gu8 *)(uintptr_t)w[3];
    GfxPart parts[3];
    SkTmpl *t = 0;
    NSt in;
    uint32_t go, gv;
    gfx_n3_cnt[0]++; gfx_n2_cnt[2]++;
    *kind = MPX_SMISS;
    if (mp_on) mp_rcur = 0x100u | ((w[0] >> 24) & 1u ? 0x80u : 0u) | (((w[0] >> 25) & 1u ? MPF_STATIC : MPF_SKIN) << 4) | MPK_VERT;      /* bit 24 of the record: made inside the mirror pass, bit 25: a morph mesh (statistics only) */
    if (!skt) plat_fatal("native=3: skin tables not allocated");
    n2_code(w, code);
    parts[0].p = GFX_ADDR(w[1]); parts[0].n = N2D_MESHQ(w) * 16u; parts[0].addr = w[1]; parts[0].tte = 0;
    parts[1].p = vn; parts[1].n = vnb - 16u; parts[1].addr = N2S_VID(w); parts[1].tte = 0;                 /* the vertex packet without its program start qword; addr: identity of the structure (the vertex prim) */
    parts[2].p = (const gu8 *)code; parts[2].n = 16; parts[2].addr = (gu32)(uintptr_t)code; parts[2].tte = 0;
    if (epoch && epoch != skt_epoch) {                                      /* a writer drained since the lists were made: they are all dead, give their memory back */
        for (i = 0; i < SKT_N; i++) { skt[i].valid = 0; skt[i].n = 0; skt[i].cap = 0; skt[i].d = 0; }
        skt_used = 0; skt_epoch = epoch;
    }
    nst_get(&in);
    if (epoch && (gfx_sink_want & GFX_WANT_UNPACK)) {
        SkTmpl *set;
        h = (w[1] * 0x9e3779b1u ^ N2S_VID(w) * 0x85ebca6bu ^ (w[2] + w[4] * 977u) * 0xc2b2ae35u) >> 8;
        set = &skt[(h & (SKT_N / 2 - 1)) * 2];
        for (i = 0; i < 2; i++)
            if (set[i].valid && set[i].key[0] == w[1] && set[i].key[1] == w[2] && set[i].key[2] == N2S_VID(w) && set[i].key[3] == w[4]) { t = &set[i]; break; }
        if (!t)
            t = set[0].valid && (!set[1].valid || (h & 0x8000u)) ? &set[1] : &set[0];                   /* the way to replace: the free one, else alternately */
    }
    if (t && !n2_verify && vif.state == 0 && t->valid && t->epoch == epoch && t->key[0] == w[1] && t->key[1] == w[2] && t->key[2] == N2S_VID(w) && t->key[3] == w[4] &&
        nst_eq(&t->in, &in) && t->rc == n2_rc_find(0) && t->base == vif.base && t->ofst == vif.ofst && t->itops == vif.itops) {
        if (ops->skin_draw(key, gen, N2D_NCODES(w))) {                      /* the entry of this generation is there (the mirror pass): nothing to convert, nothing to parse */
            nst_set(&t->out);
            vif.dbf ^= t->flips; vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
            gfx_n3_cnt[1]++;
            *kind = MPX_SHIT;
            if (mp_on) mp_rcur = 0;
            return;
        }
        if (!gfx_sink_unpack_flg || vif.nu + t->n <= UD_MAX) {              /* convert from the remembered descriptors: the parser sees only the 16 byte program start qword */
            *kind = MPX_SCONV;
            if (gfx_sink_unpack_flg)
                for (k = 0; k < t->n; k++)
                    sk_expand(&ud_list[vif.nu++], &t->d[k], t, vn);
            nst_set(&t->out);
            px.seg = parts; px.n = 3; px.hint = 0; px.cur = 2; px_chk = 0;
            GP_ENTER(go, GP_REST);
            GP_ENTER(gv, GP_VIF);
            ops->skin_arm(key, gen, 1 | (int)(((w[0] >> 25) & 1u) << 4));
            vif_run(parts[2].p, parts[2].n, 0);
            vif_detach();
            ops->skin_arm(0, 0, 0);
            GP_LEAVE(gv);
            px.n = 0; px.seg = 0;
            GP_LEAVE(go);
            gfx_n3_cnt[gfx_sink_unpack_flg ? 2 : 9]++;
            if (mp_on) mp_rcur = 0;
            return;
        }
    }
    if (t && t->valid && t->epoch == epoch && t->key[0] == w[1] && t->key[2] == N2S_VID(w) && !(t->in.cl == in.cl && t->in.wl == in.wl && t->in.mode == in.mode && t->in.mask == in.mask && t->base == vif.base))
        gfx_n3_cnt[8]++;                                                    /* a remembered list whose VIF state is not the current one */
    {   /* the parser runs over the mesh packet and the vertex packet; the descriptors it makes are remembered */
        gu32 nu0 = vif.nu, cu0 = vif.c_unp, lost0 = vif.nu_lost, arena0 = ud_arena_n, b0 = vif.base, o0 = vif.ofst, i0 = vif.itops, t0 = vif.tops, d0 = vif.dbf, row0[4], col0[4], rc0 = n2_rc_find(1), m0;
        int flg0 = gfx_sink_unpack_flg != 0;
        memcpy(row0, vif.row, 16); memcpy(col0, vif.col, 16);
        px.seg = parts; px.n = 3; px.hint = 0; px.cur = 0; px_chk = 0;
        gfx_native_now = 2;
        GP_ENTER(go, GP_REST);
        GP_ENTER(gv, GP_VIF);
        for (i = 0; i < 2; i++) {
            px.cur = i;
            vif_run(parts[i].p, parts[i].n, 0);
        }
        if (t && flg0 && epoch) {
            gu32 n = vif.nu - nu0, kk;
            int ok = vif.state == 0 && n <= SKT_MAXD && vif.nu >= nu0 && vif.c_unp - cu0 == n && vif.nu_lost == lost0 && ud_arena_n == arena0 && vif.base == b0 && vif.ofst == o0 &&
                     vif.itops == i0 && vif.tops == t0 && vif.dbf == d0 && !memcmp(row0, vif.row, 16) && !memcmp(col0, vif.col, 16) && rc0;
            for (kk = 0; ok && kk < n; kk++) {
                const GfxUnpack *u = &ud_list[nu0 + kk];
                int in_a = u->data >= parts[0].p && u->data + u->nbytes <= parts[0].p + parts[0].n, in_b = u->data >= parts[1].p && u->data + u->nbytes <= parts[1].p + parts[1].n;
                ok = u->flg && (in_a || in_b) && u->addr - t0 < 0x10000u && u->num < 0x10000u && u->nsrc < 0x10000u && u->cl < 0x10000u && u->wl < 0x10000u &&
                     !memcmp(u->row, row0, 16) && !memcmp(u->col, col0, 16);
            }
            if (!ok) {
                t->valid = 0;
                gfx_n3_cnt[5]++;
            } else {
                int same = 0;
                NSt out;
                nst_get(&out);
                if (n2_verify && t->valid && t->epoch == epoch && t->key[0] == w[1] && t->key[1] == w[2] && t->key[2] == N2S_VID(w) && t->key[3] == w[4] && t->n == n && nst_eq(&t->in, &in) && nst_eq(&t->out, &out) &&
                    !memcmp(t->row, row0, 16) && !memcmp(t->col, col0, 16)) {
                    same = 1;
                    for (kk = 0; same && kk < n; kk++) {                    /* field by field, with the vertex packet's pointers as offsets */
                        const GfxUnpack *u = &ud_list[nu0 + kk];
                        const SkDesc *sd = &t->d[kk];
                        const NDesc *d = &sd->d;
                        int rel = u->data >= parts[1].p && u->data + u->nbytes <= parts[1].p + parts[1].n;
                        same = (rel ? sd->rel && sd->voff == (gu32)(u->data - parts[1].p) : !sd->rel && d->data == u->data && d->src == u->src) && u->nbytes == d->nbytes && u->addr == d->addr + t0 && u->vn == d->vn &&
                               u->vl == d->vl && u->usn == d->usn && u->masked == d->masked && u->mode == d->mode && u->num == d->num && u->nsrc == d->nsrc && u->cl == d->cl && u->wl == d->wl && u->mask == d->mask;
                    }
                    gfx_n3_cnt[7]++; gfx_n3_cnt[6] += !same;
                }
                if (!same) {
                    gu32 need = (n * (gu32)sizeof(SkDesc) + 7u) & ~7u;
                    if (t->d && t->cap < need) t->d = 0;
                    if (!t->d && need && skt_used + need <= skt_budget) { t->d = (SkDesc *)(skt_arena + skt_used); t->cap = need; skt_used += need; if (skt_used > gfx_n3_cnt[10]) gfx_n3_cnt[10] = skt_used; }
                    if (need && !t->d) {
                        t->valid = 0;
                        gfx_n3_cnt[5]++;
                    } else {
                        t->valid = 1; t->epoch = epoch; t->n = n; t->in = in; t->out = out;
                        memcpy(t->row, row0, 16); memcpy(t->col, col0, 16);
                        t->key[0] = w[1]; t->key[1] = w[2]; t->key[2] = N2S_VID(w); t->key[3] = w[4];
                        t->base = b0; t->ofst = o0; t->itops = i0; t->rc = rc0;
                        for (kk = 0; kk < n; kk++) {
                            const GfxUnpack *u = &ud_list[nu0 + kk];
                            SkDesc *sd = &t->d[kk];
                            NDesc *d = &sd->d;
                            sd->rel = u->data >= parts[1].p && u->data + u->nbytes <= parts[1].p + parts[1].n;
                            sd->voff = sd->rel ? (gu32)(u->data - parts[1].p) : 0;
                            d->data = sd->rel ? 0 : u->data; d->nbytes = u->nbytes; d->src = u->src; d->mask = u->mask; d->addr = (gu16)(u->addr - t0); d->num = (gu16)u->num; d->nsrc = (gu16)u->nsrc; d->cl = (gu16)u->cl; d->wl = (gu16)u->wl;
                            d->vn = u->vn; d->vl = u->vl; d->usn = u->usn; d->masked = u->masked; d->mode = u->mode;
                        }
                        gfx_n3_cnt[4]++;
                    }
                }
            }
        }
        m0 = (gu32)gfx_cnt.vif_mscals;
        px.cur = 2;
        ops->skin_arm(key, gen, (n2_verify ? 2 : 1) | (int)(((w[0] >> 25) & 1u) << 4));
        vif_run(parts[2].p, parts[2].n, 0);
        vif_detach();
        ops->skin_arm(0, 0, 0);
        gfx_native_now = 0;
        GP_LEAVE(gv);
        px.n = 0; px.seg = 0;
        GP_LEAVE(go);
        gfx_n3_cnt[3]++;
        if (t && flg0 && epoch && t->valid && t->key[0] == w[1] && t->key[2] == N2S_VID(w))             /* the flips of the program start codes, for the draws that skip them */
            t->flips = (vif.dbf ^ d0) & 1u;
        (void)m0;
        if (mp_on) mp_rcur = 0;
    }
}

/* ------------------------------------------------------------ lazy hardware side effects */
/* the render side of a reset: parser state, sinks (backend), GS model (task 6.5: runs on the render thread in thread mode) */
void gfx_stream_reset_render(const char *sink_list)
{
    memset(&gs, 0, sizeof gs);
    n2_mirror_clear();                                           /* task 6.24 */
    memset(&vif, 0, sizeof vif);
    memset(&gif_p2, 0, sizeof gif_p2);
    memset(&gif_p3, 0, sizeof gif_p3);
    if (sink_list)
        gfx_sink_select_exec(sink_list);
    else
        gfx_sink_init();
    gsmem_reset();
    { gu32 i; for (i = 0; i < 16; i++) __atomic_store_n(&gs_wr_pages[i], 0, __ATOMIC_RELAXED); }
}

void gfx_stream_reset(void)
{
    memset(hw_io, 0, sizeof hw_io);
    memset(hw_gs, 0, sizeof hw_gs);
    csr_finish_pend = 0;
    *(gu64 *)&hw_gs[0x1000] = 0x55ull << 16;            /* CSR: GS ID/revision field (bits 16..23) */
    *(gu64 *)&hw_gs[0x1010] = 0xff00;                   /* IMR: everything masked */
    gfxq_reset();
    inited = 1;
}

void gfx_hw_poll(void)
{
    static int busy;
    gu32 ch;

    if (!inited)
        gfx_stream_reset();
    if (busy)
        return;
    busy = 1;
    for (ch = 0; ch < 10; ch++)
        if (R32(ch_base[ch])[0] & 0x100)
            gfx_dma_start(ch);       /* direct CHCR.STR kick through the register macros */
    busy = 0;
}

/* Himuro include/typedefs.h EE_HWREG(): every game access to a hardware register macro evaluates this
 * once, so it doubles as the point where a pending CHCR.STR write is acted upon. */
void *port_hw_reg(unsigned addr)
{
    gfx_hw_poll();
    return gfx_hw_ptr(addr);
}

#include "gfx_rthread.inc"
