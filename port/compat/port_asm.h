#ifndef PORT_ASM_H
#define PORT_ASM_H
/* Native replacements for the PORT_ASM_* wrappers around Himuro's inline asm.
 * grep -rn PORT_ASM_TODO third_party/Himuro to list what task 1.2 must rewrite. */
#ifdef __cplusplus
extern "C" {
#endif
/* defined in port/hal/ee_ram.c: prints file:line and aborts */
void port_asm_todo(const char *file, int line);
#ifdef __cplusplus
}
#endif

/* Object-like on PS2 (see typedefs.h); here an object-like name that expands to a
 * function-like macro, which then swallows the original "(asm text : operands)" group.
 * Arguments may contain #if (gcc allows it). */
/* Task 1.2: every PORT_ASM_TODO statement is preceded by PORT_SITE(id, operands...) (tools/port/asm2c.py), which holds
 * its translation to the software VU0 (port_vu0.h). The statement itself then becomes a no-op: the expansion
 * "PORT_SITE_<id>(operands), ((void)0)" is one comma expression, so it works as the body of an unbraced if too.
 * Every statement has a prefix (checked by asm2c.py --check); port_asm_todo() in ee_ram.c is no longer referenced here. */
#include "port_vu0.h"
/* a 32-bit C value (int, float, pointer, ...) as raw bits / raw bits stored into a C lvalue (sign-extended if 64-bit) */
#define PORT_BITS32(e) ({ union { __typeof__(e) v; unsigned int u; } _bu; _bu.u = 0; _bu.v = (e); _bu.u; })
#define PORT_SETBITS32(lv, bits) do { union { __typeof__(lv) v; unsigned int u; unsigned long long w; } _su; \
    if (sizeof(lv) > 4) _su.w = (unsigned long long)(long long)(int)(bits); else { _su.w = 0; _su.u = (bits); } \
    (lv) = _su.v; } while (0)
#include "asm_sites.gen.h"
#ifdef PORT_PROF
/* task 6.0: one ProfSite per expansion (own static), counted always, timed one call in 8 (prof.c) */
#define PORT_SITE(id, ...) ({ static ProfSite _ps = { #id }; prof_site_begin(&_ps); PORT_SITE_##id(__VA_ARGS__); prof_site_end(&_ps); 0; }),
#else
#define PORT_SITE(id, ...) PORT_SITE_##id(__VA_ARGS__),
#endif
#define PORT_ASM_TODO    port_asm_todo_
#define PORT_ASM_HACK    port_asm_hack_
#define PORT_ASM_HACK_NV port_asm_hack_
/* the statement text is dead natively; asm2c.py --check proves every statement has its PORT_SITE prefix */
#define port_asm_todo_(...) ((void)0)
#define port_asm_hack_(...) ((void)0)
#define PORT_REG_ASM(decl, reg) decl
#endif
