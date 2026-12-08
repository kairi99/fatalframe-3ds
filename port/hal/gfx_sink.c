/* Graphics sink registry and dispatch (task 2.2), and the trace writer as the first sink.
 * Interface: gfx_sink.h. The trace sink only forwards to gfx_trace.c, so the trace bytes, the per-tick hashes and
 * the lazy trace opening are exactly those of task 1.4b. Cost with only the trace sink registered: one indirect
 * call per event instead of a direct one; the decoded-event paths (reg/vertex/image/mscal) are not entered. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_src.h"
#include "gfx_internal.h"
#include "gfx_sink.h"
#include "hal.h"

uint32_t gfx_sink_want;
uint32_t gfx_sink_unpack_flg = 1;
uint32_t gfx_sink_vertex_idle;   /* task 6.53 (vtxskip): see gfx_sink.h */
uint32_t gfx_sink_gifskip;       /* task 6.62 (gifskip): see gfx_sink.h */
uint32_t gfx_rb_nodata;
extern uint64_t hal_prof_gfx_us;            /* gfx_stream.c: wall time inside gfx_dma_start (parse + sink callbacks) */
static uint64_t tick_us, nticks, prof_last;
static FILE *prof_log;
static int prof_log_init;            /* wall time of the tick (vsync) callbacks of all sinks: frame flush + present */

static void prof_print(void)
{
    plat_log("gfx-prof: ticks=%u dma+parse+sinks %.1f us/tick, vsync callbacks %.1f us/tick\n", (unsigned)nticks,
             nticks ? (double)hal_prof_gfx_us / (double)nticks : 0.0, nticks ? (double)tick_us / (double)nticks : 0.0);
}

static int cnt_on;
static void cnt_print(uint32_t tick)      /* ZERO_GFX_CNT=1 (task 6.3): work counters at ticks 1300 and 9999 (in-game window), one name=value per line */
{
    const GfxCnt *c = &gfx_cnt;
#define P(n) fprintf(stderr, "gfxcnt %u %s %llu\n", (unsigned)tick, #n, (unsigned long long)c->n)
    P(dma_calls); P(dma_tags); P(dma_segs); P(dma_bytes); P(flat_bytes); P(flat_realloc_bytes); P(trace_bytes);
    P(vif_codes); P(vif_unpacks); P(vif_mscals); P(vif_direct_bytes);
    P(gif_tags); P(gif_qw_regs); P(gif_regs); P(gif_img_qw);
    P(up_n); P(up_bytes); P(up_copy_bytes); P(up_malloc_bytes); P(up_sample_bytes); P(up_full_cmp_bytes); P(up_write_bytes);
    P(s_dma); P(s_xfer); P(s_event); P(s_reg); P(s_vertex); P(s_image); P(s_mscal); P(s_unpack); P(s_mpg); P(s_tick); P(s_gspriv);
    P(tex_hash_bytes); P(tex_read_px);
#undef P
}

/* ------------------------------------------------------------ trace sink */
static void t_tick(void *u, uint32_t tick, uint32_t field) { (void)u; gfx_trace_tick(tick, field); }
static void t_dma(void *u, uint32_t ch, uint32_t mode, uint32_t flags, uint32_t nseg, const uint32_t *seg,
                  const uint8_t *data, uint32_t n) { (void)u; gfx_trace_dma(ch, mode, flags, nseg, seg, data, n); }
static void t_gspriv(void *u, uint32_t addr, uint64_t v) { (void)u; gfx_trace_gspriv(addr, v); }
static void t_xfer(void *u, const GfxXfer *x) { (void)u; gfx_trace_xfer(x->kind, x->flags, x->f, x->nbytes, x->dir, x->hash); }
static void t_event(void *u, uint32_t c, uint32_t a, uint32_t b, uint32_t cc, uint32_t d) { (void)u; gfx_trace_event(c, a, b, cc, d); }

static const GfxSink trace_sink = { "trace", 0, 0, t_tick, t_dma, t_gspriv, t_xfer, t_event, 0, 0, 0, 0, 0 };

static const GfxSink *sinks[GFX_SINK_MAX] = { &trace_sink };
static int nsinks = 1;
static int inited;

static void recompute(void)
{
    int i;
    gfx_sink_want = 0;
    for (i = 0; i < nsinks; i++)
        gfx_sink_want |= sinks[i]->want;
}

int gfx_sink_add(const GfxSink *s)
{
    int i;
    for (i = 0; i < nsinks; i++)
        if (sinks[i] == s)
            return 0;
    if (nsinks == GFX_SINK_MAX)
        return -1;
    sinks[nsinks++] = s;
    recompute();
    return 0;
}

int gfx_sink_vertex_only(const GfxSink *s)
{
    int i, in = 0;
    for (i = 0; i < nsinks; i++) {
        if (sinks[i] == s) in = 1;
        else if (sinks[i]->want & GFX_WANT_VERTEX) return 0;
    }
    return in;
}

int gfx_sink_remove(const GfxSink *s)
{
    int i;
    if (s == &trace_sink)
        return -1;
    for (i = 1; i < nsinks; i++)
        if (sinks[i] == s) {
            memmove(&sinks[i], &sinks[i + 1], (size_t)(nsinks - i - 1) * sizeof sinks[0]);
            nsinks--;
            recompute();
            return 0;
        }
    return -1;
}

const GfxSink *render_sink(void) __attribute__((weak));

int gfxq_defer_select(const char *list) __attribute__((weak));

int hal_gfx_render_selected;                          /* read by devskip.c (task 6.7): the game must know, on its own thread, that the render sink is the consumer */
int gfx_sink_select(const char *list)
{
    if (list && strstr(list, "render"))
        hal_gfx_render_selected = 1;
    if (gfxq_defer_select && gfxq_defer_select(list))     /* task 6.5: thread mode, the render thread selects (the backend lives there) */
        return 0;
    return gfx_sink_select_exec(list);
}

int gfx_sink_select_exec(const char *list)
{
    char buf[64], *p, *save = 0;
    int rc = 0;

    inited = 1;
    nsinks = 1;                       /* trace stays */
    if (!list)
        list = "";
    strncpy(buf, list, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = strtok_r(buf, ",", &save); p; p = strtok_r(0, ",", &save)) {
        if (!strcmp(p, "trace"))
            continue;
        if (!strcmp(p, "render") && render_sink) {
            if (gfx_sink_add(render_sink()))
                rc = -1;
        } else {
            plat_log("gfx: unknown or unavailable sink '%s' ignored", p);
            rc = -1;
        }
    }
    recompute();
    return rc;
}

void gfx_sink_init(void)
{
    if (inited)
        return;
    inited = 1;
    gfx_sink_select_exec(getenv("ZERO_SINKS"));
    cnt_on = getenv("ZERO_GFX_CNT") != 0;
    if (getenv("ZERO_GFX_PROF"))                  /* measurement aid (task 2.2): per-tick cost of the graphics HAL side, printed at exit */
        atexit(prof_print);
}

/* ------------------------------------------------------------ dispatch */
void gfx_sink_tick(gu32 tick, gu32 field)
{
    int i;
    uint64_t t0 = plat_time_us();
    uint32_t go;
    GP_ENTER(go, GP_TICK);
    if (!inited) gfx_sink_init();
    gfx_cnt.s_tick++;
    if (gfx_rec.tick)
        gfx_rec.tick(tick, field);
    if (cnt_on && (tick == 1300 || tick == 9999))
        cnt_print(tick);
#ifdef PORT_GFX_DIAG
    gfx_src_set(0);                                   /* task 6.65: what the tick end itself does belongs to no source */
#endif
    gsmem_tick(tick);                                 /* task 2.3: rotating verification of one skipped upload, optional log */
    { extern int render_tick_drawn_t(uint32_t, uint32_t) __attribute__((weak));       /* task 6.56 */
      static FILE *tc; static int tc_init, last_drawn = 1; static GfxCnt l;
      int drawn = render_tick_drawn_t ? render_tick_drawn_t(tick, field) : 1;
      if (!tc_init) { const char *e = getenv("ZERO_TICKCNT"); tc_init = 1; if (e && *e) tc = fopen(e, "w"); }     /* ZERO_TICKCNT=<file>: per tick of the interval that ends here: drawn, dma tags, segments, bytes, gif tags, register writes, vertices, uploads, upload bytes, bytes written, sample / full compared, copies, images */
      if (tc) { fprintf(tc, "%u %d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", (unsigned)tick, last_drawn, (unsigned long long)(gfx_cnt.dma_tags - l.dma_tags), (unsigned long long)(gfx_cnt.dma_segs - l.dma_segs),
                (unsigned long long)(gfx_cnt.dma_bytes - l.dma_bytes), (unsigned long long)(gfx_cnt.gif_tags - l.gif_tags), (unsigned long long)(gfx_cnt.gif_regs - l.gif_regs), (unsigned long long)(gfx_cnt.s_vertex - l.s_vertex),
                (unsigned long long)(gfx_cnt.up_n - l.up_n), (unsigned long long)(gfx_cnt.up_bytes - l.up_bytes), (unsigned long long)(gfx_cnt.up_write_bytes - l.up_write_bytes),
                (unsigned long long)(gfx_cnt.up_sample_bytes - l.up_sample_bytes + gfx_cnt.up_full_cmp_bytes - l.up_full_cmp_bytes), (unsigned long long)(gfx_cnt.s_xfer - l.s_xfer), (unsigned long long)(gfx_cnt.s_image - l.s_image)); l = gfx_cnt; }
#ifdef PORT_GFX_DIAG
      gfx_src_tick_end((unsigned)tick, last_drawn);
#endif
      last_drawn = drawn;
      { extern void gfx_hostat_init(void); extern void gfx_hostat_tick(int, unsigned); static int hi; if (!hi) { hi = 1; gfx_hostat_init(); } gfx_hostat_tick(drawn, (unsigned)tick); }
      gsmem_set_phase(tick, drawn); }
    if (!prof_log_init) {                             /* ZERO_GFX_PROF_LOG=<file>: "tick microseconds" spent in gfx_dma_start (parse + sinks) during the tick that ends here */
        const char *e = getenv("ZERO_GFX_PROF_LOG");
        prof_log_init = 1;
        if (e && *e)
            prof_log = fopen(e, "w");
    }
    if (prof_log && gfxq_mode != 1) {
        fprintf(prof_log, "%u %llu\n", (unsigned)tick, (unsigned long long)(hal_prof_gfx_us - prof_last));
        prof_last = hal_prof_gfx_us;
    }
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->tick)
            sinks[i]->tick(sinks[i]->user, tick, field);
    GP_LEAVE(go);
    tick_us += plat_time_us() - t0;
    nticks++;
}

void gfx_sink_dma(gu32 ch, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const gu8 *data, gu32 nbytes)
{
    int i;
    if (!inited) gfx_sink_init();
    gfx_cnt.s_dma++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->dma)
            sinks[i]->dma(sinks[i]->user, ch, mode, flags, nseg, seg, data, nbytes);
}

/* The transfer as parts in EE memory. The trace sink (always sinks[0]) folds them in place, and not at all while no trace is open; a sink with a dma()
 * callback of its own (none in the product, tests have some) gets one flat copy, made here at most once per call. */
int gfx_sink_dma_any(void)
{
    int i;
    if (!inited) gfx_sink_init();
    for (i = 0; i < nsinks; i++)
        if (sinks[i] == &trace_sink ? gfx_trace_on() : sinks[i]->dma != 0) return 1;
    return 0;
}
void gfx_sink_dma_parts(gu32 ch, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const GfxPart *parts, gu32 nparts, gu32 nbytes)
{
    static gu8 *flat;
    static gu32 flat_cap;
    gu32 i, k, n, have_flat = 0;

    if (!inited) gfx_sink_init();
    gfx_cnt.s_dma++;
    for (i = 0; i < (gu32)nsinks; i++) {
        uint32_t go;
        if (sinks[i] == &trace_sink) {
            GP_ENTER(go, GP_TRACE);
            gfx_trace_dma_parts(ch, mode, flags, nseg, seg, parts, nparts, nbytes);
            GP_LEAVE(go);
            continue;
        }
        if (!sinks[i]->dma)
            continue;
        if (!have_flat) {
            if (nbytes > flat_cap) {
                flat_cap = nbytes;
                flat = (gu8 *)realloc(flat, flat_cap);
                if (!flat)
                    plat_fatal("gfx: out of memory flattening a DMA transfer for a sink");
            }
            for (k = 0, n = 0; k < nparts; k++) {
                memcpy(flat + n, parts[k].p, parts[k].n);
                n += parts[k].n;
            }
            gfx_cnt.flat_bytes += n;
            have_flat = 1;
        }
        GP_ENTER(go, GP_SINK);
        sinks[i]->dma(sinks[i]->user, ch, mode, flags, nseg, seg, flat, nbytes);
        GP_LEAVE(go);
    }
}

void gfx_sink_gspriv(gu32 addr, gu64 value)
{
    int i;
    if (!inited) gfx_sink_init();
    gfx_cnt.s_gspriv++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->gspriv)
            sinks[i]->gspriv(sinks[i]->user, addr, value);
}

void gfx_sink_xfer(gu32 kind, gu32 flags, const gu32 *f, gu32 nbytes, gu32 dir, gu64 hash)
{
    GfxXfer x;
    int i;
    uint32_t go;
    if (!inited) gfx_sink_init();
    x.kind = kind; x.flags = flags; memcpy(x.f, f, sizeof x.f); x.nbytes = nbytes; x.dir = dir; x.hash = hash; x.src_addr = 0; x.pad = 0;
    gfx_cnt.s_xfer++;
    GP_ENTER(go, GP_SINK);
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->xfer)
            sinks[i]->xfer(sinks[i]->user, &x);
    GP_LEAVE(go);
}

void gfx_sink_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d)
{
    int i;
    if (!inited) gfx_sink_init();
    gfx_cnt.s_event++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->event)
            sinks[i]->event(sinks[i]->user, code, a, b, c, d);
}

void gfx_sink_reg(gu32 reg, gu64 data)
{
    int i;
    gfx_cnt.s_reg++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->reg)
            sinks[i]->reg(sinks[i]->user, reg, data);
}

void gfx_sink_vertex(const GfxVertex *v)
{
    int i;
    gfx_cnt.s_vertex++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->vertex)
            sinks[i]->vertex(sinks[i]->user, v);
}

int gfx_sink_image(const GfxXfer *x, const gu8 *data, gu32 n)
{
    int i, skip = 0;
    uint32_t go;
    gfx_cnt.s_image++;
    GP_ENTER(go, GP_SINK);
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->image)
            skip |= sinks[i]->image(sinks[i]->user, x, data, n);
    GP_LEAVE(go);
    return skip;
}

int gfx_sink_readback(const GfxXfer *x, gu8 *dst, gu32 n)
{
    int i;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->readback && sinks[i]->readback(sinks[i]->user, x, dst, n))
            return 1;
    return 0;
}

void gfx_sink_mscal(const GfxMscal *m)
{
    int i;
    gfx_cnt.s_mscal++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->mscal)
            sinks[i]->mscal(sinks[i]->user, m);
}

const GfxNativeOps *gfx_sink_native_ops(void)
{
    int i;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->native)
            return sinks[i]->native;
    return 0;
}

void gfx_sink_unpack(const GfxUnpack *u)
{
    int i;
    gfx_cnt.s_unpack++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->unpack)
            sinks[i]->unpack(sinks[i]->user, u);
}

void gfx_sink_mpg(gu32 addr, gu32 ninstr)
{
    int i;
    gfx_cnt.s_mpg++;
    for (i = 0; i < nsinks; i++)
        if (sinks[i]->mpg)
            sinks[i]->mpg(sinks[i]->user, addr, ninstr);
}
