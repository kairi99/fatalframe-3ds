/* Task 6.73: console clock of the build tick, see tickclock.h. The game thread writes the tick table, the render side and the backend thread
 * one array each (single writer each, no locks); the summary is computed at exit from the raw stamps. */
#include "tickclock.h"
#include "gt_prof.h"
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t plat_clock_hz(void);

typedef struct { uint64_t start, end, sa, sb, ha, hb, fa, fb, sacc; } TT;   /* sa/sb: first entry / last leave of SORT, ha/hb of SHADOW, fa/fb FlushModel; sacc: time in SORT */
typedef struct { uint64_t s, e; } Iv;
#define MAXW 1100u
#define RCAP 3072u
#define KCAP 6144u
static TT *g_t, cur;
static Iv *g_r, *g_k;
static uint32_t g_a = 6654, g_b = 7190, g_rn, g_kn, g_rovf, g_kovf;
static uint64_t g_last, sin_t, hin_t;
static double *g_scr;                                  /* 4 x MAXW scratch of tc_report (heap, not bss: zero cost when the key is off) */
static volatile int g_rec;

void tc_init(void)
{
    const char *e = getenv("ZERO_TICKCLOCK"), *w = getenv("ZERO_TICKCLOCK_WIN");
    if (!e || !atoi(e) || tc_on) return;
    if (w) { unsigned a, b; if (sscanf(w, "%u-%u", &a, &b) == 2 && b >= a && b - a < MAXW) { g_a = a; g_b = b; } else plat_log("tickclock: bad ZERO_TICKCLOCK_WIN '%s', using %u-%u\n", w, g_a, g_b); }
    g_t = (TT *)calloc(g_b - g_a + 1, sizeof *g_t); g_r = (Iv *)calloc(RCAP, sizeof *g_r); g_k = (Iv *)calloc(KCAP, sizeof *g_k);
    g_scr = (double *)calloc(4u * MAXW, sizeof *g_scr);
    if (!g_t || !g_r || !g_k || !g_scr || !gt_on) { plat_log("tickclock: off (no memory or no game-thread split)\n"); free(g_t); free(g_r); free(g_k); free(g_scr); g_t = 0; g_r = g_k = 0; g_scr = 0; return; }
    tc_on = 1;
}

void tc_reg(int from, int to, uint64_t n)
{
    if (to == GT_SORT && from != GT_SORT) { if (!cur.sa) cur.sa = n; sin_t = n; }
    else if (from == GT_SORT && to != GT_SORT) { cur.sb = n; cur.sacc += n - sin_t; }
    if (to == GT_SHADOW && from != GT_SHADOW) { if (!cur.ha) cur.ha = n; hin_t = n; }
    else if (from == GT_SHADOW && to != GT_SHADOW) { cur.hb = n; (void)hin_t; }
}

void tc_phase(int ph, uint64_t t0, uint64_t n)
{
    if (ph != GT_PH_FlushModel) return;
    if (!cur.fa) cur.fa = t0;
    cur.fb = n;
}

void tc_tick(uint32_t i, uint64_t now)
{
    if (i >= g_a && i <= g_b) { TT *t = &g_t[i - g_a]; *t = cur; t->start = g_last; t->end = now; }
    memset(&cur, 0, sizeof cur); g_last = now;
    g_rec = i + 2 >= g_a && i <= g_b;                /* the interval i + 1 is in the window, or the one before it (records run across the boundary) */
}

void tc_rec(uint64_t t0, uint64_t t1)
{
    if (!g_rec) return;
    if (g_rn < RCAP) { g_r[g_rn].s = t0; g_r[g_rn++].e = t1; } else g_rovf++;
}

void tc_bk(uint64_t t0, uint64_t t1)
{
    if (!g_rec || (t1 - t0) * 5000u < plat_clock_hz()) return;     /* under 0.2 ms: not recorded */
    if (g_kn < KCAP) { g_k[g_kn].s = t0; g_k[g_kn++].e = t1; } else g_kovf++;
}

/* total length of the intervals of v[0..n) (sorted) inside [S, E] */
static uint64_t overlap(const Iv *v, uint32_t n, uint64_t S, uint64_t E)
{
    uint32_t lo = 0, hi = n;
    uint64_t sum = 0;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (v[m].e <= S) lo = m + 1; else hi = m; }
    for (; lo < n && v[lo].s < E; lo++) { uint64_t a = v[lo].s > S ? v[lo].s : S, b = v[lo].e < E ? v[lo].e : E; if (b > a) sum += b - a; }
    return sum;
}
/* end of the last interval that starts before E (0 if none) */
static uint64_t last_end(const Iv *v, uint32_t n, uint64_t E)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (v[m].s < E) lo = m + 1; else hi = m; }
    return lo ? v[lo - 1].e : 0;
}
/* idle time (ms) of the core in [S, min(E, S + len)] (len in clock ticks) */
static double idle(const Iv *v, uint32_t n, uint64_t S, uint64_t E, double len)
{
    uint64_t e = S + (uint64_t)len < E ? S + (uint64_t)len : E;
    return (double)((e - S) - overlap(v, n, S, e)) * (1000.0 / (double)plat_clock_hz());
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double pct(double *v, uint32_t n, int p) { return n ? v[(size_t)(n - 1) * (size_t)p / 100u] : 0; }
static void stat(const char *what, double *v, uint32_t n)
{
    qsort(v, n, sizeof *v, cmpd);
    plat_log("tickclock: %-42s median %7.2f  p10 %7.2f  p90 %7.2f ms\n", what, pct(v, n, 50), pct(v, n, 10), pct(v, n, 90));
}

void tc_report(void)
{
    double *v = g_scr, *x = v + MAXW, *o2 = x + MAXW, *o3 = o2 + MAXW;
    uint32_t bt[MAXW];
    uint32_t i, n = g_b - g_a + 1, nb = 0, k;
    double ms = 1000.0 / (double)plat_clock_hz(), thr;
    if (!tc_on) return;
    tc_on = 0; g_rec = 0;                                    /* stop the recorders; the summary reads what they stored */
    for (i = 0; i < n; i++) v[i] = g_t[i].end && g_t[i].start ? (double)g_t[i].sacc * ms : 0;
    memcpy(x, v, n * sizeof *x); qsort(x, n, sizeof *x, cmpd);
    thr = pct(x, n, 90) * 0.5;                               /* build tick: SORT time at least half of the p90 (about 10 ms against 0.5 ms in the other tick) */
    for (i = 0; i < n; i++) if (v[i] > 0 && v[i] >= thr && g_t[i].sa) bt[nb++] = i;
    plat_log("tickclock: window %u-%u, %u build ticks (SORT >= %.2f ms), %u render records (%u lost), %u backend intervals >= 0.2 ms (%u lost); all times in ms from the clock of the console\n", g_a, g_b, nb, thr, g_rn, g_rovf, g_kn, g_kovf);
    if (!nb) return;
#define COL(name, expr) do { for (k = 0; k < nb; k++) { const TT *t = &g_t[bt[k]]; (void)t; v[k] = (expr); } stat(name, v, nb); } while (0)
    COL("build tick length", (double)(t->end - t->start) * ms);
    COL("SORT first start, from tick start", (double)(t->sa - t->start) * ms);
    COL("SORT time (sum)", (double)t->sacc * ms);
    COL("SHADOW first start, from tick start", t->ha ? (double)(t->ha - t->start) * ms : 0);
    COL("window [SORT start, tick end]", (double)(t->end - t->sa) * ms);
    COL("IDLE core 2 in the window", (double)((t->end - t->sa) - overlap(g_r, g_rn, t->sa, t->end)) * ms);
    COL("IDLE core 3 in the window", (double)((t->end - t->sa) - overlap(g_k, g_kn, t->sa, t->end)) * ms);
    COL("IDLE core 2, first 4 ms after SORT start", idle(g_r, g_rn, t->sa, t->end, 4.0 / ms));
    COL("IDLE core 3, first 4 ms after SORT start", idle(g_k, g_kn, t->sa, t->end, 4.0 / ms));
    COL("render busy in the window", (double)overlap(g_r, g_rn, t->sa, t->end) * ms);
    COL("backend busy in the window", (double)overlap(g_k, g_kn, t->sa, t->end) * ms);
    for (k = 0; k < nb; k++) { const TT *t = &g_t[bt[k]]; uint64_t r = last_end(g_r, g_rn, t->end), b = last_end(g_k, g_kn, t->end); o2[k] = r > t->start ? (double)(r - t->start) * ms : 0; o3[k] = b > t->start ? (double)(b - t->start) * ms : 0; }
    stat("render thread idle from (tick start)", o2, nb);
    stat("backend idle from (tick start)", o3, nb);
    plat_log("tickclock: raw samples (ms from tick start; len, SORT start/sum, SHADOW start/end, Flush start/end, idle2, idle3, render idle from, backend idle from):\n");
    for (k = 0; k < 20 && k < nb; k++) {
        uint32_t j = bt[nb <= 20 ? k : (size_t)k * (nb - 1) / 19];
        const TT *t = &g_t[j];
        uint64_t S = t->sa, E = t->end, T = t->start, r = last_end(g_r, g_rn, E), b = last_end(g_k, g_kn, E);
        plat_log("tickclock: t%u len %5.2f sort %5.2f/%5.2f shad %5.2f-%5.2f flush %5.2f-%5.2f idle2 %5.2f idle3 %5.2f off2 %5.2f off3 %5.2f\n", g_a + j, (double)(E - T) * ms, (double)(S - T) * ms, (double)t->sacc * ms,
                t->ha ? (double)(t->ha - T) * ms : 0, t->hb ? (double)(t->hb - T) * ms : 0, t->fa ? (double)(t->fa - T) * ms : 0, t->fb ? (double)(t->fb - T) * ms : 0,
                (double)((E - S) - overlap(g_r, g_rn, S, E)) * ms, (double)((E - S) - overlap(g_k, g_kn, S, E)) * ms, r > T ? (double)(r - T) * ms : 0, b > T ? (double)(b - T) * ms : 0);
    }
}
