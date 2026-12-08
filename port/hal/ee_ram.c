/* EE RAM, scratchpad and asm-TODO marker for the native build. */
#include "port_addr.h"
#include "port_asm.h"

/* 4 KB aligned: matches EE page granularity; 64 B would be enough for DMA/VU alignment */
unsigned char port_ee_spr[PORT_SPR_SIZE]    __attribute__((aligned(64)));

extern int printf(const char *, ...);
extern void abort(void);

#ifdef PORT_EE_HEAP
extern void *memalign(unsigned long, unsigned long);
extern void plat_fatal(const char *fmt, ...) __attribute__((weak));
extern void *memset(void *, int, unsigned long);
unsigned char *port_ee_ram, *port_ee_far;
extern void plat_log(const char *fmt, ...) __attribute__((weak));
#define plat_log_w plat_log
extern void up_pool_init(void);

void *port_big_alloc(unsigned long bytes, unsigned long align)
{
    void *p = memalign(align, bytes);
    if (!p) {
        if (plat_fatal) plat_fatal("out of memory: port_big_alloc (%lu bytes, align %lu) at start-up", bytes, align);   /* task 6.58: the log (SD card on the console) gets the line too; not linked into every test program */
        printf("FATAL: out of memory allocating %lu bytes at start-up\n", bytes);
        abort();
    }
    memset(p, 0, bytes);   /* .bss semantics: the game and the models rely on zeroed memory */
    return p;
}

extern char *getenv(const char *);
extern unsigned long strtoul(const char *, char **, int);
void port_ee_alloc(void)
{
    const char *e;
    if (port_ee_ram) return;
    /* 64 KiB aligned (task 6.80): the game forms addresses as `LOAD_ADDRESS_nn | u16 offset` (ene_ctl.c EneBlinkDataSet, SEGMENT_ADDR), an OR that equals the PS2's add only when the base has no bits below 64 KiB */
    port_ee_ram = port_big_alloc(PORT_EE_RAM_SIZE + 0x10000, 0x10000);
    if ((e = getenv("ZERO_EE_SKEW"))) port_ee_ram += strtoul(e, 0, 0) & 0xffff;   /* test only (run_eealign.sh): a base that is not 64 KiB aligned must break the game (the extra 64 KiB keeps it inside the block) */
    port_ee_far = port_big_alloc(PORT_EE_FAR_SIZE, 0x10000);
    up_pool_init();   /* task 6.82: the upload arena next, while the heap is still in one piece */
    if (plat_log_w) plat_log_w("memory: EE RAM base %p (aligned to 0x%lx), far block %p (0x%lx)\n", (void *)port_ee_ram, (unsigned long)((unsigned long)port_ee_ram & -(unsigned long)port_ee_ram), (void *)port_ee_far, (unsigned long)((unsigned long)port_ee_far & -(unsigned long)port_ee_far));
}
#else
unsigned char port_ee_ram[PORT_EE_RAM_SIZE] __attribute__((aligned(0x10000)));   /* 64 KiB: see port_ee_alloc */
unsigned char port_ee_far[PORT_EE_FAR_SIZE] __attribute__((aligned(0x10000)));
void port_ee_alloc(void) {}
#endif

void port_asm_todo(const char *file, int line)
{
    printf("PORT_ASM_TODO hit: %s:%d (inline asm not yet ported)\n", file, line);
    abort();
}
