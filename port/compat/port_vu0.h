#ifndef PORT_VU0_H
#define PORT_VU0_H
/* Software VU0 macro-mode (COP2) for the native port (task 1.2).
 *
 * The EE keeps VU0 state (vf4..vf31, ACC, Q, I, R, vi regs, clip flags) in registers that persist across
 * separate asm statements AND across functions, so the state is one global (port_vu0, defined in
 * port/hal/vu0_state.c) and every asm instruction becomes one call below. Semantics are those of the EE oracle
 * (tools/ee_oracle/vu0.py + fp.py, itself a model of the PCSX2 interpreter); see docs/phase1/1.2-asm-port.md.
 *
 * Conventions:
 *   dest  = field mask, x=8 y=4 z=2 w=1 (the .xyzw suffix of the mnemonic)
 *   fd/fs/ft/it/is = register numbers (vf0 reads (0,0,0,1) and is never written; vi0 reads 0)
 *   fsf/ftf = field index 0..3 (x..w) for vdiv/vsqrt/vrsqrt/vrinit
 *   the broadcast field is part of the name: port_vu0_madd, _maddx.._maddw, _maddi, _maddq; "a" forms write ACC
 *
 * Floating point: operands are sanitised in software exactly like the EE (denormal -> +-0, Inf/NaN -> +-Fmax) and
 * results are sanitised the same way, so only ONE host property is relied on: IEEE operations round toward ZERO
 * (the EE rounds toward zero). Boot code must set it (x86: MXCSR RC=11, ARM: FPSCR RMode=11, plus FZ and DN = RunFast, see fpenv.c); ftoi/itof-int part,
 * min/max, abs, clip and moves are pure integer code. Not modelled: MAC/status flags (never read by the game: only
 * cfc2 of $vi18 clip and $vi13 occur), pipeline latencies (every result is immediate, as in the oracle).
 *
 * Hot paths can later be replaced one function at a time; keep these functions free of hidden state.
 */
#include "port_fp.h"
#include "../hal/prof.h"   /* task 6.0: PROF_VU(kind) counters, empty unless -DPORT_PROF */
#ifdef __cplusplus
extern "C" {
#endif

typedef union { float f[4]; unsigned int u[4]; } PortVf;

typedef struct {
    PortVf vf[32];
    PortVf acc;
    unsigned int vi[32];      /* 0..15 integer regs; 16 status, 17 MAC (not modelled), 18 clip, 20 R, 21 I, 22 Q */
    unsigned char mem[4096] __attribute__((aligned(16)));   /* VU0 data memory (vsqi/vsqd/vlqi...) */
    unsigned int misaligned;  /* count of lqc2/sqc2/lq/sq with an address not 16-byte aligned (the EE traps) */
    unsigned int misaligned_first;
    unsigned int clean;       /* task 6.1: bit r set = all four words of vf[r] are zero or >= 2^-PVF_A (fast-path guard cache); every writer clears it */
} PortVu0;

extern PortVu0 port_vu0;
/* 128-bit EE GPRs used as scratch by lq/sq asm ($6/$7 are loaded in one statement and stored in another, so they
 * persist like the VU0 registers) */
extern unsigned char port_ee_gpr128[32][16] __attribute__((aligned(16)));
void port_vu0_reset(void);           /* vf0=(0,0,0,1), everything else 0, R=1.0 bits like the oracle */
unsigned int port_pc_counter0(void); /* scePcGetCounter0 replacement (see vu0_state.c) */

#define PVU0_REG_CLIP 18
#define PVU0_REG_R    20
#define PVU0_REG_I    21
#define PVU0_REG_Q    22
#define PVU0_ONE      0x3F800000u
#define PVU0_FMAX     0x7F7FFFFFu

/* ---- bit helpers ---------------------------------------------------------------------------------------------- */
static inline float pvu0_bf(unsigned int b) { union { unsigned int u; float f; } x; x.u = b; return x.f; }
static inline unsigned int pvu0_fb(float f) { union { unsigned int u; float f; } x; x.f = f; return x.u; }
static inline unsigned int pvu0_san(unsigned int b)
{
    unsigned int e = b & 0x7F800000u;
    if (e == 0) return b & 0x80000000u;
    if (e == 0x7F800000u) return (b & 0x80000000u) | PVU0_FMAX;
    return b;
}
/* the arithmetic primitives: sanitised operands, host RZ rounding, sanitised result. A zero result is re-signed from the
 * operand bits (task 2.1c): the VFP11 flushes underflow to +0 and the sign is gone by the time the result is seen here.
 * -DPORT_VFP11_NOFIX (tests only) restores the old sanitise-only post-processing to prove the host model reproduces the failures. */
#ifdef PORT_VFP11_NOFIX
#define PVU0_ZMUL(sa, sb, r) pvu0_san(r)
#define PVU0_ZADD(sa, sb, r) pvu0_san(r)
#else
#define PVU0_ZMUL(sa, sb, r) PVU0_FIXZ(r, pfp_zmul(sa, sb))
#define PVU0_ZADD(sa, sb, r) PVU0_FIXZ(r, pfp_zadd(sa, sb))
#endif
/* r (a plain variable, evaluated twice): raw host result; zero/denormal -> zexpr (evaluated only then); Inf/NaN -> +-Fmax */
#define PVU0_FIXZ(r, zexpr) \
    ((((r) & 0x7F800000u) == 0) ? (zexpr) : (((r) & 0x7F800000u) == 0x7F800000u) ? (((r) & 0x80000000u) | PVU0_FMAX) : (r))
static inline unsigned int pvu0_fadd(unsigned int a, unsigned int b)
{ PROF_VU(PROF_VU_LANE_ADD);
    unsigned int sa = pvu0_san(a), sb = pvu0_san(b), r = pvu0_fb(pfp_hw_add(pvu0_bf(sa), pvu0_bf(sb)));
    return PVU0_ZADD(sa, sb, r);
}
static inline unsigned int pvu0_fsub(unsigned int a, unsigned int b)
{ PROF_VU(PROF_VU_LANE_SUB);
    unsigned int sa = pvu0_san(a), sb = pvu0_san(b), r = pvu0_fb(pfp_hw_sub(pvu0_bf(sa), pvu0_bf(sb)));
    return PVU0_ZADD(sa, sb ^ 0x80000000u, r);
}
static inline unsigned int pvu0_fmul(unsigned int a, unsigned int b)
{ PROF_VU(PROF_VU_LANE_MUL);
    unsigned int sa = pvu0_san(a), sb = pvu0_san(b), r = pvu0_fb(pfp_hw_mul(pvu0_bf(sa), pvu0_bf(sb)));
    return PVU0_ZMUL(sa, sb, r);
}

#define PVU0_WR(fd) (port_vu0.vf[fd])
#define PVU0_DIRTY(fd) (port_vu0.clean &= ~(1u << (fd)))   /* task 6.1: vf[fd] changed outside the fast paths */

enum { PVU0_ADD, PVU0_SUB, PVU0_MUL, PVU0_MADD, PVU0_MSUB };
/* bc: -1 vector ft, 0..3 ft.x..w, 4 I, 5 Q */
static inline void pvu0_fmac(int op, int dest, int fd, int fs, int ft, int bc, int to_acc)
{ PROF_VU(op);
    PortVu0 *v = &port_vu0;
    unsigned int b = 0, s, t, r;
    int l;
    if (bc >= 0 && bc <= 3) b = v->vf[ft].u[bc];
    else if (bc == 4) b = v->vi[PVU0_REG_I];
    else if (bc == 5) b = v->vi[PVU0_REG_Q];
    for (l = 0; l < 4; l++) {
        if (!(dest & (8 >> l))) continue;
        s = v->vf[fs].u[l];
        t = bc < 0 ? v->vf[ft].u[l] : b;
        switch (op) {
        case PVU0_ADD:  r = pvu0_fadd(s, t); break;
        case PVU0_SUB:  r = pvu0_fsub(s, t); break;
        case PVU0_MUL:  r = pvu0_fmul(s, t); break;
        case PVU0_MADD: r = pvu0_fadd(v->acc.u[l], pvu0_fmul(s, t)); break;
        default:        r = pvu0_fsub(v->acc.u[l], pvu0_fmul(s, t)); break;
        }
        if (to_acc) v->acc.u[l] = r;
        else if (fd) v->vf[fd].u[l] = r;
    }
    if (!to_acc) PVU0_DIRTY(fd);
}

#define PVU0_FMAC_FORMS(NAME, OP) \
    static inline void port_vu0_##NAME(int d, int fd, int fs, int ft)   { pvu0_fmac(OP, d, fd, fs, ft, -1, 0); } \
    static inline void port_vu0_##NAME##x(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 0, 0); } \
    static inline void port_vu0_##NAME##y(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 1, 0); } \
    static inline void port_vu0_##NAME##z(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 2, 0); } \
    static inline void port_vu0_##NAME##w(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 3, 0); } \
    static inline void port_vu0_##NAME##i(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 4, 0); } \
    static inline void port_vu0_##NAME##q(int d, int fd, int fs, int ft) { pvu0_fmac(OP, d, fd, fs, ft, 5, 0); } \
    static inline void port_vu0_##NAME##a(int d, int fs, int ft)         { pvu0_fmac(OP, d, 0, fs, ft, -1, 1); } \
    static inline void port_vu0_##NAME##ax(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 0, 1); } \
    static inline void port_vu0_##NAME##ay(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 1, 1); } \
    static inline void port_vu0_##NAME##az(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 2, 1); } \
    static inline void port_vu0_##NAME##aw(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 3, 1); } \
    static inline void port_vu0_##NAME##ai(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 4, 1); } \
    static inline void port_vu0_##NAME##aq(int d, int fs, int ft)        { pvu0_fmac(OP, d, 0, fs, ft, 5, 1); }
PVU0_FMAC_FORMS(vadd, PVU0_ADD)
PVU0_FMAC_FORMS(vsub, PVU0_SUB)
PVU0_FMAC_FORMS(vmul, PVU0_MUL)
PVU0_FMAC_FORMS(vmadd, PVU0_MADD)
PVU0_FMAC_FORMS(vmsub, PVU0_MSUB)

/* max/min compare the raw words as sign-magnitude integers, no sanitising (oracle fp.fmax/fmin) */
static inline unsigned int pvu0_imax(unsigned int a, unsigned int b)
{
    int sa = (int)a, sb = (int)b;
    return (unsigned int)((sa < 0 && sb < 0) ? (sa < sb ? sa : sb) : (sa > sb ? sa : sb));
}
static inline unsigned int pvu0_imin(unsigned int a, unsigned int b)
{
    int sa = (int)a, sb = (int)b;
    return (unsigned int)((sa < 0 && sb < 0) ? (sa > sb ? sa : sb) : (sa < sb ? sa : sb));
}
static inline void pvu0_minmax(int is_max, int dest, int fd, int fs, int ft, int bc)
{ PROF_VU(PROF_VU_MINMAX);
    PortVu0 *v = &port_vu0;
    unsigned int b = 0, t;
    int l;
    if (fd == 0) return;
    PVU0_DIRTY(fd);
    if (bc >= 0 && bc <= 3) b = v->vf[ft].u[bc];
    else if (bc == 4) b = v->vi[PVU0_REG_I];
    for (l = 0; l < 4; l++) {
        if (!(dest & (8 >> l))) continue;
        t = bc < 0 ? v->vf[ft].u[l] : b;
        v->vf[fd].u[l] = is_max ? pvu0_imax(v->vf[fs].u[l], t) : pvu0_imin(v->vf[fs].u[l], t);
    }
}
#define PVU0_MM_FORMS(NAME, ISMAX) \
    static inline void port_vu0_##NAME(int d, int fd, int fs, int ft)  { pvu0_minmax(ISMAX, d, fd, fs, ft, -1); } \
    static inline void port_vu0_##NAME##x(int d, int fd, int fs, int ft) { pvu0_minmax(ISMAX, d, fd, fs, ft, 0); } \
    static inline void port_vu0_##NAME##y(int d, int fd, int fs, int ft) { pvu0_minmax(ISMAX, d, fd, fs, ft, 1); } \
    static inline void port_vu0_##NAME##z(int d, int fd, int fs, int ft) { pvu0_minmax(ISMAX, d, fd, fs, ft, 2); } \
    static inline void port_vu0_##NAME##w(int d, int fd, int fs, int ft) { pvu0_minmax(ISMAX, d, fd, fs, ft, 3); } \
    static inline void port_vu0_##NAME##i(int d, int fd, int fs, int ft) { pvu0_minmax(ISMAX, d, fd, fs, ft, 4); }
PVU0_MM_FORMS(vmax, 1)
PVU0_MM_FORMS(vmini, 0)

/* cross product pair: opmula ACC.xyz = (fs.y*ft.z, fs.z*ft.x, fs.x*ft.y); opmsub fd.xyz = ACC.xyz - same products */
static inline void port_vu0_vopmula(int fs, int ft)
{ PROF_VU(PROF_VU_OPM);
    PortVu0 *v = &port_vu0;
    unsigned int a0 = pvu0_fmul(v->vf[fs].u[1], v->vf[ft].u[2]);
    unsigned int a1 = pvu0_fmul(v->vf[fs].u[2], v->vf[ft].u[0]);
    unsigned int a2 = pvu0_fmul(v->vf[fs].u[0], v->vf[ft].u[1]);
    v->acc.u[0] = a0; v->acc.u[1] = a1; v->acc.u[2] = a2;
}
static inline void port_vu0_vopmsub(int fd, int fs, int ft)
{ PROF_VU(PROF_VU_OPM);
    PortVu0 *v = &port_vu0;
    unsigned int r0 = pvu0_fsub(v->acc.u[0], pvu0_fmul(v->vf[fs].u[1], v->vf[ft].u[2]));
    unsigned int r1 = pvu0_fsub(v->acc.u[1], pvu0_fmul(v->vf[fs].u[2], v->vf[ft].u[0]));
    unsigned int r2 = pvu0_fsub(v->acc.u[2], pvu0_fmul(v->vf[fs].u[0], v->vf[ft].u[1]));
    if (fd) { v->vf[fd].u[0] = r0; v->vf[fd].u[1] = r1; v->vf[fd].u[2] = r2; PVU0_DIRTY(fd); }
}

/* ---- unary / conversions: first register is the destination --------------------------------------------------- */
static inline void port_vu0_vabs(int d, int fd, int fs)
{ PROF_VU(PROF_VU_MOVE);
    int l;
    if (!fd) return;
    PVU0_DIRTY(fd);
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[fd].u[l] = port_vu0.vf[fs].u[l] & 0x7FFFFFFFu;
}
static inline void port_vu0_vmove(int d, int fd, int fs)
{ PROF_VU(PROF_VU_MOVE);
    int l;
    if (!fd) return;
    PVU0_DIRTY(fd);
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[fd].u[l] = port_vu0.vf[fs].u[l];
}
static inline void port_vu0_vmr32(int d, int fd, int fs)
{ PROF_VU(PROF_VU_MOVE);
    unsigned int s[4];
    int l;
    if (!fd) return;
    PVU0_DIRTY(fd);
    for (l = 0; l < 4; l++) s[l] = port_vu0.vf[fs].u[l];
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[fd].u[l] = s[(l + 1) & 3];
}
/* trunc(float * 2**k) saturated to int32 (cvt.w.s / vftoi*); pure integer code */
static inline unsigned int pvu0_to_int(unsigned int b, int k)
{
    unsigned int e = (b >> 23) & 0xFF, m, v;
    int neg = (int)(b >> 31), sh;
    if ((int)e + k >= 158) return neg ? 0x80000000u : 0x7FFFFFFFu;
    if (e == 0) return 0;
    m = (b & 0x7FFFFFu) | 0x800000u;
    sh = (int)e - 150 + k;
    v = sh >= 0 ? (m << sh) : (sh > -32 ? (m >> -sh) : 0);
    return neg ? (0u - v) : v;
}
/* signed int -> float (host rounding mode: RZ), then exact scale by 2**-k on the exponent field */
static inline unsigned int pvu0_from_int(unsigned int w, int k)
{
    unsigned int b = pvu0_fb((float)(int)w);
    return (b & 0x7FFFFFFFu) ? b - ((unsigned int)k << 23) : b;
}
#define PVU0_CVT(NAME, K) \
    static inline void port_vu0_vftoi##K(int d, int fd, int fs) { \
        int l; PROF_VU(PROF_VU_CVT); if (!fd) return; PVU0_DIRTY(fd); \
        for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[fd].u[l] = pvu0_to_int(port_vu0.vf[fs].u[l], K); } \
    static inline void port_vu0_vitof##K(int d, int fd, int fs) { \
        int l; PROF_VU(PROF_VU_CVT); if (!fd) return; PVU0_DIRTY(fd); \
        for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[fd].u[l] = pvu0_from_int(port_vu0.vf[fs].u[l], K); }
PVU0_CVT(cvt, 0)
PVU0_CVT(cvt, 4)
PVU0_CVT(cvt, 12)
PVU0_CVT(cvt, 15)

/* vclipw.xyz fs, ft: compare fs.xyz against +-ft.w, shift 6 new bits into the clip register (vi18) */
static inline void port_vu0_vclipw(int fs, int ft)
{ PROF_VU(PROF_VU_CLIP);
    PortVu0 *v = &port_vu0;
    unsigned int w = v->vf[ft].u[3];
    int val = (int)((w & 0x7F800000u) ? (w & 0x7FFFFFFFu) : 0x007FFFFFu);
    unsigned int c = (v->vi[PVU0_REG_CLIP] << 6) & 0xFFFFFFu;
    int bit;
    for (bit = 0; bit < 6; bit++) {
        unsigned int x = v->vf[fs].u[bit >> 1] ^ ((bit & 1) ? 0x80000000u : 0);
        if ((int)x > val) c |= 1u << bit;
    }
    v->vi[PVU0_REG_CLIP] = c;
}

/* ---- Q / I / R ------------------------------------------------------------------------------------------------ */
static inline void pvu0_setq(unsigned int b) { port_vu0.vi[PVU0_REG_Q] = pvu0_san(b); }
static inline void port_vu0_vdiv(int fs, int fsf, int ft, int ftf)
{ PROF_VU(PROF_VU_DIV);
    unsigned int a = pvu0_san(port_vu0.vf[fs].u[fsf]), b = pvu0_san(port_vu0.vf[ft].u[ftf]);
    if ((b & 0x7FFFFFFFu) == 0) port_vu0.vi[PVU0_REG_Q] = ((a ^ b) & 0x80000000u) | PVU0_FMAX;
    else { unsigned int q = pvu0_fb(pfp_hw_div(pvu0_bf(a), pvu0_bf(b))); port_vu0.vi[PVU0_REG_Q] = PVU0_ZMUL(a, b, q); }
}
/* sqrt without libm/errno handling (the argument is |x| >= 0): the hardware instruction, honouring the host rounding mode */
#if defined(__SSE2__)
static inline float pvu0_sqrtf(float x) { float r; __asm__("sqrtss %1, %0" : "=x"(r) : "xm"(x)); return r; }
static inline double pvu0_sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "xm"(x)); return r; }
#elif defined(__ARM_PCS_VFP) || defined(__VFP_FP__)
static inline float pvu0_sqrtf(float x) { float r; __asm__("vsqrt.f32 %0, %1" : "=t"(r) : "t"(x)); return r; }
static inline double pvu0_sqrt(double x) { double r; __asm__("vsqrt.f64 %P0, %P1" : "=w"(r) : "w"(x)); return r; }
#else
static inline float pvu0_sqrtf(float x) { return __builtin_sqrtf(x); }
static inline double pvu0_sqrt(double x) { return __builtin_sqrt(x); }
#endif
static inline void port_vu0_vsqrt(int ft, int ftf)
{ PROF_VU(PROF_VU_SQRT);
    unsigned int b = pvu0_san(port_vu0.vf[ft].u[ftf]);
    pvu0_setq(pvu0_fb(pvu0_sqrtf(pvu0_bf(b & 0x7FFFFFFFu))));
}
/* Q = fs / sqrt(|ft|). The EE rounds the exact quotient once; here sqrt and the division are done in double
 * and rounded once to float (RZ): can differ from the oracle by 1 ulp only when the exact result lies within
 * ~2^-52 (relative) below a float boundary. Measured in port/tests/vu0 (see doc). */
static inline void port_vu0_vrsqrt(int fs, int fsf, int ft, int ftf)
{ PROF_VU(PROF_VU_RSQRT);
    unsigned int a = pvu0_san(port_vu0.vf[fs].u[fsf]), b = pvu0_san(port_vu0.vf[ft].u[ftf]);
    if ((b & 0x7FFFFFFFu) == 0)
        port_vu0.vi[PVU0_REG_Q] = ((a ^ b) & 0x80000000u) | ((a & 0x7FFFFFFFu) ? PVU0_FMAX : 0);
    else
    {
        unsigned int q = pvu0_fb(pfp_hw_d2f((double)pvu0_bf(a) / pvu0_sqrt((double)pvu0_bf(b & 0x7FFFFFFFu))));
        port_vu0.vi[PVU0_REG_Q] = PVU0_ZMUL(a, 0, q);
    }
}
static inline void port_vu0_vrinit(int fs, int fsf) { PROF_VU(PROF_VU_RNG); port_vu0.vi[PVU0_REG_R] = PVU0_ONE | (port_vu0.vf[fs].u[fsf] & 0x7FFFFFu); }
static inline void port_vu0_vrxor(int fs, int fsf)
{ PROF_VU(PROF_VU_RNG);
    port_vu0.vi[PVU0_REG_R] = PVU0_ONE | ((port_vu0.vi[PVU0_REG_R] ^ port_vu0.vf[fs].u[fsf]) & 0x7FFFFFu);
}
static inline void port_vu0_vrget(int d, int ft)
{ PROF_VU(PROF_VU_RNG);
    int l;
    if (!ft) return;
    PVU0_DIRTY(ft);
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[ft].u[l] = port_vu0.vi[PVU0_REG_R];
}
static inline void port_vu0_vrnext(int d, int ft)
{ PROF_VU(PROF_VU_RNG);
    unsigned int r = port_vu0.vi[PVU0_REG_R];
    unsigned int x = (r >> 4) & 1, y = (r >> 22) & 1;
    port_vu0.vi[PVU0_REG_R] = (((r << 1) ^ x ^ y) & 0x7FFFFFu) | PVU0_ONE;
    port_vu0_vrget(d, ft);
}
static inline void port_vu0_vnop(void) {}
static inline void port_vu0_vwaitq(void) {}

/* ---- integer side / VU0 data memory --------------------------------------------------------------------------- */
static inline unsigned int pvu0_vi(int r) { return r ? port_vu0.vi[r & 15] & 0xFFFFu : 0; }
static inline void pvu0_setvi(int r, unsigned int v) { if (r & 15) port_vu0.vi[r & 15] = v & 0xFFFFu; }
static inline void port_vu0_viadd(int id, int is, int it)  { PROF_VU(PROF_VU_INT); pvu0_setvi(id, pvu0_vi(is) + pvu0_vi(it)); }
static inline void port_vu0_visub(int id, int is, int it)  { PROF_VU(PROF_VU_INT); pvu0_setvi(id, pvu0_vi(is) - pvu0_vi(it)); }
static inline void port_vu0_viand(int id, int is, int it)  { PROF_VU(PROF_VU_INT); pvu0_setvi(id, pvu0_vi(is) & pvu0_vi(it)); }
static inline void port_vu0_vior(int id, int is, int it)   { PROF_VU(PROF_VU_INT); pvu0_setvi(id, pvu0_vi(is) | pvu0_vi(it)); }
static inline void port_vu0_viaddi(int it, int is, int imm5)
{ PROF_VU(PROF_VU_INT);   /* imm5: signed 5-bit immediate as written in the asm (0xf = 15, 0xb = 11, ...) */
    pvu0_setvi(it, pvu0_vi(is) + (unsigned int)((imm5 & 16) ? (imm5 & 31) - 32 : (imm5 & 31)));
}
static inline unsigned char *pvu0_vmem(int r) { return port_vu0.mem + ((pvu0_vi(r) * 16u) & 0xFFFu); }
static inline void pvu0_stq(unsigned char *a, int d, int fs)
{
    int l;
    for (l = 0; l < 4; l++) if (d & (8 >> l)) ((unsigned int *)a)[l] = port_vu0.vf[fs].u[l];
}
static inline void pvu0_ldq(unsigned char *a, int d, int ft)
{
    int l;
    if (!ft) return;
    PVU0_DIRTY(ft);
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[ft].u[l] = ((unsigned int *)a)[l];
}
static inline void port_vu0_vsqi(int d, int fs, int it) { PROF_VU(PROF_VU_INT); pvu0_stq(pvu0_vmem(it), d, fs); pvu0_setvi(it, pvu0_vi(it) + 1); }
static inline void port_vu0_vsqd(int d, int fs, int it) { PROF_VU(PROF_VU_INT); pvu0_setvi(it, pvu0_vi(it) - 1); pvu0_stq(pvu0_vmem(it), d, fs); }
static inline void port_vu0_vlqi(int d, int ft, int is) { PROF_VU(PROF_VU_INT); pvu0_ldq(pvu0_vmem(is), d, ft); pvu0_setvi(is, pvu0_vi(is) + 1); }
static inline void port_vu0_vlqd(int d, int ft, int is) { PROF_VU(PROF_VU_INT); pvu0_setvi(is, pvu0_vi(is) - 1); pvu0_ldq(pvu0_vmem(is), d, ft); }
static inline void port_vu0_vmtir(int it, int fs, int fsf) { PROF_VU(PROF_VU_INT); pvu0_setvi(it, port_vu0.vf[fs].u[fsf]); }
static inline void port_vu0_vmfir(int d, int ft, int is)
{ PROF_VU(PROF_VU_INT);
    unsigned int v = pvu0_vi(is);
    int l;
    if (!ft) return;
    if (v & 0x8000u) v |= 0xFFFF0000u;
    PVU0_DIRTY(ft);
    for (l = 0; l < 4; l++) if (d & (8 >> l)) port_vu0.vf[ft].u[l] = v;
}

/* ---- EE <-> VU0 transfers ------------------------------------------------------------------------------------- */
static inline void pvu0_align(const void *p)
{
    if ((unsigned long)p & 15) { if (!port_vu0.misaligned++) port_vu0.misaligned_first = (unsigned int)(unsigned long)p; }
}
static inline void port_vu0_lqc2(int ft, const void *p)
{ PROF_VU(PROF_VU_LDST);
    const unsigned int *w = (const unsigned int *)p;
    pvu0_align(p);
    if (ft) { PVU0_DIRTY(ft); port_vu0.vf[ft].u[0] = w[0]; port_vu0.vf[ft].u[1] = w[1]; port_vu0.vf[ft].u[2] = w[2]; port_vu0.vf[ft].u[3] = w[3]; }
}
static inline void port_vu0_sqc2(int fs, void *p)
{ PROF_VU(PROF_VU_LDST);
    unsigned int *w = (unsigned int *)p;
    pvu0_align(p);
    w[0] = port_vu0.vf[fs].u[0]; w[1] = port_vu0.vf[fs].u[1]; w[2] = port_vu0.vf[fs].u[2]; w[3] = port_vu0.vf[fs].u[3];
}
/* qmtc2 of a 32-bit C value held in a GPR: low word = value, second word = its sign extension (mfc1/int regs are
 * sign-extended on the EE), upper 64 bits 0 (undefined on hardware; the game only reads lane x afterwards) */
static inline void port_vu0_qmtc2_32(int fd, unsigned int v)
{ PROF_VU(PROF_VU_LDST);
    if (!fd) return;
    PVU0_DIRTY(fd);
    port_vu0.vf[fd].u[0] = v; port_vu0.vf[fd].u[1] = (v & 0x80000000u) ? 0xFFFFFFFFu : 0; port_vu0.vf[fd].u[2] = 0; port_vu0.vf[fd].u[3] = 0;
}
static inline unsigned int port_vu0_qmfc2_32(int fs) { return port_vu0.vf[fs].u[0]; }
static inline unsigned int port_vu0_cfc2(int r)
{
    if (r == PVU0_REG_R) return port_vu0.vi[r] & 0x7FFFFFu;
    return r ? port_vu0.vi[r] : 0;
}
static inline void port_vu0_ctc2(int r, unsigned int v)
{
    if (r == 0 || r == 17 || r == 26 || r == 29) return;   /* vi0, MAC, TPC, VPU_STAT are read-only */
    if (r == PVU0_REG_R) port_vu0.vi[r] = (v & 0x7FFFFFu) | PVU0_ONE;
    else if (r == 28) port_vu0.vi[r] = v & 0x0C0Cu;
    else port_vu0.vi[r] = v;
}
/* lq/sq of a GPR used as 128-bit scratch in the asm */
static inline void port_ee_lq(void *gpr, const void *p) { PROF_VU(PROF_VU_LDST); pvu0_align(p); __builtin_memcpy(gpr, p, 16); }
static inline void port_ee_sq(const void *gpr, void *p) { PROF_VU(PROF_VU_LDST); pvu0_align(p); __builtin_memcpy(p, gpr, 16); }

#ifdef __cplusplus
}
#endif
#endif
