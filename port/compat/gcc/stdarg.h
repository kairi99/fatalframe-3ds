/* Replaces Himuro's include/gcc/stdarg.h (hand-copied MIPS va macros) in the native build (task 2.1).
 *
 * The MIPS macros walk the argument area by pointer arithmetic: they align `double` to 8 on the *absolute address* and
 * assume the EE calling convention's padding. On x86-32 doubles are not padded and on ARM (AAPCS) they are padded relative to
 * the argument area, so the macros misparse some x86 calls (an odd number of words before a double: SetEffects(EF_DITHER,
 * 1, 2, 24.0f, ...)) and they need a hard-float-compatible va_list on ARM. The compiler's own <stdarg.h> is ABI-correct on
 * both. Narrow types: modern GCC traps on va_arg(ap, u_char) (the argument is promoted to int), so they are read as an int and
 * truncated to the LOW byte (effect.c / message.c read u_char / char this way). Task 4 (docs/phase4/grain-alpha-bug.md): an
 * earlier version of this file returned the HIGH byte (0) on the assumption that the 32-bit MIPS little-endian macro does;
 * the PCSX2 reference shows the real game gets the low byte (SetEffects(EF_DITHER, 1, 2, ...) selects ALPHA_1 0x48). */
#ifndef GCC_STDARG_H
#define GCC_STDARG_H
#include <stdarg.h>
#undef va_arg
#define va_arg(ap, type) \
    __builtin_choose_expr(sizeof(type) < 4, \
        (type)__builtin_va_arg(ap, int), \
        __builtin_va_arg(ap, type))
#endif
