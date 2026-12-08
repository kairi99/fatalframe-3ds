/* libpad over plat_pad_read (task 1.5).
 *
 * Covers the 12 scePad* functions the game calls (src/os/pad.c, src/graphics/mov/movie.c).
 *
 * How verified
 *  - Callers: PadSyncCallback / PadSyncCallback2 / PadReadFunc fix the state walk, the
 *    return values they accept and the buffer bytes they read (r[0]==0 valid, r[1] id,
 *    r[2..3] buttons, r[4..7] sticks, r[8..19] pressure; plyr_ctl.c/ingame.c use push[]).
 *  - Machine code of the EE library in SLUS_203.88 (addresses from symbol_addrs.txt):
 *      scePadGetState  0x22dc88: closed port -> 99; stable(6) with req state busy(2) -> 5
 *      scePadGetReqState 0x22dda0: returns the request byte (0 done, 1 failed, 2 busy)
 *      scePadSetMainMode/SetActAlign/EnterPressMode: accepted -> 1 and set req state busy(2)
 *      scePadSetActDirect: returns 1 unconditionally (fire and forget)
 *      scePadInfoMode 0x22e068: needs "info valid" and req state != busy, else 0;
 *          CurID = idbyte>>4 (0xF3 -> 0), CurExID = IdTable[cur offs] (0 if one mode),
 *          CurExOffs = cur offs, IdTable(-1) = number of modes
 *      scePadInfoAct 0x22de28: needs info valid and >=2 modes, actno -1 -> actuator count
 *      scePadInfoPressMode 0x22e550: 1 iff the button mask is 0x3ffff (all 18 pressure capable)
 *      scePadRead 0x22dc08: returns the frame length (word at +96, 0 if no frame), copies it.
 *    The IOP side (padman.irx) was not disassembled; the DualShock 2 mode table {4,7}
 *    (digital 0x41, analog 0x73, pressure 0x79) is the documented real behaviour.
 *
 * Timing: the real library reports progress as the IOP finishes work. Here, "time" is the
 * number of scePadGetState calls on a port (the game calls it at least once per vblank per
 * port), so a run is reproducible and needs no clock. Connection walk after plug-in:
 * FindPad(1) -> FindCTP1(2) -> Stable(6), one step per call. A mode/align/press request
 * keeps GetState at ExecCmd(5) for PAD_REQ_CALLS calls.
 *
 * Differences from hardware, by design: the DMA buffer given to scePadPortOpen is not used
 * (the frame is built on each scePadRead); pressure bytes are 0xFF when the digital button
 * is down, else 0 (platform.h has no analog pressure); vibration is accepted and dropped.
 * Only slot 0 exists (multitap not supported: other slots count as a closed port).
 */
#include <string.h>
#include "sce/libpad.h"
#include "platform.h"

#define PAD_PORTS      2
#define PAD_REQ_CALLS  2

enum { REQ_DONE = 0, REQ_FAILED = 1, REQ_BUSY = 2 };
enum { PEND_NONE, PEND_MAIN, PEND_ALIGN, PEND_PRESS };

typedef struct {
    int open;
    int state;       /* last state reported */
    int info_valid;
    int req;         /* REQ_* */
    int req_left;
    int pend;        /* what the running request will apply */
    int pend_arg;
    int mode;        /* 0 digital (0x41), 1 analog (0x73) */
    int press;       /* pressure mode entered */
} hal_pad_t;

static hal_pad_t g_pad[PAD_PORTS];
static int g_vib_logged;

static hal_pad_t *pad_get(int port, int slot)
{
    if (port < 0 || port >= PAD_PORTS || slot != 0 || !g_pad[port].open)
        return 0;
    return &g_pad[port];
}

static int pad_connected(int port)
{
    plat_pad_t p;
    return plat_pad_read(port, &p) != 0;
}

static int pad_begin_req(hal_pad_t *p, int pend, int arg)
{
    if (!p->info_valid || p->req == REQ_BUSY)
        return 0;
    p->req = REQ_BUSY;
    p->req_left = PAD_REQ_CALLS;
    p->pend = pend;
    p->pend_arg = arg;
    return 1;
}

static void pad_finish_req(hal_pad_t *p)
{
    if (p->pend == PEND_MAIN) {
        p->mode = p->pend_arg;
        if (!p->mode)
            p->press = 0;
    } else if (p->pend == PEND_PRESS) {
        p->press = p->mode; /* pressure only exists in analog mode */
        if (!p->press)
            p->req = REQ_FAILED;
    }
    p->pend = PEND_NONE;
    if (p->req == REQ_BUSY)
        p->req = REQ_DONE;
}

int scePadInit(int mode)
{
    (void)mode;
    memset(g_pad, 0, sizeof g_pad);
    g_vib_logged = 0;
    return 1;
}

int scePadPortOpen(int port, int slot, void *addr)
{
    (void)addr;
    if (port < 0 || port >= PAD_PORTS || slot != 0)
        return 0;
    memset(&g_pad[port], 0, sizeof g_pad[port]);
    g_pad[port].open = 1;
    g_pad[port].state = scePadStateDiscon;
    return 1;
}

int scePadGetState(int port, int slot)
{
    hal_pad_t *p = pad_get(port, slot);
    if (!p)
        return scePadStateClosed;

    if (!pad_connected(port)) {
        memset(p, 0, sizeof *p);
        p->open = 1;
        p->state = scePadStateDiscon;
        return p->state;
    }
    switch (p->state) {
    case scePadStateDiscon:
        p->state = scePadStateFindPad;
        break;
    case scePadStateFindPad:
        p->state = scePadStateFindCTP1;
        break;
    case scePadStateFindCTP1:
        p->state = scePadStateStable;
        p->info_valid = 1;
        break;
    default:
        break;
    }
    if (p->state == scePadStateStable && p->req == REQ_BUSY) {
        if (--p->req_left <= 0)
            pad_finish_req(p);
        else
            return scePadStateExecCmd;
    }
    return p->state;
}

int scePadRead(int port, int slot, unsigned char *rdata)
{
    hal_pad_t *p = pad_get(port, slot);
    plat_pad_t in;
    int i;

    if (!p || !p->info_valid || !plat_pad_read(port, &in))
        return 0;
    memset(rdata, 0xff, 32);
    rdata[0] = 0;
    rdata[1] = p->press ? 0x79 : (p->mode ? 0x73 : 0x41);
    rdata[2] = (unsigned char)(in.buttons & 0xff);
    rdata[3] = (unsigned char)(in.buttons >> 8);
    if (p->mode) {
        rdata[4] = in.rx;
        rdata[5] = in.ry;
        rdata[6] = in.lx;
        rdata[7] = in.ly;
    }
    if (p->press) {
        /* SDK order: right left up down triangle circle cross square L1 R1 L2 R2 */
        static const unsigned char bit[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
        for (i = 0; i < 12; i++)
            rdata[8 + i] = (in.buttons >> bit[i]) & 1 ? 0x00 : 0xff;
    }
    return 32;
}

/* DualShock 2: two modes (digital id 4, analog id 7) and two actuators. */
int scePadInfoMode(int port, int slot, int term, int offs)
{
    hal_pad_t *p = pad_get(port, slot);
    static const int table[2] = {4, 7};

    if (!p || !p->info_valid || p->req == REQ_BUSY)
        return 0;
    switch (term) {
    case InfoModeCurID:     return p->mode ? 7 : 4;
    case InfoModeCurExID:   return table[p->mode];
    case InfoModeCurExOffs: return p->mode;
    case InfoModeIdTable:
        if (offs == -1)
            return 2;
        return (offs >= 0 && offs < 2) ? table[offs] : 0;
    }
    return 0;
}

int scePadSetMainMode(int port, int slot, int offs, int lock)
{
    hal_pad_t *p = pad_get(port, slot);
    (void)lock; /* mode lock only matters to the physical Analog button, which we do not have */
    if (!p || offs < 0 || offs > 1)
        return 0;
    return pad_begin_req(p, PEND_MAIN, offs);
}

int scePadInfoAct(int port, int slot, int actno, int term)
{
    hal_pad_t *p = pad_get(port, slot);
    (void)term;
    if (!p || !p->info_valid)
        return 0;
    if (actno == -1)
        return 2;
    return 0; /* per-actuator size/power tables: not queried by the game */
}

int scePadSetActAlign(int port, int slot, const unsigned char *data)
{
    hal_pad_t *p = pad_get(port, slot);
    (void)data; /* vibration assignment: accepted, no rumble motor behind it */
    if (!p)
        return 0;
    return pad_begin_req(p, PEND_ALIGN, 0);
}

int scePadGetReqState(int port, int slot)
{
    hal_pad_t *p = pad_get(port, slot);
    return p ? p->req : 0;
}

int scePadInfoPressMode(int port, int slot)
{
    hal_pad_t *p = pad_get(port, slot);
    return p ? 1 : 0;
}

int scePadEnterPressMode(int port, int slot)
{
    hal_pad_t *p = pad_get(port, slot);
    if (!p)
        return 0;
    return pad_begin_req(p, PEND_PRESS, 0);
}

int scePadSetActDirect(int port, int slot, const unsigned char *data)
{
    hal_pad_t *p = pad_get(port, slot);
    if (!p)
        return 0;
    if (!g_vib_logged) {
        g_vib_logged = 1;
        plat_log("pad: vibration requested (%02x %02x), dropped (no rumble backend); logged once\n",
                 data ? data[0] : 0, data ? data[1] : 0);
    }
    return 1;
}
