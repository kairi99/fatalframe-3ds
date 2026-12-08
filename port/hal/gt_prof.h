/* Task 6.18: game-thread time split. Every microsecond of the game thread belongs to exactly ONE region (a stack: entering a region
 * suspends the one below it), so the regions add up to the tick time. Used from the game thread only (the render and backend threads never
 * call it). Switch: run setting gtprof=0|1 (env ZERO_GTPROF, default 1 on the console except 0 in play mode, 0 on Linux unless ZERO_GTPROF=1); off = one test per hook.
 * Cost: one plat_clock() read per enter and per leave (gt_report prints the measured cost and the hook calls per tick).
 * Per-tick figures are kept for GT_MAXT ticks (uint16 in 10 us units: GT_N * 2 * GT_MAXT bytes, about 0.5 MiB, allocated by gt_init). */
#ifndef GT_PROF_H
#define GT_PROF_H
#include <stdint.h>
#include "tickclock.h"                          /* task 6.73 */

#define GT_REGION_LIST(X) \
    X(CODE,    "game code proper (logic, animation, camera, 2D, the rest)") \
    X(SORT,    "model walk: SgSortUnit*/SortUnitRefCoord (visibility, skinning, packets)") \
    X(ROOM,    "DrawRoom, own part") \
    X(FURN,    "DrawFurniture, own part") \
    X(GIRL,    "DrawGirl, own part") \
    X(ENEMY,   "DrawEnemy/DrawFlyMove, own part") \
    X(MIRROR,  "MirrorDraw, own part") \
    X(SHADOW,  "DrawShadow/DrawRoomShadow, own part") \
    X(CLOTH,   "acsMoveCloth (per-vertex cloth)") \
    X(GCOORD,  "CalcGirlCoord") \
    X(EFFECT,  "EffectControl") \
    X(G2D,     "gra2dDraw / DrawAll2DMes_P2") \
    X(PRERENDER, "SgPreRender (room/model load)") \
    X(HO_WALK, "hand-off: DMA chain walk (tags, parts)") \
    X(HO_CLASS, "hand-off: image classifier + split") \
    X(HO_COPY, "hand-off: record, copy into the ring") \
    X(HO_PARSE, "inline GS parse (single-thread mode only)") \
    X(W_FREE,  "WAIT free record slot (render thread behind)") \
    X(W_RING,  "WAIT ring space") \
    X(W_SKIN,  "WAIT skin arena space (task 6.25: native=3, render thread behind)") \
    X(W_DRAIN, "WAIT drain before a HAL writer") \
    X(W_BIG,   "WAIT oversize transfer (flush)") \
    X(W_RB,    "WAIT read-back from the GS") \
    X(W_OTHER, "WAIT other (quiesce, reset, ...)") \
    X(SND_IOP, "sound: IOP module steps") \
    X(SND_MIX, "sound: SPU2 mixer") \
    X(SND_IRQ, "sound: SPU2 IRQ service") \
    X(SND_RPC, "sound: RPC calls from the game") \
    X(SND_OUT, "sound: hash + output write") \
    X(IO,      "disc I/O (read())") \
    X(PACE,    "pacing sleep (tick early)") \
    X(VSYNC,   "plat_vsync (pad, apt, status)")
enum {
#define X(id, txt) GT_##id,
    GT_REGION_LIST(X)
#undef X
    GT_N
};
/* inclusive per main-loop step (not exclusive: for the phases of one tick) */
#define GT_PHASE_LIST(X) X(PlayMpegEvent) X(EiMain) X(GameMain) X(CheckDMATrans) X(sceGsSyncPath) X(vfunc) X(DrawAll2DMes_P2) X(FlushModel) X(ClearTextureCache) X(SeCtrlMain) \
    X(gra3dDraw) X(MirrorDraw) X(DrawRoom) X(DrawFurniture) X(DrawGirl) X(DrawEnemy) X(EffectControl) X(CalcGirlCoord)
enum {
#define X(n) GT_PH_##n,
    GT_PHASE_LIST(X)
#undef X
    GT_PH_N
};
#define GT_MAXT 8192u
/* Task 6.22 (mprof.h): the sub-regions of the model walk are further regions of this stack, one per (caller context, sub-region): ids GT_N .. GT_N + MP_NREG - 1 */
#define MP_NCTX 16
#define MP_NSUB 22
#define MP_NREG (MP_NCTX * MP_NSUB)
/* Task 6.26 (mprof.h MPQ_LIST): sub-regions of EffectControl, CalcGirlCoord, DrawFurniture, DrawEnemy/DrawFlyMove, DrawShadow/DrawRoomShadow: regions GT_N + MP_NREG .. + MP_NRST - 1 */
#define MP_NRST 40

/* Weak definitions: test programs that compile a HAL file with this header force-included (port_force.h) link without gt_prof.c; gt_on stays 0 there and plat_clock is never called. */
int gt_on __attribute__((weak));
int gt_cur __attribute__((weak));
uint64_t gt_t __attribute__((weak)), gt_phacc[GT_PH_N] __attribute__((weak));
/* defined once in gt_prof.c: a weak definition here cost 13.7 KB of bss in every file (1.95 MB in the 3DS image). Touched only when gt_on is set, which only gt_prof.c does */
extern uint64_t gt_acc[GT_N + MP_NREG + MP_NRST] __attribute__((weak));
uint32_t gt_calls __attribute__((weak));
uint64_t plat_clock(void) __attribute__((weak));

static inline int gt_enter(int id)
{
    uint64_t n; int o;
    if (!gt_on) return 0;
    n = plat_clock(); o = gt_cur;
    if (tc_on) tc_reg(o, id, n);
    gt_acc[o] += n - gt_t; gt_t = n; gt_cur = id; gt_calls++;
    return o;
}
static inline void gt_leave(int o)
{
    uint64_t n;
    if (!gt_on) return;
    n = plat_clock();
    if (tc_on) tc_reg(gt_cur, o, n);
    gt_acc[gt_cur] += n - gt_t; gt_t = n; gt_cur = o;
}
/* the region wrapped around one statement */
#define GT_CALL(id, call) do { int _g = gt_enter(GT_##id); call; gt_leave(_g); } while (0)

void gt_init(void);                                  /* switch on (allocates the per-tick table) */
void gt_tick(uint32_t i);                            /* end of the interval i (the work of tick i + 1): stores the per-region time */
void gt_phase(int ph, uint64_t t0);                  /* inclusive time of one main-loop step since the clock reading t0 */
const char *gt_name(int id);
int gt_csv_header(char *buf, unsigned cap);          /* ",gt_CODE_us,..." (leading comma) */
int gt_csv_row(char *buf, unsigned cap, uint32_t i);
typedef void (*gt_emit_fn)(const char *line);
/* average per tick over the ticks first..last (tick numbers) split into even / odd ticks; one block of lines */
void gt_report(gt_emit_fn emit, uint32_t first, uint32_t last, const char *label);
void gt_report_cost(gt_emit_fn emit, uint32_t ticks);
#endif
