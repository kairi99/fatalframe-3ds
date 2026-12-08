/* Task 6.58: one counter set for every run-time allocation that has a degraded path (see docs/phase6/6.58-allocation-sites.md), and the host-only fault injection that the gate
 * port/tests/render/check_alloc_sites.sh uses. A site names itself with a string ("file.what"); the first 8 failures are logged, all are counted. */
#include "hal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t af_n, af_first, af_last;
static uint64_t af_bytes;
static const char *af_site;                     /* site of the first failure */

void hal_alloc_fail(const char *site, size_t bytes)
{
    uint32_t t = hal_vblank_count(), n = __atomic_fetch_add(&af_n, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&af_bytes, (uint64_t)bytes, __ATOMIC_RELAXED);
    if (!n) { af_first = t; af_site = site; }
    af_last = t;
    if (n < 8) plat_log("alloc: %s: out of memory (%u bytes), the run continues degraded (failure %u, tick %u)\n", site, (unsigned)bytes, (unsigned)(n + 1), (unsigned)t);
}

/* ZERO_ALLOCFAIL=<site>:<n> makes the n-th call of that site (once) return NULL. Host builds only: on the console this is a constant 0. */
int hal_alloc_inject(const char *site)
{
#ifdef __3DS__
    (void)site;
    return 0;
#else
    static int init;
    static char want[64];
    static uint32_t nth, calls;
    if (!init) {
        const char *e = getenv("ZERO_ALLOCFAIL"), *c = e ? strrchr(e, ':') : 0;
        init = 1;
        if (c && (size_t)(c - e) < sizeof want) { memcpy(want, e, (size_t)(c - e)); want[c - e] = 0; nth = (uint32_t)strtoul(c + 1, 0, 10); }
    }
    return nth && !strcmp(site, want) && __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) == nth;
#endif
}

int hal_alloc_line(char *b, unsigned cap)
{
    return snprintf(b, cap, "allocation failures (task 6.58): %u failed, %llu bytes asked for, first at tick %u, last at tick %u, first site %s (0 = every checked run-time allocation succeeded)\n",
                    (unsigned)af_n, (unsigned long long)af_bytes, (unsigned)af_first, (unsigned)af_last, af_site ? af_site : "-");
}
