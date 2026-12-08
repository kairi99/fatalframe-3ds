/* Task 6.9: word-aligned block copy for the ARM11 build. newlib's memcpy moves 16 bytes in 13 instructions (4 loads, 4 stores, loop and alignment tests) and drops to bytes
 * (about 6 instructions each) when a pointer is not word aligned; this moves 32 bytes with one LDM and one STM. Same bytes as memcpy (no overlap allowed, as for memcpy);
 * any case it does not cover (host build, unaligned pointer or size, less than 32 bytes) calls memcpy. */
#ifndef PORT_WCOPY_H
#define PORT_WCOPY_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline void wcopy(void *d, const void *s, size_t n)
{
#if defined(__arm__) && !defined(__thumb__)
    if (n >= 32 && !(((uintptr_t)d | (uintptr_t)s | n) & 3u)) {
        size_t blocks = n >> 5;
        uint32_t *dp = (uint32_t *)d;
        const uint32_t *sp = (const uint32_t *)s;
        do {
            __asm__ volatile("ldmia %1!, {r2-r9}\n\tstmia %0!, {r2-r9}" : "+r"(dp), "+r"(sp) : : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "memory");
        } while (--blocks);
        n &= 31u;
        d = dp; s = sp;
    }
#endif
    if (n)
        memcpy(d, s, n);
}

/* Task 6.16 (fastcmp): memcmp(a, b, n) != 0 for the struct and key compares. The console's libc memcmp is a byte loop (about 10 instructions per byte); this reads words when both pointers and n
 * are word aligned (every struct compared this way is), memcmp otherwise. Only the equal / different answer, not the order. */
static inline int wdiffers(const void *a, const void *b, size_t n)
{
    if (!(((uintptr_t)a | (uintptr_t)b | n) & 3u)) {
        const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
        size_t i;
        for (i = 0; i < n / 4; i++)
            if (x[i] != y[i])
                return 1;
        return 0;
    }
    return memcmp(a, b, n) != 0;
}
static inline int fastcmp_on(void)                    /* fastcmp=0|1 (ZERO_FASTCMP, default 1) */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_FASTCMP"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}
#endif
