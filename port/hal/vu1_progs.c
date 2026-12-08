/* VU1 microprogram upload chains (tasks 1.9, 1.6b). On the PS2 these four chains (VIF1 DMA chains with MPG
 * packets that upload the VU1 code) are the .vutext section of the boot ELF: file offset 0x1475b0, 0x9b80 bytes,
 * vaddr 0x2465b0. The microcode is game data and is not in the repository: hal_vu1_progs_load() copies the
 * chains from the user's own SLUS_203.88 (plat_disc_open) into the buffers below, which sit behind the symbols the
 * game uses (SgSu*_dma_start*, see AppendVUProgTag in sgsu.c). AppendVUProgTag walks a chain by pointer
 * arithmetic (tag, QWC data quadwords, next tag) until a DMAend tag (ID 7); the tags' ADDR fields are never read,
 * so no relocation is needed. Until loaded (or if the ELF is missing) each chain is a lone DMAend tag. */
#include <stdint.h>
#include <string.h>
#include "platform.h"
#include "hal.h"

#define VUTEXT_FOFF 0x1475b0u
#define VUTEXT_ADDR 0x2465b0u
#define A16 __attribute__((aligned(16)))
/* VU1 microprogram entry labels. The game builds MSCAL codes as 0x14000000 | ((u_int)LABEL >> 3); on the PS2 the
 * labels are absolute symbols (byte offsets into VU1 micro memory, config/us/symbol_addrs.txt lines 6-17). They were
 * weak host data objects, which put host addresses into the MSCAL words (found by the 1.6b replay). */
#define VU1_LABEL(name, off) __asm__(".globl " #name "\n\t.set " #name ", " #off "\n")
VU1_LABEL(DRAWTYPE2, 0x590);
VU1_LABEL(DIVPS_PROLOGUE, 0xb20);
VU1_LABEL(DRAWTYPE2W, 0xc78);
VU1_LABEL(DIVP0_PROLOGUE_and_DIVP2_PROLOGUE, 0xf50);
VU1_LABEL(DRAWTYPE0, 0x12e0);
VU1_LABEL(MULTI_PROLOGUE, 0x1940);
VU1_LABEL(DPS_PROLOGUE, 0x1a60);
VU1_LABEL(DP0_PROLOGUE, 0x1ba0);
VU1_LABEL(DP2_PROLOGUE, 0x2100);
VU1_LABEL(SHADOWDRAWTYPE2, 0x23b8);
VU1_LABEL(SHADOWDRAWTYPE0, 0x2540);
VU1_LABEL(MULTIP_PROLOGUE, 0x3178);

#define END_CHAIN { 0x70000000u, 0, 0, 0 }

/* sizes = distance to the next chain; the last one runs to the end of .vutext (0x250130) */
A16 uint32_t SgSu_dma_start[0x1b20 / 4]   = END_CHAIN;   /* 0x2465b0 */
A16 uint32_t SgSuP0_dma_start[0x25f0 / 4] = END_CHAIN;   /* 0x2480d0 */
A16 uint32_t SgSuP2_dma_start[0x3370 / 4] = END_CHAIN;   /* 0x24a6c0 */
A16 uint32_t SgSu_dma_starts[0x2700 / 4]  = END_CHAIN;   /* 0x24da30 */

void hal_vu1_progs_load(void)
{
    static const struct { uint32_t addr; void *dst; uint32_t size; } c[4] = {
        { 0x2465b0, SgSu_dma_start,   sizeof SgSu_dma_start },
        { 0x2480d0, SgSuP0_dma_start, sizeof SgSuP0_dma_start },
        { 0x24a6c0, SgSuP2_dma_start, sizeof SgSuP2_dma_start },
        { 0x24da30, SgSu_dma_starts,  sizeof SgSu_dma_starts },
    };
    int i;
    int32_t h = plat_disc_open("SLUS_203.88");
    if (h < 0) { plat_log("hal: SLUS_203.88 not found, VU1 program uploads are empty\n"); return; }
    for (i = 0; i < 4; i++)
        if (plat_disc_read(h, VUTEXT_FOFF + (c[i].addr - VUTEXT_ADDR), c[i].dst, c[i].size) != (int32_t)c[i].size)
            plat_fatal("hal: short read of .vutext chain %d", i);
    plat_disc_close(h);
}

/* task 6.72 (hofast lever B): the four chains are written once, by hal_vu1_progs_load; the hand-off reads parts inside them in place. hal_vu1_prog_watch / _check (ZERO_HOFAST_VERIFY, host only) prove that nothing
 * writes them afterwards: the pages that lie wholly inside an array are made read-only (a write is a fault), and the whole arrays are compared with a copy taken at the first call. */
static const struct { void *a; uint32_t n; } vu1_arr[4] = {
    { SgSu_dma_start, sizeof SgSu_dma_start }, { SgSuP0_dma_start, sizeof SgSuP0_dma_start }, { SgSuP2_dma_start, sizeof SgSuP2_dma_start }, { SgSu_dma_starts, sizeof SgSu_dma_starts } };
int hal_vu1_prog_range(const void *p, unsigned n)
{
    int i;
    for (i = 0; i < 4; i++)
        if ((uintptr_t)p >= (uintptr_t)vu1_arr[i].a && (uintptr_t)p + n <= (uintptr_t)vu1_arr[i].a + vu1_arr[i].n) return 1;
    return 0;
}
#ifdef __linux__
#include <stdlib.h>
#include <sys/mman.h>
static void *vu1_snap[4];
void hal_vu1_prog_watch(void)
{
    int i;
    for (i = 0; i < 4; i++) {
        uintptr_t lo = ((uintptr_t)vu1_arr[i].a + 4095u) & ~(uintptr_t)4095u, hi = ((uintptr_t)vu1_arr[i].a + vu1_arr[i].n) & ~(uintptr_t)4095u;
        vu1_snap[i] = malloc(vu1_arr[i].n);
        memcpy(vu1_snap[i], vu1_arr[i].a, vu1_arr[i].n);
        if (hi > lo && mprotect((void *)lo, hi - lo, PROT_READ)) plat_log("hofast: mprotect of the VU1 array %d failed\n", i);
    }
}
int hal_vu1_prog_check(void)
{
    int i, bad = 0;
    for (i = 0; i < 4; i++)
        if (vu1_snap[i] && memcmp(vu1_snap[i], vu1_arr[i].a, vu1_arr[i].n)) bad++;
    return bad;
}
#else
void hal_vu1_prog_watch(void) {}
int hal_vu1_prog_check(void) { return 0; }
#endif
