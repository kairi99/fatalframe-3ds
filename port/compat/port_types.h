#ifndef PORT_TYPES_H
#define PORT_TYPES_H
/* Native type model for the EE game code.
 *  - EE "long" is 64-bit, "int" 32-bit, pointers 32-bit. Host targets are 32-bit, so
 *    int/pointer sizes already match; only "long" differs (32-bit on ARM and -m32).
 *    Himuro now spells 64-bit integers s_long/u_long (typedefs of long on PS2).
 *  - 128-bit quadword: two 64-bit halves, 16-byte aligned (little endian: lo first).
 * No libc headers are used so this compiles with -ffreestanding. */
/* aligned(8): i386 SysV aligns int64 to 4 inside structs, EE (and ARM EABI) to 8 */
typedef __INT64_TYPE__  s_long __attribute__((aligned(8)));
typedef __UINT64_TYPE__ u_long __attribute__((aligned(8)));

typedef struct { u_long lo, hi; } __attribute__((aligned(16))) u_long128;
typedef struct { s_long lo, hi; } __attribute__((aligned(16))) s_long128;

/* bit-field container types for 64-bit fields (PS2: unsigned long / long) */
#define PORT_BF_U64 u_long
#define PORT_BF_S64 s_long

#define U128_ZERO ((u_long128){0, 0})
#define U128_FROM64(x) ((u_long128){(u_long)(x), 0})
/* PS2 has "static" here; gcc >= 4 rejects static after extern */
#define PORT_STATIC_AFTER_EXTERN

_Static_assert(sizeof(void *) == 4, "port assumes 32-bit pointers (EE model)");
_Static_assert(sizeof(u_long128) == 16 && _Alignof(u_long128) == 16, "u_long128 layout");
#endif
