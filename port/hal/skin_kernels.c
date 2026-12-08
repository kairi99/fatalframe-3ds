/* Task 7.23 (study, not wired into the game): candidate kernels for the two-bone vertex blend of calc_skinned_data (libsg.h, site libsg_4),
 * for the micro-benchmark (skin_bench.c) and the Unicorn bit-identity test (tools/port/skin_vec_check.py).
 * No libc, no platform calls: this file is also built alone for the emulator test (-DSKB_TEST).
 *
 * One vertex: m = {A, B} (two quadwords), n = {C, D}; M0 / M1 = 16 floats (vf4..vf7 / vf8..vf11, column vectors, translation in the 4th).
 *   P0 = M0 * A.xyz + M0[3];  P1 = M1 * B.xyz + M1[3];  dp[0].xyz = P0 * A.w + P1 * (1 - A.w); dp[0].w = 1
 *   N0 = M0 * C.xyz;          N1 = M1 * D.xyz;          dp[1].xyz = (N0 * A.w + N1 * (1 - C.w)) * M0[15]; dp[1].w = 1
 * Every operation is one IEEE single multiply or add, in the order of the generated site (asm_sites.gen.h), products rounded before the adds
 * (VFP11 FMAC is not fused). The result is therefore equal bit for bit to the site on every input that passes the site's tiny-value guard. */
#include "skin_kernels.h"
#include "port_vu0_fast.h"
#ifdef SKB_GAME
#include "graphics/graph3d/libsg.h"
#endif

int sk_guard(const unsigned int *w, unsigned int n)
{
    unsigned int i, bad = 0, _m1;
    PVF_M1(_m1);
    for (i = 0; i < n; i++) bad |= PVF_TINY(w[i]);
    return !bad;
}

/* guard of the site (all 16 source words, the 28 matrix words it reads; here all 32 matrix words, slightly stricter) */
static inline int sk_vert_ok(const float *m, const float *n, const float *M0, const float *M1)
{
    unsigned int i, bad = 0, _m1;
    const unsigned int *a = (const unsigned int *)m, *b = (const unsigned int *)n, *c = (const unsigned int *)M0, *d = (const unsigned int *)M1;
    PVF_M1(_m1);
    for (i = 0; i < 8; i++) bad |= PVF_TINY(a[i]) | PVF_TINY(b[i]);
    for (i = 0; i < 16; i++) bad |= PVF_TINY(c[i]) | PVF_TINY(d[i]);
    return !bad;
}

static inline void sk_c_vert(float *dp, const float *m, const float *n, const float *M0, const float *M1)
{
    float aw = m[3], omw = 1.0f - m[3], omc = 1.0f - n[3], s = M0[15];
    float p0, p1, n0, n1;
    int k;
    for (k = 0; k < 3; k++) {
        p0 = ((M0[k] * m[0] + M0[4 + k] * m[1]) + M0[8 + k] * m[2]) + M0[12 + k];
        p1 = ((M1[k] * m[4] + M1[4 + k] * m[5]) + M1[8 + k] * m[6]) + M1[12 + k];
        n0 = (M0[k] * n[0] + M0[4 + k] * n[1]) + M0[8 + k] * n[2];
        n1 = (M1[k] * n[4] + M1[4 + k] * n[5]) + M1[8 + k] * n[6];
        dp[k] = p0 * aw + p1 * omw;
        dp[4 + k] = (n0 * aw + n1 * omc) * s;
    }
    dp[3] = 1.0f;
    dp[7] = 1.0f;
}

/* K1: scalar C, matrices by pointer, same guard; returns the number of vertices that failed the guard (they are skipped) */
unsigned int sk_c_run(float *dp, float *const *prim, float *const *mat, unsigned int n, int guard)
{
    unsigned int i, bad = 0;
    for (i = 0; i < n; i++) {
        if (guard && !sk_vert_ok(prim[2 * i], prim[2 * i + 1], mat[2 * i], mat[2 * i + 1])) { bad++; continue; }
        sk_c_vert(dp + 8 * i, prim[2 * i], prim[2 * i + 1], mat[2 * i], mat[2 * i + 1]);
    }
    return bad;
}

unsigned int sk_guard_run(float *const *prim, float *const *mat, unsigned int n)
{
    unsigned int i, bad = 0;
    for (i = 0; i < n; i++)
        if (!sk_vert_ok(prim[2 * i], prim[2 * i + 1], mat[2 * i], mat[2 * i + 1])) bad++;
    return bad;
}

/* K4, the memory floor: read the 16 source words and write 8 words, no arithmetic */
void sk_touch_run(float *dp, float *const *prim, unsigned int n)
{
    unsigned int i, k;
    for (i = 0; i < n; i++) {
        const unsigned int *a = (const unsigned int *)prim[2 * i], *b = (const unsigned int *)prim[2 * i + 1];
        unsigned int *o = (unsigned int *)(dp + 8 * i), s = 0;
        for (k = 0; k < 8; k++) s += a[k] + b[k];
        o[0] = s; o[7] = s ^ 1u;
    }
}

#ifdef SKB_GAME
/* K0: the game's own code: load_matrix_0, load_matrix_1, calc_skinned_data (the generated fast path, lazy matrix validation included) */
void sk_k0_run(float *dp, float *const *prim, float *const *mat, unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++) {
        load_matrix_0((float (*)[4])mat[2 * i]);
        load_matrix_1((float (*)[4])mat[2 * i + 1]);
        calc_skinned_data((sceVu0FVECTOR *)(dp + 8 * i), prim[2 * i], prim[2 * i + 1]);
    }
}
#endif

#ifdef __arm__
/* K2: VFPv2 short vectors. LEN = 3 (FPSCR[18:16] = 2), stride 1, set once for the whole run and restored before return (FMXR is serializing).
 * Bank map: s0-s7 scalar bank (broadcast operands), s8-s23 = the two matrices' columns (M0 or M1, 4 x 4), s24-s26 and s28-s30 = position and
 * normal accumulators (vector length 3, the 4th register of each group is unused). `vmul/vmla/vadd` with the destination outside bank 0 run as
 * 3 operations; a source operand in bank 0 (Fm) is broadcast. VMLA = multiply, round, add (not fused): equals the scalar code's order.
 * The partial results P0*aw and N0*aw are parked in dp while the registers take the second matrix, and reloaded for the final add.
 * Callee-saved s16-s31 are saved with VPUSH. No VFP exception can be taken (RunFast, FZ=1, DN=1 as hal_fp_init sets; the FPSCR value is only
 * OR-ed with the LEN field), no support code is needed. */
__asm__(
    ".text\n.arm\n.align 2\n.global sk_vfp_run\n.type sk_vfp_run, %function\n"
    "sk_vfp_run:\n"
    "    cmp     r3, #0\n"
    "    bxle    lr\n"
    "    push    {r4-r10, lr}\n"
    "    vpush   {d8-d15}\n"
    "    vmrs    r4, fpscr\n"
    "    orr     r5, r4, #0x20000\n"
    "    vmsr    fpscr, r5\n"
    "    mov     r8, #0x3f800000\n"
    "1:\n"
    "    ldr     r5, [r1], #4\n"            /* m  = {A, B} */
    "    ldr     r6, [r1], #4\n"            /* n  = {C, D} */
    "    ldr     r7, [r2], #4\n"            /* M0 */
    "    ldr     r12, [r2], #4\n"           /* M1 */
    "    add     r9, r0, #16\n"             /* dp[1] */
    "    vldmia  r5, {s0-s3}\n"             /* A */
    "    vldmia  r6, {s4-s7}\n"             /* C */
    "    vldmia  r7, {s8-s23}\n"            /* M0 */
    "    vmul.f32 s24, s8, s0\n"
    "    vmul.f32 s28, s8, s4\n"
    "    vmla.f32 s24, s12, s1\n"
    "    vmla.f32 s28, s12, s5\n"
    "    vmla.f32 s24, s16, s2\n"
    "    vmla.f32 s28, s16, s6\n"
    "    vadd.f32 s24, s24, s20\n"          /* P0 = ((c0 ax + c1 ay) + c2 az) + c3 */
    "    vmul.f32 s24, s24, s3\n"           /* P0 * aw */
    "    vmul.f32 s28, s28, s3\n"           /* N0 * aw */
    "    add     r10, r5, #16\n"
    "    vstmia  r0, {s24-s26}\n"           /* park P0w, N0w in dp */
    "    vstmia  r9, {s28-s30}\n"
    "    vldmia  r10, {s0-s2}\n"            /* B.xyz */
    "    add     r10, r6, #16\n"
    "    vldmia  r10, {s4-s6}\n"            /* D.xyz */
    "    vldmia  r12, {s8-s23}\n"           /* M1 */
    "    vmul.f32 s24, s8, s0\n"
    "    vmul.f32 s28, s8, s4\n"
    "    vmla.f32 s24, s12, s1\n"
    "    vmla.f32 s28, s12, s5\n"
    "    vmla.f32 s24, s16, s2\n"
    "    vmla.f32 s28, s16, s6\n"
    "    vadd.f32 s24, s24, s20\n"          /* P1 */
    "    vmov    s7, r8\n"                  /* 1.0 */
    "    vldr    s3, [r5, #12]\n"           /* A.w */
    "    vldr    s0, [r6, #12]\n"           /* C.w */
    "    vldr    s1, [r7, #60]\n"           /* M0[15] */
    "    vsub.f32 s3, s7, s3\n"             /* 1 - A.w */
    "    vsub.f32 s0, s7, s0\n"             /* 1 - C.w */
    "    vmul.f32 s24, s24, s3\n"           /* P1 * (1 - A.w) */
    "    vmul.f32 s28, s28, s0\n"           /* N1 * (1 - C.w) */
    "    vldmia  r0, {s20-s22}\n"           /* P0w */
    "    vldmia  r9, {s12-s14}\n"           /* N0w */
    "    vadd.f32 s24, s20, s24\n"
    "    vadd.f32 s28, s12, s28\n"
    "    vmul.f32 s28, s28, s1\n"           /* * M0[15] */
    "    vstmia  r0, {s24-s26}\n"
    "    vstmia  r9, {s28-s30}\n"
    "    str     r8, [r0, #12]\n"
    "    str     r8, [r9, #12]\n"
    "    add     r0, r0, #32\n"
    "    subs    r3, r3, #1\n"
    "    bne     1b\n"
    "    vmsr    fpscr, r4\n"
    "    vpop    {d8-d15}\n"
    "    pop     {r4-r10, pc}\n"
    ".size sk_vfp_run, .-sk_vfp_run\n");
#endif
