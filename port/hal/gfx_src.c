/* Task 6.65: cost attribution by source (see gfx_src.h). Diagnostic, compiled only with -DPORT_GFX_DIAG, active only with ZERO_SRC=<prefix>. */
#ifdef PORT_GFX_DIAG
#define _GNU_SOURCE
#ifdef __arm__          /* task 6.67: no backtrace() in newlib; the ARM exception unwinder of libgcc (needs -funwind-tables, the diagnostic 3DS build sets it) */
#include <unwind.h>
#else
#include <execinfo.h>
#endif
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gfx_src.h"
#include "gfx_internal.h"
#include "gt_prof.h"
#include "../render/render.h"
#include "../render/vu1hle.h"
#include "platform.h"

int gfx_src_on;
unsigned gfx_src_cur;
uint64_t gfx_src_x[4];
const RenderStats *render_stats(void) __attribute__((weak));
const TexStats *texcache_stats(void) __attribute__((weak));
const Vu1Stats *vu1hle_stats(void) __attribute__((weak));

#define NID 512
#define NFR 8
enum { K_NONE, K_CTX, K_BT, K_NAMED };
typedef struct { unsigned kind, ctx, mirror; uintptr_t fr[NFR]; char name[40]; uint64_t n; } Sig;
static Sig sig[NID];
static unsigned nsig = 1, sigtab[2048];
static uintptr_t img_bias;   /* 0: absolute addresses; the map file names the address of gfx_src_init, nm gives the offset */
static FILE *fr_, *fg_;
static unsigned win_from, win_to = 0xffffffffu;
static unsigned sp_pend_tick, sp_pend_drawn, sp_pend;
static void sp_src_change(void);
void gfx_src_prof_calibrate(void);
static unsigned ctx_now, mirror_now;
#ifdef __arm__
struct bt_ctx { void **b; int n, max, skip; };
static _Unwind_Reason_Code bt_cb(struct _Unwind_Context *c, void *a)
{
    struct bt_ctx *x = (struct bt_ctx *)a;
    if (x->skip > 0) { x->skip--; return _URC_NO_REASON; }
    if (x->n >= x->max) return _URC_END_OF_STACK;
    x->b[x->n++] = (void *)(_Unwind_GetIP(c) & ~1u);
    return _URC_NO_REASON;
}
static __attribute__((noinline)) int src_backtrace(void **b, int max)   /* like backtrace(): b[0] = a return address inside the caller of this function */
{
    struct bt_ctx x; x.b = b; x.n = 0; x.max = max; x.skip = 1;
    _Unwind_Backtrace(bt_cb, &x);
    return x.n;
}
#define backtrace(b, n) src_backtrace((b), (n))
#endif


static unsigned intern(const Sig *k)
{
    uint64_t h = 1469598103934665603ull;
    unsigned i, j;
    const unsigned char *b = (const unsigned char *)k;
    for (i = 0; i < offsetof(Sig, name); i++) h = (h ^ b[i]) * 1099511628211ull;
    for (i = 0; i < sizeof k->name && k->name[i]; i++) h = (h ^ (unsigned char)k->name[i]) * 1099511628211ull;
    for (j = (unsigned)(h >> 20) & 2047;; j = (j + 1) & 2047) {
        unsigned id = sigtab[j];
        if (!id) {
            if (nsig >= NID - 1) { sig[NID - 1].n++; return NID - 1; }
            id = nsig++; sig[id] = *k; sigtab[j] = id; sig[id].n = 1; return id;
        }
        if (!memcmp(&sig[id], k, offsetof(Sig, name)) && !strncmp(sig[id].name, k->name, sizeof k->name)) { sig[id].n++; return id; }
    }
}

/* ------------------------------------------------------------ game thread: paint log */
typedef struct { unsigned gran, ord, id; } Paint;
static Paint *pl, *ps; static unsigned pln, psn, plcap, pl_mark, pseq;
static void paint(unsigned addr, unsigned id)
{
    if (pln == plcap) {
        plcap = plcap ? plcap * 2 : 1u << 16;
        pl = (Paint *)realloc(pl, plcap * sizeof *pl); ps = (Paint *)realloc(ps, plcap * sizeof *ps);
        if (!pl || !ps) abort();
    }
    pl[pln].gran = addr >> 4; pl[pln].ord = pseq++; pl[pln].id = id; pln++;
}
static int pcmp(const void *a, const void *b)
{
    const Paint *x = (const Paint *)a, *y = (const Paint *)b;
    return x->gran != y->gran ? (x->gran < y->gran ? -1 : 1) : (x->ord < y->ord ? -1 : x->ord > y->ord);
}
unsigned gfx_src_lookup(unsigned tadr)
{
    unsigned g = tadr >> 4, lo = 0, hi;
    if (!gfx_src_on) return 0;
    if (psn != pln) { memcpy(ps, pl, pln * sizeof *ps); qsort(ps, pln, sizeof *ps, pcmp); psn = pln; }
    hi = psn;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (ps[m].gran <= g) lo = m + 1; else hi = m; }
    if (!lo || g - ps[lo - 1].gran > 0x4000u) return 0;
    return ps[lo - 1].id;
}

static unsigned ctx_id(void)
{
    Sig k; memset(&k, 0, sizeof k);
    k.kind = K_CTX; k.ctx = ctx_now; k.mirror = mirror_now > 0;
    return intern(&k);
}
unsigned gfx_src_enter(unsigned gt)
{
    unsigned prev = ctx_now | (mirror_now << 8);
    if (!gfx_src_on) return 0;
    ctx_now = gt;
    if (gt == GT_MIRROR) mirror_now++;
    return prev;
}
void gfx_src_leave(unsigned prev)
{
    if (!gfx_src_on) return;
    ctx_now = prev & 0xffu; mirror_now = prev >> 8;
}
void gfx_src_paint_ctx(const void *tag)
{
    static unsigned cache_key = ~0u, cache_id;
    unsigned key = ctx_now | (mirror_now > 0) << 8;
    if (!gfx_src_on) return;
    if (ctx_now == GT_CODE) {                              /* chain tags made outside every draw wrapper: the call stack tells what they are (kind K_BT, ctx CODE) */
        void *bt[NFR + 2]; Sig k; int n, i;
        memset(&k, 0, sizeof k); k.kind = K_BT; k.ctx = ctx_now; k.mirror = mirror_now > 0;
        n = backtrace(bt, NFR + 2);
        for (i = 2; i < n && i - 2 < NFR; i++) k.fr[i - 2] = (uintptr_t)bt[i] - img_bias;
        paint((unsigned)(uintptr_t)tag, intern(&k));
        return;
    }
    if (key != cache_key) { cache_key = key; cache_id = ctx_id(); }
    else sig[cache_id].n++;
    paint((unsigned)(uintptr_t)tag, cache_id);
}
void gfx_src_paint_bt(const void *pkt)
{
    void *bt[NFR + 2];
    Sig k; int n, i;
    if (!gfx_src_on) return;
    memset(&k, 0, sizeof k);
    k.kind = K_BT; k.ctx = ctx_now; k.mirror = mirror_now > 0;
    n = backtrace(bt, NFR + 2);
    for (i = 2; i < n && i - 2 < NFR; i++) k.fr[i - 2] = (uintptr_t)bt[i] - img_bias;
    paint((unsigned)(uintptr_t)pkt, intern(&k));
}
void gfx_src_paint_named(const void *p, unsigned bytes, const char *name)
{
    Sig k; unsigned id, a, e;
    if (!gfx_src_on) return;
    memset(&k, 0, sizeof k);
    k.kind = K_NAMED; strncpy(k.name, name, sizeof k.name - 1);
    id = intern(&k);
    for (a = (unsigned)(uintptr_t)p, e = a + bytes; a < e; a += 16) paint(a, id);
}

/* ------------------------------------------------------------ game thread: hand-off accumulators */
typedef struct { uint64_t tags, wbytes, parts, copied, inplace; } GAcc;
static GAcc gacc[NID];
void gfx_src_walk(unsigned id, unsigned bytes) { if (!gfx_src_on) return; gacc[id].tags++; gacc[id].wbytes += bytes; }
void gfx_src_ho(unsigned id, unsigned copied, unsigned inplace, unsigned parts) { if (!gfx_src_on) return; id &= 0x1ff; gacc[id].copied += copied; gacc[id].inplace += inplace; gacc[id].parts += parts; }
void gfx_src_game_tick(unsigned tick)
{
    unsigned i;
    if (!gfx_src_on) return;
    if (fg_ && tick >= win_from && tick <= win_to)
        for (i = 0; i < NID; i++)
            if (gacc[i].tags || gacc[i].parts || gacc[i].copied || gacc[i].inplace)
                fprintf(fg_, "%u %u %llu %llu %llu %llu %llu\n", tick, i, (unsigned long long)gacc[i].tags, (unsigned long long)gacc[i].wbytes, (unsigned long long)gacc[i].parts,
                        (unsigned long long)gacc[i].copied, (unsigned long long)gacc[i].inplace);
    memset(gacc, 0, sizeof gacc);
    /* the chain of the packets built before this marker is walked after it (vfunc comes before DrawAll2DMes_P2 / FlushModel in the main loop): keep the paints of the last two intervals */
    if (pl_mark) { memmove(pl, pl + pl_mark, (pln - pl_mark) * sizeof *pl); pln -= pl_mark; }
    pl_mark = pln; psn = 0;
}

/* ------------------------------------------------------------ render thread: differences of the counters per source */
enum { M_GIFTAG, M_GIFREG, M_VERT, M_UPN, M_UPB, M_UPW, M_UPC, M_CPN, M_CPPX, M_PARTB, M_IMGQW, M_MSCAL, M_V1VERT, M_V1TRI, M_V1DRAW, M_DRAW, M_TRI, M_PRIM, M_TCLOOK, M_TCCONV, M_TCPX, M_TCHASH, M_NS, M_N };
static uint64_t acc[NID][M_N], last[M_N];
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void snap(uint64_t *o)
{
    const RenderStats *rs = render_stats ? render_stats() : 0;
    const TexStats *ts = texcache_stats ? texcache_stats() : 0;
    const Vu1Stats *vs = vu1hle_stats ? vu1hle_stats() : 0;
    unsigned i;
    o[M_GIFTAG] = gfx_cnt.gif_tags; o[M_GIFREG] = gfx_cnt.gif_regs; o[M_VERT] = gfx_cnt.s_vertex; o[M_UPN] = gfx_cnt.up_n; o[M_UPB] = gfx_cnt.up_bytes; o[M_UPW] = gfx_cnt.up_write_bytes;
    o[M_UPC] = gfx_cnt.up_sample_bytes + gfx_cnt.up_full_cmp_bytes; o[M_CPN] = gfx_src_x[0]; o[M_CPPX] = gfx_src_x[1]; o[M_PARTB] = gfx_src_x[2]; o[M_IMGQW] = gfx_cnt.gif_img_qw;
    o[M_MSCAL] = gfx_cnt.s_mscal;
    o[M_V1VERT] = vs ? vs->verts : 0; o[M_V1TRI] = vs ? vs->tris : 0; o[M_V1DRAW] = vs ? vs->draws : 0;
    o[M_DRAW] = rs ? rs->draws : 0; o[M_TRI] = rs ? rs->tris : 0; o[M_PRIM] = rs ? rs->prims : 0;
    o[M_TCLOOK] = ts ? ts->lookups : 0; o[M_TCCONV] = ts ? ts->converts : 0; o[M_TCPX] = ts ? ts->convert_pixels : 0; o[M_TCHASH] = gfx_cnt.tex_hash_bytes;
    o[M_NS] = now_ns();
    (void)i;
}
static void book(void)
{
    uint64_t n[M_N]; unsigned i;
    snap(n);
    for (i = 0; i < M_N; i++) { acc[gfx_src_cur][i] += n[i] - last[i]; last[i] = n[i]; }
}
void gfx_src_set(unsigned id)
{
    if (!gfx_src_on || id == gfx_src_cur) return;
    if (fr_) book();
    if (sp_act) sp_src_change();
    gfx_src_cur = id;
}
unsigned gfx_src_swap(unsigned id)
{
    unsigned o = gfx_src_cur;
    gfx_src_set(id);
    return o;
}
void gfx_src_tick_end(unsigned tick, int drawn)
{
    unsigned i, m;
    if (!gfx_src_on) return;
    gfx_src_set(0);
    sp_pend_tick = tick; sp_pend_drawn = drawn; sp_pend = 1;
    if (!fr_) return;
    book();
    if (fr_ && tick >= win_from && tick <= win_to)
        for (i = 0; i < NID; i++) {
            int nz = 0;
            for (m = 0; m < M_N; m++) if (acc[i][m]) { nz = 1; break; }
            if (!nz) continue;
            fprintf(fr_, "%u %d %u", tick, drawn, i);
            for (m = 0; m < M_N; m++) fprintf(fr_, " %llu", (unsigned long long)acc[i][m]);
            fputc('\n', fr_);
        }
    memset(acc, 0, sizeof acc);
}

static void report(void)
{
    char path[512]; FILE *f; unsigned i, k;
    const char *p = getenv("ZERO_SRC");
    if (!p || !*p) return;
    if (fr_) fclose(fr_);
    if (fg_) fclose(fg_);
    snprintf(path, sizeof path, "%s.map", p);
    f = fopen(path, "w");
    if (!f) return;
    for (i = 1; i < nsig; i++) {
        fprintf(f, "%u %u %u %u %llu %s", i, sig[i].kind, sig[i].ctx, sig[i].mirror, (unsigned long long)sig[i].n, sig[i].kind == K_CTX ? gt_name((int)sig[i].ctx) : sig[i].name[0] ? sig[i].name : "-");
        for (k = 0; k < NFR && sig[i].fr[k]; k++) fprintf(f, " %llx", (unsigned long long)sig[i].fr[k]);
        fputc('\n', f);
    }
    fprintf(f, "# init %llx\n", (unsigned long long)(uintptr_t)&gfx_src_init);
    fprintf(f, "# overflow %llu\n", (unsigned long long)sig[NID - 1].n);
    fclose(f);
}

static void gfx_src_ctor(void) __attribute__((constructor));
static void gfx_src_ctor(void) { gfx_src_init(); }
void gfx_src_init(void)
{
    static int done;
    const char *p = getenv("ZERO_SRC"), *e;
    char path[512];
    if (done) return;
    done = 1;
    gfx_src_prof_start();
    if (!p || !*p) return;
    gfx_src_on = 1;
    if ((e = getenv("ZERO_SRC_FROM"))) win_from = (unsigned)atoi(e);
    if ((e = getenv("ZERO_SRC_TO"))) win_to = (unsigned)atoi(e);
    snprintf(path, sizeof path, "%s.r", p); fr_ = fopen(path, "w");
    snprintf(path, sizeof path, "%s.g", p); fg_ = fopen(path, "w");
    atexit(report);
}

/* ------------------------------------------------------------ task 6.67: render thread clock by source and region */
uint64_t plat_clock(void);
uint64_t plat_clock_hz(void);
int sp_on, sp_act;
#define SP_MAX 15
static unsigned sp_stk[SP_MAX + 1], sp_depth, sp_win, sp_next = 1, sp_wfrom, sp_wto = 0xffffffffu;
static uint64_t sp_last, sp_lwr, sp_lcmp;
static uint64_t sp_rd_src, sp_rd_sub, sp_rd_misc, sp_pig, sp_under, sp_over, sp_recs;
static double sp_cal_read_ns, sp_cal_pair_ns;
static uint64_t cur_t[NID][SPR_N], cur_wr[NID], cur_cmp[NID];
static uint64_t tot_t[2][NID][SPR_N], tot_wr[2][NID], tot_cmp[2][NID];
static uint64_t sp_nt[2], sp_exec[2];
static unsigned sp_touched[NID], sp_ntouched; static unsigned char sp_tflag[NID];
static const char *const sp_rname[SPR_N] = { "vif", "gif", "vert", "trx", "feed", "uapp", "usnk", "cmp", "wr", "copy", "texl", "texc", "vu1", "bat", "b2d", "bk", "bkf", "walk", "snk", "tick", "oth" };

static int sp_in_window(unsigned t) { return t >= sp_wfrom && t <= sp_wto; }
static inline void sp_credit(uint64_t n)
{
    unsigned id = gfx_src_cur & (NID - 1);
    if (!sp_tflag[id]) { sp_tflag[id] = 1; sp_touched[sp_ntouched++] = id; }
    cur_t[id][sp_stk[sp_depth > SP_MAX ? SP_MAX : sp_depth]] += n - sp_last;
    sp_last = n;
}
static inline void sp_bytes(void)
{
    unsigned id = gfx_src_cur & (NID - 1);
    uint64_t w = gfx_cnt.up_write_bytes, c = gfx_cnt.up_sample_bytes + gfx_cnt.up_full_cmp_bytes;
    cur_wr[id] += w - sp_lwr; cur_cmp[id] += c - sp_lcmp; sp_lwr = w; sp_lcmp = c;
}
void sp_push(uint64_t n, unsigned r)
{
    if (!n) { n = plat_clock(); sp_rd_sub++; } else sp_pig++;
    sp_credit(n);
    sp_depth++;
    if (sp_depth <= SP_MAX) sp_stk[sp_depth] = r; else sp_over++;
}
void sp_pop(uint64_t n)
{
    if (!n) { n = plat_clock(); sp_rd_sub++; }
    sp_credit(n);
    if (sp_depth) sp_depth--; else sp_under++;
}
void sp_retag(unsigned r) { if (sp_depth && sp_depth <= SP_MAX) sp_stk[sp_depth] = r; }
static void sp_src_change(void)
{
    sp_rd_src++;
    sp_credit(plat_clock());
    sp_bytes();
}
static void sp_open(void)
{
    sp_act = 1; sp_depth = 0; sp_stk[0] = SPR_OTH;
    sp_last = plat_clock(); sp_rd_misc++;
    sp_lwr = gfx_cnt.up_write_bytes; sp_lcmp = gfx_cnt.up_sample_bytes + gfx_cnt.up_full_cmp_bytes;
}
static int sp_cal_done;
void gfx_src_prof_rec(int begin)
{
    if (begin) { if (sp_win) { if (!sp_cal_done) { sp_cal_done = 1; gfx_src_prof_calibrate(); } sp_open(); sp_recs++; } }
    else if (sp_act) { sp_rd_misc++; sp_credit(plat_clock()); sp_bytes(); sp_act = 0; }
}
void gfx_src_prof_tick(unsigned exec_us)
{
    unsigned i, r, k;
    if (!sp_pend) return;
    sp_pend = 0;
    if (sp_act) {
        sp_rd_misc++; sp_credit(plat_clock()); sp_bytes();
        k = sp_pend_drawn ? 1u : 0u;
        for (i = 0; i < sp_ntouched; i++) {
            unsigned id = sp_touched[i];
            for (r = 0; r < SPR_N; r++) { tot_t[k][id][r] += cur_t[id][r]; cur_t[id][r] = 0; }
            tot_wr[k][id] += cur_wr[id]; tot_cmp[k][id] += cur_cmp[id]; cur_wr[id] = cur_cmp[id] = 0; sp_tflag[id] = 0;
        }
        sp_ntouched = 0; sp_nt[k]++; sp_exec[k] += exec_us;
    }
    sp_next = sp_pend_tick + 1; sp_win = sp_in_window(sp_next);
    if (sp_win) { if (!sp_act) sp_open(); } else sp_act = 0;
}
void gfx_src_prof_calibrate(void)
{
    uint64_t a, b, hz = plat_clock_hz();
    volatile uint64_t sink = 0;
    int i, n = 20000;
    unsigned sd = sp_depth; uint64_t sl = sp_last;
    if (!sp_on || !hz) return;
    a = plat_clock();
    for (i = 0; i < n; i++) sink += plat_clock();
    b = plat_clock();
    sp_cal_read_ns = (double)(b - a) * 1e9 / (double)hz / n;
    sp_depth = 0; sp_stk[0] = SPR_OTH;                                 /* push / pop of the bookkeeping itself, with a clock value in hand (no read), into a source slot that is cleared afterwards */
    { unsigned sv = gfx_src_cur; uint64_t pg = sp_pig; gfx_src_cur = NID - 1;
      a = plat_clock();
      for (i = 0; i < n; i++) { sp_push(1, SPR_VU); sp_pop(1); }
      b = plat_clock();
      sp_cal_pair_ns = (double)(b - a) * 1e9 / (double)hz / n - 0.0;
      memset(cur_t[NID - 1], 0, sizeof cur_t[NID - 1]); sp_tflag[NID - 1] = 0; sp_ntouched = 0; sp_pig = pg; gfx_src_cur = sv; }
    sp_depth = sd; sp_last = sl;
    (void)sink;
}
void gfx_src_prof_start(void)
{
    const char *e = getenv("ZERO_SRCPROF");
    if (sp_on || !e || !atoi(e)) return;
    e = getenv("ZERO_MPROF");
    if (e && atoi(e)) { fprintf(stderr, "srcprof: ignored, mprof must be 0 (the source id travels in the field the mprof kind byte uses)\n"); return; }
    sp_on = gfx_src_on = 1;
#ifdef PORT_RENDER_TIMING
    gp_en = 1;                                  /* the 3DS platform sets it for every gfx=render run; the host build only on request */
#endif
    if ((e = getenv("ZERO_SRCPROF_FROM"))) sp_wfrom = (unsigned)atoi(e);
    if ((e = getenv("ZERO_SRCPROF_TO"))) sp_wto = (unsigned)atoi(e);
    sp_win = sp_in_window(sp_next);
#ifndef __arm__
    atexit(gfx_src_prof_report);
#endif
}

static double sp_ms(uint64_t t, uint64_t nt) { return nt ? (double)t * 1000.0 / (double)plat_clock_hz() / (double)nt : 0.0; }
void gfx_src_prof_report(void)
{
    static int done;
    unsigned k, i, r, j, nrow, rows[24];
    unsigned char want[NID], mapw[NID];
    if (!sp_on || done) return;
    done = 1;
    memset(mapw, 0, sizeof mapw);
    plat_log("SRCPROF begin: window ticks %u-%u, %llu dropped and %llu drawn ticks measured (%llu records opened); times are ms per tick of that kind, regions are exclusive\n", sp_wfrom, sp_wto,
             (unsigned long long)sp_nt[0], (unsigned long long)sp_nt[1], (unsigned long long)sp_recs);
    plat_log("SRCPROF clock: one clock read %.3f us (%d reads in a loop on the render thread's core); a push + pop pair of the bookkeeping without a read %.3f us\n", sp_cal_read_ns / 1000.0, 20000, sp_cal_pair_ns / 1000.0);
    { uint64_t nt = sp_nt[0] + sp_nt[1]; double d = nt ? 1.0 / (double)nt : 0.0;
      plat_log("SRCPROF reads added per tick (both kinds): at a source change %.1f, at the 2 x SP_V hooks %.1f, record and tick edges %.1f, total %.1f = %.3f ms at the calibrated cost; bookkeeping calls on the clock reads of the existing gp_/rt_ hooks (no extra read) %.1f, of all pairs %.1f = %.3f ms\n",
               (double)sp_rd_src * d, (double)sp_rd_sub * d, (double)sp_rd_misc * d, (double)(sp_rd_src + sp_rd_sub + sp_rd_misc) * d, (double)(sp_rd_src + sp_rd_sub + sp_rd_misc) * d * sp_cal_read_ns / 1e6,
               (double)sp_pig * d, (double)(sp_pig + sp_rd_sub) * d / 2.0, (double)(sp_pig + sp_rd_sub) * d * sp_cal_pair_ns / 2.0 / 1e6);
      plat_log("SRCPROF stack: %llu pops without a push, %llu pushes deeper than %d\n", (unsigned long long)sp_under, (unsigned long long)sp_over, SP_MAX); }
    for (k = 0; k < 2; k++) {
        uint64_t T[NID], sumr[SPR_N], sumall = 0, nt = sp_nt[k];
        double exec;
        memset(sumr, 0, sizeof sumr);
        for (i = 0; i < NID; i++) { T[i] = 0; for (r = 0; r < SPR_N; r++) { T[i] += tot_t[k][i][r]; sumr[r] += tot_t[k][i][r]; } sumall += T[i]; }
        nrow = 0; memset(want, 0, sizeof want);
        for (j = 0; j < 20; j++) {                                  /* the 20 largest sources */
            unsigned best = 0; uint64_t bv = 0;
            for (i = 0; i < NID; i++) if (!want[i] && T[i] > bv) { bv = T[i]; best = i; }
            if (!bv) break;
            want[best] = mapw[best] = 1; rows[nrow++] = best;
        }
        plat_log("SRCPROF %s ticks (%llu ticks): ms per tick\n", k ? "DRAWN" : "DROPPED", (unsigned long long)nt);
        { char h[400]; int o = snprintf(h, sizeof h, "SRCPROF cols %s: id total", k ? "drawn" : "dropped");
          for (r = 0; r < SPR_N; r++) o += snprintf(h + o, sizeof h - (unsigned)o, " %s", sp_rname[r]);
          snprintf(h + o, sizeof h - (unsigned)o, " wrKB cmpKB label\n"); plat_log("%s", h); }
        for (j = 0; j <= nrow; j++) {
            char line[512]; int o; uint64_t rt[SPR_N], tt = 0, wr, cm; const char *lab; char lb[24];
            if (j < nrow) { i = rows[j]; for (r = 0; r < SPR_N; r++) rt[r] = tot_t[k][i][r]; wr = tot_wr[k][i]; cm = tot_cmp[k][i];
                lab = i == 0 ? "none" : sig[i].kind == K_CTX ? gt_name((int)sig[i].ctx) : sig[i].kind == K_NAMED ? sig[i].name : "bt"; snprintf(lb, sizeof lb, "%.20s", lab); }
            else { for (r = 0; r < SPR_N; r++) rt[r] = 0; wr = cm = 0;
                for (i = 0; i < NID; i++) if (!want[i]) { for (r = 0; r < SPR_N; r++) rt[r] += tot_t[k][i][r]; wr += tot_wr[k][i]; cm += tot_cmp[k][i]; }
                snprintf(lb, sizeof lb, "all others"); i = 999; }
            for (r = 0; r < SPR_N; r++) tt += rt[r];
            o = snprintf(line, sizeof line, "SRCPROF row %s %3u %7.3f", k ? "drawn" : "dropped", i, sp_ms(tt, nt));
            for (r = 0; r < SPR_N; r++) o += snprintf(line + o, sizeof line - (unsigned)o, " %6.3f", sp_ms(rt[r], nt));
            snprintf(line + o, sizeof line - (unsigned)o, " %7.1f %7.1f %s\n", nt ? (double)wr / 1024.0 / (double)nt : 0.0, nt ? (double)cm / 1024.0 / (double)nt : 0.0, lb);
            plat_log("%s", line);
        }
        { char line[512]; int o; uint64_t wr = 0, cm = 0;
          for (i = 0; i < NID; i++) { wr += tot_wr[k][i]; cm += tot_cmp[k][i]; }
          o = snprintf(line, sizeof line, "SRCPROF row %s sum %7.3f", k ? "drawn" : "dropped", sp_ms(sumall, nt));
          for (r = 0; r < SPR_N; r++) o += snprintf(line + o, sizeof line - (unsigned)o, " %6.3f", sp_ms(sumr[r], nt));
          snprintf(line + o, sizeof line - (unsigned)o, " %7.1f %7.1f total\n", nt ? (double)wr / 1024.0 / (double)nt : 0.0, nt ? (double)cm / 1024.0 / (double)nt : 0.0); plat_log("%s", line); }
        exec = nt ? (double)sp_exec[k] / (double)nt / 1000.0 : 0.0;
        plat_log("SRCPROF check %s: sources sum %.3f ms, existing exec clock (rt_exec) %.3f ms, remainder %.3f ms (%.2f %% of exec); clock-read cost inside the sum: about %.3f ms\n", k ? "drawn" : "dropped",
                 sp_ms(sumall, nt), exec, exec - sp_ms(sumall, nt), exec > 0 ? (exec - sp_ms(sumall, nt)) * 100.0 / exec : 0.0,
                 nt ? (double)(sp_rd_src + sp_rd_sub + sp_rd_misc) / (double)(sp_nt[0] + sp_nt[1]) * sp_cal_read_ns / 1e6 : 0.0);
    }
    plat_log("SRCPROF map-init %llx\n", (unsigned long long)(uintptr_t)&gfx_src_init);
    for (i = 1; i < NID; i++) if (mapw[i] && i < nsig) {                    /* the id of every listed source (both tables), as in the ZERO_SRC .map file */
        char line[400]; int o = snprintf(line, sizeof line, "SRCPROF map %u %u %u %u %llu %s", i, sig[i].kind, sig[i].ctx, sig[i].mirror, (unsigned long long)sig[i].n,
                                         sig[i].kind == K_CTX ? gt_name((int)sig[i].ctx) : sig[i].name[0] ? sig[i].name : "-");
        for (k = 0; k < NFR && sig[i].fr[k]; k++) o += snprintf(line + o, sizeof line - (unsigned)o, " %llx", (unsigned long long)sig[i].fr[k]);
        plat_log("%s\n", line);
    }
    plat_log("SRCPROF end\n");
}
#endif
