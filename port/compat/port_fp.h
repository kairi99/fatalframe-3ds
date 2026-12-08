/* EE floating-point corner cases the host would otherwise get wrong (task 2.1). Force-included with port_force.h.
 *
 * The EE FPU has no Inf and no NaN. Plain C on the host does: x/0 and 0/0 give Inf/NaN, and float->int conversion of an
 * out-of-range value gives INT_MIN on x86 (cvttss2si) but saturates on ARM; NaN/Inf then leak into game state and, as
 * packet words, into the graphics trace, differently per platform. Found with ZERO_FPE=1 (hal/fpenv.c) on the first 3000 ticks:
 * three sites only (camera.c CompleCameraPos x2, effect_oth.c SetEffSQTex). The sites call these helpers under TARGET_NATIVE.
 *   port_fdiv  EE div.s: a divisor of +-0 (or a denormal, which the EE reads as 0) gives +-FLT_MAX, sign = xor of the signs.
 *   port_f2i   EE cvt.w.s: saturates (+ -> 0x7fffffff, - -> 0x80000000); NaN cannot occur, we return 0 as ARM does. */
#ifndef PORT_FP_H
#define PORT_FP_H
/* ---- task 2.1c: VFP11 flush-to-zero returns +0 whatever the sign of the true result -------------------------------------
 * (VFP11 TRM ARM DDI 0274H, 1.5.2 and 5.9: "replaced with a positive zero"; subnormal INPUTS also read as +0, 1.5.2/1.5.4).
 * x86 SSE FTZ and the EE keep the sign. Wherever bit-exactness with the oracle matters (software VU0, libvu0) a zero result is
 * therefore re-signed in software from the ORIGINAL operand bits; the test is behind `r == 0`, so the common path costs one
 * compare. Rules (oracle tools/ee_oracle/fp.py): product/quotient: sign = xor of operand signs; a/sqrt(|b|): sign of a;
 * sum: both operands zero -> -0 only if both -0; exact cancellation -> +0; otherwise (underflow) the sign of the larger operand.
 * A subnormal operand counts as a zero of its own sign.
 * Host model: building with -DPORT_VFP11_MODEL adds a runtime switch (port_vfp11_model) that makes the host primitives below
 * behave like a VFP11: subnormal inputs read as +0 and an underflowed (zero-from-non-zero) result is +0. */
#ifdef PORT_VFP11_MODEL
extern int port_vfp11_model;
#endif
typedef union { float f; unsigned u; } pfp_fu;
static inline unsigned pfp_bits(float f) { pfp_fu x; x.f = f; return x.u; }
static inline float pfp_flt(unsigned u) { pfp_fu x; x.u = u; return x.f; }
#ifdef PORT_VFP11_MODEL
static inline float pfp_in(float a) /* subnormal (not zero!) -> +0 */
{
    unsigned u = pfp_bits(a);
    return (port_vfp11_model && (u & 0x7f800000u) == 0 && (u & 0x007fffffu)) ? 0.0f : a;
}
static inline float pfp_hw_mul(float a, float b)
{
    float fa = pfp_in(a), fb = pfp_in(b), r = fa * fb;
    if (port_vfp11_model && r == 0.0f && fa != 0.0f && fb != 0.0f) r = 0.0f;
    return r;
}
static inline float pfp_hw_add(float a, float b)
{
    float fa = pfp_in(a), fb = pfp_in(b), r = fa + fb;
    if (port_vfp11_model && r == 0.0f && !(fa == 0.0f && fb == 0.0f)) r = 0.0f;
    return r;
}
static inline float pfp_hw_sub(float a, float b)
{
    float fa = pfp_in(a), fb = pfp_in(b), r = fa - fb;
    if (port_vfp11_model && r == 0.0f && !(fa == 0.0f && fb == 0.0f)) r = 0.0f;
    return r;
}
static inline float pfp_hw_div(float a, float b)
{
    float fa = pfp_in(a), fb = pfp_in(b), r = fa / fb;
    if (port_vfp11_model && r == 0.0f && fa != 0.0f) r = 0.0f;
    return r;
}
/* double -> float narrowing (vu rsqrt): d != 0 and a zero result means underflow */
static inline float pfp_hw_d2f(double d)
{
    float r = (float)d;
    if (port_vfp11_model && r == 0.0f && d != 0.0) r = 0.0f;
    return r;
}
#else
static inline float pfp_hw_mul(float a, float b) { return a * b; }
static inline float pfp_hw_add(float a, float b) { return a + b; }
static inline float pfp_hw_sub(float a, float b) { return a - b; }
static inline float pfp_hw_div(float a, float b) { return a / b; }
static inline float pfp_hw_d2f(double d) { return (float)d; }
#endif
/* zero-result sign rules on raw operand bits */
static inline unsigned pfp_zmul(unsigned a, unsigned b) { return (a ^ b) & 0x80000000u; }
static inline unsigned pfp_zadd(unsigned a, unsigned b) /* a + b, b already negated for a subtraction */
{
    unsigned ma = a & 0x7fffffffu, mb = b & 0x7fffffffu;
    if (ma < 0x00800000u) ma = 0;
    if (mb < 0x00800000u) mb = 0;
    if (!ma && !mb) return a & b & 0x80000000u;
    if (ma == mb) return 0;
    return (ma > mb ? a : b) & 0x80000000u;
}
/* zero-result slow paths kept out of line (cold): the hot path is the host operation, one compare and a never-taken branch */
#define PFP_COLD __attribute__((noinline, cold, unused))
static PFP_COLD float pfp_zero_mul(float a, float b) { return pfp_flt(pfp_zmul(pfp_bits(a), pfp_bits(b))); }
static PFP_COLD float pfp_zero_add(float a, float b) { return pfp_flt(pfp_zadd(pfp_bits(a), pfp_bits(b))); }
static PFP_COLD float pfp_zero_sub(float a, float b) { return pfp_flt(pfp_zadd(pfp_bits(a), pfp_bits(b) ^ 0x80000000u)); }
static inline float pfp_mul(float a, float b)
{
    float r = pfp_hw_mul(a, b);
    if (__builtin_expect(r == 0.0f, 0)) r = pfp_zero_mul(a, b);
    return r;
}
static inline float pfp_add(float a, float b)
{
    float r = pfp_hw_add(a, b);
    if (__builtin_expect(r == 0.0f, 0)) r = pfp_zero_add(a, b);
    return r;
}
static inline float pfp_sub(float a, float b)
{
    float r = pfp_hw_sub(a, b);
    if (__builtin_expect(r == 0.0f, 0)) r = pfp_zero_sub(a, b);
    return r;
}
static inline float pfp_div(float a, float b) /* b non-zero, finite */
{
    float r = pfp_hw_div(a, b);
    if (__builtin_expect(r == 0.0f, 0)) r = pfp_zero_mul(a, b);
    return r;
}
/* FPSCR the ARM build runs with (task 2.1c): RunFast + round toward zero. HAL_FPSCR_MASK covers DN, FZ, RMode, STRIDE, LEN and
 * the five exception-enable bits; the sticky flags (N Z C V, IDC, IXC UFC OFC DZC IOC) are deliberately outside it. */
#define HAL_FPSCR_WANT 0x03C00000u
#define HAL_FPSCR_MASK 0x03F71F00u
static inline float port_fdiv(float a, float b)
{
    union { float f; unsigned u; } x, y, r;
    x.f = a; y.f = b;
    if ((y.u & 0x7f800000u) == 0) {
        r.u = ((x.u ^ y.u) & 0x80000000u) | 0x7f7fffffu;
        return r.f;
    }
    return pfp_div(a, b);
}
static inline int port_f2i(float f)
{
    if (f != f) return 0;
    if (f >= 2147483648.0f) return 0x7fffffff;
    if (f <= -2147483648.0f) return (int)0x80000000u;
    return (int)f;
}
#endif
