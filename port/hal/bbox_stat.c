/* Task 6.23 (deliverable A): counters of the CheckBoundingBox fast path (port/compat/port_bbox.h) and the report of the cross-check build. */
#include <stdio.h>
#include <stdlib.h>
unsigned port_bbox_cnt[8];       /* 0 calls, 1 fast path taken, 2 refused by a guard, 3 not tried (scissor flag / BoundClip variant), 4 cross-checked, 5 mismatches */
unsigned port_bbox_why[16];
unsigned port_bbox_force, port_bbox_force_n;
unsigned port_bbox_hist[3][256];
static unsigned nrep;
void port_bbox_mismatch(const char *what, int a, int b)
{
    port_bbox_cnt[5]++;
    if (nrep++ < 10)
        fprintf(stderr, "BBOX CROSS-CHECK MISMATCH (%s): fast %d, old %d\n", what, a, b);
}
static void report(void)
{
    (void)0;
    if (port_bbox_cnt[0] && (port_bbox_cnt[4] || getenv("ZERO_BBOX_STATS")))
        fprintf(stderr, "task 6.23 bbox: calls %u, fast path %u, refused by a guard %u, not tried %u, cross-checked %u, MISMATCHES %u\n", port_bbox_cnt[0], port_bbox_cnt[1], port_bbox_cnt[2], port_bbox_cnt[3], port_bbox_cnt[4], port_bbox_cnt[5]);
    if (getenv("ZERO_BBOX_STATS")) { int i; for (i = 1; i < 16; i++) fprintf(stderr, " why%d=%u", i, port_bbox_why[i]); { int k, e; for (k = 0; k < 3; k++) { fprintf(stderr, "\n hist m%d:", k); for (e = 0; e < 256; e++) if (port_bbox_hist[k][e]) fprintf(stderr, " exp%d:%u", e - 127, port_bbox_hist[k][e]); } } fprintf(stderr, " wscissor=%u noclipv=%u\n", port_bbox_cnt[6], port_bbox_cnt[7]); }
}
__attribute__((constructor)) static void init(void) { const char *e = getenv("ZERO_BBOX_TESTREFUSE"); if (e) port_bbox_force = (unsigned)atoi(e); atexit(report); }

#ifdef PORT_BBOX_DUMP
void port_bbox_dump(const void *rec)
{
    static FILE *f; static unsigned n, from = 0, lim = 8000; static int init;
    if (!init) {
        const char *e = getenv("ZERO_BBOX_DUMP");
        init = 1;
        if (e) f = fopen(e, "wb");
        if (getenv("ZERO_BBOX_DUMP_FROM")) from = (unsigned)atoi(getenv("ZERO_BBOX_DUMP_FROM"));
        if (getenv("ZERO_BBOX_DUMP_N")) lim = (unsigned)atoi(getenv("ZERO_BBOX_DUMP_N"));
    }
    if (f && n >= from && n < from + lim) fwrite(rec, 1, 352, f);
    if (f && n == from + lim) fclose(f);
    n++;
}
#endif
