/* Floating-point environment (task 1.4a). hal_fp_init() is called once from hal_boot().
 *
 * Policy: the EE (FPU and VU0) rounds toward zero, has no denormals (results flush to +-0, denormal
 * operands read as +-0) and never produces Inf/NaN (overflow gives +-FLT_MAX). The port sets the host
 * FPU, once, at start-up, to:
 *   - round toward zero,
 *   - flush-to-zero for results and (where the hardware has it) denormal operands.
 * That makes every plain C float add / sub / mul / div / sqrt and int<->float conversion round like the
 * EE for finite, normal values, so libvu0.c can be ordinary C.  In round-toward-zero mode a finite
 * overflow already yields FLT_MAX, like the EE.
 *
 * Not reproduced: clamping of Inf/NaN produced from Inf/NaN *inputs* or from 0/0, x/0 in game code
 * (libvu0's own divisions are handled explicitly, see vu_div in libvu0.c). The EE FPU's other quirks
 * (denormal handling in compares, the "sticky" flags) are not modelled.
 *
 * x86 (linux32): the mode must reach SSE (MXCSR: RC = 11, FTZ bit 15, DAZ bit 6) as well as the x87
 * control word (fesetround does both). All float code in the build must use SSE (-msse2 -mfpmath=sse):
 * the default x87 path keeps extended-precision intermediates and rounds twice.
 * ARM (3DS, ARM11 VFPv2 = VFP11): FPSCR = 0x03C00000: RMode (23:22) = 0b11 round toward zero, FZ (24) = 1, DN (25) = 1,
 * exception enables and flags clear. That is RunFast (VFP11 TRM DDI 0274H 1.5.4) plus round-toward-zero, which RunFast does not
 * constrain. RULE: the VFP11 must never leave RunFast, not even briefly: outside it a tiny result, a subnormal operand or a NaN
 * bounces to support code (undefined-instruction exception) that the 3DS kernel does not provide, and the process is killed.
 * Anything that changes the mode (tests, fesetround, libm) may change RMode only. FZ on the VFP11 also reads subnormal inputs
 * as +0 and returns +0 (never -0) for underflow: see port_fp.h for how the sign of such zeros is reconstructed.
 * Default NaN: an invalid operation returns 0x7FC00000 on ARM (DN=1); x86 SSE returns 0xFFC00000. Game-visible NaNs are
 * avoided by port_fdiv/port_f2i (port_fp.h); the software VU0 sanitises every operand and result and cannot produce one.
 * FPSCR is per thread (saved/restored by the kernel, 3dbrew KThreadContext) and its initial value in a new thread is not
 * documented: any new libctru thread that runs game maths must call hal_fp_init() first.
 */
#include <fenv.h>
#include <stdlib.h>
#include "port_fp.h" /* HAL_FPSCR_WANT / HAL_FPSCR_MASK */

#if defined(__i386__) || defined(__x86_64__)
void hal_fp_init(void)
{
    unsigned int csr;
    fesetround(FE_TOWARDZERO);
    __asm__ volatile("stmxcsr %0" : "=m"(csr));
    csr |= (3u << 13) | (1u << 15) | (1u << 6); /* RC=toward zero, FTZ, DAZ */
    __asm__ volatile("ldmxcsr %0" : : "m"(csr));
    /* Debug aid (task 2.1): ZERO_FPE=1 makes invalid operations and x/0 in game code raise SIGFPE, to find the places where the
     * EE (which has no Inf/NaN) and IEEE hosts differ. Off by default. */
    if (getenv("ZERO_FPE")) {
        csr &= ~((1u << 7) | (1u << 9));       /* unmask IM (invalid), ZM (divide by zero) */
        __asm__ volatile("ldmxcsr %0" : : "m"(csr));
    }
}
#elif defined(__arm__)
void hal_fp_init(void)
{
    /* Full RunFast + round toward zero (task 2.1c): DN (25) | FZ (24) | RMode = RZ (23:22); LEN/STRIDE = 0 (scalar), all five
     * exception-enable bits (12:8) and all cumulative flags clear. Written as one constant, not read-modify-write, so nothing the
     * kernel or libctru left in the register survives. Outside RunFast the VFP11 bounces tiny results, subnormals and NaNs to
     * support code through the undefined-instruction vector; the 3DS provides none and the process dies (DDI 0274H 1.5, 5.2). */
    unsigned int fpscr = HAL_FPSCR_WANT;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr));
}
#else
void hal_fp_init(void)
{
    fesetround(FE_TOWARDZERO);
}
#endif

/* Task 6.85: a NaN reached game code that the EE could never see one in (console p13: SgAtanf recursed on NaN until the game
 * thread's stack overflowed). Callers return an EE-plausible value; this logs the first few with the caller's address
 * (symbolise with addr2line on the elf) so the source can be found and fixed like the task 2.1 sites. */
#include "../platform/platform.h"
void port_nan_seen(const char *where, void *ra)
{
    static int n;
    if (n < 8) plat_log("fp: NaN into %s from %p (task 6.85; EE has no NaN)\n", where, ra);
    n++;
}
