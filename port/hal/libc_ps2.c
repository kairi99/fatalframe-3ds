/* PS2 newlib rand / srand (task 1.4a).
 *
 * How verified: disassembled from SLUS_203.88 (srand 0x2405f8, rand 0x240608) and checked against the
 * EE oracle on the first 1000 outputs (port/tests/libvu0/test_rand.c).
 *   state: one 32-bit word in the static reent struct (_impure_ptr -> 0x348ea8, field at +88),
 *          initial value 1 (read from the ELF .data image at 0x348f00).
 *   srand(s):  state = s
 *   rand():    state = state * 1103515245 + 12345   (32-bit wrap; `mult` keeps the low word)
 *              return state & 0x7fffffff
 * (This is the classic ANSI generator; note it is 32-bit, unlike newer newlib's 64-bit _rand_next.)
 * The game never calls srand, so its sequence always starts from state 1.
 *
 * Strong definitions: they win over the host libc at link time (an executable's own definition
 * precedes libc.a / libc.so; see docs/phase1/1.4a-libvu0.md for the check on zero_headless).
 *
 * sqrtf: the ELF's sqrtf (0x23a718 -> fdlibm __ieee754_sqrtf, integer bit-by-bit) is correctly rounded to
 * NEAREST, whatever the FPU mode. With the host in round-toward-zero (fpenv.c) the host sqrtf would
 * differ by 1 ulp on ~50% of inputs (measured against the oracle, 4000 inputs). The game calls sqrtf
 * directly once (sgsu.c:608; everything else goes through SgSqrtf). Same strong-symbol mechanism as rand.
 * Negative input gives NaN as on the host (the original returns via matherr; not exercised).
 *
 * <stdlib.h> is not included: it clashes with the game's u_long typedef.
 */
int rand(void);
void srand(unsigned int seed);
float sqrtf(float x);

static unsigned int ps2_rand_next = 1;

void srand(unsigned int seed)
{
    ps2_rand_next = seed;
}

int rand(void)
{
    ps2_rand_next = ps2_rand_next * 1103515245u + 12345u;
    return (int)(ps2_rand_next & 0x7fffffffu);
}

/* Integer square root, fdlibm __ieee754_sqrtf (what the ELF runs), correctly rounded to nearest-even. Task 2.1: the earlier
 * version executed the host's sqrt instruction between fesetround() calls; on the 3DS emulator the VFP sqrt ignored the rounding
 * mode (2020/4000 vectors exact), and the result must not depend on the host FPU mode or libm's fenv anyway. Pure integer
 * arithmetic gives the same bits on every host. The original's final "use floating add to find out rounding direction" step
 * assumes round-to-nearest and reduces to q += (q & 1) when bits remain. */
float sqrtf(float x)
{
    union { float f; int i; } u;
    int ix, s, q, m, t, i;
    unsigned r;

    u.f = x;
    ix = u.i;
    if ((ix & 0x7f800000) == 0x7f800000) {        /* Inf, NaN */
        if (ix == 0x7f800000) return x;
        if (ix == (int)0xff800000) { u.i = 0x7fc00000; return u.f; } /* sqrt(-Inf): NaN */
        return x;                                 /* NaN stays */
    }
    if (ix <= 0) {
        if ((ix & 0x7fffffff) == 0) return x;     /* +-0 */
        u.i = 0x7fc00000;                         /* negative: NaN (never reached by the game, see fpenv ZERO_FPE) */
        return u.f;
    }
    m = ix >> 23;
    if (m == 0) {                                 /* subnormal */
        for (i = 0; (ix & 0x00800000) == 0; i++) ix <<= 1;
        m -= i - 1;
    }
    m -= 127;
    ix = (ix & 0x007fffff) | 0x00800000;
    if (m & 1) ix += ix;
    m >>= 1;
    ix += ix;
    q = s = 0;
    r = 0x01000000;
    while (r != 0) {
        t = s + (int)r;
        if (t <= ix) { s = t + (int)r; ix -= t; q += (int)r; }
        r >>= 1;
        ix += ix;
    }
    if (ix != 0) q += (q & 1);
    ix = (q >> 1) + 0x3f000000;
    ix += m << 23;
    u.i = ix;
    return u.f;
}

/* tanf (task 2.1): fdlibm float tan, the algorithm in the ELF's libm (newlib sf_tan.c + kf_tan.c + the |x| < 3pi/4 case of
 * ef_rem_pio2.c), written out so every host computes the same bits. Reason: glibc's tanf differs from the original by 1 ulp
 * on 10% of inputs (1800/2000 exact on x86), newlib's matches (2000/2000 on ARM), so using each host's libm made the Linux
 * and 3DS builds disagree. Verified against the 2000 oracle vectors (port/tests/libvu0/test_rand.c). Pure float arithmetic in
 * the game's FP mode (round toward zero, as on the EE); keep -ffp-contract=off. The game's only callers pass camera->fov / 2
 * (sgcam.c) and an effect scale, far inside the range handled here. Larger |x| (never reached) falls back to double tan(). */
float tanf(float x);
double tan(double x);

static const float
    tf_one = 1.0f,
    tf_pio4 = 7.8539812565e-01f,      /* 0x3f490fda */
    tf_pio4lo = 3.7748947079e-08f,    /* 0x33222168 */
    tf_T[13] = {
        3.3333334327e-01f, 1.3333334029e-01f, 5.3968254477e-02f, 2.1869488060e-02f, 8.8632395491e-03f,
        3.5920790397e-03f, 1.4562094584e-03f, 5.8804126456e-04f, 2.4646313977e-04f, 7.8179444245e-05f,
        7.1407252108e-05f, -1.8558637748e-05f, 2.5907305826e-05f },
    tf_pio2_1 = 1.5707855225e+00f,    /* 0x3fc90f80 */
    tf_pio2_1t = 1.0804334124e-05f,   /* 0x37354443 */
    tf_pio2_2 = 1.0804273188e-05f,    /* 0x37354400 */
    tf_pio2_2t = 6.0770999344e-11f;   /* 0x2e85a308 */

static float tf_word(float x, int mask_low12)
{
    union { float f; int i; } u;
    u.f = x;
    if (mask_low12) u.i &= 0xfffff000;
    return u.f;
}

static float tf_kernel(float x, float y, int iy)
{
    union { float f; int i; } ux;
    float z, r, v, w, s;
    int ix, hx;

    ux.f = x;
    hx = ux.i;
    ix = hx & 0x7fffffff;
    if (ix < 0x31800000) {                        /* |x| < 2**-28 */
        if ((int)x == 0) {
            if ((ix | (iy + 1)) == 0) return tf_one / (x < 0 ? -x : x);
            return (iy == 1) ? x : -tf_one / x;
        }
    }
    if (ix >= 0x3f2ca140) {                       /* |x| >= 0.6744 */
        if (hx < 0) { x = -x; y = -y; }
        z = tf_pio4 - x;
        w = tf_pio4lo - y;
        x = z + w;
        y = 0.0f;
    }
    z = x * x;
    w = z * z;
    r = tf_T[1] + w * (tf_T[3] + w * (tf_T[5] + w * (tf_T[7] + w * (tf_T[9] + w * tf_T[11]))));
    v = z * (tf_T[2] + w * (tf_T[4] + w * (tf_T[6] + w * (tf_T[8] + w * (tf_T[10] + w * tf_T[12])))));
    s = z * x;
    r = y + z * (s * (r + v) + y);
    r += tf_T[0] * s;
    w = x + r;
    if (ix >= 0x3f2ca140) {
        v = (float)iy;
        return (float)(1 - ((hx >> 30) & 2)) * (v - 2.0f * (x - (w * w / (w + v) - r)));
    }
    if (iy == 1) return w;
    {
        float a, t;
        z = tf_word(w, 1);
        v = r - (z - x);
        t = a = -tf_one / w;
        t = tf_word(t, 1);
        s = tf_one + t * z;
        return t + a * (s + t * v);
    }
}

float tanf(float x)
{
    union { float f; int i; } u;
    float y0, y1, z;
    int hx, ix, n;

    u.f = x;
    hx = u.i;
    ix = hx & 0x7fffffff;
    if (ix <= 0x3f490fda)                         /* |x| <= pi/4 */
        return tf_kernel(x, 0.0f, 1);
    if (ix < 0x4016cbe4) {                        /* |x| < 3pi/4: n = +-1 */
        if (hx > 0) {
            z = x - tf_pio2_1;
            if ((ix & 0xfffffff0) != 0x3fc90fd0) { y0 = z - tf_pio2_1t; y1 = (z - y0) - tf_pio2_1t; }
            else { z -= tf_pio2_2; y0 = z - tf_pio2_2t; y1 = (z - y0) - tf_pio2_2t; }
            n = 1;
        } else {
            z = x + tf_pio2_1;
            if ((ix & 0xfffffff0) != 0x3fc90fd0) { y0 = z + tf_pio2_1t; y1 = (z - y0) + tf_pio2_1t; }
            else { z += tf_pio2_2; y0 = z + tf_pio2_2t; y1 = (z - y0) + tf_pio2_2t; }
            n = -1;
        }
        return tf_kernel(y0, y1, 1 - ((n & 1) << 1));
    }
    if (ix >= 0x7f800000) return x - x;           /* Inf, NaN */
    return (float)tan((double)x);                 /* not reached by the game */
}
