/* Task 7.23 (key skbench / ZERO_SKBENCH=1, default off): start-up micro-benchmark of the two-bone skinning vertex loop, on the calling thread
 * (the game thread's core). Synthetic data (random floats from a counter, no game data). Kernels, all producing the same 8 floats per vertex:
 *   K0   the game's own code: load_matrix_0 + load_matrix_1 + calc_skinned_data per vertex (type 3 meshes: new matrices every vertex), lazy validation included
 *   K1   scalar C, matrices by pointer, the site's tiny-value guard inline        K1n  the same without the guard
 *   K2   guard pass (as K3) then the VFPv2 short-vector kernel                    K2n  the vector kernel alone
 *   K3   the guard alone (16 source words, 32 matrix words per vertex)             K4   memory floor: read 16 source words, write 2
 * Pool modes: warm = 48 vertices repeated (everything in L1); l2 = 8192 vertices (0.9 MB, L2 sized), passes 2..4 timed; cold = 1086 vertices (the ghost
 * fight's count), a 3 MB read sweep before every timed pass, a fresh slot each pass (excluded from the time). ns per vertex. After each K the
 * destination is compared with K0's (identical = 0 vertices differ). Run once at start, before the game touches port_vu0 (saved and restored). */
#include "skin_kernels.h"
#include "platform.h"
#include "port_vu0.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#define NMAX 8192u
#define NBONE 64u
#define SWEEP (3u << 20)

static float *sb_a, *sb_b, *sb_m, *sb_d, *sb_ref;
static float **sb_prim, **sb_mat;
static volatile unsigned int sb_sink;

static unsigned int sb_rng(unsigned int *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
static float sb_f(unsigned int *s) { float x = 0.0625f + (float)(sb_rng(s) & 0xFFFFu) * (8.0f / 65536.0f); return (sb_rng(s) & 1u) ? -x : x; }

static void sb_sweep(const unsigned char *fl)
{
    unsigned int k, s = 0;
    for (k = 0; k < SWEEP; k += 32) s += fl[k];
    sb_sink += s;
}

static void sb_pointers(unsigned int off, unsigned int n, unsigned int nbone)
{
    unsigned int i, s = 77u + off;
    for (i = 0; i < n; i++) {
        sb_prim[2 * i] = sb_a + 8 * (off + i);
        sb_prim[2 * i + 1] = sb_b + 8 * (off + i);
        sb_mat[2 * i] = sb_m + 16 * (sb_rng(&s) % nbone);
        sb_mat[2 * i + 1] = sb_m + 16 * (sb_rng(&s) % nbone);
    }
}

typedef enum { K0, K1, K1N, K2, K2N, K3, K4, KN } Kid;
static const char *const kname[KN] = { "K0 game site", "K1 C+guard", "K1n C", "K2 vfp+guard", "K2n vfp", "K3 guard", "K4 floor" };

static void sb_run(Kid k, unsigned int n)
{
    unsigned int bad = 0;
    switch (k) {
    case K0: sk_k0_run(sb_d, sb_prim, sb_mat, n); break;
    case K1: bad = sk_c_run(sb_d, sb_prim, sb_mat, n, 1); break;
    case K1N: sk_c_run(sb_d, sb_prim, sb_mat, n, 0); break;
#ifdef __arm__
    case K2: bad = sk_guard_run(sb_prim, sb_mat, n); sk_vfp_run(sb_d, sb_prim, sb_mat, n); break;
    case K2N: sk_vfp_run(sb_d, sb_prim, sb_mat, n); break;
#else
    case K2: case K2N: break;
#endif
    case K3: bad = sk_guard_run(sb_prim, sb_mat, n); break;
    case K4: sk_touch_run(sb_d, sb_prim, n); break;
    default: break;
    }
    sb_sink += bad;
}

static void sb_mode(const char *mode, unsigned int n, unsigned int reps, unsigned int warmup, int cold, unsigned int nbone, unsigned char *fl)
{
    double us[KN];
    unsigned int diff[KN];
    Kid k;
    unsigned int r, slots = NMAX / n ? NMAX / n : 1;
    char line[512];
    int len;
    for (k = K0; k < KN; k++) {
        uint64_t t = 0;
        us[k] = 0; diff[k] = 0;
#ifndef __arm__
        if (k == K2 || k == K2N) continue;
#endif
        for (r = 0; r < warmup + reps; r++) {
            uint64_t t0, t1;
            sb_pointers((cold ? (r % slots) : 0) * n, n, nbone);
            if (cold) sb_sweep(fl);
            t0 = plat_time_us();
            sb_run(k, n);
            t1 = plat_time_us();
            if (r >= warmup) t += t1 - t0;
        }
        us[k] = (double)t * 1000.0 / ((double)n * (double)reps);
        if (k == K0) memcpy(sb_ref, sb_d, (size_t)n * 32u);
        else if (k <= K2N) {
            unsigned int i; const unsigned char *x = (const unsigned char *)sb_d, *y = (const unsigned char *)sb_ref;
            for (i = 0; i < n; i++) diff[k] += memcmp(x + 32u * i, y + 32u * i, 32u) != 0;
        }
    }
    len = snprintf(line, sizeof line, "skbench %-4s n=%-5u ns/vertex:", mode, n);
    for (k = K0; k < KN; k++) len += snprintf(line + len, sizeof line - (size_t)len, " %s %.1f%s;", kname[k], us[k], (k <= K2N && k != K0 && diff[k]) ? " (DIFFERS)" : "");
    plat_log("%s\n", line);
}

void skin_bench(void)
{
    static PortVu0 saved;
    unsigned int i, s = 12345u;
    unsigned char *fl;
    uint32_t fpscr = 0;
#ifdef __arm__
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
#endif
    sb_a = memalign(32, NMAX * 32u); sb_b = memalign(32, NMAX * 32u); sb_m = memalign(32, NBONE * 64u);
    sb_d = memalign(32, NMAX * 32u); sb_ref = memalign(32, NMAX * 32u);
    sb_prim = malloc(NMAX * 2u * sizeof(float *)); sb_mat = malloc(NMAX * 2u * sizeof(float *)); fl = malloc(SWEEP);
    if (!sb_a || !sb_b || !sb_m || !sb_d || !sb_ref || !sb_prim || !sb_mat || !fl) { plat_log("skbench: out of memory, skipped\n"); return; }
    memcpy(&saved, &port_vu0, sizeof saved);
    memset(fl, 1, SWEEP);
    for (i = 0; i < NMAX * 8u; i++) { sb_a[i] = sb_f(&s); sb_b[i] = sb_f(&s); }
    for (i = 0; i < NMAX; i++) { sb_a[8 * i + 3] = (float)(sb_rng(&s) & 1023u) / 1024.0f; sb_b[8 * i + 3] = (float)(sb_rng(&s) & 1023u) / 1024.0f; }
    for (i = 0; i < NBONE * 16u; i++) sb_m[i] = sb_f(&s);
    plat_log("skbench start: FPSCR %08x (expect 03c00000), SKB vertex = 64 B source + 32 B dest\n", (unsigned)fpscr);
    sb_mode("warm", 48, 400, 20, 0, 16, fl);
    sb_mode("l2", 8192, 3, 1, 0, NBONE, fl);
    sb_mode("cold", 1086, 24, 2, 1, NBONE, fl);
    sb_mode("cold", 2539, 12, 1, 1, NBONE, fl);
    memcpy(&port_vu0, &saved, sizeof saved);
    free(sb_a); free(sb_b); free(sb_m); free(sb_d); free(sb_ref); free(sb_prim); free(sb_mat); free(fl);
}
