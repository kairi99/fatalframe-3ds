/* Task 6.26: stall clocks, see stall.h. Frame trigger, log lines, end-of-run table, heap wrappers, test-only delay injection. */
#include "stall.h"
#include "gt_prof.h"
#include "platform.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

StClk st_ck[2];
uintptr_t st_lo[2], st_hi[2];
uint64_t st_ctr[ST_C_N];
uint32_t st_inj_site;
uint32_t st_gtick;

uint64_t plat_clock_hz(void);

#define ST_PERIOD_MS 55.0      /* a shown frame longer than this writes a line */
#define ST_MAXLINES 400
static const char *const rn[ST_R_N] = {
#define X(id, t) #id,
    ST_R_LIST(X)
#undef X
};
static const char *const rt_[ST_R_N] = {
#define X(id, t) t,
    ST_R_LIST(X)
#undef X
};
static const char *const bn[ST_B_N] = {
#define X(id, t) #id,
    ST_B_LIST(X)
#undef X
};
static const char *const bt_[ST_B_N] = {
#define X(id, t) t,
    ST_B_LIST(X)
#undef X
};
static const char *const cn[ST_C_N] = { "convert", "convert_KB", "mesh_create", "upload", "upload_KB", "records", "bk_texture_create" };

static uint64_t g_hz, g_prev_now;
static double g_read_us;
static uint64_t pR[ST_NREG], pB[ST_NREG], pG[GT_N], pC[ST_C_N];
static uint32_t pRn[ST_NREG], pBn[ST_NREG];
static volatile uint32_t g_rtick, g_have_prev;
static uint32_t g_frames, g_stalls, g_lines, g_over;
static uint64_t g_run_Rn, g_run_Bn;
static uint64_t g_lastR[ST_NREG], g_lastB[ST_NREG];       /* task 6.97: whole-run totals of the last frame snapshot, printed by st_report */
static uint32_t g_lastRn[ST_NREG], g_lastBn[ST_NREG];
static double g_max_other_r, g_max_other_b;
#define NCAUSE (ST_R_N + ST_B_N + GT_N)
static uint32_t g_cause_n[NCAUSE];
static double g_cause_ms[NCAUSE];
static struct { uint32_t site; uint32_t ms, every, after, n; } g_inj;

static const char *cause_name(int k, char *b, size_t cap)
{
    if (k < GT_N) snprintf(b, cap, "game:%s", gt_name(k));
    else if (k < GT_N + ST_R_N) snprintf(b, cap, "render:%s", rn[k - GT_N]);
    else snprintf(b, cap, "backend:%s", bn[k - GT_N - ST_R_N]);
    return b;
}

static uint64_t rd64(const volatile uint64_t *p) { uint64_t a, b; int i = 0; do { a = *p; b = *p; } while (a != b && ++i < 4); return b; }
/* the running region of another thread and the time it was entered, read as a consistent pair (the owner moves both at every hook) */
static void live(const volatile int *cur, const volatile uint64_t *t, int *c, uint64_t *tt)
{
    int i;
    for (i = 0; i < 6; i++) { *c = *cur; *tt = rd64(t); if (*c == *cur && *tt == rd64(t)) break; }
}
static uint64_t dlt(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

/* one thread's clock at time `now`, the running region included (read from another thread: a torn read of the running region is possible and only costs accuracy) */
static void snap_ck(int th, uint64_t now, uint64_t *acc, uint32_t *cnt)
{
    StClk *c = &st_ck[th];
    int cur, k, n = th ? ST_B_N : ST_R_N;
    uint64_t t;
    for (k = 0; k < n; k++) { acc[k] = rd64(&c->acc[k]); cnt[k] = c->cnt[k]; }
    live(&c->cur, &c->t, &cur, &t);
    if (cur >= 0 && cur < n && now > t) acc[cur] += now - t;
}

void st_inject_do(uint32_t site)
{
    if (g_inj.site != site) return;
    if (++g_inj.n <= g_inj.after || (g_inj.n - g_inj.after - 1) % g_inj.every) return;
    plat_sleep_us(g_inj.ms * 1000u);
}

void st_thread_bounds(int th, const void *near_sp, size_t stack)
{
    StClk *c;
    uintptr_t base = (uintptr_t)near_sp + 256u;
    if (!st_on || th < 0 || th > 1) return;
    c = &st_ck[th];
    c->cur = 0; c->t = plat_clock();
    st_lo[th] = base - stack; st_hi[th] = base;
}

void st_tick_note(uint32_t t) { g_rtick = t; }

void st_init(int level)
{
    uint64_t t0, t1;
    int i;
    const char *e;
    if (st_on || level <= 0) return;
    if (!gt_on) { fprintf(stderr, "stall: needs the game-thread split (gtprof=1): off\n"); return; }
    g_hz = plat_clock_hz();
    t0 = plat_clock();
    for (i = 0; i < 2000; i++) (void)plat_clock();
    t1 = plat_clock();
    g_read_us = (double)(t1 - t0) * 1e6 / (double)g_hz / 2000.0;
    if ((e = getenv("ZERO_STALL_INJECT")) != NULL) {            /* test only: site:ms[:every[:after]] */
        char nm[16];
        unsigned ms = 0, ev = 1, af = 0;
        if (sscanf(e, "%15[a-z]:%u:%u:%u", nm, &ms, &ev, &af) >= 2) {
            g_inj.site = !strcmp(nm, "texconv") ? ST_INJ_TEXCONV : !strcmp(nm, "upcmp") ? ST_INJ_UPCMP : !strcmp(nm, "bktex") ? ST_INJ_BKTEX : 0;
            g_inj.ms = ms; g_inj.every = ev ? ev : 1; g_inj.after = af;
            st_inj_site = g_inj.site;
            fprintf(stderr, "stall: TEST delay injected: site %s, %u ms every %u calls after %u\n", nm, ms, g_inj.every, af);
        }
    }
    g_prev_now = 0;
    st_on = 1;
}

/* append to a line buffer, clamped: the position never passes the end (a line is cut, never overrun) */
static size_t catf(char *b, size_t cap, size_t n, const char *fmt, ...)
{
    va_list ap;
    int r;
    if (n + 1 >= cap) return n;
    va_start(ap, fmt); r = vsnprintf(b + n, cap - n, fmt, ap); va_end(ap);
    if (r < 0) return n;
    return (size_t)r >= cap - n ? cap - 1 : n + (size_t)r;
}
static double msv(uint64_t tk) { return (double)tk * 1000.0 / (double)g_hz; }

static size_t addr(char *b, size_t cap, size_t n, const uint64_t *d, const uint32_t *dn, int cnt, int th, double period_ms, int skip)
{
    int k;
    for (k = 0; k < cnt; k++) {
        double m = msv(d[k]);
        const char *nm = th ? bn[k] : rn[k];
        int heap = th ? (k == ST_B_HEAP_ALLOC || k == ST_B_HEAP_FREE) : (k == ST_R_HEAP_ALLOC || k == ST_R_HEAP_FREE);
        if (k == skip || (m < 0.2 && !heap) || (heap && !dn[k])) continue;
        n = catf(b, cap, n, heap ? " %s %.1f/%un" : " %s %.1f", nm, m, (unsigned)dn[k]);
    }
    (void)period_ms;
    return n;
}

void st_frame_end(void)
{
    uint64_t now, R[ST_NREG], B[ST_NREG], G[GT_N], C[ST_C_N], dR[ST_NREG], dB[ST_NREG], dG[GT_N];
    uint32_t Rn[ST_NREG], Bn[ST_NREG], dRn[ST_NREG], dBn[ST_NREG];
    double period;
    int k;
    if (!st_on || !st_hi[0] || !st_hi[1]) return;
    now = plat_clock();
    snap_ck(0, now, R, Rn); snap_ck(1, now, B, Bn);
    {
        int gc; uint64_t gtt;
        live(&gt_cur, &gt_t, &gc, &gtt);
        for (k = 0; k < GT_N; k++) G[k] = rd64(&gt_acc[k]);
        if (now > gtt && gc >= 0 && gc < GT_N) G[gc] += now - gtt;
    }
    for (k = 0; k < ST_C_N; k++) C[k] = rd64(&st_ctr[k]);
    if (!g_have_prev) goto keep;
    period = msv(now - g_prev_now);
    g_frames++;
    if (period > ST_PERIOD_MS) {
        char line[1000], nm[48], best[96];
        size_t n = 0;
        double work = 0, wf, wr, ws, wd, wb, wrb, wo, wp, bestv = 0, ro, bo, pm;
        int bi = -1;
        double cand[NCAUSE];
        for (k = 0; k < ST_R_N; k++) { dR[k] = dlt(R[k], pR[k]); dRn[k] = Rn[k] - pRn[k]; }
        for (k = 0; k < ST_B_N; k++) { dB[k] = dlt(B[k], pB[k]); dBn[k] = Bn[k] - pBn[k]; }
        for (k = 0; k < GT_N; k++) { dG[k] = dlt(G[k], pG[k]); }
        memset(cand, 0, sizeof cand);
        for (k = 0; k < GT_N; k++) {
            int w = k == GT_W_FREE || k == GT_W_RING || k == GT_W_SKIN || k == GT_W_DRAIN || k == GT_W_BIG || k == GT_W_RB || k == GT_W_OTHER || k == GT_PACE;
            if (!w) { work += msv(dG[k]); cand[k] = msv(dG[k]); }
        }
        wf = msv(dG[GT_W_FREE]); wr = msv(dG[GT_W_RING]); ws = msv(dG[GT_W_SKIN]); wd = msv(dG[GT_W_DRAIN]); wb = msv(dG[GT_W_BIG]); wrb = msv(dG[GT_W_RB]); wo = msv(dG[GT_W_OTHER]); wp = msv(dG[GT_PACE]);
        for (k = 0; k < ST_R_N; k++) if (k != ST_R_W_EMPTY) cand[GT_N + k] = msv(dR[k]);
        for (k = 0; k < ST_B_N; k++) if (k != ST_B_IDLE && k != ST_B_W_PACE && k != ST_B_W_VBLANK) cand[GT_N + ST_R_N + k] = msv(dB[k]);
        for (k = 0; k < NCAUSE; k++) if (cand[k] > bestv) { bestv = cand[k]; bi = k; }
        ro = msv(dR[ST_R_OTHER]) * 100.0 / period; bo = msv(dB[ST_B_OTHER]) * 100.0 / period;
        pm = period;
        g_stalls++;
        if (ro > g_max_other_r) g_max_other_r = ro;
        if (bo > g_max_other_b) g_max_other_b = bo;
        if (bi >= 0) { g_cause_n[bi]++; g_cause_ms[bi] += pm; }
        if (g_lines < ST_MAXLINES) {
            g_lines++;
            cause_name(bi < 0 ? 0 : bi, best, sizeof best);
            n = catf(line, sizeof line, 0, "stall: tick g=%u r=%u period %.1f ms cause %s %.1f | G work %.1f wait free %.1f ring %.1f skin %.1f drain %.1f big %.1f rb %.1f other %.1f pace %.1f",
                     (unsigned)st_gtick, (unsigned)g_rtick, period, best, bestv, work, wf, wr, ws, wd, wb, wrb, wo, wp);
            n = catf(line, sizeof line, n, " | n: convert %u (%u KB) mesh %u upload %u (%u KB) rec %u bktex %u", (unsigned)(C[ST_C_TEXCONV] - pC[ST_C_TEXCONV]), (unsigned)(C[ST_C_TEXCONV_KB] - pC[ST_C_TEXCONV_KB]),
                     (unsigned)(C[ST_C_MESHC] - pC[ST_C_MESHC]), (unsigned)(C[ST_C_UPLOAD] - pC[ST_C_UPLOAD]), (unsigned)(C[ST_C_UPLOAD_KB] - pC[ST_C_UPLOAD_KB]), (unsigned)(C[ST_C_REC] - pC[ST_C_REC]),
                     (unsigned)(C[ST_C_BTEXC] - pC[ST_C_BTEXC]));
            n = catf(line, sizeof line, n, " | R(ms, other %.1f%%)", ro);
            n = addr(line, sizeof line, n, dR, dRn, ST_R_N, 0, period, -1);
            n = catf(line, sizeof line, n, " | B(ms, other %.1f%%)", bo);
            n = addr(line, sizeof line, n, dB, dBn, ST_B_N, 1, period, -1);
            line[n < sizeof line - 2 ? n : sizeof line - 2] = '\n'; line[(n < sizeof line - 2 ? n : sizeof line - 2) + 1] = 0;      /* 1,000 bytes at most: plat_log's buffer is 1,024 */
            plat_log("%s", line);
        } else g_over++;
        (void)nm; (void)work;
    }
    for (k = 0; k < ST_R_N; k++) g_run_Rn += Rn[k] - pRn[k];
    for (k = 0; k < ST_B_N; k++) g_run_Bn += Bn[k] - pBn[k];
keep:
    memcpy(g_lastR, R, sizeof g_lastR); memcpy(g_lastB, B, sizeof g_lastB); memcpy(g_lastRn, Rn, sizeof g_lastRn); memcpy(g_lastBn, Bn, sizeof g_lastBn);
    memcpy(pR, R, sizeof pR); memcpy(pB, B, sizeof pB); memcpy(pG, G, sizeof pG); memcpy(pC, C, sizeof pC);
    memcpy(pRn, Rn, sizeof pRn); memcpy(pBn, Bn, sizeof pBn);
    g_prev_now = now; g_have_prev = 1;
}

void st_report(st_emit_fn emit)
{
    char b[400], nm[96];
    int k, order[NCAUSE], n = 0, i, j;
    if (!st_on) { emit("stall clocks (task 6.26): off (stall=0)\n"); return; }
    snprintf(b, sizeof b, "stall clocks (task 6.26): %u shown frames, %u over %.0f ms (%u lines written, %u not written: cap %d); worst unattributed share of a stalled frame: render thread %.1f %%, backend thread %.1f %% (acceptance: under 5 %%)\n",
             (unsigned)g_frames, (unsigned)g_stalls, ST_PERIOD_MS, (unsigned)g_lines, (unsigned)g_over, ST_MAXLINES, g_max_other_r, g_max_other_b);
    emit(b);
    for (k = 0; k < NCAUSE; k++) if (g_cause_n[k]) order[n++] = k;
    for (i = 0; i < n; i++) for (j = i + 1; j < n; j++) if (g_cause_ms[order[j]] > g_cause_ms[order[i]]) { int t = order[i]; order[i] = order[j]; order[j] = t; }
    emit("stalls by dominant cause (the clock with most time in the frame, idle and pace waits excluded): cause, frames, total period ms\n");
    for (i = 0; i < n; i++) { snprintf(b, sizeof b, "    %-28s %5u %10.1f\n", cause_name(order[i], nm, sizeof nm), (unsigned)g_cause_n[order[i]], g_cause_ms[order[i]]); emit(b); }
    snprintf(b, sizeof b, "stall clock cost: one clock read %.3f us, hook calls over the run: render thread %llu, backend thread %llu = %.1f + %.1f per shown frame => about %.0f us + %.0f us per frame (2 reads per hook)\n", g_read_us,
             (unsigned long long)g_run_Rn, (unsigned long long)g_run_Bn, g_frames ? (double)g_run_Rn / g_frames : 0.0, g_frames ? (double)g_run_Bn / g_frames : 0.0,
             g_frames ? (double)g_run_Rn / g_frames * 2.0 * g_read_us : 0.0, g_frames ? (double)g_run_Bn / g_frames * 2.0 * g_read_us : 0.0);
    emit(b);
    emit("stall totals (task 6.97, whole run, ms and hook calls; regions over 0.5 ms):\n");
    for (k = 0; k < ST_R_N; k++) if (msv(g_lastR[k]) >= 0.5) { snprintf(b, sizeof b, "    render %-10s %10.1f ms %10u calls\n", rn[k], msv(g_lastR[k]), (unsigned)g_lastRn[k]); emit(b); }
    for (k = 0; k < ST_B_N; k++) if (msv(g_lastB[k]) >= 0.5) { snprintf(b, sizeof b, "    backend %-10s %10.1f ms %10u calls\n", bn[k], msv(g_lastB[k]), (unsigned)g_lastBn[k]); emit(b); }
    (void)rt_; (void)bt_; (void)cn;
}

#ifndef PORT_HEAPCENSUS   /* task 6.52: hal/heapcensus.c has its own wrappers */
/* ---- heap wrappers (linked with -Wl,--wrap=malloc,... in the Linux and 3DS executables) ---- */
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
/* task 6.27: an allocation that returns NULL is logged (first 12, with the size, the caller's address for addr2line, and the heap state); the result is unchanged. The 3DS heap was seen within 0.3 MiB of its end
 * at the finder change of player6k (docs/phase6/6.27-native3-loss.md), and a NULL that the caller does not check ends the process without a message. */
static void mem_fail(const char *what, size_t n, void *caller)
{
    static unsigned cnt;
    static volatile int busy;                                    /* plat_log may allocate: a failure inside it must not come back here (the log lock is not recursive) */
    if (busy) return;
    busy = 1;
    if (cnt++ < 12) plat_log("MEMORY: %s(%u bytes) returned NULL, caller %p (failure %u)\n", what, (unsigned)n, caller, cnt);
    busy = 0;
}
void *__wrap_malloc(size_t n) __attribute__((noinline));
void *__wrap_malloc(size_t n) { int s; void *p; if (!st_on) { p = __real_malloc(n); if (!p && n) mem_fail("malloc", n, __builtin_return_address(0)); return p; } s = st_in(ST_R_HEAP_ALLOC, ST_B_HEAP_ALLOC); p = __real_malloc(n); st_out(s); if (!p && n) mem_fail("malloc", n, __builtin_return_address(0)); return p; }
void *__wrap_calloc(size_t a, size_t n) __attribute__((noinline));
void *__wrap_calloc(size_t a, size_t n) { int s; void *p; if (!st_on) { p = __real_calloc(a, n); if (!p && a && n) mem_fail("calloc", a * n, __builtin_return_address(0)); return p; } s = st_in(ST_R_HEAP_ALLOC, ST_B_HEAP_ALLOC); p = __real_calloc(a, n); st_out(s); if (!p && a && n) mem_fail("calloc", a * n, __builtin_return_address(0)); return p; }
void *__wrap_realloc(void *q, size_t n) __attribute__((noinline));
void *__wrap_realloc(void *q, size_t n) { int s; void *p; if (!st_on) { p = __real_realloc(q, n); if (!p && n) mem_fail("realloc", n, __builtin_return_address(0)); return p; } s = st_in(ST_R_HEAP_ALLOC, ST_B_HEAP_ALLOC); p = __real_realloc(q, n); st_out(s); if (!p && n) mem_fail("realloc", n, __builtin_return_address(0)); return p; }
void __wrap_free(void *q) { int s; if (!st_on) { __real_free(q); return; } s = st_in(ST_R_HEAP_FREE, ST_B_HEAP_FREE); __real_free(q); st_out(s); }
#ifdef __3DS__
void *__real_linearAlloc(size_t);
void *__real_linearMemAlign(size_t, size_t);
void __real_linearFree(void *);
/* Task 6.89: every live linear block (pointer, size, caller) in a small table, so that the movie player can name what still holds the linear heap after the purge (lincensus_dump, console p15: 1311 KiB
 * unaccounted for). Cost: one spin lock and a hash probe per linearAlloc / linearFree (none is in a per-frame path). Blocks past LC_N are counted in lc_lost only. */
#define LC_N 8192u
typedef struct { void *p; uint32_t n; void *caller; } LcEnt;
static LcEnt lc[LC_N];
static volatile int lc_lock;
static uint32_t lc_lost;
static void lc_add(void *p, size_t n, void *caller)
{
    uint32_t h = ((uintptr_t)p >> 7) * 2654435761u, i;
    if (!p) return;
    while (__sync_lock_test_and_set(&lc_lock, 1)) {}
    for (i = 0; i < LC_N; i++) { LcEnt *e = &lc[(h + i) % LC_N]; if (!e->p || e->p == (void *)1) { e->p = p; e->n = (uint32_t)n; e->caller = caller; break; } }
    if (i == LC_N) lc_lost++;
    __sync_lock_release(&lc_lock);
}
static void lc_del(void *p)
{
    uint32_t h = ((uintptr_t)p >> 7) * 2654435761u, i;
    if (!p) return;
    while (__sync_lock_test_and_set(&lc_lock, 1)) {}
    for (i = 0; i < LC_N; i++) { LcEnt *e = &lc[(h + i) % LC_N]; if (e->p == p) { e->p = (void *)1; break; } if (!e->p) break; }
    __sync_lock_release(&lc_lock);
}
/* live linear blocks grouped by caller (resolve the addresses with addr2line on zero3ds.elf): count and KiB per caller, the 12 largest groups */
void lincensus_dump(const char *when)
{
    static struct { void *c; uint32_t n, kib; } g[48];
    uint32_t i, j, ng = 0, tot = 0, cnt = 0;
    while (__sync_lock_test_and_set(&lc_lock, 1)) {}
    for (i = 0; i < LC_N; i++) {
        LcEnt *e = &lc[i];
        if (e->p <= (void *)1) continue;
        tot += e->n; cnt++;
        for (j = 0; j < ng && g[j].c != e->caller; j++) ;
        if (j == ng && ng < 48) { g[ng].c = e->caller; g[ng].n = g[ng].kib = 0; ng++; }
        if (j < ng) { g[j].n++; g[j].kib += e->n; }
    }
    __sync_lock_release(&lc_lock);
    plat_log("linear census (%s): %u live blocks, %u KiB, %u not tracked; by caller (bytes in KiB, rounded down per group):\n", when, (unsigned)cnt, (unsigned)(tot / 1024), (unsigned)lc_lost);
    for (j = 0; j < ng; j++) plat_log("linear census:   caller %p: %u blocks, %u KiB\n", g[j].c, (unsigned)g[j].n, (unsigned)(g[j].kib / 1024));
}
void *__wrap_linearAlloc(size_t n) { int s; void *p; if (!st_on) p = __real_linearAlloc(n); else { s = st_in(ST_R_HEAP_ALLOC, ST_B_HEAP_ALLOC); p = __real_linearAlloc(n); st_out(s); } lc_add(p, n, __builtin_return_address(0)); return p; }
void *__wrap_linearMemAlign(size_t n, size_t a) { int s; void *p; if (!st_on) p = __real_linearMemAlign(n, a); else { s = st_in(ST_R_HEAP_ALLOC, ST_B_HEAP_ALLOC); p = __real_linearMemAlign(n, a); st_out(s); } lc_add(p, n, __builtin_return_address(0)); return p; }
void __wrap_linearFree(void *q) { int s; lc_del(q); if (!st_on) { __real_linearFree(q); return; } s = st_in(ST_R_HEAP_FREE, ST_B_HEAP_FREE); __real_linearFree(q); st_out(s); }
#endif
#endif
