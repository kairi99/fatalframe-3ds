/* Task 6.96: ZERO_SOAK_LOG=1 (3DS run.txt key soak=1): one "soak:" line at the start of every soak cycle (port/tests/scripts/soak.input), read-only.
 * Armed at the first tick in room 13 (end of the @kimono prefix); a cycle starts each time the player enters floor 2 afterwards (the stairs; a re-entry within 1500 ticks is a bounce, ignored). Each line reports the checkpoints the finished
 * cycle saw (mask, SOAK_ALL when complete) and the memory counters: malloc arena / in use / free blocks (plus, on the console, the largest block malloc would give), linear free and largest linear
 * block (console), texture cache entries / KiB when the render library is linked. Flat counters over the cycles = no leak. Called from hal_debug_dump_tick. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <malloc.h>
#include "platform.h"
#include "typedefs.h"
#include "main/glob.h"
#include "ingame/map/map_ctrl.h"
#include "ingame/menu/pause.h"
#include "ingame/ig_glob.h"
#include "ingame/plyr/plyr_ctl.h"
#include "../render/render.h"

extern void plat_heap_state(unsigned *v) __attribute__((weak));        /* 3DS: heap area, in use, free blocks, largest malloc, linear free (KiB) */
extern unsigned plat_lin_largest(void) __attribute__((weak));          /* 3DS: largest linear block, KiB */
extern const TexStats *texcache_stats(void) __attribute__((weak));

enum { B_POCKET = 1, B_DOWN = 2, B_MENU = 4, B_MAP = 8, B_PAUSE = 16, B_FINDER = 32, B_R13 = 64, B_R3 = 128, SOAK_ALL = 255 };

void hal_soak_log_tick(uint32_t tick)
{
    static int init, armed, cyc, floor_prev;
    static unsigned mask, seen13;
    static uint32_t t_prev;
    unsigned fl, mode = ingame_wrk.mode;
    if (!init) init = getenv("ZERO_SOAK_LOG") ? 1 : -1;
    if (init < 0) return;
    fl = map_wrk.floor;
    if (!armed) {
        if (mode == 6 && fl == 1 && room_wrk.room_no == 13) armed = 1, floor_prev = 1, t_prev = tick, seen13 = 1;
        else return;
    }
    if (fl == 2 && floor_prev != 2 && (!cyc || tick - t_prev > 1500)) {   /* a bounce on the stairs (up, straight down, up) is not a new cycle */
        unsigned hv[5] = { 0, 0, 0, 0, 0 }, ll = 0, a = 0, u = 0, f = 0;
        const TexStats *ts = texcache_stats ? texcache_stats() : 0;
#ifdef __GLIBC__
        struct mallinfo2 mi = mallinfo2();
#else
        struct mallinfo mi = mallinfo();
#endif
        if (plat_heap_state) plat_heap_state(hv);
        if (plat_lin_largest) ll = plat_lin_largest();
        a = (unsigned)(mi.arena / 1024); u = (unsigned)(mi.uordblks / 1024); f = (unsigned)(mi.fordblks / 1024);
        plat_log("soak: cycle %d tick %u dt %u prev_mask 0x%x%s arena %u inuse %u free %u largest %u lin_free %u lin_largest %u tex %u/%u\n", cyc, (unsigned)tick, (unsigned)(tick - t_prev), mask,
                 mask == SOAK_ALL ? " ok" : (cyc ? " INCOMPLETE" : ""), a, u, f, hv[3], hv[4], ll, ts ? ts->entries : 0, ts ? (unsigned)(ts->bytes / 1024) : 0);
        cyc++; mask = 0; t_prev = tick; seen13 = 0;
    }
    floor_prev = fl;
    if (mode == 10) mask |= B_MENU;
    if (mode == 12) mask |= B_MAP;
    if (mode == 11 || (mode == 6 && pause_wrk.mode)) mask |= B_PAUSE;
    if (mode == 6 && plyr_wrk.mode == 1) mask |= B_FINDER;
    if (fl == 2 && plyr_wrk.move_box.pos[0] < 25600 && plyr_wrk.move_box.pos[2] > 15300) mask |= B_POCKET;
    if (fl == 1 && (mask & B_POCKET)) mask |= B_DOWN;
    if (mode == 6 && fl == 1 && room_wrk.room_no == 13) { seen13 = 1; mask |= B_R13; }
    if (mode == 6 && fl == 1 && room_wrk.room_no == 3 && seen13) mask |= B_R3;
}
