/* Task 6.0: scoped timers (see prof.h). Whole file is empty unless built with -DPORT_PROF. */
#ifdef PORT_PROF
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "prof.h"

/* ---- functions that count as scopes when their translation unit is built with -finstrument-functions ----
 * X(name, period): period 1 = every call timed, N = counted always and timed one call in N (N power of two; used for
 * functions called thousands of times per tick, chosen from the x86 call counts in docs/phase6/6.0-cpu-profile.md).
 * Sampled scopes must be leaves or near-leaves (see prof_exit). */
#define PROF_FUNCS(X) \
    X(gra3dDraw, 1) X(gra2dDraw, 1) X(InGameMain, 1) X(DrawGirl, 1) X(DrawOneRoom, 1) X(DrawRoomShadow, 1) \
    X(DrawShadow, 1) X(CalcShadowMatrix, 1) X(AssignShadow, 1) X(AssignShadowPrim, 8) X(CheckBoundingBoxShadowTrace, 8) \
    X(ShadowBoundClip, 16) X(BoundClip, 16) X(ClipCheck, 8) X(CheckBoundingBox, 4) X(BoundingBoxCalcP, 4) \
    X(SgSortUnitP, 1) X(SetVUMeshDataPost, 4) X(SetVUMeshData, 4) X(SetVUVNData, 4) X(SetVUVNDataPost, 4) X(SetVU1Header, 4) \
    X(SetCoordData, 4) X(SetMaterialData, 4) X(SetSpotGroup, 4) X(SetPointGroup, 4) X(SetLightData, 4) X(SelectLight, 4) \
    X(_SetMulMatrix, 8) X(_MulMatrix, 8) X(_MulRotMatrix, 4) X(_NormalizeVector, 8) X(_SetRotTransPersMatrix, 8) \
    X(DrawRoom, 1) X(DrawFurniture, 1) X(DrawEnemy, 1) X(DrawFlyMove, 1) X(MirrorDraw, 1) X(SetEnvironment, 1) X(CalcGirlCoord, 1) \
    X(SgSetRefCamera, 1) X(SgReadLights, 1) X(FogSelection, 1) X(PlyrAcsAlphaCtrl, 1) X(MakeDebugValue, 1) X(CalcReflectLight, 1) \
    X(SetBWLight, 8) X(CheckBoundingBoxShadow, 8) X(SgSortUnitPrim, 8) X(SetMaterialDataVU, 8) \
    X(LoadSgProg, 8) X(SetVUMeshDataP, 8) X(SgSortUnitPrimP, 8) X(SetLWS, 4) X(QueSetMatrix, 4) X(_CalcLen, 4) X(CheckCoordCache, 4) \
    X(SetMaxColor255, 4) X(SetMaterialPointerCoordVU, 4) X(ShadowMeshDataVU, 4) X(SgAtan2f, 4) X(SgSqrtf, 4) X(SgCosf, 4) X(SgACosf, 4) \
    X(_SetLWMatrix0, 4) X(ShadowModelMesh, 4) X(DrawShadowModelPrim, 4) \
    X(SgCalcLen, 8) X(SgRSqrtf, 8) X(SgSinf, 4) X(SgAtanf, 4) \
    X(sceVu0CopyVector, 16) X(sceVu0CopyVectorXYZ, 16) X(sceVu0CopyMatrix, 8) X(sceVu0UnitMatrix, 8) X(sceVu0AddVector, 16) \
    X(sceVu0SubVector, 16) X(sceVu0MulVector, 16) X(sceVu0ScaleVector, 16) X(sceVu0ScaleVectorXYZ, 16) X(sceVu0DivVector, 8) \
    X(sceVu0DivVectorXYZ, 8) X(sceVu0InterVector, 8) X(sceVu0InterVectorXYZ, 8) X(sceVu0ClampVector, 8) \
    X(sceVu0InnerProduct, 8) X(sceVu0OuterProduct, 8) X(sceVu0Normalize, 8) X(sceVu0ApplyMatrix, 8) X(sceVu0MulMatrix, 8) \
    X(sceVu0TransposeMatrix, 8) X(sceVu0InversMatrix, 4) X(sceVu0TransMatrix, 8) X(sceVu0RotMatrixX, 4) X(sceVu0RotMatrixY, 4) \
    X(sceVu0RotMatrixZ, 4) X(sceVu0RotMatrix, 4) X(sceVu0CameraMatrix, 1) X(sceVu0NormalLightMatrix, 1) \
    X(sceVu0LightColorMatrix, 1) X(sceVu0ViewScreenMatrix, 1) X(sceVu0DropShadowMatrix, 1) X(sceVu0RotTransPers, 8) \
    X(sceVu0RotTransPersN, 4) \
    X(hal_sound_tick, 1) X(gfx_dma_start, 1)

/* static game functions cannot be named from here: a guarded block at the end of their source file exports the address
 * (void *prof_addr_<name>(void), `#ifdef PORT_PROF`; see docs/phase6/6.0-cpu-profile.md "Game source edits") */
#define PROF_STATIC_FUNCS(X) X(calc_skinned_data, 16) X(_PrepareBoundingBoxMatrices, 4) X(_CalcWeightedVertexSM, 1)

#define X(n, p) extern void n();
PROF_FUNCS(X)
#undef X
#define X(n, p) extern void *prof_addr_##n(void);
PROF_STATIC_FUNCS(X)
#undef X

int prof_active;
uint32_t prof_vu0_ops[PROF_VU_N];
static uint32_t vu_snap[PROF_VU_N];
static uint32_t site_mask = 31;                /* sites: timed one call in 32 (cmake/run.txt: prof_site_period) */

#define MAXD 64
typedef struct { ProfScope *s; void *fn; uint64_t t0, child; } Frame;
static Frame stk[MAXD];
static int sp;
static ProfScope *scopes;                      /* all registered scopes */
static ProfSite *sites;
static uint64_t ovh;                           /* clock ticks charged to a timed call by the two clock reads (subtracted) */
static uint64_t toplevel, t_begin, t_end, miss_calls, mismatches, hook_calls;
static uint32_t from_tick = 1300, to_tick = 3300, cur_tick;
static int ready, done;
#define MT 256
static struct { void *fn; uint64_t n; } mt[MT];   /* hook lookups that matched no scope, by function address */

/* hook lookup: open addressing on the function address */
#define HT 1024
static struct { void *fn; ProfScope *s; } ht[HT];
static ProfScope fscope[sizeof((void *[]){
#define X(n, p) 0,
PROF_FUNCS(X) PROF_STATIC_FUNCS(X)
#undef X
}) / sizeof(void *)];
static void reg_scope(ProfScope *s) { if (!s->reg) { s->reg = 1; s->next = scopes; scopes = s; } }
static void ht_add(void *fn, ProfScope *s)
{
    uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) >> 22;
    while (ht[h & (HT - 1)].fn) h++;
    ht[h & (HT - 1)].fn = fn; ht[h & (HT - 1)].s = s;
}
static inline ProfScope *ht_find(void *fn)
{
    uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) >> 22;
    for (;; h++) {
        void *k = ht[h & (HT - 1)].fn;
        if (k == fn) return ht[h & (HT - 1)].s;
        if (!k) return 0;
    }
}
static void dummy_fn(void) {}
static void prof_calibrate(void);
static ProfScope calib_scope = { "(calibration)", 1 };

static inline uint64_t now(void) { return plat_clock(); }
static uint32_t rng_state = 12345;
/* random (not every-Nth) selection: a fixed stride aliases with loops that call the same scopes a fixed number of times per parent call */
static inline int pick(uint32_t period) { rng_state = rng_state * 1664525u + 1013904223u; return ((rng_state >> 12) & (period - 1)) == 0; }

void prof_enter(ProfScope *s)
{
    if (sp < MAXD) {
        Frame *f = &stk[sp];
        f->s = s; f->fn = 0; f->child = 0; f->t0 = 0;
        if (prof_active) {
            if (!s->reg) reg_scope(s);
            s->calls++;
            if (s->period == 1 || pick(s->period)) { f->t0 = now(); s->timed++; }
        }
    }
    sp++;
}

static void pop_frame(ProfScope *s, Frame *f)
{
    if (f->t0) {
        uint64_t dt = now() - f->t0, sc;
        dt = dt > ovh ? dt - ovh : 0;
        sc = dt * s->period;
        s->incl += sc;
        /* f->child = this call's scoped-children time, estimated from their own samples (each timed child call counts
         * dt * its period); signed on purpose: a sampled call that happens to miss all its children gets no deduction, one that
         * hits a rare child gets too much, and the sum over many calls is unbiased */
        s->self += (uint64_t)(((int64_t)dt - (int64_t)f->child) * (int64_t)s->period);
        if (sp > 0) stk[sp - 1].child += sc; else toplevel += sc;
    }
}

void prof_exit(ProfScope *s)
{
    sp--;
    if (sp < MAXD && sp >= 0) {
        Frame *f = &stk[sp];
        if (f->s != s) { mismatches++; return; }
        pop_frame(s, f);
    }
}

/* -finstrument-functions hooks */
void __cyg_profile_func_enter(void *fn, void *cs) __attribute__((no_instrument_function));
void __cyg_profile_func_exit(void *fn, void *cs) __attribute__((no_instrument_function));
void __cyg_profile_func_enter(void *fn, void *cs)
{
    ProfScope *s;
    (void)cs;
    if (!ready) return;
    s = ht_find(fn);
    if (!s) {
        if (prof_active) {
            uint32_t h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) >> 24, k;
            miss_calls++;
            for (k = 0; k < MT; k++, h++) { if (mt[h & (MT - 1)].fn == fn) { mt[h & (MT - 1)].n++; break; } if (!mt[h & (MT - 1)].fn) { mt[h & (MT - 1)].fn = fn; mt[h & (MT - 1)].n = 1; break; } }
        }
        return;
    }
    prof_enter(s);
    if (sp - 1 < MAXD) stk[sp - 1].fn = fn;
}
void __cyg_profile_func_exit(void *fn, void *cs)
{
    (void)cs;
    if (sp > 0 && sp <= MAXD && stk[sp - 1].fn == fn) { ProfScope *s = stk[sp - 1].s; sp--; pop_frame(s, &stk[sp]); }
}

/* sites: never nested, never contain scopes */
static uint64_t site_t0;
void prof_site_begin(ProfSite *s)
{
    if (!prof_active) return;
    if (!s->reg) { s->reg = 1; s->next = sites; sites = s; }
    s->calls++;
    if (pick(site_mask + 1)) { s->timed++; site_t0 = now(); } else site_t0 = 0;
}
void prof_site_end(ProfSite *s)
{
    if (prof_active && site_t0) {
        uint64_t dt = now() - site_t0;
        dt = dt > ovh ? dt - ovh : 0;
        s->ticks += dt;
        if (sp > 0 && sp <= MAXD) stk[sp - 1].child += dt * (site_mask + 1);
        else toplevel += dt * (site_mask + 1);
        site_t0 = 0;
    }
}

/* ---- window control ---- */
void prof_config(uint32_t from, uint32_t to)
{
    from_tick = from; to_tick = to;
    if (getenv("ZERO_PROF_SITE_PERIOD")) site_mask = (uint32_t)atoi(getenv("ZERO_PROF_SITE_PERIOD")) - 1;
}

static int cmp64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

static void init(void)
{
    int i = 0;
    uint64_t d[501];
#define X(n, p) fscope[i].name = #n; fscope[i].period = p; ht_add((void *)n, &fscope[i]); i++;
    PROF_FUNCS(X)
#undef X
#define X(n, p) fscope[i].name = #n; fscope[i].period = p; ht_add(prof_addr_##n(), &fscope[i]); i++;
    PROF_STATIC_FUNCS(X)
#undef X
    ht_add((void *)dummy_fn, &calib_scope);
    ready = 1;
    /* clock cost: median span between two back-to-back reads (what a timed call's interval contains of its own timing) */
    for (i = 0; i < 501; i++) { uint64_t a = now(), b = now(); d[i] = b - a; }
    qsort(d, 501, sizeof d[0], cmp64);
    ovh = d[250];
    prof_calibrate();
}

static void flush_stack(uint64_t t)
{
    int i;
    for (i = 0; i < sp && i < MAXD; i++) {
        Frame *f = &stk[i];
        if (f->t0) {
            uint64_t dt = t > f->t0 ? t - f->t0 : 0;
            f->s->incl += dt * f->s->period;
            f->s->self += (uint64_t)(((int64_t)dt - (int64_t)f->child) * (int64_t)f->s->period);
            if (i > 0) stk[i - 1].child += dt * f->s->period; else toplevel += dt * f->s->period;
            f->t0 = t; f->child = 0;
        }
    }
}

void prof_tick(uint32_t tick)
{
    uint64_t t;
    cur_tick = tick;
    if (!ready) init();
    if (tick == from_tick && !prof_active) {
        int i;
        t = now();
        for (i = 0; i < sp && i < MAXD; i++) { stk[i].t0 = t; stk[i].child = 0; }   /* frames open now: counted from here */
        memcpy(vu_snap, prof_vu0_ops, sizeof vu_snap);
        t_begin = t; prof_active = 1;
    } else if (tick == to_tick && prof_active) {
        t = now();
        flush_stack(t);
        t_end = t; prof_active = 0; done = 1;
        {   /* store VU0 op deltas */
            int k;
            for (k = 0; k < PROF_VU_N; k++) vu_snap[k] = prof_vu0_ops[k] - vu_snap[k];
        }
    }
}

/* ---- report ---- */
static const char *vu_name[PROF_VU_N] = { "vadd*", "vsub*", "vmul*", "vmadd*", "vmsub*", "vmax/vmini*", "vopmula/vopmsub",
    "vabs/vmove/vmr32", "vftoi/vitof*", "vclipw", "vdiv", "vsqrt", "vrsqrt", "vrinit/vrxor/vrget/vrnext", "viadd/vsqi/vlqi/vmtir..",
    "lqc2/sqc2/qmtc2/lq/sq", "FP lane add (incl. madd)", "FP lane sub (incl. msub)", "FP lane mul (incl. madd/msub)" };

typedef struct { const char *name; double calls, incl, self; uint32_t period; uint64_t timed; int is_site; } Row;
static int cmp_row(const void *a, const void *b) { double x = ((const Row *)a)->self, y = ((const Row *)b)->self; return x < y ? 1 : x > y ? -1 : 0; }

int prof_report(const char *dir)
{
    char path[300];
    FILE *t, *c;
    Row *rows;
    static const char *phases[] = { "PlayMpegEvent", "EiMain", "GameMain", "CheckDMATrans", "sceGsSyncPath", "vfunc", "DrawAll2DMes_P2", "FlushModel", "ClearTextureCache", "SeCtrlMain", 0 };
    double gm = 0, g3 = 0, g2 = 0, phase_sum = 0;
    int n = 0, cap = 0, i;
    ProfScope *s;
    ProfSite *st;
    double hz = (double)plat_clock_hz(), nt = (double)(to_tick - from_tick), ms_per = 1000.0 / hz / nt, win_ms;
    double sites_calls = 0, sites_ms = 0, sites_timed = 0, tot_top, tot_scope_self = 0;
    if (!done) { if (prof_active) { uint64_t tt = now(); flush_stack(tt); t_end = tt; prof_active = 0; nt = (double)(cur_tick - from_tick); ms_per = 1000.0 / hz / (nt > 0 ? nt : 1); done = 1; } else return -1; }
    win_ms = (double)(t_end - t_begin) * 1000.0 / hz;
    for (s = scopes; s; s = s->next) cap++;
    for (st = sites; st; st = st->next) cap++;
    cap += 2;
    rows = calloc((size_t)cap + 1, sizeof *rows);
    if (!rows) { fprintf(stderr, "prof: out of memory (%u bytes), report skipped\n", (unsigned)(((size_t)cap + 1) * sizeof *rows)); return -2; }
    for (s = scopes; s; s = s->next) {
        if (s == &calib_scope || !s->calls) continue;
        rows[n].name = s->name; rows[n].calls = (double)s->calls; rows[n].incl = (double)s->incl * ms_per; rows[n].self = (double)(int64_t)s->self * ms_per;
        rows[n].period = s->period; rows[n].timed = s->timed; n++;
        tot_scope_self += (double)(int64_t)s->self * ms_per;
    }
    for (st = sites; st; st = st->next) {
        double scaled = (double)st->ticks * (double)(site_mask + 1) * ms_per;
        sites_calls += (double)st->calls; sites_ms += scaled; sites_timed += (double)st->timed;
    }
    tot_top = (double)toplevel * ms_per;
    rows[n].name = "(vu0 inline-asm sites, all)"; rows[n].calls = sites_calls; rows[n].incl = sites_ms; rows[n].self = sites_ms; rows[n].period = site_mask + 1; n++;
    qsort(rows, (size_t)n, sizeof *rows, cmp_row);

    snprintf(path, sizeof path, "%s/profile.txt", dir);
    t = fopen(path, "w");
    snprintf(path, sizeof path, "%s/profile.csv", dir);
    c = fopen(path, "w");
    if (!t || !c) { if (t) fclose(t); if (c) fclose(c); free(rows); return -2; }
    fprintf(t, "Fatal Frame port: CPU profile, ticks %u..%u (%u ticks), clock %.0f Hz\n", (unsigned)from_tick, (unsigned)(from_tick + (uint32_t)nt), (unsigned)nt, hz);
    fprintf(t, "Window wall time %.2f ms = %.3f ms/tick. Sum of top-level scopes %.3f ms/tick (%.1f%% of the window); the remainder is not in any scope.\n",
            win_ms, win_ms / nt, tot_top, 100.0 * tot_top * nt / win_ms);
    fprintf(t, "Clock read cost subtracted per timed call: %llu ticks (%.3f us). Sampled scopes (period>1) are counted on every call and timed on one in N; their time is the sample scaled by N.\n",
            (unsigned long long)ovh, (double)ovh * 1e6 / hz);
    fprintf(t, "Hook lookups that matched no scope (instrumented but unlisted functions): %.1f/tick. Scope-stack mismatches: %llu.\n", (double)miss_calls / nt, (unsigned long long)mismatches);
    fprintf(t, "self = inclusive minus scoped children and timed inline-asm sites; %% of tick = self / window time per tick.\n\n");
    fprintf(t, "%-34s %10s %12s %12s %9s %6s\n", "scope", "calls/tick", "ms/tick incl", "ms/tick self", "% of tick", "timed");
    fprintf(c, "scope,calls_per_tick,ms_per_tick_incl,ms_per_tick_self,pct_of_tick,period\n");
    for (i = 0; i < n; i++) {
        Row *r = &rows[i];
        double pct = 100.0 * r->self * nt / win_ms;
        fprintf(t, "%-34s %10.1f %12.4f %12.4f %8.2f%% %s%u\n", r->name, r->calls / nt, r->incl, r->self, pct, r->period > 1 ? "1/" : "all", r->period > 1 ? r->period : 0);
        fprintf(c, "%s,%.2f,%.5f,%.5f,%.3f,%u\n", r->name, r->calls / nt, r->incl, r->self, pct, r->period);
    }
    fprintf(t, "\nInline-asm sites (software VU0): %.0f sites executed per tick, timed one in %u (%.0f timed). Time in sites: %.4f ms/tick (%.2f%% of tick), already removed from the self time of the scope that contains them.\n",
            sites_calls / nt, (unsigned)(site_mask + 1), sites_timed, sites_ms, 100.0 * sites_ms * nt / win_ms);
    for (s = scopes; s; s = s->next) {
        if (!strcmp(s->name, "GameMain")) gm = (double)s->incl * ms_per;
        else if (!strcmp(s->name, "gra3dDraw")) g3 = (double)s->incl * ms_per;
        else if (!strcmp(s->name, "gra2dDraw")) g2 = (double)s->incl * ms_per;
    }
    fprintf(t, "\nMain-loop phases (inclusive, ms/tick):\n");
    fprintf(c, "\nphase,ms_per_tick\n");
    {
        int k;
        for (k = 0; phases[k]; k++)
            for (s = scopes; s; s = s->next)
                if (!strcmp(s->name, phases[k])) { double v = (double)s->incl * ms_per; fprintf(t, "  %-24s %9.4f   %5.1f%%\n", s->name, v, 100.0 * v * nt / win_ms); fprintf(c, "%s,%.5f\n", s->name, v); phase_sum += v; }
    }
    fprintf(t, "  sum of phases            %9.4f   (window %.4f ms/tick; the difference is main-loop glue)\n", phase_sum, win_ms / nt);
    fprintf(t, "GameMain = %.4f ms/tick: gra3dDraw %.4f + gra2dDraw %.4f + rest of game logic %.4f\n", gm, g3, g2, gm - g3 - g2);
    fprintf(c, "GameMain_rest,%.5f\n", gm - g3 - g2);
    fprintf(t, "Closure: sum of all scope self times + asm sites = %.4f ms/tick = %.1f%% of the window time per tick\n", tot_scope_self + sites_ms, 100.0 * (tot_scope_self + sites_ms) * nt / win_ms);
    {
        double timed = sites_timed;
        for (s = scopes; s; s = s->next) if (s != &calib_scope) timed += (double)s->timed;
        fprintf(t, "Instrumentation cost estimate: %.0f timed scope/site calls per tick = %.0f clock reads, about %.3f ms/tick at %.3f us per read span (a lower bound: untimed hook calls, counters and lookups come on top; the compiled-out comparison is in the doc).\n",
                timed / nt, 2.0 * timed / nt, 2.0 * timed / nt * (double)ovh * 1000.0 / hz, (double)ovh * 1e6 / hz);
    }
    fprintf(t, "\nSoftware VU0 operations executed per tick (counted, not timed):\n");
    fprintf(c, "\nvu0_op,per_tick\n");
    for (i = 0; i < PROF_VU_N; i++) { fprintf(t, "  %-32s %12.1f\n", vu_name[i], (double)vu_snap[i] / nt); fprintf(c, "%s,%.2f\n", vu_name[i], (double)vu_snap[i] / nt); }
    fprintf(t, "\nTop inline-asm sites by estimated time (name = id from asm_sites.gen.h, e.g. sgsu_3):\n%-34s %10s %12s\n", "site", "calls/tick", "ms/tick");
    fprintf(c, "\nsite,calls_per_tick,ms_per_tick\n");
    {   /* selection of the 40 largest by timed ticks */
        int shown;
        for (shown = 0; shown < 40; shown++) {
            ProfSite *best = 0;
            for (st = sites; st; st = st->next) if (st->ticks != (uint64_t)-1 && (!best || st->ticks > best->ticks)) best = st;
            if (!best || !best->ticks) break;
            fprintf(t, "%-34s %10.1f %12.4f\n", best->name, (double)best->calls / nt, (double)best->ticks * (double)(site_mask + 1) * ms_per);
            fprintf(c, "%s,%.2f,%.5f\n", best->name, (double)best->calls / nt, (double)best->ticks * (double)(site_mask + 1) * ms_per);
            best->ticks = (uint64_t)-1;
        }
    }
    fprintf(t, "\nInstrumented but unlisted functions (address, calls/tick; resolve with tools/3ds/prof_resolve.py or nm):\n");
    {
        int shown, k;
        for (shown = 0; shown < 20; shown++) {
            int b = -1;
            for (k = 0; k < MT; k++) if (mt[k].fn && mt[k].n != (uint64_t)-1 && (b < 0 || mt[k].n > mt[b].n)) b = k;
            if (b < 0) break;
            fprintf(t, "  %p %10.1f\n", mt[b].fn, (double)mt[b].n / nt);
            fprintf(c, "unlisted,%p,%.2f\n", mt[b].fn, (double)mt[b].n / nt);
            mt[b].n = (uint64_t)-1;
        }
    }
    fprintf(t, "\nTotal self time of all scopes: %.3f ms/tick\n", tot_scope_self);
    fclose(t); fclose(c);
    free(rows);
    return 0;
}

/* optional extra: hook cost calibration, called by the platform after init */
static void prof_calibrate(void)
{
    uint64_t t0, t1;
    int i;
    void (*f)(void) = dummy_fn;
    prof_active = 1;
    t0 = now();
    for (i = 0; i < 2000; i++) { __cyg_profile_func_enter((void *)f, 0); __cyg_profile_func_exit((void *)f, 0); }
    t1 = now();
    prof_active = 0;
    calib_scope.calls = calib_scope.incl = calib_scope.self = calib_scope.timed = 0;
    fprintf(stderr, "prof: timed hook pair %.3f us, clock read span %.3f us\n", (double)(t1 - t0) * 1e6 / (double)plat_clock_hz() / 2000.0, (double)ovh * 1e6 / (double)plat_clock_hz());
}
#endif
