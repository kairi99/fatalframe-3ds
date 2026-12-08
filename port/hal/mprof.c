/* Task 6.22: model-path profile, see mprof.h. Accumulation per tick range and tick parity (odd tick number = drawn build), report, csv. */
#include "mprof.h"
#include "gfx_internal.h"                /* task 6.23: gfx_cnt, gfx_n2_cnt for the native=2 lines */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* task 6.51: the profile tables (1.9 MiB) must not come from the malloc heap on the 3DS: the heap is within about 1 MiB of its end during the ghost fight, and the tables made
 * the 504 KB reference copies of upload skipping fail from tick ~3650 (mprof=1 changed what the render thread skips). The linear heap has 10 MiB free there. */
#ifdef __3DS__
void *linearAlloc(size_t);
#endif
static void *mp_table(size_t n)
{
#ifdef __3DS__
    void *p = linearAlloc(n);
    if (p) { memset(p, 0, n); return p; }
#endif
    return calloc(n, 1);
}

uint64_t mp_v[MPV_NV];
uint64_t mp_r[MPRV_NV];

#ifdef PORT_RENDER_TIMING
extern uint64_t rt_acc[8];
#endif
uint64_t plat_clock_hz(void);

#define NR 9                                        /* the five ranges of 6.18, the in-game window (5), and (task 6.53) the three windows of ghost6k: idle, fight, dying (6..8) */
#define NRIG 5                                      /* index of the in-game window; every other index has a tick range in g_rg */
static const uint32_t g_rg[NR][2] = { { 1300, 2400 }, { 2500, 3000 }, { 3700, 4400 }, { 4500, 5100 }, { 5200, 6000 }, { 0, 0 }, { 6654, 7189 }, { 7190, 8067 }, { 8068, 8473 } };
#define HEAVY 3                                     /* the heavy room (4500-5100) gets the full report */
#define HEAVY2 7                                    /* so does the ghost fight (task 6.53) */
#define IN_WIN(r, t) ((r) == NRIG ? (t) >= g_from : (t) >= g_rg[r][0] && (t) <= g_rg[r][1])
typedef struct { uint64_t v[MPV_NV]; uint32_t n; } GAcc;
typedef struct { uint64_t v[MPRV_NV]; uint32_t n; } RAcc;
static GAcc (*g_ga)[2];                             /* [NR][2]: parity of the tick number (0 even, 1 odd) */
static RAcc (*g_ra)[2];                             /* [NR][2]: 0 dropped, 1 drawn */
static uint64_t g_last[MPV_NV], g_rlast[MPRV_NV];
static uint32_t g_from, g_nt;
static uint64_t g_hz;
static double g_pair_tk, g_read_tk, g_snap_tk, g_snap_n;
double mp_cal_tk[3];
static int g_cal_done;

/* ---- per-tick table of selected columns (10 us units / raw counts, saturating) ---- */
#define GC_SUB MPS_N
#define GC_CNT MPC_N
#define GC_WB MPK_N
#define GC_HC MPK_N
#define GC_Q MPQ_NPAR                               /* task 6.26: the five parents of the rest sub-regions (own part + sub-regions), last columns; the sub-regions are in the report only (heap) */
#define GCOLS (GC_SUB + GC_CNT + GC_WB + GC_HC + GC_Q)
#define RCOLS (MPR_FAM * 3 + MP_NBK)
static uint16_t *g_tab, *g_rtab;
static uint32_t g_rnt;

/* ---- tag kind side array ---- */
static unsigned g_tbase[2], g_tn;
static uint16_t *g_tk[2];
void mp_tag_register(unsigned buf, unsigned base, unsigned ntags)
{
    if (!mp_on || buf > 1) return;
    if (!g_tk[buf] || ntags > g_tn) {
        free(g_tk[buf]);
        g_tk[buf] = (uint16_t *)calloc(ntags + 4, sizeof(uint16_t));
        if (!g_tk[buf]) { g_tbase[buf] = 0; return; }
    }
    g_tn = ntags; g_tbase[buf] = base;
}
void mp_tag_note(unsigned buf, unsigned idx, unsigned tb)
{
    if (buf < 2 && g_tk[buf] && idx < g_tn) g_tk[buf][idx] = (uint16_t)tb;
}
unsigned mp_tag_lookup(unsigned tadr)
{
    unsigned b;
    for (b = 0; b < 2; b++)
        if (g_tk[b] && g_tbase[b] && tadr >= g_tbase[b] && tadr < g_tbase[b] + g_tn * 16u)
            return g_tk[b][(tadr - g_tbase[b]) >> 4];
    return 0;
}

static const char *const g_sname[MPS_N] = {
#define X(id, s, k, t) #id,
    MP_SUB_LIST(X)
#undef X
};
static const char *const g_stext[MPS_N] = {
#define X(id, s, k, t) t,
    MP_SUB_LIST(X)
#undef X
};
static const char *const g_cname[MPC_N] = {
#define X(id, t) #id,
    MP_CNT_LIST(X)
#undef X
};
static const char *const g_ctext[MPC_N] = {
#define X(id, t) t,
    MP_CNT_LIST(X)
#undef X
};
static const char *const g_kname[MPK_N] = { "other", "setup", "header", "material", "mesh preset", "mesh non-pre", "vertex data", "texture", "prog load", "2D", "native run" };
static const char *const g_hname[MPH_N] = { "other", "setup", "header (packet)", "material (packet)", "mesh preset (packet)", "mesh non-pre (packet)", "vertex data (packet)", "texture", "prog load", "2D", "native run (chunk)", "native header record", "native material record", "native material reference", "native draw record", "native draw expanded", "native run (one item)" };
static const char *const g_rxname[MPX_N] = { "header record", "material record", "material reference", "draw hit", "draw miss (parsed)", "draw, no identity", "run wrapper", "skin record, hit", "skin record, converted", "skin record, parsed" };
static const char *const g_upname[MPU_N_] = { "uploads", "upload bytes", "trxdir (regs, page marks, xfer)", "upload_feed (without apply)", "upload_apply (all)", "  sinks (image + xfer)", "  compare (gsmem)", "  bytes compared", "  GS-model write", "  bytes written", "  texture cache category", "uploads deferred (not written)", "identity skips", "identity skip bytes" };
static const char *const g_fname[MPR_FAM] = { "preset static", "non-preset static", "skinned", "shadow", "mirror pass", "2D/effects", "other" };
static const char *const g_xname[16] = { "other", "room", "furniture", "girl", "enemy", "shadow", "-", "-", "mirror direct", "room (mirror)", "furniture (mirror)", "girl (mirror)", "enemy (mirror)", "shadow (mirror)", "-", "-" };
static const char *const g_vsname[MP_NVS] = { "UNPACK descriptors", "vu1hle_flush (unit emit, draw issue)", "frame begin", "mpg", "mscal not drawn", "2D flush_batch", "2D vertices", "other" };
static const char *const g_bkname[MP_NBK] = { "state", "uniform", "draw (2D)", "draw3d", "mesh draw", "texture", "mesh create/destroy", "frame/target/present" };
static const char *const g_qname[MPQ_N] = {
#define X(id, par, t) #id,
    MPQ_LIST(X)
#undef X
};
static const char *const g_qtext[MPQ_N] = {
#define X(id, par, t) t,
    MPQ_LIST(X)
#undef X
};
static const unsigned char g_qpar[MPQ_N] = {
#define X(id, par, t) par,
    MPQ_LIST(X)
#undef X
};
static const char *const g_qparname[MPQ_NPAR] = { "EffectControl", "CalcGirlCoord", "DrawFurniture (own part of its loop)", "DrawEnemy / DrawFlyMove", "DrawShadow / DrawRoomShadow" };
static const int g_qparreg[MPQ_NPAR] = { GT_EFFECT, GT_GCOORD, GT_FURN, GT_ENEMY, GT_SHADOW };
/* input repeat buffers (heap, allocated by mp_init) */
#define INP_CAP 2048u
static unsigned char *g_inb[5], *g_ins;             /* per slot: bytes of the previous sample; the sample being built */
static unsigned g_inn[5], g_incur, g_insn;
static uint32_t g_inwhen[5], g_tickno;
void mp_inp_begin(unsigned slot) { if (!mp_on || slot > 4 || !g_ins) return; g_incur = slot + 1; g_insn = 0; }
void mp_inp_add(const void *p, unsigned n) { if (!mp_on || !g_incur) return; if (g_insn + n > INP_CAP) { g_insn = INP_CAP + 1; return; } memcpy(g_ins + g_insn, p, n); g_insn += n; }
void mp_inp_end(void)
{
    unsigned s = g_incur - 1;
    if (!mp_on || !g_incur) return;
    g_incur = 0;
    if (g_insn > INP_CAP) return;                                  /* too large to keep: not counted */
    if (g_inwhen[s] == g_tickno) {                                 /* the slot was sampled in the previous tick (g_inwhen = tick counter + 1 at the sample) */
        unsigned cls = s ? 2u : 0u;
        mp_v[MPV_QR + cls]++;
        if (g_inn[s] == g_insn && !memcmp(g_inb[s], g_ins, g_insn)) mp_v[MPV_QR + cls + 1]++;
    }
    memcpy(g_inb[s], g_ins, g_insn); g_inn[s] = g_insn; g_inwhen[s] = g_tickno + 1;
}

static const char *const g_stname[MP_NSTEP] = { "hash + cache lookup", "conversion of VU1 data", "state + uniform build", "batch join" };

void mp_init(int level, uint32_t ingame_from)
{
    uint64_t t0, t1;
    int i, o;
    if (mp_on || level <= 0) return;
    if (!gt_on) { fprintf(stderr, "mprof: needs the game-thread split (gtprof=1): off\n"); return; }
    g_hz = plat_clock_hz();
    g_ga = (GAcc (*)[2])mp_table(NR * 2 * sizeof(GAcc));
    g_ra = (RAcc (*)[2])mp_table(NR * 2 * sizeof(RAcc));
    g_tab = (uint16_t *)mp_table((size_t)GT_MAXT * GCOLS * sizeof(uint16_t));
    g_ins = (unsigned char *)mp_table(INP_CAP); for (i = 0; i < 5; i++) g_inb[i] = (unsigned char *)mp_table(INP_CAP);
    if (!g_ins || !g_inb[0] || !g_inb[1] || !g_inb[2] || !g_inb[3] || !g_inb[4]) { fprintf(stderr, "mprof: out of memory: off\n"); return; }
    g_rtab = (uint16_t *)mp_table((size_t)GT_MAXT * RCOLS * sizeof(uint16_t));
    if (!g_ga || !g_ra || !g_tab || !g_rtab) { fprintf(stderr, "mprof: out of memory: off\n"); return; }
    g_from = ingame_from;
    mp_gmask = level >= 2 ? 0u : 3u; mp_hmask = level >= 2 ? 0u : 15u; mp_wmask = level >= 2 ? 0u : 15u; mp_rmask = level >= 2 ? 0u : 3u;
    mp_cb = 0; mp_mir = 0; mp_fam = MPF_OTHER; mp_kind = MPK_OTHER; mp_sdepth = 0;
    t0 = plat_clock();
    for (i = 0; i < 2000; i++) (void)plat_clock();
    t1 = plat_clock();
    g_read_tk = (double)(t1 - t0) / 2000.0;
    mp_on = 1;
    t0 = plat_clock();
    for (i = 0; i < 1000; i++) { o = gt_enter(GT_N + MPS_WALK); gt_leave(o); }
    t1 = plat_clock();
    mp_on = 0;
    g_pair_tk = (double)(t1 - t0) / 1000.0;
    memset(mp_v, 0, sizeof mp_v); memset(mp_r, 0, sizeof mp_r);
    memset(&gt_acc[GT_N], 0, sizeof(uint64_t) * (MP_NREG + MP_NRST));
    mp_on = level;
}

static void sat(uint16_t *d, uint64_t v) { *d = v > 65535 ? 65535 : (uint16_t)v; }

void mp_tick_game(uint32_t i)
{
    uint64_t d[MPV_NV], t0 = plat_clock(), t1;
    uint32_t t = i + 1, r, p = t & 1, j;
    if (!mp_on) return;
    if (!g_cal_done && i >= 32 && (i & 31) == 0 && mp_calib_dma) {
        double c[3];
        if (mp_calib_dma(c)) { mp_cal_tk[0] = c[0]; mp_cal_tk[1] = c[1]; mp_cal_tk[2] = c[2]; g_cal_done = 1; }
    }
    g_tickno++;                                            /* task 6.26: intervals completed (samples of the input repeat are compared with the previous interval) */
    for (j = 0; j < MP_NREG; j++) mp_v[MPV_RT + j] = gt_acc[GT_N + j];
    for (j = 0; j < MPQ_N; j++) mp_v[MPV_QT + j] = gt_acc[GT_N + MP_NREG + j];
    for (j = 0; j < MPQ_NPAR; j++) mp_v[MPV_QP + j] = gt_acc[g_qparreg[j]];
    mp_v[MPV_HREG] = gt_acc[GT_HO_WALK]; mp_v[MPV_HREG + 1] = gt_acc[GT_HO_CLASS]; mp_v[MPV_HREG + 2] = gt_acc[GT_HO_COPY];
    for (j = 0; j < MPV_NV; j++) { d[j] = mp_v[j] - g_last[j]; g_last[j] = mp_v[j]; }
    for (r = 0; r < NR; r++) {
        int in = IN_WIN(r, t);
        if (!in) continue;
        for (j = 0; j < MPV_NV; j++) g_ga[r][p].v[j] += d[j];
        g_ga[r][p].n++;
    }
    if (i < GT_MAXT) {
        uint16_t *row = g_tab + (size_t)i * GCOLS;
        uint32_t c, s, k = 0;
        for (s = 0; s < MPS_N; s++) {
            uint64_t a = 0;
            for (c = 0; c < MP_NCTX; c++) a += d[MPV_RT + c * MP_NSUB + s];
            sat(&row[k++], a * 100000ull / g_hz);
        }
        for (s = 0; s < MPC_N; s++) sat(&row[k++], d[MPV_CNT + s]);
        for (s = 0; s < MPK_N; s++) sat(&row[k++], d[MPV_WB + s] / 16);
        for (s = 0; s < MPK_N; s++) sat(&row[k++], d[MPV_HC_COP + s] / 16);
        for (s = 0; s < MPQ_NPAR; s++) {
            uint64_t a = d[MPV_QP + s];
            for (c = 0; c < MPQ_N; c++) if (g_qpar[c] == s) a += d[MPV_QT + c];
            sat(&row[k++], a * 100000ull / g_hz);
        }
        if (i + 1 > g_nt) g_nt = i + 1;
    }
    t1 = plat_clock();
    g_snap_tk += (double)(t1 - t0); g_snap_n += 1.0;
}

extern gu64 gfx_n2_cnt[24];
extern gu64 gfx_n3_cnt[16];
void mp_tick_render(uint32_t i, int drawn, uint32_t exec_us)
{
    uint64_t d[MPRV_NV];
    uint32_t t = i + 1, r, p = drawn ? 1u : 0u, j;
    static uint64_t hl[8], h3[4];
    if (!mp_on) return;
    {                                                                           /* task 6.23: HAL counters of the interval */
        uint64_t cur[8];
        cur[0] = gfx_cnt.vif_codes; cur[1] = gfx_cnt.vif_unpacks; cur[2] = gfx_cnt.dma_segs; cur[3] = gfx_n2_cnt[0]; cur[4] = gfx_n2_cnt[1]; cur[5] = gfx_n2_cnt[2]; cur[6] = gfx_native_cnt[10]; cur[7] = gfx_native_cnt[1];
        mp_r[MPRV_N2 + 3] += cur[0] - hl[0]; mp_r[MPRV_N2 + 4] += cur[1] - hl[1]; mp_r[MPRV_N2 + 5] += cur[2] - hl[2]; mp_r[MPRV_N2 + 6] += cur[3] - hl[3]; mp_r[MPRV_N2 + 7] += cur[4] - hl[4];
        mp_r[MPRV_N2 + 8] += cur[5] - hl[5]; mp_r[MPRV_N2 + 9] += cur[6] - hl[6]; mp_r[MPRV_N2 + 10] += cur[7] - hl[7];
        for (j = 0; j < 8; j++) hl[j] = cur[j];
        mp_r[MPRV_N3 + 12] += gfx_n3_cnt[0] - h3[0]; mp_r[MPRV_N3 + 13] += gfx_n3_cnt[3] - h3[1]; mp_r[MPRV_N3 + 14] += gfx_n3_cnt[2] - h3[2];     /* task 6.25: records, parsed, converted from the remembered descriptors */
        h3[0] = gfx_n3_cnt[0]; h3[1] = gfx_n3_cnt[3]; h3[2] = gfx_n3_cnt[2];
    }
#ifdef PORT_RENDER_TIMING
    mp_r[MPRV_ACC] = rt_acc[1]; mp_r[MPRV_ACC + 1] = rt_acc[2]; mp_r[MPRV_ACC + 2] = rt_acc[3];
#endif
    for (j = 0; j < MPRV_NV; j++) { d[j] = mp_r[j] - g_rlast[j]; g_rlast[j] = mp_r[j]; }
    d[MPRV_EXEC] = exec_us;
    for (r = 0; r < NR; r++) {
        int in = IN_WIN(r, t);
        if (!in) continue;
        for (j = 0; j < MPRV_NV; j++) g_ra[r][p].v[j] += d[j];
        g_ra[r][p].n++;
    }
    if (i < GT_MAXT) {
        uint16_t *row = g_rtab + (size_t)i * RCOLS;
        uint32_t k = 0, f;
        for (f = 0; f < MPR_FAM; f++) sat(&row[k++], d[MPRV_MT + f] * 100000ull / g_hz);
        for (f = 0; f < MPR_FAM; f++) sat(&row[k++], d[MPRV_MN + f]);
        for (f = 0; f < MPR_FAM; f++) sat(&row[k++], d[MPRV_PT + f] * 100000ull / g_hz);
        for (f = 0; f < MP_NBK; f++) sat(&row[k++], d[MPRV_BT + f] * 100000ull / g_hz);
        if (i + 1 > g_rnt) g_rnt = i + 1;
    }
}

int mp_csv_header(char *buf, unsigned cap)
{
    int n = 0;
    uint32_t s;
    if (!mp_on) return 0;
    for (s = 0; s < MPS_N; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mp_%s_us", g_sname[s]);
    for (s = 0; s < MPC_N; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mp_n_%s", g_cname[s]);
    for (s = 0; s < MPK_N; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mp_wqw_%s", g_kname[s]);
    for (s = 0; s < MPK_N; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mp_copqw_%s", g_kname[s]);
    { static const char *const pn[MPQ_NPAR] = { "EFFECT", "GCOORD", "FURN", "ENEMY", "SHADOW" }; for (s = 0; s < MPQ_NPAR; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mp_q_%s_total_us", pn[s]); }
    for (s = 0; s < MPR_FAM; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mpr_hle_us_%d", (int)s);
    for (s = 0; s < MPR_FAM; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mpr_batches_%d", (int)s);
    for (s = 0; s < MPR_FAM; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mpr_parse_sampled_us_%d", (int)s);
    for (s = 0; s < MP_NBK; s++) n += snprintf(buf + n, cap - (unsigned)n, ",mpr_bk_us_%d", (int)s);
    return n;
}
int mp_csv_row(char *buf, unsigned cap, uint32_t i)
{
    int n = 0;
    uint32_t c;
    if (!mp_on) return 0;
    for (c = 0; c < GCOLS && (unsigned)n < cap; c++) n += snprintf(buf + n, cap - (unsigned)n, ",%u", g_tab && i < g_nt ? (c < GC_SUB || c >= GCOLS - GC_Q ? 10u : 1u) * g_tab[(size_t)i * GCOLS + c] : 0u);
    for (c = 0; c < RCOLS && (unsigned)n < cap; c++) {
        uint32_t cc = c < MPR_FAM ? 10u : c < 2 * MPR_FAM ? 1u : 10u;
        n += snprintf(buf + n, cap - (unsigned)n, ",%u", g_rtab && i < g_rnt ? cc * g_rtab[(size_t)i * RCOLS + c] : 0u);
    }
    return n;
}

/* ---------------------------------------------------------------- the report */
static mp_emit_fn E;
static void L(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void L(const char *fmt, ...)
{
    char b[520];
    va_list ap;
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    E(b);
}
static double ms(double tk) { return tk * 1000.0 / (double)g_hz; }

/* parity p: 0 even, 1 odd, 2 both; averages per tick */
typedef struct { double raw[MP_NCTX][MP_NSUB], est[MP_NCTX][MP_NSUB], calls[MP_NCTX][MP_NSUB], samp[MP_NCTX][MP_NSUB]; double n; } Cells;
static double gv(int r, int p, int idx)             /* sum of vector element idx over the ticks of parity p */
{
    return p == 2 ? (double)(g_ga[r][0].v[idx] + g_ga[r][1].v[idx]) : (double)g_ga[r][p].v[idx];
}
static double gn(int r, int p) { return p == 2 ? (double)(g_ga[r][0].n + g_ga[r][1].n) : (double)g_ga[r][p].n; }
static void cells(int r, int p, Cells *C)
{
    int c, s;
    double n = gn(r, p);
    memset(C, 0, sizeof *C);
    C->n = n;
    if (n <= 0) return;
    for (c = 0; c < MP_NCTX; c++) {
        double adj = 0;
        for (s = 0; s < MPS_N; s++) {
            double raw = gv(r, p, MPV_RT + c * MP_NSUB + s) / n, ca = gv(r, p, MPV_N + c * MP_NSUB + s) / n, sa = gv(r, p, MPV_S + c * MP_NSUB + s) / n, est = raw;
            if (s == MPS_WALK) { C->raw[c][s] = raw; C->calls[c][s] = ca; C->samp[c][s] = sa; continue; }
            if (mp_sub_samp[s] && sa > 0) est = raw * ca / sa;
            else if (mp_sub_samp[s] && ca > 0) est = 0;
            adj += est - raw;
            C->raw[c][s] = raw; C->est[c][s] = est; C->calls[c][s] = ca; C->samp[c][s] = sa;
        }
        C->est[c][MPS_WALK] = C->raw[c][MPS_WALK] - adj;
    }
}
static double csum(const Cells *C, int s, int which)   /* over contexts */
{
    double a = 0;
    int c;
    for (c = 0; c < MP_NCTX; c++) a += which == 0 ? C->raw[c][s] : which == 1 ? C->est[c][s] : which == 2 ? C->calls[c][s] : C->samp[c][s];
    return a;
}
static double sort_total(const Cells *C)                /* ticks per tick, SORT sub-regions only (MIME is outside) */
{
    double a = 0;
    int s;
    for (s = 0; s < MPS_N; s++) if (s != MPS_MIME) a += csum(C, s, 0);
    return a;
}

static double pair_ms(void) { return ms(g_pair_tk); }

static void pkt_line(int r)                    /* task 6.23: bytes of the packet buffer the game wrote per odd (drawn) tick, by kind (KB) */
{
    char b[500];
    double no = gn(r, 1);
    int w = snprintf(b, sizeof b, "   packet KB written per odd tick:"), k;
    for (k = 0; k < MPK_N && no > 0; k++) {
        double kb = gv(r, 1, MPV_WB + k) / no / 1024;
        if (kb >= 0.005) w += snprintf(b + w, sizeof b - (size_t)w, " %s %.2f,", g_kname[k], kb);
    }
    L("%s\n", b);
}
static void game_full(int r, const char *lab)
{
    Cells C[3];
    int p, s, c, k;
    double hz = (double)g_hz, tot[3], inc[3], n[3];
    (void)hz;
    for (p = 0; p < 3; p++) { cells(r, p, &C[p]); n[p] = C[p].n; tot[p] = ms(sort_total(&C[p])); inc[p] = n[p] > 0 ? ms(gv(r, p, MPV_SINC) / n[p]) : 0; }
    L("model walk split, %s (%u ticks: even %u, odd %u): ms per tick; the SORT region of the gt split is replaced by its sub-regions (columns: all, even, odd)\n", lab, (unsigned)n[2], (unsigned)n[0], (unsigned)n[1]);
    L("  SORT = sum of the sub-regions below: %.3f (even %.3f, odd %.3f); inclusive clock of the sort wrappers %.3f (even %.3f, odd %.3f): difference %.1f %% (even %.1f, odd %.1f)\n",
      tot[2], tot[0], tot[1], inc[2], inc[0], inc[1], inc[2] > 0 ? 100.0 * (tot[2] - inc[2]) / inc[2] : 0.0, inc[0] > 0 ? 100.0 * (tot[0] - inc[0]) / inc[0] : 0.0, inc[1] > 0 ? 100.0 * (tot[1] - inc[1]) / inc[1] : 0.0);
    {
        double wsamp = 0, pm = pair_ms();
        for (s = 1; s < MPS_N; s++) wsamp += csum(&C[1], s, 3);
        L("  sub-region (est = measured, sampled ones scaled by calls/bracketed; WALK = the rest)   est ms: all  even   odd | net odd | calls/tick odd  bracketed | net us/call odd\n");
        for (s = 0; s < MPS_N; s++) {
            double e[3], ca = csum(&C[1], s, 2), sa = csum(&C[1], s, 3), net;
            for (p = 0; p < 3; p++) e[p] = ms(csum(&C[p], s, 1));
            if (e[2] < 0.0005 && ca < 0.05) continue;
            net = s == MPS_WALK ? e[1] - pm * (ca + 0.5 * wsamp) : e[1] - pm * 0.5 * ca;     /* the hook cost: half a pair of every bracketed call inside the sub-region, half in the one below it */
            L("    %-8s %7.3f %7.3f %7.3f | %7.3f | %8.1f %8.1f | %8.2f   %s%s\n", g_sname[s], e[2], e[0], e[1], net, ca, sa, ca > 0 ? net * 1000.0 / ca : 0.0, mp_sub_samp[s] ? "[sampled] " : "", s == MPS_WALK ? "own part (derived)" : g_stext[s]);
        }
    }
    L("  by caller (ms per tick: even / odd; the three largest sub-regions of the odd ticks):\n");
    for (c = 0; c < MP_NCTX; c++) {
        double e = 0, o = 0, top[3] = { 0, 0, 0 };
        int ti[3] = { -1, -1, -1 }, j;
        for (s = 0; s < MPS_N; s++) if (s != MPS_MIME) { e += C[0].est[c][s]; o += C[1].est[c][s]; }
        if (ms(e) < 0.0005 && ms(o) < 0.0005) continue;
        for (s = 0; s < MPS_N; s++) {
            double v = C[1].est[c][s];
            for (k = 0; k < 3; k++) if (ti[k] < 0 || v > top[k]) { for (j = 2; j > k; j--) { top[j] = top[j - 1]; ti[j] = ti[j - 1]; } top[k] = v; ti[k] = s; break; }
        }
        L("    %-20s %7.3f / %7.3f   odd: %s %.3f, %s %.3f, %s %.3f\n", g_xname[c], ms(e), ms(o), ti[0] >= 0 ? g_sname[ti[0]] : "-", ms(top[0]), ti[1] >= 0 ? g_sname[ti[1]] : "-", ms(top[1]), ti[2] >= 0 ? g_sname[ti[2]] : "-", ms(top[2]));
    }
    L("  counters per tick (even / odd):\n");
    for (k = 0; k < MPC_N; k += 3) {
        char b[400];
        int w = 0, q;
        for (q = k; q < k + 3 && q < MPC_N; q++) {
            double e = gn(r, 0) > 0 ? gv(r, 0, MPV_CNT + q) / gn(r, 0) : 0, o = gn(r, 1) > 0 ? gv(r, 1, MPV_CNT + q) / gn(r, 1) : 0;
            w += snprintf(b + w, sizeof b - (size_t)w, "  %-8s %8.1f / %8.1f", g_cname[q], e, o);
        }
        L("   %s\n", b);
    }
    L("  packet buffer per tick, KB (even / odd): written by AppendDmaBuffer | referenced by AppendDmaTag | tags\n");
    for (k = 0; k < MPK_N; k++) {
        double ne = gn(r, 0), no = gn(r, 1);
        double w0 = ne > 0 ? gv(r, 0, MPV_WB + k) / ne / 1024 : 0, w1 = no > 0 ? gv(r, 1, MPV_WB + k) / no / 1024 : 0, f0 = ne > 0 ? gv(r, 0, MPV_RB + k) / ne / 1024 : 0, f1 = no > 0 ? gv(r, 1, MPV_RB + k) / no / 1024 : 0;
        double t0 = ne > 0 ? gv(r, 0, MPV_TG + k) / ne : 0, t1 = no > 0 ? gv(r, 1, MPV_TG + k) / no : 0;
        if (w0 + w1 + f0 + f1 < 0.0005) continue;
        L("    %-13s %8.2f / %8.2f | %9.1f / %9.1f | %7.1f / %7.1f\n", g_kname[k], w0, w1, f0, f1, t0, t1);
    }
    {
        double ca = gn(r, 1) > 0 ? gv(r, 1, MPV_CNT + MPC_DTAG) / gn(r, 1) : 0, cb = gn(r, 1) > 0 ? gv(r, 1, MPV_CNT + MPC_DBUF) / gn(r, 1) : 0, cf = gn(r, 1) > 0 ? gv(r, 1, MPV_CNT + MPC_FLUSH) / gn(r, 1) : 0;
        L("  DMA bookkeeping (counts x calibrated hot-loop unit cost, NOT measured in place, included in the sub-regions above; odd ticks): AppendDmaTag %.0f x %.3f us, AppendDmaBuffer %.0f x %.3f us, FlushModel(0) %.0f x %.3f us = %.3f ms\n",
          ca, ms(mp_cal_tk[0]) * 1000.0, cb, ms(mp_cal_tk[1]) * 1000.0, cf, ms(mp_cal_tk[2]) * 1000.0, ms(ca * mp_cal_tk[0] + cb * mp_cal_tk[1] + cf * mp_cal_tk[2]));
    }
    {
        double hp = 0, hs[3];
        for (p = 0; p < 3; p++) {
            double calls = 0, br = 0;
            for (s = 0; s < MPS_N; s++) { calls += csum(&C[p], s, 2); br += csum(&C[p], s, 3); }
            hs[p] = br;
            (void)calls;
        }
        hp = hs[1] * pair_ms();
        L("  hook overhead (odd ticks): %.0f bracketed calls x %.3f us per enter+leave (one clock read %.3f us) = %.3f ms = %.1f %% of the odd-tick SORT (%.3f ms); about half of each pair is inside the sub-region, half inside the region below it\n",
          hs[1], pair_ms() * 1000.0, ms(g_read_tk) * 1000.0, hp, tot[1] > 0 ? 100.0 * hp / tot[1] : 0.0, tot[1]);
        L("  snapshot cost: %.3f ms per tick (mp_tick_game, outside SORT); all game-thread hooks: %.1f enter/leave pairs per odd tick in the sub-regions\n", g_snap_n > 0 ? ms(g_snap_tk / g_snap_n) : 0.0, hs[1]);
    }
    pkt_line(r);
}

static void game_compact(int r, const char *lab)
{
    Cells C[3];
    int p, s;
    char b[500];
    for (p = 0; p < 3; p++) cells(r, p, &C[p]);
    L("model walk split, %s (%u ticks): SORT %.3f ms per tick (even %.3f, odd %.3f), wrappers' clock %.3f; est ms per odd tick:\n", lab, (unsigned)C[2].n, ms(sort_total(&C[2])), ms(sort_total(&C[0])), ms(sort_total(&C[1])),
      C[2].n > 0 ? ms(gv(r, 2, MPV_SINC) / C[2].n) : 0.0);
    for (p = 1; p >= 0; p--) {
        int w = snprintf(b, sizeof b, "   %s:", p ? "odd" : "even");
        for (s = 0; s < MPS_N; s++) {
            double e = ms(csum(&C[p], s, 1));
            if (e >= 0.0005 && s != MPS_MIME) w += snprintf(b + w, sizeof b - (size_t)w, " %s %.2f", g_sname[s], e);
        }
        L("%s\n", b);
    }
    pkt_line(r);
}

/* hand-off by kind */
static double hest(int r, int row, int k, int p)         /* estimated ticks per shown frame (both parities summed) for row WALK, CLS1, CLS2, COPY */
{
    double t = gv(r, p, MPV_HS_T + row * MPK_N + k) - gv(r, p, MPV_HS_N + row * MPK_N + k) * g_read_tk, m = gv(r, p, MPV_HS_M + row * MPK_N + k), tot = gv(r, p, MPV_HM_M + row * MPK_N + k);
    return m > 0 && t > 0 ? t * tot / m : 0.0;
}
static void ho_full(int r, const char *lab)
{
    int k, row;
    double frames = (g_ga[r][0].n + g_ga[r][1].n) / 2.0, tot[4] = { 0, 0, 0, 0 };
    double reg[3];
    if (frames <= 0) return;
    for (k = 0; k < 3; k++) reg[k] = ms(gv(r, 2, MPV_HREG + k) / frames);
    L("hand-off by packet kind, %s (%.0f shown frames = two ticks each): per shown frame. copied = memcpy into the ring, in place = the render thread reads the game's memory (image runs / static model data)\n", lab, frames);
    L("    kind          tags    walked KB  copied KB  in-place KB (image / static)   how handled      est ms: walk  class  copy\n");
    for (k = 0; k < MPK_N; k++) {
        double tg = gv(r, 2, MPV_HW_TAG + k) / frames, by = gv(r, 2, MPV_HW_BYT + k) / frames / 1024, co = gv(r, 2, MPV_HC_COP + k) / frames / 1024, im = gv(r, 2, MPV_HC_INP + k) / frames / 1024, st = gv(r, 2, MPV_HC_STA + k) / frames / 1024;
        double w = ms(hest(r, 0, k, 2) / frames), c = ms((hest(r, 1, k, 2) + hest(r, 2, k, 2)) / frames), cp = ms(hest(r, 3, k, 2) / frames);
        const char *how;
        if (by < 0.0005 && tg < 0.05) continue;
        how = co + im + st < 0.0005 ? "walked only" : (im + st < 0.0005 ? "copied" : (co < 0.0005 ? "read in place" : "mixed"));
        L("    %-13s %7.1f %9.1f %9.1f %9.1f / %-9.1f   %-14s %8.3f %6.3f %6.3f\n", g_kname[k], tg, by, co, im, st, how, w, c, cp);
        tot[0] += w; tot[1] += c; tot[2] += cp;
    }
    L("    sum of the estimates                                                                         %8.3f %6.3f %6.3f\n", tot[0], tot[1], tot[2]);
    L("    exact region time (gt regions, per shown frame)                                              %8.3f %6.3f %6.3f   (HO_WALK, HO_CLASS, HO_COPY)\n", reg[0], reg[1], reg[2]);
    L("    not attributed to a kind (region - estimates: record headers, ring allocation, decisions, hooks)  %6.3f %6.3f %6.3f\n", reg[0] - tot[0], reg[1] - tot[1], reg[2] - tot[2]);
    (void)row;
    L("    hand-off time estimates are sampled: walk 1 tag in %u, classifier and decision 1 part in %u, copy 1 run in %u (rows of the same kind scaled by tags / bytes / parts / bytes); hook pairs per shown frame %.0f x %.3f us = %.3f ms\n",
      (unsigned)mp_wmask + 1, (unsigned)mp_hmask + 1, (unsigned)mp_hmask + 1, gv(r, 2, MPV_HPAIR) / frames, pair_ms() * 1000.0, gv(r, 2, MPV_HPAIR) / frames * pair_ms());
}
/* task 6.24: exact hand-off clocks per transfer kind, per shown frame */
static void hx_full(int r, const char *lab)
{
    double frames = (g_ga[r][0].n + g_ga[r][1].n) / 2.0, reg[3], sum = 0, rt, ck = g_read_tk;
    int k;
    if (frames <= 0) return;
    for (k = 0; k < 3; k++) reg[k] = ms(gv(r, 2, MPV_HREG + k) / frames);
    rt = reg[0] + reg[1] + reg[2];
    L("hand-off by transfer kind (task 6.24, EXACT clocks, every item timed, waits taken out; %s, per shown frame): items, KB, ms\n", lab);
    for (k = 0; k < MPH_N; k++) {
        double n = gv(r, 2, MPV_HX_N + k) / frames, by = gv(r, 2, MPV_HX_B + k) / frames / 1024, t = ms((gv(r, 2, MPV_HX_T + k) - gv(r, 2, MPV_HX_N + k) * 0.5 * ck) / frames);
        if (n < 0.005) continue;
        L("    %-30s %8.1f items %9.1f KB %8.3f ms\n", g_hname[k], n, by, t);
        sum += t;
    }
    {
        double w = ms(gv(r, 2, MPV_HX_WALK) / frames), tl = ms(gv(r, 2, MPV_HX_TAIL) / frames), kicks = gv(r, 2, MPV_HX_KICK) / frames, tags = gv(r, 2, MPV_HX_TAGS) / frames;
        double pairs = gv(r, 2, MPV_HX_PAIR) / frames;
        L("    chain walk loops %.3f ms (%.1f chains, %.1f tags walked); rest of the chain calls (loop, bookkeeping) %.3f ms; clock-read cost taken out of the items: %.1f items x half a read of %.3f us = %.3f ms\n", w, kicks, tags, tl, pairs, ms(ck) * 1000.0, ms(pairs * 0.5 * ck));
        L("    sum of the rows %.3f ms vs the regions walk %.3f + classifier %.3f + copy %.3f = %.3f ms: NOT ATTRIBUTED %.3f ms per shown frame\n", sum + w + tl, reg[0], reg[1], reg[2], rt, rt - (sum + w + tl));
    }
    {
        double hn = gv(r, 2, MPV_HX_REC) / frames, mn = gv(r, 2, MPV_HX_REC + 1) / frames, rn = gv(r, 2, MPV_HX_REC + 2) / frames, dn = gv(r, 2, MPV_HX_REC + 3) / frames;
        double xf = 0;
        for (k = 0; k < MPH_N; k++) if (k < MPK_N || k == MPH_NRUN) xf += gv(r, 2, MPV_HX_N + k) / frames;
        L("    native records per shown frame: %.1f header, %.1f material, %.1f material reference, %.1f draw; hand-off items per shown frame (chunks + runs): %.1f (per tick %.1f)\n", hn, mn, rn, dn, xf, xf / 2.0);
    }
}
static void ho_compact(int r, const char *lab)
{
    double frames = (g_ga[r][0].n + g_ga[r][1].n) / 2.0;
    double reg[3], by = 0, co = 0;
    int k;
    if (frames <= 0) return;
    for (k = 0; k < 3; k++) reg[k] = ms(gv(r, 2, MPV_HREG + k) / frames);
    for (k = 0; k < MPK_N; k++) { by += gv(r, 2, MPV_HW_BYT + k); co += gv(r, 2, MPV_HC_COP + k); }
    L("hand-off, %s: per shown frame walk %.3f ms, classify %.3f ms, copy %.3f ms; %.1f KB walked, %.1f KB copied\n", lab, reg[0], reg[1], reg[2], by / frames / 1024, co / frames / 1024);
}

/* render */
static double rv(int r, int d, int idx) { return (double)g_ra[r][d].v[idx]; }
static void n2_line(int r, int d, double n)
{
    double q = n > 0 ? 1.0 / n : 0.0;
    int f;
    char b[400];
    int w = 0;
    L("  task 6.23 counters per tick: batches run through the parser path (decode / hash / convert) %.1f, native hits %.1f; bytes hashed %.0f; VIF codes parsed %.0f, UNPACKs parsed %.0f, chain parts %.0f; native records executed %.1f header + %.1f material + %.1f draw (%.0f record bytes handed over, %.1f draw records expanded)\n",
      rv(r, d, MPRV_N2) * q, rv(r, d, MPRV_N2 + 1) * q, rv(r, d, MPRV_N2 + 2) * q, rv(r, d, MPRV_N2 + 3) * q, rv(r, d, MPRV_N2 + 4) * q, rv(r, d, MPRV_N2 + 5) * q, rv(r, d, MPRV_N2 + 6) * q, rv(r, d, MPRV_N2 + 7) * q, rv(r, d, MPRV_N2 + 8) * q, rv(r, d, MPRV_N2 + 9) * q, rv(r, d, MPRV_N2 + 10) * q);
    for (f = 0; f < 5; f++)
        if (rv(r, d, MPRV_N2 + 12 + f) > 0) w += snprintf(b + w, sizeof b - (size_t)w, "  family %d: %.1f native of %.1f drawn;", f, rv(r, d, MPRV_N2 + 17 + f) * q, rv(r, d, MPRV_N2 + 12 + f) * q);
    if (w) L("  task 6.23 drawn batches per tick by family (native=2 / all):%s\n", b);
    L("  task 6.25 conversions of VU1 data to meshes on the render thread (all batches, convert() calls): %.1f per tick\n", rv(r, d, MPRV_N3 + 15) * q);
    if (rv(r, d, MPRV_N3 + 12) > 0)
        L("  task 6.25 skin records per tick: %.1f executed (%.1f went through the VIF parser over the mesh packet and vertex packet, %.1f converted from the remembered descriptors); drawn from the entry of their generation (no conversion): %.1f skinned main pass, %.1f skinned mirror pass, %.1f morph main, %.1f morph mirror; conversions: %.1f + %.1f + %.1f + %.1f (%.1f KB converted)\n",
          rv(r, d, MPRV_N3 + 12) * q, rv(r, d, MPRV_N3 + 13) * q, rv(r, d, MPRV_N3 + 14) * q, rv(r, d, MPRV_N3) * q, rv(r, d, MPRV_N3 + 1) * q, rv(r, d, MPRV_N3 + 2) * q, rv(r, d, MPRV_N3 + 3) * q,
          rv(r, d, MPRV_N3 + 4) * q, rv(r, d, MPRV_N3 + 5) * q, rv(r, d, MPRV_N3 + 6) * q, rv(r, d, MPRV_N3 + 7) * q, (rv(r, d, MPRV_N3 + 8) + rv(r, d, MPRV_N3 + 9) + rv(r, d, MPRV_N3 + 10) + rv(r, d, MPRV_N3 + 11)) * q / 1024.0);
}
static void render_full(int r, int d, const char *lab)
{
    double n = (double)g_ra[r][d].n, ex, tex, vu, bk, parse, sumP = 0, sumV = 0, sumB = 0;
    int f, s, k;
    if (n <= 0) return;
    ex = rv(r, d, MPRV_EXEC) / n / 1000.0; tex = ms(rv(r, d, MPRV_ACC) / n); vu = ms(rv(r, d, MPRV_ACC + 1) / n); bk = ms(rv(r, d, MPRV_ACC + 2) / n);
    parse = ex - tex - vu - bk;
    L("render thread, %s ticks, %s (%.0f ticks): exec %.3f ms per tick = parse+GS model %.3f + texture cache %.3f + VU1 HLE %.3f + backend enqueue %.3f\n", d ? "DRAWN" : "DROPPED", lab, n, ex, parse, tex, vu, bk);
    L("  parse + GS model by family of the part (sampled 1 part in %u, exclusive of tex/VU/backend; est = sampled time x bytes / sampled bytes): parts/tick, KB/tick, est ms/tick\n", (unsigned)mp_rmask + 1);
    for (f = 0; f < MPR_FAM; f++) {
        double pt = rv(r, d, MPRV_PT + f) - rv(r, d, MPRV_PSN + f) * g_read_tk, psb = rv(r, d, MPRV_PSB + f), pb = rv(r, d, MPRV_PB + f), pn = rv(r, d, MPRV_PN + f), e = psb > 0 ? ms(pt * pb / psb / n) : 0;
        if (pn <= 0) continue;
        if (e < 0) e = 0;
        L("    %-18s %8.1f %9.1f %8.3f\n", g_fname[f], pn / n, pb / n / 1024, e);
        sumP += e;
    }
    {   /* task 6.24: native records, exact (every record timed, exclusive of the texture cache / VU1 HLE / backend clocks) */
        double sx = 0, pairs = rv(r, d, MPRV_PAIR) / n;
        for (k = 0; k < MPX_N; k++) {
            double c = rv(r, d, MPRV_RX_N + k), t = ms((rv(r, d, MPRV_RX_T + k) - c * 0.5 * g_read_tk) / n);
            if (c <= 0) continue;
            L("    native record: %-22s %8.1f per tick %8.3f ms\n", g_rxname[k], c / n, t);
            sx += t;
        }
        L("    sum of the families %.3f + native records %.3f (clock-read cost of %.1f pairs per tick taken out: half a read per record), NOT ATTRIBUTED (tick callbacks, GS model outside parts, upload path outside parts, sampling bias) %.3f\n", sumP, sx, pairs, parse - sumP - sx);
    }
    {   /* upload path split: a breakdown of time that is inside the families above (the parts that carry image data), not additive to them */
        double un = rv(r, d, MPRV_UP + MPU_N);
        if (un > 0) {
            L("  upload path of this tick kind (task 6.24; exact clocks, inside the part and sink times above): %.1f uploads, %.1f KB per tick\n", un / n, rv(r, d, MPRV_UP + MPU_BYTES) / n / 1024);
            L("    trxdir (registers, page marks, xfer sink) %.3f ms; image data feed (walk) %.3f ms; apply %.3f ms = sinks %.3f + compare %.3f (%.1f KB compared) + GS-model write %.3f (%.1f KB written) + texture cache %.3f + rest %.3f; %.1f of the uploads deferred (not written)\n",
              ms(rv(r, d, MPRV_UP + MPU_REG) / n), ms(rv(r, d, MPRV_UP + MPU_FEED) / n), ms(rv(r, d, MPRV_UP + MPU_APPLY) / n), ms(rv(r, d, MPRV_UP + MPU_SINK) / n), ms(rv(r, d, MPRV_UP + MPU_CMP) / n), rv(r, d, MPRV_UP + MPU_CMPB) / n / 1024,
              ms(rv(r, d, MPRV_UP + MPU_WR) / n), rv(r, d, MPRV_UP + MPU_WRB) / n / 1024, ms(rv(r, d, MPRV_UP + MPU_TEXC) / n),
              ms((rv(r, d, MPRV_UP + MPU_APPLY) - rv(r, d, MPRV_UP + MPU_SINK) - rv(r, d, MPRV_UP + MPU_CMP) - rv(r, d, MPRV_UP + MPU_WR) - rv(r, d, MPRV_UP + MPU_TEXC)) / n), rv(r, d, MPRV_UP + MPU_SKIPPED) / n);
        }
        if (rv(r, d, MPRV_UP + MPU_ID) > 0) L("    identity skips (texid): %.1f per tick, %.1f KB per tick not walked, compared or written\n", rv(r, d, MPRV_UP + MPU_ID) / n, rv(r, d, MPRV_UP + MPU_IDB) / n / 1024);
    }
    L("  VU1 HLE + batching by batch family (every batch timed in full; mesh cache hit = only bookkeeping remained): batches/tick, ms/tick, of which cache hits: batches, ms\n");
    for (f = 0; f < MPR_FAM; f++) {
        double mn = rv(r, d, MPRV_MN + f), mt = ms(rv(r, d, MPRV_MT + f) / n), hn = rv(r, d, MPRV_HN + f), ht = ms(rv(r, d, MPRV_HT + f) / n);
        if (mn <= 0) continue;
        L("    %-18s %8.1f %8.3f   hits %8.1f %8.3f   (miss/convert %8.1f %8.3f)\n", g_fname[f], mn / n, mt, hn / n, ht, (mn - hn) / n, mt - ht);
        sumV += mt;
    }
    for (s = 0; s < MP_NVS; s++) {
        double t = ms(rv(r, d, MPRV_VT + s) / n);
        if (rv(r, d, MPRV_VN + s) <= 0) continue;
        L("    %-34s %8.1f calls %8.3f ms\n", g_vsname[s], rv(r, d, MPRV_VN + s) / n, t);
        sumV += t;
    }
    L("    sum %.3f vs VU1 HLE line %.3f (difference %.3f: time of hooks outside the slots)\n", sumV, vu, vu - sumV);
    L("  steps inside a batch (sampled 1 batch in %u, shares of the sampled batches' time applied to the family's total): ms/tick\n", (unsigned)mp_rmask + 1);
    for (f = 0; f < MPR_FAM; f++) {
        double smt = rv(r, d, MPRV_SMT + f), mt = ms(rv(r, d, MPRV_MT + f) / n), st[MP_NSTEP], own, rest;
        char b[300];
        int w;
        if (smt <= 0) continue;
        own = 1.0;
        w = snprintf(b, sizeof b, "    %-18s", g_fname[f]);
        for (k = 0; k < MP_NSTEP; k++) { st[k] = rv(r, d, MPRV_ST + k * MPR_FAM + f) / smt; own -= st[k]; w += snprintf(b + w, sizeof b - (size_t)w, " %s %.3f,", g_stname[k], st[k] * mt); }
        rest = own * mt;
        snprintf(b + w, sizeof b - (size_t)w, " bookkeeping/rest %.3f  (%.0f sampled batches)", rest, rv(r, d, MPRV_SMN + f));
        L("%s\n", b);
    }
    L("  backend enqueue time on the render thread by command kind: calls/tick, ms/tick\n");
    for (k = 0; k < MP_NBK; k++) {
        double t = ms(rv(r, d, MPRV_BT + k) / n);
        if (rv(r, d, MPRV_BN + k) <= 0) continue;
        L("    %-24s %8.1f %8.3f\n", g_bkname[k], rv(r, d, MPRV_BN + k) / n, t);
        sumB += t;
    }
    L("    sum %.3f vs backend line %.3f\n", sumB, bk);
    n2_line(r, d, n);
    L("  hook pairs on the render side: %.1f per tick x %.3f us = %.3f ms (parts + sampled batch steps; the per-batch, slot and backend times read the existing category clocks)\n", rv(r, d, MPRV_PAIR) / n, pair_ms() * 1000.0, rv(r, d, MPRV_PAIR) / n * pair_ms());
}
static void rx_lines(int r, int d, double n, double parse)    /* task 6.24: native record clocks and the upload path, for the compact reports */
{
    int k;
    double sx = 0;
    for (k = 0; k < MPX_N; k++) {
        double c = rv(r, d, MPRV_RX_N + k), t = ms((rv(r, d, MPRV_RX_T + k) - c * 0.5 * g_read_tk) / n);
        if (c <= 0) continue;
        L("  native record: %-22s %8.1f per tick %8.3f ms\n", g_rxname[k], c / n, t);
        sx += t;
    }
    if (sx > 0 || rv(r, d, MPRV_UP + MPU_N) > 0) L("  native records together %.3f ms of the parse + GS model time %.3f ms\n", sx, parse);
    if (rv(r, d, MPRV_UP + MPU_N) > 0) {
        double un = rv(r, d, MPRV_UP + MPU_N);
        L("  upload path (inside the parse time): %.1f uploads, %.1f KB per tick; trxdir %.3f ms; image data feed (walk) %.3f ms; apply %.3f ms = sinks %.3f + compare %.3f (%.1f KB) + GS-model write %.3f (%.1f KB) + texture cache %.3f; %.1f deferred\n",
          un / n, rv(r, d, MPRV_UP + MPU_BYTES) / n / 1024, ms(rv(r, d, MPRV_UP + MPU_REG) / n), ms(rv(r, d, MPRV_UP + MPU_FEED) / n), ms(rv(r, d, MPRV_UP + MPU_APPLY) / n), ms(rv(r, d, MPRV_UP + MPU_SINK) / n), ms(rv(r, d, MPRV_UP + MPU_CMP) / n),
          rv(r, d, MPRV_UP + MPU_CMPB) / n / 1024, ms(rv(r, d, MPRV_UP + MPU_WR) / n), rv(r, d, MPRV_UP + MPU_WRB) / n / 1024, ms(rv(r, d, MPRV_UP + MPU_TEXC) / n), rv(r, d, MPRV_UP + MPU_SKIPPED) / n);
    }
    if (rv(r, d, MPRV_UP + MPU_ID) > 0) L("  identity skips (texid): %.1f per tick, %.1f KB per tick not walked, compared or written\n", rv(r, d, MPRV_UP + MPU_ID) / n, rv(r, d, MPRV_UP + MPU_IDB) / n / 1024);
}
static void render_compact_d(int r, int d1, const char *lab)
{
    int d, f;
    for (d = d1; d >= 0 && d >= d1; d--) {
        double n = (double)g_ra[r][d].n, ex, tex, vu, bk, pn = 0, bn = 0;
        if (n <= 0) continue;
        ex = rv(r, d, MPRV_EXEC) / n / 1000.0; tex = ms(rv(r, d, MPRV_ACC) / n); vu = ms(rv(r, d, MPRV_ACC + 1) / n); bk = ms(rv(r, d, MPRV_ACC + 2) / n);
        for (f = 0; f < MPR_FAM; f++) { pn += rv(r, d, MPRV_MN + f); }
        for (f = 0; f < MP_NBK; f++) bn += rv(r, d, MPRV_BN + f);
        L("render thread, %s ticks, %s: exec %.3f = parse+GS %.3f + tex %.3f + VU1 HLE %.3f + backend %.3f ms per tick; %.1f batches, %.1f backend calls per tick\n", d ? "DRAWN" : "DROPPED", lab, ex, ex - tex - vu - bk, tex, vu, bk, pn / n, bn / n);
        n2_line(r, d, n);
        rx_lines(r, d, n, ex - tex - vu - bk);
    }
}

static void render_compact(int r, const char *lab)
{
    render_compact_d(r, 1, lab);
    render_compact_d(r, 0, lab);
}

/* task 6.26: the rest of the game thread, per range: the five parents split into their sub-regions (MPQ_LIST), calls per tick, dropped (even) and drawn (odd) ticks, repeat of inputs */
static void rest_report(int r, const char *lab)
{
    double ne = gn(r, 0), no = gn(r, 1);
    int par, k;
    if (ne + no <= 0) return;
    L("rest of the game thread, %s (task 6.26; ms per tick, even ticks = dropped builds / odd ticks = drawn builds; calls per tick the same way; share = of the parent's own part plus its sub-regions, both parities):\n", lab);
    for (par = 0; par < MPQ_NPAR; par++) {
        double oe = ne > 0 ? ms(gv(r, 0, MPV_QP + par) / ne) : 0, oo = no > 0 ? ms(gv(r, 1, MPV_QP + par) / no) : 0, se = 0, so = 0, tot;
        for (k = 0; k < MPQ_N; k++) if (g_qpar[k] == par) { se += ne > 0 ? ms(gv(r, 0, MPV_QT + k) / ne) : 0; so += no > 0 ? ms(gv(r, 1, MPV_QT + k) / no) : 0; }
        tot = (ne > 0 && no > 0) ? (oe + se + oo + so) / 2 : (oe + se + oo + so);
        L("  %s: own part (not in a sub-region) %.3f / %.3f ms, sub-regions together %.3f / %.3f ms, parent total %.3f ms per tick\n", g_qparname[par], oe, oo, se, so, tot);
        for (k = 0; k < MPQ_N; k++) {
            double e, o, ce, co;
            if (g_qpar[k] != par) continue;
            e = ne > 0 ? ms(gv(r, 0, MPV_QT + k) / ne) : 0; o = no > 0 ? ms(gv(r, 1, MPV_QT + k) / no) : 0;
            ce = ne > 0 ? gv(r, 0, MPV_QN + k) / ne : 0; co = no > 0 ? gv(r, 1, MPV_QN + k) / no : 0;
            L("    %-9s %.3f / %.3f ms  %5.1f %% of the parent  calls %.2f / %.2f  %s\n", g_qname[k], e, o, tot > 0 ? 100.0 * ((ne > 0 && no > 0) ? (e + o) / 2 : e + o) / tot : 0.0, ce, co, g_qtext[k]);
        }
    }
    L("  input repeat (ticks whose inputs are bit-equal to the previous tick's; the compared bytes are listed in the doc): CalcGirlCoord %.0f of %.0f on even ticks, %.0f of %.0f on odd ticks; enemy poses (DrawEnemy, per displayed enemy) %.0f of %.0f on even, %.0f of %.0f on odd\n",
      gv(r, 0, MPV_QR + 1), gv(r, 0, MPV_QR + 0), gv(r, 1, MPV_QR + 1), gv(r, 1, MPV_QR + 0), gv(r, 0, MPV_QR + 3), gv(r, 0, MPV_QR + 2), gv(r, 1, MPV_QR + 3), gv(r, 1, MPV_QR + 2));
}

void mp_report(mp_emit_fn emit)
{
    int r;
    char lab[48];
    if (!mp_on) return;
    E = emit;
    L("model-path profile (task 6.22, mprof=%d): clock read %.3f us, enter+leave pair %.3f us (measured at start); sampled sub-regions bracket 1 call in %u (mprof=2: all)\n", mp_on, ms(g_read_tk) * 1000.0, pair_ms() * 1000.0, (unsigned)mp_gmask + 1);
    for (r = 0; r < NR; r++) {
        if (r != NRIG) snprintf(lab, sizeof lab, "ticks %u-%u", (unsigned)g_rg[r][0], (unsigned)g_rg[r][1]);
        else snprintf(lab, sizeof lab, "in-game window (from tick %u)", (unsigned)g_from);
        if (g_ga[r][0].n + g_ga[r][1].n == 0 && g_ra[r][0].n + g_ra[r][1].n == 0) continue;
        rest_report(r, lab);
        if (r == HEAVY || r == HEAVY2) {
            game_full(r, lab);
            ho_full(r, lab);
            hx_full(r, lab);
            render_full(r, 1, lab);
            render_compact_d(r, 0, lab);
        } else if (r != NRIG) {
            game_compact(r, lab);
            ho_compact(r, lab);
            render_compact(r, lab);
        }
    }
}

void mp_write_matrix(const char *path)
{
    FILE *f;
    int r, p, c, s, d, k;
    if (!mp_on || !(f = fopen(path, "w"))) return;
    fprintf(f, "range,parity,context,sub,est_ms_per_tick,raw_ms_per_tick,calls_per_tick,bracketed_per_tick\n");
    for (r = 0; r < NR; r++) {
        for (p = 0; p < 2; p++) {
            Cells C;
            cells(r, p, &C);
            if (C.n <= 0) continue;
            for (c = 0; c < MP_NCTX; c++)
                for (s = 0; s < MPS_N; s++) {
                    if (C.calls[c][s] == 0 && C.raw[c][s] == 0) continue;
                    fprintf(f, "%d,%s,%s,%s,%.5f,%.5f,%.3f,%.3f\n", r, p ? "odd" : "even", g_xname[c], g_sname[s], ms(C.est[c][s]), ms(C.raw[c][s]), C.calls[c][s], C.samp[c][s]);
                }
        }
    }
    fprintf(f, "\nrange,kind,written_bytes_even,written_bytes_odd,referenced_bytes_even,referenced_bytes_odd,tags_even,tags_odd,ho_walk_bytes_per_frame,ho_copied_bytes_per_frame,ho_inplace_image_per_frame,ho_inplace_static_per_frame\n");
    for (r = 0; r < NR; r++)
        for (k = 0; k < MPK_N; k++) {
            double ne = gn(r, 0), no = gn(r, 1), fr = (ne + no) / 2;
            if (ne + no <= 0) continue;
            fprintf(f, "%d,%s,%.1f,%.1f,%.1f,%.1f,%.2f,%.2f,%.1f,%.1f,%.1f,%.1f\n", r, g_kname[k], ne > 0 ? gv(r, 0, MPV_WB + k) / ne : 0, no > 0 ? gv(r, 1, MPV_WB + k) / no : 0, ne > 0 ? gv(r, 0, MPV_RB + k) / ne : 0, no > 0 ? gv(r, 1, MPV_RB + k) / no : 0,
                    ne > 0 ? gv(r, 0, MPV_TG + k) / ne : 0, no > 0 ? gv(r, 1, MPV_TG + k) / no : 0, gv(r, 2, MPV_HW_BYT + k) / fr, gv(r, 2, MPV_HC_COP + k) / fr, gv(r, 2, MPV_HC_INP + k) / fr, gv(r, 2, MPV_HC_STA + k) / fr);
        }
    fprintf(f, "\nrange,drawn,family,parts,part_bytes,parse_sampled_ms,parse_sampled_bytes,batches,batch_ms,hit_batches,hit_ms\n");
    for (r = 0; r < NR; r++)
        for (d = 0; d < 2; d++) {
            double n = (double)g_ra[r][d].n;
            if (n <= 0) continue;
            for (k = 0; k < MPR_FAM; k++)
                fprintf(f, "%d,%d,%s,%.2f,%.1f,%.5f,%.1f,%.2f,%.5f,%.2f,%.5f\n", r, d, g_fname[k], rv(r, d, MPRV_PN + k) / n, rv(r, d, MPRV_PB + k) / n, ms(rv(r, d, MPRV_PT + k) / n), rv(r, d, MPRV_PSB + k) / n, rv(r, d, MPRV_MN + k) / n,
                        ms(rv(r, d, MPRV_MT + k) / n), rv(r, d, MPRV_HN + k) / n, ms(rv(r, d, MPRV_HT + k) / n));
        }
    fclose(f);
}
