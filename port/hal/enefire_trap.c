/* Task 7.12: trap for SetEneFire (effect_oth.c). The console crashed there once (play706, tick 153,677): slot 0 of efcntm was type EF_ENEFIRE with pnt[1] == NULL, and the
 * game read *(u_int *)NULL. The cause is not proven (docs/phase7/7.12-enefire-null.md). SetEneFire now skips the draw of such a slot for that tick and calls this, which logs the
 * first 8 cases with everything needed to find who made the slot (all EFFECT_CONT fields, every slot's type, the bank, the room, the ghosts). Read-only. */
#include <stdint.h>
#include <string.h>
#include "platform.h"
#include "typedefs.h"
#include "enums.h"
#include "main/glob.h"
#include "ingame/event/ev_main.h"
#include "graphics/graph2d/effect.h"

static uint32_t now_tick;
void hal_enefire_tick(uint32_t tick) { now_tick = tick; }   /* called once per tick from hal_debug_dump_tick */

void port_enefire_null(EFFECT_CONT *ec)
{
    static int n;
    EFFECT_CONT *bank = (ec >= efcntm && ec < efcntm + 48) ? efcntm : efcntm_cnt;
    char types[48 * 3 + 1];
    int i;

    if (n++ >= 8)
        return;
    for (i = 0; i < 48; i++) {
        static const char hx[] = "0123456789abcdef";
        types[i * 3] = hx[bank[i].dat.uc8[0] >> 4];
        types[i * 3 + 1] = hx[bank[i].dat.uc8[0] & 15];
        types[i * 3 + 2] = ' ';
    }
    types[48 * 3] = 0;
    plat_log("enefire-null #%d: tick %u bank %s slot %d change_efbank %d msn %d mode %d stts %x room %d floor %d ev mode %d evt %d movie_on %d\n", n, (unsigned)now_tick,
             bank == efcntm ? "efcntm" : "efcntm_cnt", (int)(ec - bank), change_efbank, (int)ingame_wrk.msn_no, (int)ingame_wrk.mode, (unsigned)ingame_wrk.stts,
             (int)room_wrk.room_no, (int)map_wrk.floor, (int)ev_wrk.mode, (int)ev_wrk.evt_no, (int)ev_wrk.movie_on);
    plat_log("enefire-null #%d: dat %08x %08x %08x %08x pnt %p %p %p %p %p %p fw %g %g %g z %u flow %u cnt %u in %u keep %u out %u max %u\n", n,
             (unsigned)ec->dat.ui32[0], (unsigned)ec->dat.ui32[1], (unsigned)ec->dat.ui32[2], (unsigned)ec->dat.ui32[3], ec->pnt[0], ec->pnt[1], ec->pnt[2], ec->pnt[3], ec->pnt[4],
             ec->pnt[5], (double)ec->fw[0], (double)ec->fw[1], (double)ec->fw[2], ec->z, ec->flow, ec->cnt, ec->in, ec->keep, ec->out, ec->max);
    plat_log("enefire-null #%d: types of the bank: %s\n", n, types);
    for (i = 0; i < 4; i++)
        plat_log("enefire-null #%d: ene_wrk[%d] sta %x type %d dat_no %d hp %d nee %p%s nee_col %08x nee_size %g nee_rate %g pdf %p pdf2 %p\n", n, i, (unsigned)ene_wrk[i].sta,
                 (int)ene_wrk[i].type, (int)ene_wrk[i].dat_no, (int)ene_wrk[i].hp, ene_wrk[i].nee, ene_wrk[i].nee == (void *)ec ? " (this slot)" : "",
                 (unsigned)ene_wrk[i].nee_col, (double)ene_wrk[i].nee_size, (double)ene_wrk[i].nee_rate, ene_wrk[i].pdf, ene_wrk[i].pdf2);
}
