/* Replaces crt0: initialises the HAL and calls the game's main(). Task 1.3.
 *
 * What the PS2 crt0 provided and what the game actually needs (checked against the call
 * sites, not the SDK sources):
 *  - bss cleared: static arrays are zero on the host. (The linker-script symbols that
 *    config/us/undefined_syms.txt resolves for the PS2 build are plain globals here; the
 *    only ones the compiled TUs leave undefined are gg_load_mode / gg_room_bak, defined below.)
 *  - `_gp`: only used as the gpReg field of ThreadParam (movie.c). Defined as a dummy.
 *  - stack / heap: no InitThread / SetupThread / heap-init calls exist in src; the stack is
 *    the host stack. malloc/free (gra3d.c model loaders, debug-only) are the host's.
 *  - arguments: `int main()` takes none.
 *  - `_ctype_`: newlib's character table, read by the game's own toupper/tolower macros
 *    (include/gcc/ctype.h, used in movie.c and utility.c). Built here at boot.
 *  - libc behaviours that differ from PS2 newlib and that the game could notice: rand()
 *    (37 call sites) is the host's LCG, not the PS2 one, so random sequences differ from the
 *    console (deterministic across runs, never seeded: srand is not called); printf/puts
 *    write to the host stdout instead of the debug SIO; malloc/free address space; the
 *    host's sprintf/strtol agree on everything the game formats (%d %x %s %f).
 * Also hosts the optional load self-test (env HAL_SELFTEST_LOAD, see selftest_load). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "typedefs.h"
#include "addresses.h"
#include "os/eeiop/eeiop.h"
#include "os/eeiop/cdvd/eecdvd.h"
#include "os/fileload.h"
#include "ee/eekernel.h"
#include "ee/kernel.h"
#include "sce/misc/diei.h"
#include "sce/sifdev.h"
#include "sce/sifrpc.h"
#include "sce/libgraph.h"
#include "hal.h"

extern int game_main(void);
extern void *sceGsSyncVCallback(void *); /* no prototype in include/; stubs_weak.c / kernel.c */
extern int TerminateThread(int);
extern int DeleteThread(int);
 /* the game's main(), renamed by the build (-Dmain=game_main) */

void *_gp = 0;
char _ctype_[257];
int gg_load_mode, gg_room_bak; /* referenced by ap_ggost.c, defined by the PS2 linker script */

static void init_ctype(void)
{
    int c;
    memset(_ctype_, 0, sizeof _ctype_);
    for (c = 0; c < 256; c++) {
        char f = 0;
        if (c >= 'A' && c <= 'Z') f |= 01 | ((c <= 'F') ? 0100 : 0);
        if (c >= 'a' && c <= 'z') f |= 02 | ((c <= 'f') ? 0100 : 0);
        if (c >= '0' && c <= '9') f |= 04 | 0100;
        if (c == ' ' || (c >= 9 && c <= 13)) f |= 010;
        if (c > 32 && c < 127 && !(f & 07)) f |= 020; /* punctuation */
        if (c < 32 || c == 127) f |= 040;
        if (c == ' ') f |= 0200;
        _ctype_[c + 1] = f;
    }
}

static void hal_atexit(void)
{
    hal_sif_report();
    plat_shutdown();
}

/* FNV-1a 64, same function as tools can recompute over a slice of IMG_BD.BIN */
static uint64_t fnv(const void *p, uint32_t n)
{
    const unsigned char *b = p;
    uint64_t h = 1469598103934665603ull;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}

/* HAL_SELFTEST_LOAD="3,50,200" (or "1" for a default set): for each file number load it twice
 * through the game's own code and compare with a direct read of IMG_HD.BIN / IMG_BD.BIN made
 * with plat_disc_* (independent of the CD layer):
 *   A: eecdvd.c LoadReq -> IOP command 14 over RPC 0x19740512 -> polled with IsLoadEnd
 *      (EiMain + one vblank per iteration, as the main loop does)
 *   B: fileload.c FileLoadInit/FileLoadNReq over RPC 0x12358.
 * Prints one line per file and exits 0/1. */
static void selftest_load(const char *spec)
{
    static const int defl[] = { 5, 50, 500, 1500 };
    int files[32], nf = 0, i, bad = 0;
    int hd = plat_disc_open("IMG_HD.BIN"), bd = plat_disc_open("IMG_BD.BIN");
    unsigned char *dst = (unsigned char *)EE_ADDR(0x1400000);
    unsigned char *ref = malloc(0x600000);

    if (!ref) ALLOC_DIE("boot.selftest_ref", 0x600000);
    if (hd < 0 || bd < 0) plat_fatal("selftest: cannot open IMG_HD/IMG_BD");
    if (spec[0] >= '0' && spec[0] <= '9' && !strchr(spec, ',') && atoi(spec) == 1) {
        for (i = 0; i < 4; i++) files[nf++] = defl[i];
    } else {
        const char *p = spec;
        while (*p && nf < 32) { files[nf++] = atoi(p); p = strchr(p, ','); if (!p) break; p++; }
    }
    sceSifInitRpc(0);
    sceSifLoadModule("cdrom0:\\IOPSYS.IRX;1", 0, NULL); /* registers the RPC servers */
    EiInit();   /* RPC bind + fn 0: IOP loads IMG_HD.BIN into EE RAM */
    CdvdInit(); /* IOP command 12 */
    FileLoadInit();
    for (i = 0; i < nf; i++) {
        unsigned int ent[2];
        uint32_t tick;
        int id, pass;
        if (plat_disc_read(hd, (uint64_t)files[i] * 8, ent, 8) != 8) plat_fatal("selftest: file %d outside IMG_HD", files[i]);
        if (ent[1] == 0 || ent[1] > 0x600000) { plat_log("selftest: file %d size %u skipped\n", files[i], ent[1]); continue; }
        if (plat_disc_read(bd, (uint64_t)ent[0] * 2048, ref, ent[1]) != (int32_t)ent[1]) plat_fatal("selftest: short ref read");
        for (pass = 0; pass < 2; pass++) {
            memset(dst, 0xa5, ent[1] + 64);
            if (pass == 0) {
                id = LoadReq(files[i], (u_int)(uintptr_t)dst);
                tick = hal_vblank_count();
                while (!IsLoadEnd(id)) {
                    EiMain();
                    hal_vblank_tick();
                    if (hal_vblank_count() - tick > 100000) plat_fatal("selftest: load of file %d never finished", files[i]);
                }
            } else {
                tick = hal_vblank_count();
                FileLoadNReq(files[i], (u_int)(uintptr_t)dst);
            }
            {
                int ok = !memcmp(dst, ref, ent[1]);
                int guard = (dst[ent[1]] == 0xa5 || pass == 1); /* A must not write past size */
                plat_log("selftest: file %4d sector %7u size %8u via %-17s %u ticks fnv64 %016llx %s\n", files[i], ent[0], ent[1],
                         pass == 0 ? "LoadReq/RPC19740512" : "FileLoadNReq/RPC12358", (unsigned)(hal_vblank_count() - tick),
                         (unsigned long long)fnv(dst, ent[1]), (ok && guard) ? "MATCH" : "MISMATCH");
                if (!ok || !guard) bad++;
            }
        }
    }
    free(ref);
    hal_exit(bad ? 1 : 0);
}


/* HAL_SELFTEST_THREADS=1: exercises kernel.c the way movie.c does (decoder thread at the main
 * thread's priority, semaphore, RotateThreadReadyQueue hand-over, a vblank handler that signals
 * a semaphore, DIntr/EIntr holding a vblank). Exits 0 if every check holds. */
static volatile int g_dec_count, g_vbl_count, g_sema_dec, g_sema_vbl, g_waiter_woke;

static int selftest_vbl(int cause)
{
    g_vbl_count++;
    SignalSema(g_sema_vbl);
    return 0;
}

static void selftest_dec(void *arg)
{
    for (;;) {
        WaitSema(g_sema_dec);
        g_dec_count++;
        SignalSema(g_sema_dec);
        RotateThreadReadyQueue(1);
    }
}

static void selftest_waiter(void *arg)
{
    WaitSema(g_sema_vbl);   /* released by the vblank handler */
    g_waiter_woke = hal_vblank_count();
}

static void selftest_threads(void)
{
    ThreadParam tp;
    SemaParam sp;
    int tid, i, bad = 0, me = GetThreadId(), t0;
    unsigned char stack[16];

#define CHECK(c) do { if (!(c)) { plat_log("selftest threads: FAILED %s (line %d)\n", #c, __LINE__); bad++; } } while (0)
    memset(&sp, 0, sizeof sp); sp.initCount = 1; sp.maxCount = 1;
    g_sema_dec = CreateSema(&sp);
    sp.initCount = 0; sp.maxCount = 1;
    g_sema_vbl = CreateSema(&sp);
    CHECK(g_sema_dec > 0 && g_sema_vbl > 0);

    memset(&tp, 0, sizeof tp);
    tp.entry = selftest_dec; tp.stack = stack; tp.stackSize = 16384; tp.initPriority = 1;
    ChangeThreadPriority(me, 1);
    tid = CreateThread(&tp);
    CHECK(tid > 0 && tid != me);
    CHECK(StartThread(tid, NULL) == tid);
    CHECK(g_dec_count == 0);              /* same priority: no preemption on start */
    for (i = 0; i < 50; i++) RotateThreadReadyQueue(1);
    CHECK(g_dec_count == 50);             /* strict alternation main/decoder */
    t0 = g_dec_count;
    for (i = 0; i < 5; i++) hal_vblank_tick();  /* vblank wait gives the decoder one slice each */
    CHECK(g_dec_count == t0 + 5);

    /* vblank handler + DIntr/EIntr */
    CHECK(sceGsSyncVCallback((void *)selftest_vbl) == NULL);
    i = g_vbl_count;
    hal_vblank_tick();
    CHECK(g_vbl_count == i + 1);
    CHECK(DIntr() == 1);
    hal_vblank_tick(); hal_vblank_tick();
    CHECK(g_vbl_count == i + 1);          /* held while interrupts are off */
    CHECK(EIntr() == 0);
    CHECK(g_vbl_count == i + 2);          /* one pending bit, delivered at EIntr */

    /* a higher-priority thread blocked on the handler's semaphore wakes inside the tick */
    memset(&tp, 0, sizeof tp);
    tp.entry = selftest_waiter; tp.stack = stack; tp.stackSize = 16384; tp.initPriority = 0;
    DeleteSema(g_sema_vbl); sp.initCount = 0; g_sema_vbl = CreateSema(&sp); /* drop the count the handler left */
    {
        int w = CreateThread(&tp);
        StartThread(w, NULL);             /* prio 0 preempts at once, blocks in WaitSema, we resume */
        CHECK(g_waiter_woke == 0);
        hal_vblank_tick();
        CHECK(g_waiter_woke != 0);
        TerminateThread(w); DeleteThread(w);
    }
    CHECK(TerminateThread(tid) == tid);
    CHECK(DeleteThread(tid) == tid);
    DeleteSema(g_sema_dec); DeleteSema(g_sema_vbl);
    ChangeThreadPriority(me, 0);
    sceGsSyncVCallback(NULL);
    plat_log("selftest threads: %s (%d failures)\n", bad ? "FAIL" : "ok", bad);
    hal_exit(bad ? 1 : 0);
}

/* >>> task 1.4a addition: FP environment (round toward zero, flush-to-zero), defined in fpenv.c */
extern void hal_fp_init(void);
/* <<< */

extern void port_ee_alloc(void);   /* ee_ram.c: allocates the EE RAM blocks in the heap variant, else nothing */
#ifdef PORT_EE_HEAP
extern void mc_ee_fixup(void), movie_ee_fixup(void), fg_ee_fixup(void);
#endif
void hal_boot(void)
{
    const char *st;
    port_ee_alloc();
#ifdef PORT_EE_HEAP
    mc_ee_fixup();       /* game statics that hold EE addresses (mc.c, movie.c): not link-time constants in the heap variant */
    movie_ee_fixup();
    fg_ee_fixup();
#endif
    hal_fp_init(); /* 1.4a: must precede any game float code */
    atexit(hal_atexit);
    init_ctype();
    hal_kernel_init();
    hal_sif_init();
    hal_cd_init();
    hal_vu1_progs_load();
    st = getenv("HAL_SELFTEST_LOAD");
    if (st) selftest_load(st);
    if (getenv("HAL_SELFTEST_THREADS")) selftest_threads();
    plat_log("hal: boot complete, entering game main\n");
    game_main();
    hal_exit(0);
}
