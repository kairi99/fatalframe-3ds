#ifndef PORT_ADDR_H
#define PORT_ADDR_H
/* Address model: one static 32 MB "EE RAM" block + 16 KB scratchpad (+ far block).
 * EE_ADDR(a) evaluates to a 32-bit unsigned integer (uintptr_t) that is also a valid
 * address constant, so it works in static initialisers: static T *p = (T *)EE_ADDR(0x470100);
 * Valid only on 32-bit hosts (3DS ARM, linux -m32): int/pointer casts stay lossless. */
#define PORT_EE_RAM_SIZE   0x2000000u   /* 32 MB */
#define PORT_SPR_BASE      0x70000000u
#define PORT_SPR_SIZE      0x4000u      /* 16 KB */
/* addresses >= 32 MB used by the dev-kit-only paths (LOAD_ADDRESS_52/53/54) */
#define PORT_EE_FAR_BASE   0x4300000u
#define PORT_EE_FAR_SIZE   0xF00000u    /* 15 MB, covers 0x4300000..0x5200000 */

#ifdef PORT_EE_HEAP
/* Heap variant (task 2.1b, 3DS fallback if the launcher cannot load a ~57 MiB .bss): the two big blocks are pointers filled by
 * port_ee_alloc() (hal_boot and the platform call it; idempotent). The EE_ADDR macros are unchanged (&p[a] is p + a); the
 * address is no longer a link-time constant, so it cannot appear in static initialisers (the game has none: it builds). */
extern unsigned char *port_ee_ram;
extern unsigned char *port_ee_far;
void *port_big_alloc(unsigned long bytes, unsigned long align);   /* zeroed, aborts on failure */
#else
extern unsigned char port_ee_ram[PORT_EE_RAM_SIZE];
extern unsigned char port_ee_far[PORT_EE_FAR_SIZE];
#endif
extern unsigned char port_ee_spr[PORT_SPR_SIZE];
void port_ee_alloc(void);   /* no-op unless PORT_EE_HEAP */

#define EE_ADDR(a)      ((__UINTPTR_TYPE__)&port_ee_ram[(a)])
#define EE_ADDR_FAR(a)  ((__UINTPTR_TYPE__)&port_ee_far[(a) - PORT_EE_FAR_BASE])
#define EE_SPR_ADDR(a)  ((__UINTPTR_TYPE__)&port_ee_spr[(a) - PORT_SPR_BASE])

/* DMA physical-address / uncached-alias hooks. Host pointers are used as DMA addresses
 * directly, so for now: no masking, no alias bits. Task "renderer/DMA" may redefine. */
#define EE_PHYS_MASK    0xffffffffu
#define EE_UNCACHED_OR  0u
#define EE_ACCEL_OR     0u
#endif
