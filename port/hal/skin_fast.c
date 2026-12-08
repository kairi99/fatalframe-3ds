/* Task 7.24 (keys skfast / ZERO_SKFAST, skfast_verify / ZERO_SKFAST_VERIFY; both default 0): a faster loop for the two-bone skinning vertices of SetVUVNDataPost
 * (type 2: matrices loaded once, type 3: a bone pair per vertex), equal bit for bit to the game's own loop (load_matrix_0/1 + calc_skinned_data, site libsg_4).
 *   skfast=1  type 3 only (type 2 runs stay with the game's loop: the site alone is cheaper than C + its guard). Matrices read by pointer (no register-file loads, no lazy validation per vertex), plain C, the SITE'S OWN guards per vertex: the same source and matrix
 *             words the site tests for tiny values, the same tiny-value test on the sum before the last multiply, a finite test of the outputs (the site's NONFINITE).
 *             A vertex that fails one is computed by the game's own code (load_matrix_0/1 + calc_skinned_data), so the generic path decides it.
 *   skfast=2  no per-vertex guard: the FPSCR cumulative flags IOC DZC OFC UFC IDC are cleared before the run and read after it, and the sum of all outputs is tested for
 *             Inf / NaN once (quiet Inf and NaN raise no flag). Any flag, a non-finite sum or a misaligned pointer: the function returns 0 and the game runs its own loop
 *             for the whole run (the output is pure output; nothing else was touched). x86 host: the same with the MXCSR flags.
 * Both: the last vertex of an accepted run is repeated through the game's own code, so vf4-vf15, ACC and the clean bits of port_vu0 are what the game's loop leaves
 * (they depend on the last vertex only; vf12-vf15 and ACC are written by every vertex, vf4-vf11 by every load, and the clean bits of vf4-vf11 are a function of their
 * contents). skfast_verify=1 runs the new code and then the game's loop from the same start state, compares the outputs and the VU0 state bit for bit, counts the
 * differences, and leaves the game's results in place (so a verify run cannot change anything).
 * The FPSCR flags the run raised are OR-ed back into the caller's flags (the old loop raised them too; nothing in the game or the port reads them: plat_3ds.c masks them). */
#include "port_vu0.h"
#include "port_vu0_fast.h"
#include "graphics/graph3d/libsg.h"
#include <stdint.h>
#ifndef SKF_TEST
#include "platform.h"
#include <stdlib.h>
#include <string.h>
#endif

#if defined(__arm__)
#define SKF_FP 1
#define FPF_ALL 0x9Fu   /* IOC DZC OFC UFC IXC IDC */
#define FPF_BAD 0x8Fu   /* IOC DZC OFC UFC IDC (not IXC: every rounded operation sets it) */
static inline unsigned fp_get(void) { unsigned v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v) : : "memory"); return v; }
static inline void fp_set(unsigned v) { __asm__ volatile("vmsr fpscr, %0" : : "r"(v) : "memory"); }
#elif defined(__i386__) || defined(__x86_64__)
#define SKF_FP 1
#define FPF_ALL 0x3Fu   /* IE DE ZE OE UE PE */
#define FPF_BAD 0x1Fu
static inline unsigned fp_get(void) { unsigned v; __asm__ volatile("stmxcsr %0" : "=m"(v) : : "memory"); return v; }
static inline void fp_set(unsigned v) { __asm__ volatile("ldmxcsr %0" : : "m"(v) : "memory"); }
#else
#define SKF_FP 0
#endif

enum { C_RUN, C_T3, C_T3V, C_PAIR, C_VERT, C_FB, C_REDO, C_BAIL, C_MGUARD, C_VRUN, C_VVERT, C_VBADOUT, C_VBADST, C_N };
unsigned skf_cnt[C_N];

#define PTR(x) ((const float *)(uintptr_t)(x))

/* the words the site guards: A[0..3] B[0..2] of m, C[0..3] D[0..2] of n (B.w holds the bone indices as bytes: a subnormal bit pattern, never read) */
static inline int skf_vert_ok(const float *m, const float *n)
{
    const unsigned int *a = (const unsigned int *)m, *b = (const unsigned int *)n;
    unsigned int _m1;
    PVF_M1(_m1);
    return !(PVF_TINY(a[0]) | PVF_TINY(a[1]) | PVF_TINY(a[2]) | PVF_TINY(a[3]) | PVF_TINY(a[4]) | PVF_TINY(a[5]) | PVF_TINY(a[6]) |
             PVF_TINY(b[0]) | PVF_TINY(b[1]) | PVF_TINY(b[2]) | PVF_TINY(b[3]) | PVF_TINY(b[4]) | PVF_TINY(b[5]) | PVF_TINY(b[6]));
}

/* vf4..vf10 (all words) and vf11[0..2]: the site's lazy validation and its own test */
static int skf_mat_ok(const float *M0, const float *M1)
{
    const unsigned int *a = (const unsigned int *)M0, *b = (const unsigned int *)M1;
    unsigned int i, bad = 0, _m1;
    PVF_M1(_m1);
    for (i = 0; i < 16; i++) bad |= PVF_TINY(a[i]);
    for (i = 0; i < 15; i++) bad |= PVF_TINY(b[i]);
    return !bad;
}

/* one vertex, operations and their order as the site (asm_sites.gen.h libsg_4); returns the sum of the six computed outputs, x = the pre-scale normal sums
 * go to xt (their tiny test is the site's last guard). */
static inline float skf_vert(float *dp, const float *m, const float *n, const float *M0, const float *M1, unsigned int *xt)
{
    float aw = m[3], omw = 1.0f - m[3], omc = 1.0f - n[3], s = M0[15];
    float o[6], x;
    unsigned int k, t = 0, _m1;
    PVF_M1(_m1);
    for (k = 0; k < 3; k++) {
        float p0 = ((M0[k] * m[0] + M0[4 + k] * m[1]) + M0[8 + k] * m[2]) + M0[12 + k];
        float p1 = ((M1[k] * m[4] + M1[4 + k] * m[5]) + M1[8 + k] * m[6]) + M1[12 + k];
        float n0 = (M0[k] * n[0] + M0[4 + k] * n[1]) + M0[8 + k] * n[2];
        float n1 = (M1[k] * n[4] + M1[4 + k] * n[5]) + M1[8 + k] * n[6];
        o[k] = p0 * aw + p1 * omw;
        x = n0 * aw + n1 * omc;
        t |= (((unsigned int)pvu0_fb(x) << 1) + _m1) < PVF_THQ;
        o[3 + k] = x * s;
    }
    dp[0] = o[0]; dp[1] = o[1]; dp[2] = o[2]; dp[3] = 1.0f;
    dp[4] = o[3]; dp[5] = o[4]; dp[6] = o[5]; dp[7] = 1.0f;
    *xt = t;
    return ((o[0] + o[1]) + (o[2] + o[3])) + (o[4] + o[5]);
}

#define NONFINITE(f) ((pvu0_fb(f) & 0x7F800000u) == 0x7F800000u)

/* the game's own code for one vertex (type 3 loads the bone pair first) */
static void skf_old_vert(float *dp, const unsigned int *pr, const char *mbase, unsigned int stride)
{
    if (mbase) {
        const char *cn = (const char *)(uintptr_t)pr[0];
        load_matrix_0((float (*)[4])(mbase + (int)cn[0x1c] * (int)stride));
        load_matrix_1((float (*)[4])(mbase + (int)cn[0x1d] * (int)stride));
    }
    calc_skinned_data((sceVu0FVECTOR *)dp, (float *)(uintptr_t)pr[0], (float *)(uintptr_t)pr[1]);
}

static void skf_old_run(float *dp, const unsigned int *pr, int n, const char *mbase, unsigned int stride)
{
    int i;
    for (i = 0; i < n; i++, dp += 8, pr += 2) skf_old_vert(dp, pr, mbase, stride);
}

/* mode 2 kernel; kept out of line so that no compiler moves arithmetic across the FPSCR accesses around the call. Returns the sum, sets *bail on a misaligned pointer */
static __attribute__((noinline)) float skf_kernel(float *dp, const unsigned int *pr, int n, const char *mbase, unsigned int stride, int *bail)
{
    const float *M0 = (const float *)&port_vu0.vf[4], *M1 = (const float *)&port_vu0.vf[8];
    float sum = 0.0f;
    unsigned int xt;
    int i;
    for (i = 0; i < n; i++, dp += 8, pr += 2) {
        const float *m = PTR(pr[0]), *nn = PTR(pr[1]);
        if (((uintptr_t)m | (uintptr_t)nn) & 15u) { *bail = 1; return 0.0f; }
        if (mbase) {
            const char *cn = (const char *)(uintptr_t)pr[0];
            M0 = (const float *)(mbase + (int)cn[0x1c] * (int)stride);
            M1 = (const float *)(mbase + (int)cn[0x1d] * (int)stride);
            if (((uintptr_t)M0 | (uintptr_t)M1) & 15u) { *bail = 1; return 0.0f; }
        }
        sum += skf_vert(dp, m, nn, M0, M1, &xt);
    }
    return sum;
}

/* 1 = the run is done (outputs and VU0 state as the game's loop leaves them); 0 = nothing the game could see was changed, run the game's loop */
int skf_try(int mode, void *vpv, const unsigned int *pr, int n, const void *mbasev, unsigned int stride)
{
    float *dp = (float *)vpv;
    const char *mbase = (const char *)mbasev;
    const unsigned int *last = pr + 2 * (n - 1);
    float *dlast = dp + 8 * (n - 1);
    int i;

    if (n <= 0 || ((uintptr_t)dp & 15u)) return 0;
#if !SKF_FP
    mode = 1;
#endif
    if (mode >= 2) {
        if (n < (mbase ? 2 : 6)) return 0;   /* shortcut: two FPSCR accesses and one vertex of the game's code per run are not repaid by fewer vertices (estimate from the 7.23 console figures), upgrade: measure on the console */
        unsigned int fp0, fp1;
        int bail = 0;
        float sum;
        fp0 = fp_get();
        fp_set(fp0 & ~FPF_ALL);
        sum = skf_kernel(dp, pr, n, mbase, stride, &bail);
        fp1 = fp_get();
        fp_set((fp1 & ~FPF_ALL) | ((fp0 | fp1) & FPF_ALL));
        if (bail) { skf_cnt[C_BAIL]++; return 0; }
        if ((fp1 & FPF_BAD) || NONFINITE(sum)) { skf_cnt[C_REDO]++; return 0; }
        skf_old_vert(dlast, last, mbase, stride);
    } else {
        const float *M0 = (const float *)&port_vu0.vf[4], *M1 = (const float *)&port_vu0.vf[8];
        const float *pM0 = 0, *pM1 = 0;
        int mok = 0, lastold = 0;
        unsigned int fb = 0;
        if (!mbase) return 0;   /* type 2: the game's site alone (304 ARM instructions per vertex, 7.23) is cheaper than this guard + C (about 440): not worth a replacement */
        for (i = 0; i < n; i++, dp += 8, pr += 2) {
            const float *m = PTR(pr[0]), *nn = PTR(pr[1]);
            unsigned int xt = 1;
            int ok = 0;
            if (mbase) {
                const char *cn = (const char *)(uintptr_t)pr[0];
                M0 = (const float *)(mbase + (int)cn[0x1c] * (int)stride);
                M1 = (const float *)(mbase + (int)cn[0x1d] * (int)stride);
                if (M0 != pM0 || M1 != pM1) {
                    pM0 = M0; pM1 = M1;
                    skf_cnt[C_PAIR]++;
                    mok = !(((uintptr_t)M0 | (uintptr_t)M1) & 15u) && skf_mat_ok(M0, M1);
                }
            }
            if (mok && !(((uintptr_t)m | (uintptr_t)nn) & 15u) && skf_vert_ok(m, nn)) {
                float sum = skf_vert(dp, m, nn, M0, M1, &xt);
                ok = !xt && !NONFINITE(sum);
            }
            if (!ok) { skf_old_vert(dp, pr, mbase, stride); fb++; }
            lastold = !ok;
        }
        skf_cnt[C_FB] += fb;
        if (!lastold) skf_old_vert(dlast, last, mbase, stride);
    }
    skf_cnt[C_RUN]++;
    skf_cnt[C_VERT] += (unsigned int)n;
    if (mbase) { skf_cnt[C_T3]++; skf_cnt[C_T3V] += (unsigned int)n; }
    return 1;
}

#ifndef SKF_TEST
static int skf_mode = -1, skf_verify;
static float *skf_scr;
static unsigned int skf_cap;
static PortVu0 skf_pre, skf_post;

static void skf_init(void)
{
    const char *e = getenv("ZERO_SKFAST"), *v = getenv("ZERO_SKFAST_VERIFY");
    skf_mode = e ? atoi(e) : 0;
    skf_verify = v ? atoi(v) : 0;
    if (skf_mode < 0) skf_mode = 0;
    if (skf_verify && !skf_mode) skf_mode = 2;
    if (skf_mode) plat_log("skfast: mode %d, verify %d (task 7.24)\n", skf_mode, skf_verify);
}

static int skf_state_differs(const PortVu0 *a, const PortVu0 *b)
{
    return memcmp(a->vf, b->vf, sizeof a->vf) || memcmp(&a->acc, &b->acc, sizeof a->acc) || memcmp(a->vi, b->vi, sizeof a->vi) ||
           memcmp(a->mem, b->mem, sizeof a->mem) || a->clean != b->clean || a->misaligned != b->misaligned;
}

int port_skin_run(void *vp, const unsigned int *pr, int n, const void *mbase, unsigned int stride)
{
    int i, r, sd;
    unsigned int bo = 0;
    if (skf_mode < 0) skf_init();
    if (!skf_mode || n <= 0) return 0;
    if (!skf_verify) return skf_try(skf_mode, vp, pr, n, mbase, stride);
    if ((unsigned int)n * 32u > skf_cap) {
        float *p = (float *)realloc(skf_scr, (size_t)n * 32u);
        if (!p) return 0;
        skf_scr = p; skf_cap = (unsigned int)n * 32u;
    }
    memcpy(&skf_pre, &port_vu0, sizeof skf_pre);
    r = skf_try(skf_mode, vp, pr, n, mbase, stride);
    if (!r) return 0;
    memcpy(skf_scr, vp, (size_t)n * 32u);
    memcpy(&skf_post, &port_vu0, sizeof skf_post);
    memcpy(&port_vu0, &skf_pre, sizeof skf_pre);
    skf_old_run((float *)vp, pr, n, (const char *)mbase, stride);
    for (i = 0; i < n; i++) bo += memcmp((char *)vp + 32 * i, (char *)skf_scr + 32 * i, 32) != 0;
    skf_cnt[C_VRUN]++;
    skf_cnt[C_VVERT] += (unsigned int)n;
    skf_cnt[C_VBADOUT] += bo;
    sd = skf_state_differs(&port_vu0, &skf_post);
    skf_cnt[C_VBADST] += sd;
    if ((bo || sd) && skf_cnt[C_VBADOUT] + skf_cnt[C_VBADST] <= 8)
        plat_log("skfast: MISMATCH run of %d (type %d): %u vertices differ, state %s\n", n, mbase ? 3 : 2, bo, sd ? "differs" : "equal");
    return 1;
}

static void skf_line(unsigned int tick)
{
    plat_log("skfast: tick %u mode %d: runs %u (type 3 %u, %u vertices, %u bone-pair changes in mode 1) vertices %u, game-code vertices %u, runs redone %u, bailed %u, matrix-guard runs %u | verify: runs %u vertices %u output mismatches %u state mismatches %u\n",
             tick, skf_mode, skf_cnt[C_RUN], skf_cnt[C_T3], skf_cnt[C_T3V], skf_cnt[C_PAIR], skf_cnt[C_VERT], skf_cnt[C_FB], skf_cnt[C_REDO], skf_cnt[C_BAIL], skf_cnt[C_MGUARD],
             skf_cnt[C_VRUN], skf_cnt[C_VVERT], skf_cnt[C_VBADOUT], skf_cnt[C_VBADST]);
}

void skf_tick(unsigned int tick)   /* game thread, once per tick (kernel.c tick_work) */
{
    if (skf_mode < 0) skf_init();
    if (skf_mode && tick % 200u == 0 && tick) skf_line(tick);
}
#endif
