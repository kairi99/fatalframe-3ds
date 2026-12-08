/* Task 6.18: game-thread time split, see gt_prof.h. */
#include "gt_prof.h"
#include "platform.h"
#include "mprof.h"
#include "stall.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t gt_acc[GT_N + MP_NREG + MP_NRST];

uint64_t plat_clock_hz(void);

#define COLS (GT_N + GT_PH_N)
static uint16_t *g_tab;                             /* [GT_MAXT][COLS], 10 us units, saturating */
static uint64_t g_last[COLS];
static uint32_t g_nt;                               /* ticks stored */
static double g_read_us, g_pair_us;                 /* measured cost of one clock read and of one enter+leave */
static uint64_t g_total_acc[COLS];                  /* whole run, the ticks beyond GT_MAXT included */

static const char *const g_rname[GT_N] = {
#define X(id, txt) txt,
    GT_REGION_LIST(X)
#undef X
};
static const char *const g_pname[GT_PH_N] = {
#define X(n) #n,
    GT_PHASE_LIST(X)
#undef X
};
static const char *const g_rid[GT_N] = {
#define X(id, txt) #id,
    GT_REGION_LIST(X)
#undef X
};
const char *gt_name(int id) { return id < GT_N ? g_rname[id] : g_pname[id - GT_N]; }

void gt_init(void)
{
    uint64_t t0, t1, hz = plat_clock_hz();
    int i, o;
    if (gt_on) return;
    g_tab = (uint16_t *)(ALLOC_INJ("gt_prof.table") ? 0 : calloc((size_t)GT_MAXT * COLS, sizeof(uint16_t)));
    if (!g_tab) { ALLOC_FAIL("gt_prof.table", (size_t)GT_MAXT * COLS * sizeof(uint16_t)); return; }   /* the game-thread profile stays off */
    t0 = plat_clock();
    for (i = 0; i < 2000; i++) (void)plat_clock();
    t1 = plat_clock();
    g_read_us = (double)(t1 - t0) * 1e6 / (double)hz / 2000.0;
    gt_cur = GT_CODE; gt_t = plat_clock(); gt_on = 1;
    t0 = plat_clock();
    for (i = 0; i < 1000; i++) { o = gt_enter(GT_SORT); gt_leave(o); }
    t1 = plat_clock();
    g_pair_us = (double)(t1 - t0) * 1e6 / (double)hz / 1000.0;
    memset(gt_acc, 0, sizeof gt_acc); gt_calls = 0; gt_t = plat_clock(); gt_cur = GT_CODE;
}

void gt_phase(int ph, uint64_t t0)
{
    uint64_t n;
    if (!gt_on) return;
    n = plat_clock();
    gt_phacc[ph] += n - t0;
    if (tc_on) tc_phase(ph, t0, n);
}

void gt_tick(uint32_t i)
{
    uint64_t now, hz = plat_clock_hz();
    int c;
    if (!gt_on) return;
    if (st_on) st_gtick = i;
    now = plat_clock();
    if (tc_on) tc_tick(i, now);
    gt_acc[gt_cur] += now - gt_t; gt_t = now;
    for (c = 0; c < COLS; c++) {
        uint64_t a = c < GT_N ? gt_acc[c] : gt_phacc[c - GT_N], d = a - g_last[c];
        g_last[c] = a; g_total_acc[c] += d;
        if (i < GT_MAXT) {
            uint64_t u = d * 100000ull / hz;                /* 10 us units */
            g_tab[(size_t)i * COLS + c] = u > 65535 ? 65535 : (uint16_t)u;
        }
    }
    if (i < GT_MAXT && i + 1 > g_nt) g_nt = i + 1;
    if (mp_on) mp_tick_game(i);                          /* task 6.22 */
}

int gt_csv_header(char *buf, unsigned cap)
{
    int n = 0, c;
    for (c = 0; c < GT_N && (unsigned)n < cap; c++) n += snprintf(buf + n, cap - (unsigned)n, ",gt_%s_us", g_rid[c]);
    for (c = 0; c < GT_PH_N && (unsigned)n < cap; c++) n += snprintf(buf + n, cap - (unsigned)n, ",ph_%s_us", g_pname[c]);
    return n;
}

int gt_csv_row(char *buf, unsigned cap, uint32_t i)
{
    int n = 0, c;
    for (c = 0; c < COLS && (unsigned)n < cap; c++) n += snprintf(buf + n, cap - (unsigned)n, ",%u", g_tab && i < g_nt ? 10u * g_tab[(size_t)i * COLS + c] : 0u);
    return n;
}

void gt_report_cost(gt_emit_fn emit, uint32_t ticks)
{
    char l[320];
    if (!gt_on) { emit("game-thread split (task 6.18): off (gtprof=0)\n"); return; }
    snprintf(l, sizeof l, "game-thread split hook cost (task 6.18): one clock read %.3f us, one enter+leave %.3f us, %u hook calls over the run = %.1f per tick => about %.3f ms per tick inside the numbers (spread over the regions entered), table %u KiB\n",
             g_read_us, g_pair_us, (unsigned)gt_calls, ticks ? (double)gt_calls / ticks : 0.0, ticks ? (double)gt_calls * g_pair_us / 1000.0 / ticks : 0.0,
             (unsigned)((size_t)GT_MAXT * COLS * 2 / 1024));
    emit(l);
}

void gt_report(gt_emit_fn emit, uint32_t first, uint32_t last, const char *label)
{
    uint64_t sum[3][COLS];                                /* [0] all ticks, [1] even tick numbers, [2] odd */
    uint32_t cnt[3] = { 0, 0, 0 }, t;
    char l[240];
    int c;
    if (!g_tab) return;
    memset(sum, 0, sizeof sum);
    for (t = first; t <= last && t >= 1 && t - 1 < g_nt; t++) {
        int par = 1 + (int)(t & 1);                       /* tick number = row + 1 */
        cnt[0]++; cnt[par]++;
        for (c = 0; c < COLS; c++) { uint64_t v = 10ull * g_tab[(size_t)(t - 1) * COLS + c]; sum[0][c] += v; sum[par][c] += v; }
    }
    if (!cnt[0]) { snprintf(l, sizeof l, "game thread split, %s: no ticks\n", label); emit(l); return; }
    {
        double tot[3] = { 0, 0, 0 };
        int k;
        for (k = 0; k < 3; k++) { for (c = 0; c < GT_N; c++) tot[k] += (double)sum[k][c]; tot[k] = cnt[k] ? tot[k] / cnt[k] / 1000.0 : 0.0; }
        snprintf(l, sizeof l, "game thread split, %s (ticks %u..%u, %u ticks): total %.3f ms per tick (even ticks %.3f, odd ticks %.3f); ms per tick, exclusive parts:\n",
                 label, (unsigned)first, (unsigned)last, (unsigned)cnt[0], tot[0], tot[1], tot[2]);
        emit(l);
        for (c = 0; c < GT_N; c++) {
            double a = (double)sum[0][c] / cnt[0] / 1000.0, e = cnt[1] ? (double)sum[1][c] / cnt[1] / 1000.0 : 0, o = cnt[2] ? (double)sum[2][c] / cnt[2] / 1000.0 : 0;
            if (a < 0.0005) continue;
            snprintf(l, sizeof l, "    %-9s %7.3f  %5.1f %%  (even %7.3f, odd %7.3f)  %s\n", g_rid[c], a, tot[0] > 0 ? 100.0 * a / tot[0] : 0.0, e, o, g_rname[c]);
            emit(l);
        }
        emit("  main-loop steps, inclusive, ms per tick (even / odd):\n");
        for (c = GT_N; c < COLS; c++) {
            double a = (double)sum[0][c] / cnt[0] / 1000.0, e = cnt[1] ? (double)sum[1][c] / cnt[1] / 1000.0 : 0, o = cnt[2] ? (double)sum[2][c] / cnt[2] / 1000.0 : 0;
            if (a < 0.0005) continue;
            snprintf(l, sizeof l, "    %-18s %7.3f  (even %7.3f, odd %7.3f)\n", g_pname[c - GT_N], a, e, o);
            emit(l);
        }
    }
}
