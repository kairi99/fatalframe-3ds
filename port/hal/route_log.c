/* Task 6.91: ZERO_ROUTE_LOG=<n> prints one "route:" line whenever the watched game variables change, and every <n> ticks (0 = changes only):
 *   route: tick T msn M mode G room R floor F evm E evn N pm P hp H pos X Z mc MODE/STEP cur C file F spm MODE csr3 C3 csr4 C4
 * (ingame_wrk.msn_no / mode, room_wrk.room_no, map_wrk.floor, ev_wrk.mode / evt_no, plyr_wrk.mode / hp / position, the memory card UI, the save point menu).
 * Read-only; used by port/tests/run_route_kimono.sh and the route tools. Called once per tick from hal_debug_dump_tick. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "platform.h"
#include "typedefs.h"
#include "enums.h"
#include "main/glob.h"
#include "ingame/event/ev_main.h"
#include "ingame/menu/sp_menu.h"
#include "mc/mc_main.h"
#include "../compat/port_addr.h"
#include "ingame/map/map_ctrl.h"
#include "ingame/map/door_ctl.h"
#include "addresses.h"
#include "ingame/ig_glob.h"
#include "ingame/map/furn_dat.h"
#include "graphics/graph2d/effect_sub.h"
#include "ingame/plyr/unit_ctl.h"
#include "ingame/plyr/plyr_ctl.h"

/* ZERO_ROUTE_MAP=<tick>[,x0,x1,z0,z1[,step]]: at that tick, one "map:" line per grid row (z from 14000 down to 2000, x from 18000 to 32000, step 200): '#' blocked by the game's own
 * collision test, '.' free, 'P' the player, 'D' a door in use; plus "mapdoors:" lines (id, x, z, stts, lock). */
static int mx0 = 18000, mx1 = 32000, mz0 = 2000, mz1 = 14000, mst = 200;
/* the active events of the room (ev_wrk.pos_req), as tools/sessions/events.py: record = n_cond, n_item, par, type, x, z (u16), conditions, items */
static unsigned rd(const unsigned char *p, int n) { unsigned v = 0; int i; for (i = n - 1; i >= 0; i--) v = v << 8 | p[i]; return v; }
static void route_events(void)
{
    const unsigned char *base = &port_ee_ram[0x7f0000];
    int i, k;
    for (i = 0; i < 16; i++) {
        unsigned n = ev_wrk.pos_req[i];
        const unsigned char *rec;
        unsigned nc, ni;
        if (n == 0xff) continue;
        rec = base + rd(base + rd(base, 4) + n * 4, 4);
        nc = rec[0]; ni = rec[1];
        plat_log("mapev: #%u type %u par %u pos %u %u stts %u cond", n, rec[3], rec[2], rd(rec + 4, 2), rd(rec + 6, 2), (unsigned)event_stts[n]);
        for (k = 0; k < (int)nc; k++) plat_log(" %u", rd(rec + 8 + 2 * k, 2));
        plat_log(" items");
        for (k = 0; k < (int)ni; k++) plat_log(" %u", rd(rec + 8 + 2 * nc + 2 * k, 2));
        plat_log("\n");
    }
}

/* every event record of the room's event file (tools/sessions/events.py layout): all of them, not only those at the player's position */
static void route_events_all(void)
{
    const unsigned char *base = &port_ee_ram[0x7f0000];
    unsigned tbl = rd(base, 4), n, cnt = (rd(base + tbl, 4) - tbl) / 4;
    int k;
    for (n = 0; n < cnt && n < 256; n++) {
        const unsigned char *rec = base + rd(base + tbl + n * 4, 4);
        unsigned nc = rec[0], ni = rec[1];
        plat_log("evall: #%u type %u par %u pos %u %u stts %u cond", n, rec[3], rec[2], rd(rec + 4, 2), rd(rec + 6, 2), (unsigned)event_stts[n]);
        for (k = 0; k < (int)nc; k++) plat_log(" %u", rd(rec + 8 + 2 * k, 2));
        plat_log(" items");
        for (k = 0; k < (int)ni; k++) plat_log(" %u", rd(rec + 8 + 2 * nc + 2 * k, 2));
        plat_log("\n");
    }
}

/* "evs:" lines: every event script (table at base+4) as 4-byte words op/arg16 up to the first end command (>= 250); approximate for the few commands that are not 4 bytes */
static void route_scripts(void)
{
    const unsigned char *base = &port_ee_ram[0x7f0000];
    unsigned tbl = rd(base, 4), cnt = (rd(base + tbl, 4) - tbl) / 4, tb2 = rd(base + 4, 4), n, w;
    for (n = 0; n < cnt && n < 256; n++) {
        const unsigned char *sc = base + rd(base + tb2 + n * 4, 4);
        { int k; plat_log("evr: #%u", n); for (k = 0; k < 48; k++) plat_log(" %02x", sc[k]); plat_log("\n"); }
        plat_log("evs: #%u", n);
        for (w = 0; w < 60; w++) {
            unsigned op = sc[w * 4];
            plat_log(" %u/%u/%u", op, sc[w * 4 + 1], rd(sc + w * 4 + 2, 2));
            if (op >= 250) break;
        }
        plat_log("\n");
    }
}

/* ZERO_ROUTE_ROOMS: "mapr:" lines, per room id its bounding box (PosInAreaJudge0, step 200) and the events of its event areas (map data MAP_REQ_EVENT) */
static void route_rooms(void)
{
    int r;
    for (r = 0; r < 90; r++) {
        int x, z, bx0 = 99999, bx1 = -1, bz0 = 99999, bz1 = -1, i, n = 0;
        int *tp = (int *)(map_wrk.dat_adr);
        unsigned char *tb;
        tp = (int *)(*tp + LOAD_ADDRESS_02); tb = (unsigned char *)(*tp + LOAD_ADDRESS_02);
        unsigned id = tb[r + 1];   /* room data index r -> room id (the floor's room table) */
        unsigned dr = GetDataRoom(MAP_REQ_EVENT, (u_char)id);
        if (r >= tb[0]) break;
        for (z = 4000; z < 52000; z += 200) for (x = 10000; x < 45000; x += 200) if (PosInAreaJudge0((u_char)r, (u_short)z, (u_short)x)) {
            if (x < bx0) bx0 = x;
            if (x > bx1) bx1 = x;
            if (z < bz0) bz0 = z;
            if (z > bz1) bz1 = z;
        }
        if (bx1 < 0 && dr == 0xff) continue;
        plat_log("mapr: idx %d id %u box x %d..%d z %d..%d ev", r, id, bx0, bx1, bz0, bz1);
        if (dr != 0xff) {
            int *a = (int *)(map_wrk.dat_adr + MAP_REQ_EVENT * 4);
            a = (int *)(a[0] + LOAD_ADDRESS_02 + dr * 4);
            a = (int *)(a[1] + LOAD_ADDRESS_02);
            n = *(u_char *)(a[0] + LOAD_ADDRESS_02);
            for (i = 0; i < n; i++) {
                int *b = (int *)(map_wrk.dat_adr + MAP_REQ_EVENT * 4), *c;
                b = (int *)(b[0] + LOAD_ADDRESS_02); b = &b[dr] + 1; b = (int *)(*b + LOAD_ADDRESS_02); b = &b[i] + 1; c = (int *)(*b + LOAD_ADDRESS_02);
                plat_log(" %u", *(u_char *)(*c + LOAD_ADDRESS_02));
            }
        }
        plat_log("\n");
    }
}

/* ZERO_ROUTE_COMP=1: "comp:" rows of the whole floor, step 200: room data index as a letter (lower case = free, upper = blocked by MapHitCheck of that room), ' ' outside every room */
static void route_comp(void)
{
    int x, z, r, nr;
    int *tp = (int *)(map_wrk.dat_adr);
    unsigned char *tb;
    char row[300];
    tp = (int *)(*tp + LOAD_ADDRESS_02); tb = (unsigned char *)(*tp + LOAD_ADDRESS_02); nr = tb[0];
    for (r = 0; r < nr; r++) plat_log("compidx: %c = idx %d id %u\n", 'a' + r, r, (unsigned)tb[r + 1]);
    for (z = 36000; z >= 8000; z -= 200) {
        int i = 0;
        for (x = 10000; x <= 46000; x += 200, i++) {
            row[i] = ' ';
            for (r = 0; r < nr; r++) if (PosInAreaJudge0((u_char)r, (u_short)z, (u_short)x)) { row[i] = MapHitCheck((u_short)z, (u_short)x, tb[r + 1]) ? 'A' + r : 'a' + r; break; }
        }
        row[i] = 0;
        plat_log("comp: %5d %s\n", z, row);
    }
}

/* ZERO_ROUTE_DOORS=1 also prints "mapdd:" for every door of the floor: id x z type (door type room_id) */
static void route_floor_doors(void)
{
    int *d = (int *)(((int *)map_wrk.dat_adr)[MAP_DOOR_DAT] + LOAD_ADDRESS_02), *x, *arr;
    unsigned short *tbl;
    int j, n;
    x = (int *)(d[0] + LOAD_ADDRESS_02);
    tbl = (unsigned short *)(x[1] + LOAD_ADDRESS_02);
    n = tbl[0];
    arr = (int *)(d[2] + LOAD_ADDRESS_02);
    for (j = 0; j < n; j++) {
        int *rec = (int *)(arr[j] + LOAD_ADDRESS_02);
        unsigned short *r = (unsigned short *)((unsigned char *)(*rec + LOAD_ADDRESS_02) + 4);
        plat_log("mapdd: id %u pos %u %d %u type %d\n", tbl[1 + j], r[0], (short)r[1], r[2], (short)r[4]);
    }
}

/* ZERO_ROUTE_FURN=1 also: "mapfd:" every furniture of the floor by room id: id model pos */
static void route_furn_data(void)
{
    int r, i;
    for (r = 0; r < 60; r++) {
        unsigned rn = GetDataRoom(MAP_FURNITUR, (u_char)r);
        int *addr, *ab;
        unsigned n;
        if (rn == 0xff) continue;
        addr = (int *)(map_wrk.dat_adr + MAP_FURNITUR * 4); addr = (int *)(*addr + LOAD_ADDRESS_02);
        ab = (int *)(addr[rn + 1] + LOAD_ADDRESS_02);
        n = *(u_char *)(*ab + LOAD_ADDRESS_02);
        plat_log("mapfd: room %d:", r);
        for (i = 0; i < (int)n; i++) {
            int *a2 = (int *)(ab[i + 1] + LOAD_ADDRESS_02);
            FURN_DATA_POP *f = (FURN_DATA_POP *)(*a2 + LOAD_ADDRESS_02);
            plat_log(" [id %u mdl %u @%u,%u]", f->id, f->model_no, f->pos_x, f->pos_z);
        }
        plat_log("\n");
    }
}

static void route_map(void)
{
    if (getenv("ZERO_ROUTE_FURN")) route_furn_data();
    if (getenv("ZERO_ROUTE_FURN")) { int f; for (f = 0; f < 60; f++) if (furn_wrk[f].use != 5) { plat_log("mapfurn: #%d furn_no %u id %u pos %.0f %.0f %.0f use %u\n", f, (unsigned)furn_wrk[f].furn_no, (unsigned)furn_wrk[f].id, furn_wrk[f].pos[0], furn_wrk[f].pos[1], furn_wrk[f].pos[2], (unsigned)furn_wrk[f].use); if (furn_wrk[f].use < 2) { sceVu0FVECTOR tv; u_int fs = 0; int h = GetFurnHintPos(&furn_wrk[f], tv, &fs); plat_log("mapfh: #%d hint %d attr %x fpos %.0f %.0f %.0f distf %.0f\n", f, h, (unsigned)fs, tv[0], tv[1], tv[2], furn_dat[furn_wrk[f].id].dist_f); } } }
    if (getenv("ZERO_ROUTE_DOORS")) route_floor_doors();
    if (getenv("ZERO_ROUTE_COMP")) route_comp();
    if (getenv("ZERO_ROUTE_DOORS")) { int d; for (d = 0; d < 300; d++) if (door_keep[d].room_id || door_keep[d].attr) plat_log("mapdk: id %d room_id %u attr %x stts %x mdl %u\n", d, (unsigned)door_keep[d].room_id, (unsigned)door_keep[d].attr, (unsigned)door_keep[d].stts, (unsigned)door_keep[d].mdl_no); }
    if (getenv("ZERO_ROUTE_ROOMS")) route_rooms();
    if (getenv("ZERO_ROUTE_EVENTS")) { route_scripts(); route_events_all(); route_events(); }
    int x, z, i, k;
    char row[160];
    unsigned room = plyr_wrk.pr_info.room_no;
    plat_log("mapdim: room %u x0 %d x1 %d z0 %d z1 %d step %d\n", room, mx0, mx1, mz0, mz1, mst);
    for (i = 0; i < 20; i++)
        if (door_wrk[i].door_id != 0xffff)
            plat_log("mapdoors: id %u pos %.0f %.0f stts %u lock %u\n", (unsigned)door_wrk[i].door_id, door_wrk[i].pos[0], door_wrk[i].pos[2], (unsigned)door_wrk[i].stts, (unsigned)door_wrk[i].lock);
    for (z = mz1; z >= mz0; z -= mst) {
        for (i = 0, x = mx0; x <= mx1; x += mst, i++) {
            row[i] = MapHitCheckAll((u_short)z, (u_short)x, (u_char)room) ? '#' : '.';
            for (k = 0; k < 20; k++)
                if (door_wrk[k].door_id != 0xffff && (int)door_wrk[k].pos[0] > x - mst / 2 - 1 && (int)door_wrk[k].pos[0] < x + mst / 2 + 1 && (int)door_wrk[k].pos[2] > z - mst / 2 - 1 && (int)door_wrk[k].pos[2] < z + mst / 2 + 1) row[i] = 'D';
            if ((int)plyr_wrk.move_box.pos[0] > x - mst / 2 - 1 && (int)plyr_wrk.move_box.pos[0] < x + mst / 2 + 1 && (int)plyr_wrk.move_box.pos[2] > z - mst / 2 - 1 && (int)plyr_wrk.move_box.pos[2] < z + mst / 2 + 1) row[i] = 'P';
        }
        row[i] = 0;
        plat_log("map: %5d %s\n", z, row);
    }
}


/* ZERO_ROUTE_FH=<furn_wrk slot>: while the finder is up (plyr mode 1), every 10 ticks the pieces of SearchFurnHint for that furniture: hint pos, camera, sight test, frame test, depth probe */
static void route_fh(uint32_t tick)
{
    const char *e = getenv("ZERO_ROUTE_FH");
    if (!e || tick % 10) return;
    plat_log("ph: tick %u photo mode %d furn0 %u/%u furn1 %u/%u igmode %d game %d get_item %d ev128 %d ev135 %d sta %x pmode %d\n", (unsigned)tick, (int)photo_wrk.mode, (unsigned)photo_wrk.furn[0].no, (unsigned)photo_wrk.furn[0].type, (unsigned)photo_wrk.furn[1].no, (unsigned)photo_wrk.furn[1].type, (int)ingame_wrk.mode, (int)ingame_wrk.game, (int)ev_wrk.get_item, (int)event_stts[128], (int)event_stts[135], (unsigned)plyr_wrk.sta, (int)plyr_wrk.mode);
    if (plyr_wrk.mode != 1) return;
    int f = atoi(e);
    sceVu0FVECTOR tv; u_int fs = 0; float tx = 0, ty = 0; PP_JUDGE ppj;
    int h = GetFurnHintPos(&furn_wrk[f], tv, &fs);
    int out = OutSightChk(tv, camera.p, plyr_wrk.move_box.rot[1], PI, furn_dat[furn_wrk[f].id].dist_f);
    int fi = FrameInsideChk(tv, &tx, &ty);
    ppj.num = 1; ppj.result[0] = 0; ppj.p[0][0] = tv[0]; ppj.p[0][1] = tv[1]; ppj.p[0][2] = tv[2]; ppj.p[0][3] = tv[3];
    CheckPointDepth(&ppj);
    plat_log("fh: tick %u hint %d out %d frame %d (%.0f %.0f) fp %.0f %.0f radius %.0f depth %d fh_no %d cam %.0f %.0f %.0f ply %.0f %.0f rot %.2f pht %u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n", (unsigned)tick, h, out, fi, tx, ty, (double)plyr_wrk.fp[0], (double)plyr_wrk.fp[1], (double)circle_radius_tbl[cam_custom_wrk.charge_range], (int)ppj.result[0], (int)(short)plyr_wrk.fh_no, camera.p[0], camera.p[1], camera.p[2], plyr_wrk.move_box.pos[0], plyr_wrk.move_box.pos[2], (double)plyr_wrk.move_box.rot[1], ev_wrk.pht_ev[0], ev_wrk.pht_ev[1], ev_wrk.pht_ev[2], ev_wrk.pht_ev[3], ev_wrk.pht_ev[4], ev_wrk.pht_ev[5], ev_wrk.pht_ev[6], ev_wrk.pht_ev[7], ev_wrk.pht_ev[8], ev_wrk.pht_ev[9]);
}

void hal_route_log_tick(uint32_t tick)
{
    route_fh(tick);
    static int mapinit;
    static uint32_t maptick;
    if (!mapinit) { const char *m = getenv("ZERO_ROUTE_MAP"); mapinit = m ? 1 : -1; maptick = m ? (uint32_t)atoi(m) : 0; if (m && sscanf(m, "%*u,%d,%d,%d,%d,%d", &mx0, &mx1, &mz0, &mz1, &mst) >= 4) { /* box given */ } }
    if (mapinit > 0 && tick == maptick) route_map();
    static int init, every;
    static unsigned last[16];
    unsigned cur[16];
    int i, nev = 0;
    if (!init) {
        const char *e = getenv("ZERO_ROUTE_LOG");
        init = e ? 1 : -1;
        every = e ? atoi(e) : 0;
    }
    if (init < 0) return;
    cur[0] = ingame_wrk.msn_no; cur[1] = ingame_wrk.mode; cur[2] = room_wrk.room_no; cur[3] = map_wrk.floor;
    cur[4] = ev_wrk.mode; cur[5] = ev_wrk.evt_no; cur[6] = plyr_wrk.mode; cur[7] = 1;
    cur[8] = mc_ctrl.mode; cur[9] = mc_ctrl.step; cur[10] = mc_ctrl.now_cur; cur[11] = mc_ctrl.sel_file;
    cur[12] = spmenu_wrk.mode; cur[13] = spmenu_wrk.csr[3]; cur[14] = spmenu_wrk.csr[4]; cur[15] = 0;
    for (i = 0; i < 4; i++) cur[15] |= (ene_wrk[i].sta & 1) << i;
    for (i = 0; i < (int)sizeof event_stts; i++) nev += event_stts[i] != 0;
    static char inv[512], invl[512];
    { char *o = inv; for (i = 0; i < 200; i++) if (poss_item[i]) o += sprintf(o, "%d:%d,", i, poss_item[i]); *o = 0; }   /* inventory: item id:count */
    { char *o = inv + strlen(inv); *o++ = ' '; *o++ = 'p'; *o++ = 'q'; for (i = 0; i < 16; i++) if (ev_wrk.pos_req[i] != 0xff && !event_stts[ev_wrk.pos_req[i]]) o += sprintf(o, " %u", ev_wrk.pos_req[i]); *o = 0; }   /* events of the player's areas still unplayed */
    if (last[7] && memcmp(cur, last, sizeof cur) == 0 && strcmp(inv, invl) == 0 && !(every && tick % every == 0)) return;
    strcpy(invl, inv);
    for (i = 0; i < 16; i++) last[i] = cur[i];
    plat_log("route: tick %u msn %u mode %u room %u floor %u evm %u evn %u pm %u hp %u pos %.0f %.0f mc %u/%u cur %u file %u spm %u csr3 %u csr4 %u tg %u nev %d ene %x inv %s\n", (unsigned)tick,
             cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], cur[6], (unsigned)plyr_wrk.hp, plyr_wrk.move_box.pos[0], plyr_wrk.move_box.pos[2],
             cur[8], cur[9], cur[10], cur[11], cur[12], cur[13], cur[14], (unsigned)(time_wrk.game / 60), nev, cur[15], inv);
}
