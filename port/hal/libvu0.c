/* libvu0 (sceVu0*) in scalar C (task 1.4a).
 *
 * Covers the 29 functions the game calls (1,201 call sites) plus the ones of the same library
 * that the oracle can check (InterVectorXYZ, CopyVectorXYZ, FTOI/ITOF, ViewScreenMatrix,
 * DropShadowMatrix). Not implemented, not referenced by the game: ClipScreen, ClipScreen3, ClipAll.
 * sceVu0RotCameraMatrix / sceVu0ViewClipMatrix are game code (effect_oth.c), not libvu0.
 *
 * How verified: every function was disassembled from SLUS_203.88 (addresses in
 * docs/phase1/1.4a-libvu0.md) and the order of floating-point operations below is the order of the
 * VU0 multiply-accumulate chains / EE FPU instructions in that machine code. Results were compared
 * with the EE oracle (tools/ee_oracle) on port/tests/libvu0 test vectors; see the doc for the
 * per-function exactness.
 *
 * Numeric contract (see fpenv.c): the host runs in round-toward-zero, flush-to-zero mode, SSE (x86)
 * or VFP (ARM) arithmetic, and this file is compiled without FMA contraction. Under those
 * conditions a plain C float mul/add equals one VU0 FMAC operation (exact result truncated) and
 * "vmadd" is mul-then-add with two truncations, as the oracle models it. Every sum below is written
 * in the same association order as the ACC chain of the original.
 *
 * Things the original does that plain C would not:
 *   - 0 - x instead of -x where the original subtracts from a zero register (differs for x == +0).
 *   - VU DIV / EE div.s by zero give +-FLT_MAX (sign = xor of the operand signs), not Inf: vu_div().
 *   - VU SQRT takes |x|.
 * Other non-finite handling (clamping of overflow) is not reproduced: in round-toward-zero mode a
 * finite overflow already yields FLT_MAX, which is what the EE produces; only Inf/NaN *inputs* differ.
 *
 * Aliasing: each function reads all of its inputs before its first store, exactly as the original
 * (which loads into VU registers first) -- or, where the original interleaves, in the same order.
 */
#include <stdlib.h>
#include <string.h>
#include "typedefs.h"
#include "platform.h"
#include "sce/libvu0.h"

#if defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#if defined(__i386__) && !defined(__SSE2_MATH__)
#warning "libvu0.c needs -msse2 -mfpmath=sse on x86 (x87 double rounding breaks bit-exactness)"
#endif

/* prototypes for library functions the game does not reference (no header declares them) */
void sceVu0CopyVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1);
void sceVu0InterVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2, float r);
void sceVu0FTOI4Vector(sceVu0IVECTOR v0, sceVu0FVECTOR v1);
void sceVu0FTOI0Vector(sceVu0IVECTOR v0, sceVu0FVECTOR v1);
void sceVu0ITOF4Vector(sceVu0FVECTOR v0, sceVu0IVECTOR v1);
void sceVu0ITOF0Vector(sceVu0FVECTOR v0, sceVu0IVECTOR v1);
/* register order from the machine code: a0 m, a1 n (3 floats, plane normal), a2 mode, f12..f14 light */
void sceVu0DropShadowMatrix(sceVu0FMATRIX m, float lx, float ly, float lz, float *n, int mode);
/* f12..f19 = scrz ax ay cx cy zmin zmax nearz, 9th float (farz) on the stack */
void sceVu0ViewScreenMatrix(sceVu0FMATRIX m, float scrz, float ax, float ay, float cx, float cy,
                            float zmin, float zmax, float nearz, float farz);

typedef union { float f; unsigned int u; } vu_fu;

/* Signed zero under flush-to-zero (task 2.1c): VFP11 FZ returns +0 for every underflow, the EE (and x86 SSE FTZ) keep the sign.
 * A zero sign can only matter where a result is stored or fed to something that looks at it, so:
 *   VM/VA/VS      one multiply/add/subtract whose result is used as is: the zero result is re-signed from the operand bits
 *                 (port_fp.h), cost one compare per operation;
 *   chains        (dot, cross, inter, matrix-vector) run on the raw host ops and are recomputed with VM/VA/VS only when the final
 *                 value is zero (a non-zero final value does not depend on the sign of a zero partial result): one compare per chain;
 *   RM/RA/RS      raw host ops where the zero sign is destroyed afterwards (sums of squares, 0.0f + x, 0.0f - x, ftoi of the value).
 * Operations that cannot underflow (x + 1.0f, int->float scaling, negation) stay plain C.
 * -DPORT_VFP11_NOFIX (tests only) removes the fix to show that the VFP11 host model fails without it. */
#include "port_fp.h"
#define RM(a, b) pfp_hw_mul(a, b)
#define RA(a, b) pfp_hw_add(a, b)
#define RS(a, b) pfp_hw_sub(a, b)
#define VU_UNLIKELY(x) __builtin_expect((x) != 0, 0)
#ifdef PORT_VFP11_NOFIX
#define VM(a, b) pfp_hw_mul(a, b)
#define VA(a, b) pfp_hw_add(a, b)
#define VS(a, b) pfp_hw_sub(a, b)
#define VU_ZFIX(slow, raw) (raw)
#else
#define VM(a, b) pfp_mul(a, b)
#define VA(a, b) pfp_add(a, b)
#define VS(a, b) pfp_sub(a, b)
/* chain value v computed on raw ops; when it is zero, evaluate the slow (fully re-signed) form instead. The slow form sits in
 * the cold branch only (it is an expression: re-evaluates the chain with VM/VA/VS). */
#define VU_ZFIX(slow, raw) ({ float v_ = (raw); if (VU_UNLIKELY(v_ == 0.0f)) v_ = (slow); v_; })
#endif

#define VU_FMAX_BITS 0x7F7FFFFFu

/* VU0 DIV / EE FPU div.s: a zero (or denormal, flushed) divisor gives +-FLT_MAX, sign = sa ^ sb */
static float vu_div(float a, float b)
{
    vu_fu x, y, r;
    x.f = a;
    y.f = b;
    if ((y.u & 0x7F800000u) == 0) {
        r.u = ((x.u ^ y.u) & 0x80000000u) | VU_FMAX_BITS;
        return r.f;
    }
    return pfp_div(a, b);
}

/* VU0 SQRT: square root of the magnitude */
static float vu_sqrt(float a)
{
    return __builtin_sqrtf(__builtin_fabsf(a));
}

/* r = ((c0 * x + c1 * y) + c2 * z) + c3 * w per lane: vmulax / vmadday / vmaddaz / vmaddw */
static void vu_mac(float *r, const float *c0, const float *c1, const float *c2, const float *c3,
                   float x, float y, float z, float w)
{
    int l;
    for (l = 0; l < 4; l++) {
        r[l] = VU_ZFIX(VA(VA(VA(VM(c0[l], x), VM(c1[l], y)), VM(c2[l], z)), VM(c3[l], w)),
                       RA(RA(RA(RM(c0[l], x), RM(c1[l], y)), RM(c2[l], z)), RM(c3[l], w)));
    }
}

/* m is a column-major float[16]; r = m * v (the ApplyMatrix chain) */
static void vu_apply(float *r, const float *m, const float *v)
{
    vu_mac(r, m, m + 4, m + 8, m + 12, v[0], v[1], v[2], v[3]);
}

/* VU max/min compare the raw words as sign-magnitude integers, no sanitising (oracle fp.fmax/fmin) */
static unsigned int vu_fmax(unsigned int a, unsigned int b)
{
    int sa = (int)a, sb = (int)b;
    return (unsigned int)((sa < 0 && sb < 0) ? (sa < sb ? sa : sb) : (sa > sb ? sa : sb));
}
static unsigned int vu_fmin(unsigned int a, unsigned int b)
{
    int sa = (int)a, sb = (int)b;
    return (unsigned int)((sa < 0 && sb < 0) ? (sa > sb ? sa : sb) : (sa < sb ? sa : sb));
}

/* vftoiN: truncate(f * 2^N) saturated to int32; denormals/zero -> 0 */
static int vu_ftoi(float f, int n)
{
    vu_fu u;
    unsigned int e, m, v;
    int s;
    u.f = f;
    e = (u.u >> 23) & 0xFF;
    if ((int)(e + n) >= 158) return (u.u >> 31) ? (int)0x80000000 : 0x7FFFFFFF;
    if (e == 0) return 0;
    m = (u.u & 0x7FFFFF) | 0x800000;
    s = (int)e - 150 + n;
    v = s >= 0 ? (m << s) : (s > -32 ? (m >> -s) : 0u);
    return (int)((u.u >> 31) ? (0u - v) : v);
}

/* ---- simple vector ops ---------------------------------------------------------------------- */

void sceVu0CopyVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1) /* 0x22ca90 */
{
    float t0 = v1[0], t1 = v1[1], t2 = v1[2], t3 = v1[3];
    v0[0] = t0; v0[1] = t1; v0[2] = t2; v0[3] = t3;
}

void sceVu0CopyVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1) /* 0x22d328: three scalar lw/sw pairs, w untouched */
{
    v0[0] = v1[0];
    v0[1] = v1[1];
    v0[2] = v1[2];
}

void sceVu0CopyMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1) /* 0x22caa0 */
{
    float t[16];
    int i;
    float *a = (float *)m0, *b = (float *)m1;
    for (i = 0; i < 16; i++) t[i] = b[i];
    for (i = 0; i < 16; i++) a[i] = t[i];
}

void sceVu0UnitMatrix(sceVu0FMATRIX m) /* 0x22cb08 */
{
    float *a = (float *)m;
    int i;
    for (i = 0; i < 16; i++) a[i] = 0.0f;
    a[0] = a[5] = a[10] = a[15] = 1.0f;
}

void sceVu0AddVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2) /* 0x22ca00 */
{
    float r0 = VA(v1[0], v2[0]), r1 = VA(v1[1], v2[1]), r2 = VA(v1[2], v2[2]), r3 = VA(v1[3], v2[3]);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0SubVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2) /* 0x22ca18 */
{
    float r0 = VS(v1[0], v2[0]), r1 = VS(v1[1], v2[1]), r2 = VS(v1[2], v2[2]), r3 = VS(v1[3], v2[3]);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0MulVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2) /* 0x22ca30 */
{
    float r0 = VM(v1[0], v2[0]), r1 = VM(v1[1], v2[1]), r2 = VM(v1[2], v2[2]), r3 = VM(v1[3], v2[3]);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0ScaleVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, float s) /* 0x22ca48: w scaled too */
{
    float r0 = VM(v1[0], s), r1 = VM(v1[1], s), r2 = VM(v1[2], s), r3 = VM(v1[3], s);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0ScaleVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1, float s) /* 0x22d378: w copied from v1 */
{
    float r0 = VM(v1[0], s), r1 = VM(v1[1], s), r2 = VM(v1[2], s), r3 = v1[3];
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

/* DIV unit: Q = 1.0 / q (zero divisor -> +-FLT_MAX), then v * Q. NOT v / q. */
void sceVu0DivVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, float q) /* 0x22c998 */
{
    float Q = vu_div(1.0f, q);
    float r0 = VM(v1[0], Q), r1 = VM(v1[1], Q), r2 = VM(v1[2], Q), r3 = VM(v1[3], Q);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0DivVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1, float q) /* 0x22c9b8: w copied from v1 */
{
    float Q = vu_div(1.0f, q);
    float r0 = VM(v1[0], Q), r1 = VM(v1[1], Q), r2 = VM(v1[2], Q), r3 = v1[3];
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

/* v0 = v1 * r + v2 * (1 - r)   (vmulax then vmaddx), w included */
void sceVu0InterVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2, float r) /* 0x22c9d8 */
{
    float s = 1.0f - r;
    float r0 = VU_ZFIX(VA(VM(v1[0], r), VM(v2[0], s)), RA(RM(v1[0], r), RM(v2[0], s)));
    float r1 = VU_ZFIX(VA(VM(v1[1], r), VM(v2[1], s)), RA(RM(v1[1], r), RM(v2[1], s)));
    float r2 = VU_ZFIX(VA(VM(v1[2], r), VM(v2[2], s)), RA(RM(v1[2], r), RM(v2[2], s)));
    float r3 = VU_ZFIX(VA(VM(v1[3], r), VM(v2[3], s)), RA(RM(v1[3], r), RM(v2[3], s)));
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

void sceVu0InterVectorXYZ(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2, float r) /* 0x22d348: w = v1.w */
{
    float s = 1.0f - r;
    float r0 = VU_ZFIX(VA(VM(v1[0], r), VM(v2[0], s)), RA(RM(v1[0], r), RM(v2[0], s)));
    float r1 = VU_ZFIX(VA(VM(v1[1], r), VM(v2[1], s)), RA(RM(v1[1], r), RM(v2[1], s)));
    float r2 = VU_ZFIX(VA(VM(v1[2], r), VM(v2[2], s)), RA(RM(v1[2], r), RM(v2[2], s)));
    float r3 = v1[3];
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = r3;
}

/* lane-wise max(v, min) then min(.., max), on raw words (see vu_fmax) */
void sceVu0ClampVector(sceVu0FVECTOR v0, sceVu0FVECTOR v1, float min, float max) /* 0x22cdf0 */
{
    vu_fu lo, hi, t[4];
    int i;
    lo.f = min;
    hi.f = max;
    for (i = 0; i < 4; i++) {
        t[i].f = v1[i];
        t[i].u = vu_fmax(t[i].u, lo.u);
        t[i].u = vu_fmin(t[i].u, hi.u);
    }
    for (i = 0; i < 4; i++) v0[i] = t[i].f;
}

void sceVu0FTOI4Vector(sceVu0IVECTOR v0, sceVu0FVECTOR v1) /* 0x22cac8 */
{
    int a = vu_ftoi(v1[0], 4), b = vu_ftoi(v1[1], 4), c = vu_ftoi(v1[2], 4), d = vu_ftoi(v1[3], 4);
    v0[0] = a; v0[1] = b; v0[2] = c; v0[3] = d;
}

void sceVu0FTOI0Vector(sceVu0IVECTOR v0, sceVu0FVECTOR v1) /* 0x22cad8 */
{
    int a = vu_ftoi(v1[0], 0), b = vu_ftoi(v1[1], 0), c = vu_ftoi(v1[2], 0), d = vu_ftoi(v1[3], 0);
    v0[0] = a; v0[1] = b; v0[2] = c; v0[3] = d;
}

void sceVu0ITOF4Vector(sceVu0FVECTOR v0, sceVu0IVECTOR v1) /* 0x22cae8: int -> float (truncating), then * 2^-4 (exact) */
{
    float a = (float)v1[0] * 0.0625f, b = (float)v1[1] * 0.0625f, c = (float)v1[2] * 0.0625f, d = (float)v1[3] * 0.0625f;
    v0[0] = a; v0[1] = b; v0[2] = c; v0[3] = d;
}

void sceVu0ITOF0Vector(sceVu0FVECTOR v0, sceVu0IVECTOR v1) /* 0x22caf8 */
{
    float a = (float)v1[0], b = (float)v1[1], c = (float)v1[2], d = (float)v1[3];
    v0[0] = a; v0[1] = b; v0[2] = c; v0[3] = d;
}

/* ---- dot / cross / normalise -------------------------------------------------------------- */

float sceVu0InnerProduct(sceVu0FVECTOR v0, sceVu0FVECTOR v1) /* 0x22c880 */
{
    return VU_ZFIX(VA(VA(VM(v0[0], v1[0]), VM(v0[1], v1[1])), VM(v0[2], v1[2])),
                   RA(RA(RM(v0[0], v1[0]), RM(v0[1], v1[1])), RM(v0[2], v1[2])));
}

/* cross product v1 x v2; every product is rounded separately (vopmula, vopmsub); w = 0 */
void sceVu0OuterProduct(sceVu0FVECTOR v0, sceVu0FVECTOR v1, sceVu0FVECTOR v2) /* 0x22c860 */
{
    float x = VU_ZFIX(VS(VM(v1[1], v2[2]), VM(v2[1], v1[2])), RS(RM(v1[1], v2[2]), RM(v2[1], v1[2])));
    float y = VU_ZFIX(VS(VM(v1[2], v2[0]), VM(v2[2], v1[0])), RS(RM(v1[2], v2[0]), RM(v2[2], v1[0])));
    float z = VU_ZFIX(VS(VM(v1[0], v2[1]), VM(v2[0], v1[1])), RS(RM(v1[0], v2[1]), RM(v2[0], v1[1])));
    v0[0] = x; v0[1] = y; v0[2] = z; v0[3] = 0.0f;
}

/* Q = sqrt(|x*x + y*y + z*z|); Q = 1.0 / (0 + Q); v0.xyz = v1.xyz * Q; w = 0.
 * A zero vector gives Q = +FLT_MAX and the result (0, 0, 0, 0) (0 * FLT_MAX), not NaN. */
void sceVu0Normalize(sceVu0FVECTOR v0, sceVu0FVECTOR v1) /* 0x22c8a8 */
{
    float x = v1[0], y = v1[1], z = v1[2];
    float s = RA(RA(RM(x, x), RM(y, y)), RM(z, z)); /* squares: +0 whatever the flush */
    float q = 0.0f + vu_sqrt(s);
    float Q = vu_div(1.0f, q);
    float r0 = VM(x, Q), r1 = VM(y, Q), r2 = VM(z, Q);
    v0[0] = r0; v0[1] = r1; v0[2] = r2; v0[3] = 0.0f;
}

/* ---- matrices ------------------------------------------------------------------------------ */

void sceVu0ApplyMatrix(sceVu0FVECTOR v0, sceVu0FMATRIX m, sceVu0FVECTOR v1) /* 0x22c7e8 */
{
    float r[4];
    vu_apply(r, (const float *)m, v1);
    v0[0] = r[0]; v0[1] = r[1]; v0[2] = r[2]; v0[3] = r[3];
}

/* Task 6.18 (run setting vu0cache, ZERO_VU0CACHE, default 1): sceVu0MulMatrix and sceVu0RotMatrixX/Y/Z are pure functions of their inputs (no VU0 register is touched, no global state is read
 * besides the FP environment, which is fixed), and the game calls them every tick with the same inputs for everything that stands still (furniture, doors, the room, a camera at rest).
 * Content-addressed caches, direct mapped, allocated on first use: 512 entries of 192 B (MulMatrix key 128 B) and 512 entries of 148 B (Rot key 68 B + axis) = 170 KB. */
extern int port_cut618(int id);
extern unsigned port_cut618_cnt[8];
#ifndef PORT_CUT618_VU0CACHE
#define PORT_CUT618_VU0CACHE 2
#endif
#define VC_ENT 512
typedef struct { unsigned k[32]; unsigned o[16]; int valid; } VcMul;
typedef struct { unsigned k[17]; unsigned o[16]; int valid; } VcRot;
static VcMul *vc_mul; static VcRot *vc_rot;
static inline unsigned vc_hash(const unsigned *k, int n)
{
    unsigned h = 2166136261u;
    int i;
    for (i = 0; i < n; i++) h = (h ^ k[i]) * 16777619u;
    return (h ^ (h >> 15)) & (VC_ENT - 1);
}
static int vc_on(void)
{
    static int v = -1;
    if (v < 0) v = port_cut618(PORT_CUT618_VU0CACHE);
    return v;
}
/* returns the entry to fill on a miss, or NULL after a hit (m0 is written) or when the cache is off */
static VcRot *vc_rot_get(int axis, float *m0, const float *m1, float r, unsigned key[17], int *hit)
{
    VcRot *e;
    *hit = 0;
    if (!vc_on()) return NULL;
    if (!vc_rot) { vc_rot = (VcRot *)(ALLOC_INJ("libvu0.rot_cache") ? 0 : calloc(VC_ENT, sizeof(VcRot))); if (!vc_rot) { ALLOC_FAIL("libvu0.rot_cache", VC_ENT * sizeof(VcRot)); return NULL; } }
    memcpy(key, m1, 64);
    memcpy(&key[16], &r, 4);
    key[16] ^= (unsigned)axis * 0x9E3779B9u;      /* the axis is part of the key without a 18th word: the xor cannot collide with another (axis, float) pair of the same slot because the compare also uses it */
    port_cut618_cnt[5]++;
    e = &vc_rot[vc_hash(key, 17)];
    if (e->valid && memcmp(e->k, key, 68) == 0) { memcpy(m0, e->o, 64); port_cut618_cnt[4]++; *hit = 1; return NULL; }
    return e;
}
static void vc_rot_put(VcRot *e, const unsigned key[17], const float *m0)
{
    if (!e) return;
    memcpy(e->k, key, 68); memcpy(e->o, m0, 64); e->valid = 1;
}

/* m0 = m1 * m2: column j of m0 = m1 applied to column j of m2. m1 is held in registers by the
 * original, m2 is read and m0 written one column at a time (so m0 == m2 and m0 == m1 are fine). */
void sceVu0MulMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1, sceVu0FMATRIX m2) /* 0x22c818 */
{
    float a[16], r[4];
    const float *b = (const float *)m1;
    float *o = (float *)m0;
    const float *c = (const float *)m2;
    int i, j;
    VcMul *e = NULL;
    unsigned key[32];
    if (vc_on()) {
        if (!vc_mul) { vc_mul = (VcMul *)(ALLOC_INJ("libvu0.mul_cache") ? 0 : calloc(VC_ENT, sizeof(VcMul))); if (!vc_mul) ALLOC_FAIL("libvu0.mul_cache", VC_ENT * sizeof(VcMul)); }
        if (vc_mul) {
            memcpy(key, b, 64); memcpy(key + 16, c, 64);
            port_cut618_cnt[7]++;
            e = &vc_mul[vc_hash(key, 32)];
            if (e->valid && memcmp(e->k, key, sizeof key) == 0) { memcpy(o, e->o, 64); port_cut618_cnt[6]++; return; }
        }
    }
    for (i = 0; i < 16; i++) a[i] = b[i];
    for (j = 0; j < 4; j++) {
        vu_apply(r, a, c + 4 * j);
        for (i = 0; i < 4; i++) o[4 * j + i] = r[i];
    }
    if (e) { memcpy(e->k, key, sizeof key); memcpy(e->o, o, 64); e->valid = 1; }
}

void sceVu0TransposeMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1) /* 0x22c8e0 */
{
    float t[16];
    const float *b = (const float *)m1;
    float *a = (float *)m0;
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) t[4 * j + i] = b[4 * i + j];
    for (i = 0; i < 16; i++) a[i] = t[i];
}

/* Rigid-transform inverse: transpose of the 3x3 part (column w = 0), translation = 0 - R^T t,
 * m0[3][3] = m1[3][3]. The (0 - x) form matters for x == +0. */
void sceVu0InversMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1) /* 0x22c928 */
{
    const float *b = (const float *)m1;
    float *a = (float *)m0;
    float c0[3], c1[3], c2[3], t[3], r[3], w;
    c0[0] = b[0]; c0[1] = b[1]; c0[2] = b[2];
    c1[0] = b[4]; c1[1] = b[5]; c1[2] = b[6];
    c2[0] = b[8]; c2[1] = b[9]; c2[2] = b[10];
    t[0] = b[12]; t[1] = b[13]; t[2] = b[14];
    w = b[15];
    {
        /* result columns k0..k2 = rows of the input rotation; translation = 0 - (k0*t.x + k1*t.y) + k2*t.z chain */
        float k0[3], k1[3], k2[3], p;
        int l;
        k0[0] = c0[0]; k0[1] = c1[0]; k0[2] = c2[0];
        k1[0] = c0[1]; k1[1] = c1[1]; k1[2] = c2[1];
        k2[0] = c0[2]; k2[1] = c1[2]; k2[2] = c2[2];
        for (l = 0; l < 3; l++) {
            p = RM(k0[l], t[0]);            /* 0.0f - p below turns a zero p of either sign into +0 */
            p = RA(p, RM(k1[l], t[1]));
            p = RA(p, RM(k2[l], t[2]));
            r[l] = 0.0f - p;
        }
        a[0] = k0[0]; a[1] = k0[1]; a[2] = k0[2]; a[3] = 0.0f;
        a[4] = k1[0]; a[5] = k1[1]; a[6] = k1[2]; a[7] = 0.0f;
        a[8] = k2[0]; a[9] = k2[1]; a[10] = k2[2]; a[11] = 0.0f;
    }
    a[12] = r[0]; a[13] = r[1]; a[14] = r[2]; a[15] = w;
}

/* m0 = m1 with xyz of its last column increased by tv.xyz (0 + x is not x for x == -0: kept as is) */
void sceVu0TransMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1, sceVu0FVECTOR tv) /* 0x22ca60 */
{
    const float *b = (const float *)m1;
    float *a = (float *)m0;
    float t[12], r0 = VA(b[12], tv[0]), r1 = VA(b[13], tv[1]), r2 = VA(b[14], tv[2]), r3 = b[15];
    int i;
    for (i = 0; i < 12; i++) t[i] = b[i];
    for (i = 0; i < 12; i++) a[i] = t[i];
    a[12] = r0; a[13] = r1; a[14] = r2; a[15] = r3;
}

/* ---- rotations (polynomial sine/cosine of _sceVu0ecossin, 0x22cb30) ------------------------ */

/* x = reduced angle (pi/2 -/+ |angle| with the sign handling of the callers), neg = angle < 0.
 * s = x + c3 x^3 + c2 x^5 + c1 x^7 + c0 x^9 (summed in that order, powers built by repeated * x^2);
 * *cs = s; *sn = +-sqrt(|1 - s*s|) with a minus sign when the original angle was negative. */
static void vu_ecossin(float x, int neg, float *sn, float *cs)
{
    vu_fu c[4];
    float t[4], x2, acc, s, s2, w, q;
    int i;
    c[0].u = 0x362E9C14u; c[1].u = 0xB94FB21Fu; c[2].u = 0x3C08873Eu; c[3].u = 0xBE2AAAA4u;
    acc = 0.0f + x;
    /* raw ops: s = 0.0f + acc below is +0 for a zero acc of either sign, and s*s is +0 */
    x2 = RM(x, x);
    for (i = 0; i < 4; i++) t[i] = RM(c[i].f, x);
    for (i = 0; i < 4; i++) t[i] = RM(t[i], x2);
    for (i = 0; i < 3; i++) t[i] = RM(t[i], x2);
    acc = RA(acc, t[3]);
    t[0] = RM(t[0], x2); t[1] = RM(t[1], x2);
    acc = RA(acc, t[2]);
    t[0] = RM(t[0], x2);
    acc = RA(acc, t[1]);
    acc = RA(acc, t[0]);
    s = 0.0f + acc;
    s2 = RM(s, s);
    w = 1.0f - s2;
    q = 0.0f + vu_sqrt(w);
    *sn = neg ? (0.0f - q) : (0.0f + q);
    *cs = s;
}

/* pi/2 as the original's constant 0x3fc90fdb */
static void vu_rotprep(float a, float *sn, float *cs)
{
    vu_fu pio2;
    pio2.u = 0x3FC90FDBu;
    if (a < 0.0f) vu_ecossin(pio2.f + a, 1, sn, cs);
    else vu_ecossin(pio2.f - a, 0, sn, cs);
}

/* o = A * (columns of m1), column by column (read column, write column) */
static void vu_rotapply(float *o, const float *m1, const float A[4][4])
{
    int j, l;
    for (j = 0; j < 4; j++) {
        float r[4];
        const float *v = m1 + 4 * j;
        vu_mac(r, A[0], A[1], A[2], A[3], v[0], v[1], v[2], v[3]);
        for (l = 0; l < 4; l++) o[4 * j + l] = r[l];
    }
}

void sceVu0RotMatrixZ(sceVu0FMATRIX m0, sceVu0FMATRIX m1, float rz) /* 0x22cba8 */
{
    float sn, cs, A[4][4];
    unsigned key[17];
    int hit;
    VcRot *e = vc_rot_get(2, (float *)m0, (const float *)m1, rz, key, &hit);
    if (hit) return;
    vu_rotprep(rz, &sn, &cs);
    A[0][0] = 0.0f + cs; A[0][1] = 0.0f + sn; A[0][2] = 0.0f; A[0][3] = 0.0f;
    A[1][0] = 0.0f - sn; A[1][1] = 0.0f + cs; A[1][2] = 0.0f; A[1][3] = 0.0f;
    A[2][0] = 0.0f; A[2][1] = 0.0f; A[2][2] = 1.0f; A[2][3] = 0.0f;
    A[3][0] = 0.0f; A[3][1] = 0.0f; A[3][2] = 0.0f; A[3][3] = 1.0f;
    vu_rotapply((float *)m0, (const float *)m1, A);
    vc_rot_put(e, key, (const float *)m0);
}

void sceVu0RotMatrixX(sceVu0FMATRIX m0, sceVu0FMATRIX m1, float rx) /* 0x22cc50 */
{
    float sn, cs, A[4][4];
    unsigned key[17];
    int hit;
    VcRot *e = vc_rot_get(0, (float *)m0, (const float *)m1, rx, key, &hit);
    if (hit) return;
    vu_rotprep(rx, &sn, &cs);
    A[0][0] = 0.0f + 1.0f; A[0][1] = 0.0f; A[0][2] = 0.0f; A[0][3] = 0.0f;
    A[1][0] = 0.0f; A[1][1] = 0.0f + cs; A[1][2] = 0.0f + sn; A[1][3] = 0.0f;
    A[2][0] = 0.0f; A[2][1] = 0.0f - sn; A[2][2] = 0.0f + cs; A[2][3] = 0.0f;
    A[3][0] = 0.0f; A[3][1] = 0.0f; A[3][2] = 0.0f; A[3][3] = 0.0f + 1.0f;
    vu_rotapply((float *)m0, (const float *)m1, A);
    vc_rot_put(e, key, (const float *)m0);
}

void sceVu0RotMatrixY(sceVu0FMATRIX m0, sceVu0FMATRIX m1, float ry) /* 0x22ccf8 */
{
    float sn, cs, A[4][4];
    unsigned key[17];
    int hit;
    VcRot *e = vc_rot_get(1, (float *)m0, (const float *)m1, ry, key, &hit);
    if (hit) return;
    vu_rotprep(ry, &sn, &cs);
    A[0][0] = 0.0f + cs; A[0][1] = 0.0f; A[0][2] = 0.0f - sn; A[0][3] = 0.0f;
    A[1][0] = 0.0f; A[1][1] = 0.0f + 1.0f; A[1][2] = 0.0f; A[1][3] = 0.0f;
    A[2][0] = 0.0f + sn; A[2][1] = 0.0f; A[2][2] = 0.0f + cs; A[2][3] = 0.0f;
    A[3][0] = 0.0f; A[3][1] = 0.0f; A[3][2] = 0.0f; A[3][3] = 0.0f + 1.0f;
    vu_rotapply((float *)m0, (const float *)m1, A);
    vc_rot_put(e, key, (const float *)m0);
}

/* m0 = Rx * Ry * Rz * m1: Z into m0, then Y and X in place */
void sceVu0RotMatrix(sceVu0FMATRIX m0, sceVu0FMATRIX m1, sceVu0FVECTOR rot) /* 0x22cda0 */
{
    sceVu0RotMatrixZ(m0, m1, rot[2]);
    sceVu0RotMatrixY(m0, m0, rot[1]);
    sceVu0RotMatrixX(m0, m0, rot[0]);
}

/* ---- camera / light / projection matrices (composed exactly as the original calls) -------- */

void sceVu0CameraMatrix(sceVu0FMATRIX m, sceVu0FVECTOR p, sceVu0FVECTOR zd, sceVu0FVECTOR yd) /* 0x22ce18 */
{
    float M[16], T[4];
    sceVu0UnitMatrix((sceVu0FVECTOR *)M);
    sceVu0OuterProduct(T, yd, zd);
    sceVu0Normalize(M, T);
    sceVu0Normalize(M + 8, zd);
    sceVu0OuterProduct(M + 4, M + 8, M);
    sceVu0TransMatrix((sceVu0FVECTOR *)M, (sceVu0FVECTOR *)M, p);
    sceVu0InversMatrix(m, (sceVu0FVECTOR *)M);
}

void sceVu0NormalLightMatrix(sceVu0FMATRIX m, sceVu0FVECTOR l0, sceVu0FVECTOR l1, sceVu0FVECTOR l2) /* 0x22cec8 */
{
    float T[4];
    float *a = (float *)m;
    sceVu0ScaleVector(T, l0, -1.0f);
    sceVu0Normalize(a, T);
    sceVu0ScaleVector(T, l1, -1.0f);
    sceVu0Normalize(a + 4, T);
    sceVu0ScaleVector(T, l2, -1.0f);
    sceVu0Normalize(a + 8, T);
    a[12] = 0.0f; a[13] = 0.0f; a[14] = 0.0f; a[15] = 1.0f;
    sceVu0TransposeMatrix(m, m);
}

/* four CopyVector calls in this order (matters if an input aliases m) */
void sceVu0LightColorMatrix(sceVu0FMATRIX m, sceVu0FVECTOR c0, sceVu0FVECTOR c1, sceVu0FVECTOR c2, sceVu0FVECTOR a) /* 0x22cf88 */
{
    float *o = (float *)m;
    sceVu0CopyVector(o, c0);
    sceVu0CopyVector(o + 4, c1);
    sceVu0CopyVector(o + 8, c2);
    sceVu0CopyVector(o + 12, a);
}

static float vu_neg(float x) /* neg.s: exact sign flip */
{
    vu_fu u;
    u.f = x;
    u.u ^= 0x80000000u;
    return u.f;
}

/* EE FPU scalar code in the original (round toward zero, div.s by zero -> +-FLT_MAX) */
void sceVu0ViewScreenMatrix(sceVu0FMATRIX m, float scrz, float ax, float ay, float cx, float cy,
                            float zmin, float zmax, float nearz, float farz) /* 0x22cff0 */
{
    float *o = (float *)m;
    float T[16];
    float t0 = VA(vu_neg(zmin), zmax);
    float a = VM(VM(farz, nearz), t0);
    float b = VA(VM(vu_neg(zmax), nearz), VM(zmin, farz));
    float d = VA(vu_neg(nearz), farz);
    a = vu_div(a, d);
    b = vu_div(b, d);
    sceVu0UnitMatrix(m);
    o[5] = scrz; o[0] = scrz;
    o[10] = 0.0f; o[15] = 0.0f;
    o[11] = 1.0f; o[14] = 1.0f;
    sceVu0UnitMatrix((sceVu0FVECTOR *)T);
    T[0] = ax; T[5] = ay; T[10] = a; T[12] = cx; T[13] = cy; T[14] = b;
    sceVu0MulMatrix(m, (sceVu0FVECTOR *)T, m);
}

/* planar projected shadow matrix; EE FPU scalar code, two branches on mode */
void sceVu0DropShadowMatrix(sceVu0FMATRIX m, float lx, float ly, float lz, float *n, int mode) /* 0x22d0f8 */
{
    float *o = (float *)m;
    float n0 = n[0], n1 = n[1], n2 = n[2];
    if (mode) {
        float p0 = VM(lx, n0), p1 = VM(ly, n1), p2 = VM(lz, n2);
        float k, r4, r1;
        o[3] = lx; o[7] = ly; o[11] = lz;
        o[12] = vu_neg(n0); o[13] = vu_neg(n1); o[14] = vu_neg(n2);
        k = VA(p0, p1);
        k = VA(k, p2);
        k = 1.0f - k;
        r4 = VM(ly, n0);
        r1 = VM(lx, n1);
        o[4] = r4;
        o[1] = r1;
        o[8] = VM(lz, n0);
        o[9] = VM(lz, n1);
        o[15] = k - 1.0f;
        o[0] = VA(p0, k);
        o[5] = VA(p1, k);
        o[10] = VA(p2, k);
        o[2] = VM(lx, n2);
        o[6] = VM(ly, n2);
    } else {
        float p0 = VM(lx, n0), p1 = VM(ly, n1), p2 = VM(lz, n2);
        float dot, f1, r3 = VM(ly, n0), r12 = VM(lx, n2), r10 = VM(lz, n1), r13, r2, r4, r7;
        float x9 = vu_neg(n0), x11 = vu_neg(n1);
        o[3] = 0.0f; o[7] = 0.0f; o[11] = 0.0f;
        dot = VA(p0, p1);
        dot = VA(dot, p2);
        f1 = vu_div(-1.0f, dot);
        p0 = VS(p0, dot);
        p1 = VS(p1, dot);
        p2 = VS(p2, dot);
        r13 = VM(ly, n2);
        r2 = VM(lz, n0);
        r4 = VM(lx, n1);
        r7 = vu_neg(n2);
        o[15] = VM(f1, vu_neg(dot));
        o[0] = VM(f1, p0);
        o[4] = VM(f1, r3);
        o[8] = VM(f1, r2);
        o[12] = VM(f1, x9);
        o[1] = VM(f1, r4);
        o[5] = VM(f1, p1);
        o[9] = VM(f1, r10);
        o[13] = VM(f1, x11);
        o[2] = VM(f1, r12);
        o[6] = VM(f1, r13);
        o[10] = VM(f1, p2);
        o[14] = VM(f1, r7);
    }
}

/* ---- projection ---------------------------------------------------------------------------- */

/* clip-space w is NOT divided (vmulq.xyz): out = (x/w, y/w, z/w, w) as fixed point.
 * mode == 0: all four lanes ftoi4; mode != 0: x, y ftoi4, z, w ftoi0 (the vftoi0.zw only runs when mode != 0;
 * the vftoi4 sits in the branch delay slot and always runs). */
static void vu_rtp(int *o, const float *m, const float *v, int mode)
{
    float r[4], Q;
    vu_apply(r, m, v);
    Q = vu_div(1.0f, r[3]);
    r[0] = RM(r[0], Q); r[1] = RM(r[1], Q); r[2] = RM(r[2], Q); /* only ftoi sees them */
    o[0] = vu_ftoi(r[0], 4);
    o[1] = vu_ftoi(r[1], 4);
    if (mode) {
        o[2] = vu_ftoi(r[2], 0);
        o[3] = vu_ftoi(r[3], 0);
    } else {
        o[2] = vu_ftoi(r[2], 4);
        o[3] = vu_ftoi(r[3], 4);
    }
}

void sceVu0RotTransPers(sceVu0IVECTOR v0, sceVu0FMATRIX m0, sceVu0FVECTOR v1, int mode) /* 0x22d2e0 */
{
    vu_rtp(v0, (const float *)m0, v1, mode);
}

/* The original is a do-while on n (n <= 0 would run ~2^32 times); here n <= 0 does nothing.
 * Element i is read before element i is written, so v0 == v1 (as int/float views) is safe. */
void sceVu0RotTransPersN(sceVu0IVECTOR *v0, sceVu0FMATRIX m0, sceVu0FVECTOR *v1, int n, int mode) /* 0x22d288 */
{
    int i;
    for (i = 0; i < n; i++) vu_rtp(v0[i], (const float *)m0, v1[i], mode);
}
