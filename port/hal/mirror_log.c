/* Task 7.19: see mirror_log.h. Pure functions, no game headers. */
#include <stdio.h>
#include <string.h>
#include "mirror_log.h"

void mlog_reset(MlogBlk *b) { memset(b, 0, sizeof *b); }

unsigned mlog_room_idx(unsigned room)
{
    if (room < MLOG_ROOMS) return room;
    return room == 0xff ? MLOG_BAD : MLOG_OTHER;
}

void mlog_sample(MlogBlk *b, unsigned r0, unsigned r1, unsigned r2, unsigned msn, int live, int fight, int finder, int event)
{
    b->room[0][mlog_room_idx(r0)]++; b->room[1][mlog_room_idx(r1)]++; b->room[2][mlog_room_idx(r2)]++;
    if (!b->ticks || msn < b->msn_min) b->msn_min = msn;
    if (!b->ticks || msn > b->msn_max) b->msn_max = msn;
    b->ticks++;
    b->live += live != 0; b->fight += fight != 0; b->finder += finder != 0; b->event += event != 0;
}

int mlog_area(int x0, int x1, int y0, int y1, unsigned *area)
{
    if (x1 < x0 || y1 < y0) return 1;
    /* output pixels of the 400 x 240 picture; the same factors as port_mirror_gate (6.30) */
    *area = (unsigned)((double)(x1 - x0 + 1) * (double)(y1 - y0 + 1) * (400.0 / 640.0) * (240.0 / 224.0) + 0.5);
    return 0;
}

void mlog_pass(MlogBlk *b, int drawn, int x0, int x1, int y0, int y1)
{
    unsigned a = 0;
    b->passes++; b->passes_drawn += drawn != 0;
    if (mlog_area(x0, x1, y0, y1, &a)) b->empty++;
    else { b->area_sum += a; b->area_n++; }
}

void mlog_md(MlogBlk *b, uint64_t incl, uint64_t waits)
{
    b->md_clk += incl; b->md_wait += waits > incl ? incl : waits; b->md_n++;
}

/* "r23:380 r26:20 none:5": the three most frequent entries of a counter row, ticks in descending order; "-" when the row is empty */
static int fmt_rooms(char *o, size_t n, const unsigned *row)
{
    int len = 0, k;
    unsigned used[3] = { MLOG_NR, MLOG_NR, MLOG_NR };
    for (k = 0; k < 3; k++) {
        unsigned i, best = MLOG_NR, bv = 0;
        for (i = 0; i < MLOG_NR; i++) {
            if (row[i] > bv && i != used[0] && i != used[1]) { bv = row[i]; best = i; }
        }
        if (best == MLOG_NR) break;
        used[k] = best;
        if (best < MLOG_ROOMS) len += snprintf(o + len, n - (size_t)len, "%sr%u:%u", k ? " " : "", best, bv);
        else len += snprintf(o + len, n - (size_t)len, "%s%s:%u", k ? " " : "", best == MLOG_BAD ? "none" : "bad", bv);
        if ((size_t)len >= n) return (int)n - 1;
    }
    if (!len) len = snprintf(o, n, "-");
    return len;
}

int mlog_format(char *out, size_t n, const MlogBlk *b, unsigned f1, unsigned f2, unsigned t1, unsigned t2, uint64_t hz)
{
    char r[3][64];
    unsigned fr = f2 >= f1 ? f2 - f1 + 1 : 1;
    double ms_in = 0, ms_w = 0, apx = 0;
    char msn[24];
    int k;
    for (k = 0; k < 3; k++) fmt_rooms(r[k], sizeof r[k], b->room[k]);
    if (hz) { ms_in = (double)b->md_clk * 1000.0 / (double)hz / fr; ms_w = (double)b->md_wait * 1000.0 / (double)hz / fr; }
    if (b->area_n) apx = (double)b->area_sum / b->area_n;
    if (!b->ticks) snprintf(msn, sizeof msn, "-");
    else if (b->msn_min == b->msn_max) snprintf(msn, sizeof msn, "%u", b->msn_min);
    else snprintf(msn, sizeof msn, "%u-%u", b->msn_min, b->msn_max);
    return snprintf(out, n, "mirror: frames %u..%u: ticks %u..%u (%u sampled): room %s, display %s, player %s, mission %s, ticks live-ghost %u fight %u finder %u event %u, "
                    "passes %u (drawn %u), MirrorDraw %.2f ms per shown frame (%.2f of it blocked, %u calls), window px avg %.0f over %u, empty %u\n",
                    f1, f2, t1, t2, b->ticks, r[0], r[1], r[2], msn, b->live, b->fight, b->finder, b->event,
                    b->passes, b->passes_drawn, ms_in, ms_w, b->md_n, apx, b->area_n, b->empty);
}
