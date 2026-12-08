/* Task 6.52 measurement, only built with -DPORT_HEAPCENSUS=ON (3DS): replaces the heap wrappers of stall.c (it has none of the stall clocks) and keeps a table of the live allocations of 16 KiB and more
 * (malloc, calloc, realloc, memalign, linearAlloc, linearMemAlign) with the caller's address, so that "who holds the heap" is measured, not read from the code. The table and a snapshot of it
 * at the largest total are written to the log by heapcensus_dump (addresses are resolved with addr2line on zero3ds.elf). Not part of any shipped build. */
#include <stddef.h>
#include <stdint.h>
#include "platform.h"
#ifdef PORT_HEAPCENSUS
#define HC_MIN (16u * 1024u)
#define HC_N 4096u
typedef struct { void *p; uint32_t n; void *caller; } HcEnt;
static HcEnt hc[HC_N], hc_peak[HC_N];
static volatile int hc_lock;
static uint32_t hc_live, hc_max, hc_peak_at;
static int hc_busy;
void *__real_malloc(size_t); void *__real_calloc(size_t, size_t); void *__real_realloc(void *, size_t); void __real_free(void *); void *__real_memalign(size_t, size_t);
#ifdef __3DS__
void *__real_linearAlloc(size_t); void *__real_linearMemAlign(size_t, size_t); void __real_linearFree(void *);
#endif
static HcEnt *hc_find(void *p, int want_free)
{
    uint32_t h = ((uintptr_t)p >> 4) * 2654435761u, i;
    for (i = 0; i < HC_N; i++) {
        HcEnt *e = &hc[(h + i) % HC_N];
        if (e->p == p) return e;
        if ((!e->p || e->p == (void *)1) && want_free) return e;   /* tombstones are reused */
        if (!e->p && !want_free) return 0;
    }
    return 0;
}
#define LOCK() while (__sync_lock_test_and_set(&hc_lock, 1)) {}
#define UNLOCK() __sync_lock_release(&hc_lock)
static void hc_add(void *p, size_t n, void *caller)
{
    HcEnt *e;
    uint32_t j;
    if (!p || n < HC_MIN) return;
    LOCK();
    e = hc_find(p, 1);
    if (e) {
        e->p = p; e->n = (uint32_t)n; e->caller = caller; hc_live += (uint32_t)n;
        if (hc_live > hc_max + 256 * 1024) { hc_max = hc_live; for (j = 0; j < HC_N; j++) hc_peak[j] = hc[j]; }
    }
    UNLOCK();
}
static void hc_del(void *p)
{
    HcEnt *e;
    if (!p) return;
    LOCK();
    e = hc_find(p, 0);
    if (e) { hc_live -= e->n; e->n = 0; e->p = (void *)1; }   /* tombstone: probing continues past it */
    UNLOCK();
}
void *__wrap_malloc(size_t n) { void *p = __real_malloc(n); hc_add(p, n, __builtin_return_address(0)); return p; }
void *__wrap_calloc(size_t a, size_t n) { void *p = __real_calloc(a, n); hc_add(p, a * n, __builtin_return_address(0)); return p; }
void *__wrap_realloc(void *q, size_t n) { void *p = __real_realloc(q, n); if (p) { hc_del(q); hc_add(p, n, __builtin_return_address(0)); } return p; }
void *__wrap_memalign(size_t a, size_t n) { void *p = __real_memalign(a, n); hc_add(p, n, __builtin_return_address(0)); return p; }
void __wrap_free(void *q) { hc_del(q); __real_free(q); }
#ifdef __3DS__
void *__wrap_linearAlloc(size_t n) { void *p = __real_linearAlloc(n); hc_add(p, n, (void *)((uintptr_t)__builtin_return_address(0) | 1)); return p; }   /* bit 0 set: linear heap */
void *__wrap_linearMemAlign(size_t n, size_t a) { void *p = __real_linearMemAlign(n, a); hc_add(p, n, (void *)((uintptr_t)__builtin_return_address(0) | 1)); return p; }
void __wrap_linearFree(void *q) { hc_del(q); __real_linearFree(q); }
#endif
static void dump_tab(const char *when, const HcEnt *t)
{
    uint32_t i, tot = 0, used[2] = {0, 0};
    for (i = 0; i < HC_N; i++) if (t[i].p > (void *)1) {
        int lin = (uintptr_t)t[i].caller & 1;
        plat_log("CENSUS %s %s %u KiB caller %p\n", when, lin ? "linear" : "heap", (unsigned)(t[i].n / 1024), (void *)((uintptr_t)t[i].caller & ~(uintptr_t)1));
        used[lin] += t[i].n; tot += t[i].n;
    }
    plat_log("CENSUS %s total of the live allocations of 16 KiB and more: heap %u KiB, linear %u KiB\n", when, (unsigned)(used[0] / 1024), (unsigned)(used[1] / 1024));
}
void heapcensus_dump(const char *when)
{
    if (hc_busy) return;
    hc_busy = 1;
    dump_tab(when, hc);
    plat_log("CENSUS peak table follows (largest total of the run, the snapshot is taken when it grows by 256 KiB)\n");
    dump_tab("peak", hc_peak);
    hc_busy = 0;
}
#endif
