/* Task 7.19: game-side half of the "mirror:" log line (docs/phase7/7.19-mirror-log.md). Reads game state only; enabled by the console in play mode
 * (hal_mlog_enable), so every other run (host harness, scripted console runs) does exactly what it did. All functions run on the game thread. */
#include <stdint.h>
#include <string.h>
#include "platform.h"
#include "typedefs.h"
#include "enums.h"
#include "main/glob.h"
#include "ingame/event/ev_main.h"
#include "mirror_log.h"

int port_mlog_on;
static MlogBlk g_blk;
static uint64_t (*g_wait_clock)(void);
static uint64_t g_w0;

void hal_mlog_enable(uint64_t (*wait_clock)(void)) { g_wait_clock = wait_clock; mlog_reset(&g_blk); port_mlog_on = 1; }

void hal_mlog_tick(void)
{
    int i, live = 0, fight = 0;
    if (!port_mlog_on) return;
    /* live = a slot with sta bit 0 set: the enemy is entered and EneRule runs for it (ene_ctl.c:87); it says nothing about hp or distance.
     * fight = the game's own "a ghost is here" test (move_ctl.c:3229): live, hp != 0 and in the player's room. Slot 3 is included. */
    for (i = 0; i < 4; i++) {
        if (ene_wrk[i].sta & 1) {
            live = 1;
            if (ene_wrk[i].hp != 0 && ene_wrk[i].room_no == plyr_wrk.pr_info.room_no) fight = 1;
        }
    }
    mlog_sample(&g_blk, room_wrk.room_no, room_wrk.disp_no[0], plyr_wrk.pr_info.room_no, ingame_wrk.msn_no, live, fight,
                plyr_wrk.mode == PMODE_FINDER, ingame_wrk.mode == INGAME_MODE_EVENT);
}

/* Task 7.27: 1 while the Camera Obscura viewfinder is up (the platform's gyro mode 1 and the stick choice). Game thread, read only. */
int hal_finder_up(void) { return plyr_wrk.mode == PMODE_FINDER; }

void hal_mlog_flush(unsigned f1, unsigned f2, unsigned t1, unsigned t2, uint64_t clock_hz)
{
    char line[512];
    if (!port_mlog_on) return;
    if (f2 >= f1) {
        mlog_format(line, sizeof line, &g_blk, f1, f2, t1, t2, clock_hz);
        plat_log("%s", line);
    }
    mlog_reset(&g_blk);
}

void hal_mlog_pass(int drawn, int x0, int x1, int y0, int y1) { mlog_pass(&g_blk, drawn, x0, x1, y0, y1); }

uint64_t port_mlog_in(void)
{
    g_w0 = g_wait_clock ? g_wait_clock() : 0;
    return plat_clock();
}

void port_mlog_out(uint64_t t0)
{
    uint64_t t1 = plat_clock(), w1 = g_wait_clock ? g_wait_clock() : 0;
    mlog_md(&g_blk, t1 - t0, w1 - g_w0);
}
