/* Task 6.1: counters of the native fast paths of the software-VU0 sites (see port_vu0_fast.h). The cross-check itself lives in
 * port/tests/vu0/fast_cc.c (debug builds and tests only: it holds two copies of the VU0 state). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "port_vu0.h"
#include "asm_sites.gen.h"

unsigned int pvf_n[PVF_NSITES + 1][4];

const char *const pvf_names[] = { PVF_SITE_NAMES, 0 };   /* ~2 KB; names the sites in reports and cross-check messages */
#if defined(PORT_VU0_CROSSCHECK) || defined(PORT_VU0_STATS)
static unsigned int total_compared, total_fallback, total_mismatch;

static void pvf_report(void)
{
    int i;
    unsigned int calls = 0, fb = 0, mm = 0;
    unsigned int gcalls = 0;
    for (i = 0; i < PVF_NSITES; i++) { if (i < PVF_NFAST) calls += pvf_n[i][0]; else gcalls += pvf_n[i][0]; fb += pvf_n[i][1]; mm += pvf_n[i][2]; }
    if (!calls) return;
    fprintf(stderr, "vu0-fast: %u site executions with a fast path (+ %u of sites without one), %u fallbacks to the generic model (%.4f%%), %u mismatches%s\n", calls, gcalls, fb,
            100.0 * fb / calls, mm,
#ifdef PORT_VU0_CROSSCHECK
            " (cross-check: fast path and generic model compared on every non-fallback execution)"
#else
            ""
#endif
    );
    if (getenv("ZERO_VU0_STATS")) {
        for (i = 0; i < PVF_NSITES; i++)
            if (pvf_n[i][0]) fprintf(stderr, "vu0-fast-site %s %u %u %u\n", pvf_names[i], pvf_n[i][0], pvf_n[i][1], pvf_n[i][2]);
    }
    (void)total_compared; (void)total_fallback; (void)total_mismatch;
}
static void __attribute__((constructor)) pvf_init(void) { atexit(pvf_report); }
#endif

