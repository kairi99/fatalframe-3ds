/* Task 6.0 Part B: development switch that suppresses draw preparation on alternate ticks (NOT enabled by default).
 *   ZERO_SKIP_DRAW=<mask>   bit set = skip that stage on the chosen ticks (see PORT_CUT_* in port/compat/port_force.h)
 *   ZERO_SKIP_PARITY=0|1|2  tick parity to skip (default 1 = odd ticks; the drawn ticks are the even ones; 2 = every tick, the upper-bound measurement; task 6.20)
 *   ZERO_SKIP_FROM=N        first tick the switch is active (default 0)
 * The tick is the vblank count, i.e. the number of main-loop iterations. Game code calls port_skip_cut() through
 * guarded (TARGET_NATIVE) call sites only.
 *
 * Task 6.7: the product setting (ZERO_DSKIP=1, run setting dskip=1, default off). In a tick the renderer drops, the game builds no vertex,
 * material or light packets for the 3D models (visibility tests and texture uploads stay). The decision "tick N is dropped" is render_tick_drawn() in the render core (the same call the renderer makes at
 * its tick marker, whatever the thread), fed with the tick number; this file only adds the game's view of it:
 *   port_dskip_build()   the packets built now are sent after the next vblank (vfunc is in the middle of the main loop), so
 *                        they land in tick count+1;
 *   port_dskip_flush()   the main loop's FlushModel(1) runs after that vblank: the chain lands in tick count. The chain is still SENT (it carries
 *                        the 2D list and the texture uploads, which keep the renderer's upload-skip sequence matching); this call only checks that the
 *                        two decisions agree (counters, printed at exit).
 * Active only when the render sink is selected (without it nothing is dropped). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "typedefs.h"
#include "enums.h"
#include "main/glob.h"
#include "mirror_log.h"
uint32_t hal_vblank_count(void);
int render_tick_drawn(uint32_t field) __attribute__((weak));
int render_tick_drawn_t(uint32_t tick, uint32_t field) __attribute__((weak));
int render_tick_built_t(uint32_t tick, uint32_t field) __attribute__((weak));   /* task 6.28: by tick number (the governor's schedule) */
static int tick_built(uint32_t t) { return render_tick_built_t ? render_tick_built_t(t, t & 1) : render_tick_drawn(t & 1); }
static int tick_drawn(uint32_t t) { return render_tick_drawn_t ? render_tick_drawn_t(t, t & 1) : render_tick_drawn(t & 1); }

extern int hal_gfx_render_selected;              /* gfx_sink.c: set by gfx_sink_select() on the game thread, before the render thread exists */

static int dskip_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ZERO_DSKIP");
        const char *s = getenv("ZERO_SINKS");
        v = e && atoi(e) && render_tick_drawn && (hal_gfx_render_selected || (s && strstr(s, "render")));
    }
    return v;
}

/* Task 6.88: an in-engine event scene runs (the game's own mode; the player has no control and the camera and the characters follow the event script, one step per tick).
 * Read by the render thread at its tick marker (a one-byte hint to the pace governor: a stale value moves a schedule switch by a tick, never a drawn frame's content). */
int port_event_active(void) { return ingame_wrk.mode == INGAME_MODE_EVENT; }
/* Task 7.13, for the log of hal/evlag.c (game thread): where an event scene runs, and which scene a stream is (tune = SCENE0010_STR + scene index, -1 = not a scene stream) */
void port_event_where(int *room, int *msn) { *room = (int)room_wrk.room_no; *msn = (int)ingame_wrk.msn_no; }
int port_event_scene_of(int tune) { return tune >= (int)SCENE0010_STR && tune < (int)SCENE0010_STR + 100 ? tune - (int)SCENE0010_STR : -1; }

/* counters: a build whose sorts were skipped must land in a dropped tick, and the other way round */
static uint32_t n_build, n_submit, n_lost, n_wasted, build_tick, build_pending;
static void dskip_report(void)
{
    plat_log("dskip: %u ticks built without 3D, %u dropped-tick chains, %u builds skipped but sent into a drawn tick (picture lost), %u dropped chains without a skipped build (2D only)\n",
             (unsigned)n_build, (unsigned)n_submit, (unsigned)n_lost, (unsigned)n_wasted);
}

void port_dskip_stats(uint32_t *o)               /* task 8.7: o[0] on, o[1] builds without 3D, o[2] dropped-tick chains, o[3] lost, o[4] wasted */
{
    o[0] = (uint32_t)dskip_on(); o[1] = n_build; o[2] = n_submit; o[3] = n_lost; o[4] = n_wasted;
}

/* Task 6.29: the mirror keys. cut_depth > 0 = inside a cut part of the reflection pass.
 * Task 6.30: area gate (ZERO_MIRRORPX=N, ZERO_MIRRORPX2=M). port_mirror_gate() runs once per pass on the game thread, before the pass, and sets
 * the mode that port_mirror_mode() answers for that pass; with no gate key the answer is the key mirror= (task 6.29), unchanged. */
static int mirror_cut_depth;
static int mirror_base_mode(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_MIRROR"); v = e ? atoi(e) : 0; if (v < 0 || v > 3) v = 0; }
    return v;
}
static int px_env(const char *n) { const char *e = getenv(n); int v = e ? atoi(e) : 0; return v > 0 ? v : 0; }
/* all of the gate's state in one object (one name for the state check of the gates: harness-only, never read by game logic) */
static struct {
    int n, m, log_on, pass_mode, lvl, hold, init;           /* thresholds, log switch, mode of the pass in progress (-1 none), level, drawn passes since the last switch */
    uint32_t pass, inv, cut, run, drawn, cut_drawn, sw, lvl_ticks[3], prev_tick;
    unsigned hist[13], hist_drawn[13];
    uint32_t *log; unsigned log_n, log_cap;                 /* per pass: tick area x0 x1 y0 y1 level mode */
} mirror_gate_state = { .pass_mode = -1, .prev_tick = 0xffffffffu };
#define GS mirror_gate_state
static void gate_init(void)
{
    if (GS.init) return;
    GS.init = 1;
    GS.n = mirror_base_mode() == 1 ? 0 : px_env("ZERO_MIRRORPX");
    GS.m = px_env("ZERO_MIRRORPX2"); if (GS.m <= GS.n) GS.m = 0;
    GS.log_on = getenv("ZERO_MIRRORPX_LOG") != NULL;
    GS.lvl = -1;
}
int port_mirror_mode(void) { return GS.pass_mode >= 0 ? GS.pass_mode : mirror_base_mode(); }
void port_mirror_cut(int d) { mirror_cut_depth += d; }
int port_mirror_cut_on(void) { return mirror_cut_depth > 0; }
static uint32_t mir_n, mir_first, mir_last;
static uint32_t *mir_ticks, *mir_hits; static unsigned mir_cap;   /* per pass: its tick, and (mirror=1..3) how many build calls the cut skipped in it */
static void mirror_report(void)
{
    plat_log("task 6.29 mirror: mode %d, %u reflection passes run, in ticks %u..%u\n", port_mirror_mode(), mir_n, mir_first, mir_last);
}
static void mirror_ticks_write(void)
{
    const char *f = getenv("ZERO_MIRROR_TICKS");
    if (f && mir_ticks && mir_hits) { FILE *o = fopen(f, "w"); if (o) { unsigned i; for (i = 0; i < mir_n; i++) fprintf(o, "%u %u\n", mir_ticks[i], mir_hits[i]); fclose(o); } }
}
int port_mirror_noglass(void)    /* task 6.31 key mrglass: harness switch, read by MirrorDraw only */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_MRGLASS"); v = e && atoi(e) == 1; }
    return v;
}
void port_mirror_pass(void)
{
    uint32_t t = hal_vblank_count();
    const char *f = getenv("ZERO_MIRROR_TICKS");        /* gate: file with the tick of every pass (one per line) */
    if (!mir_n) { mir_first = t; atexit(mirror_report); if (f) atexit(mirror_ticks_write); }
    mir_last = t; mir_n++;
    if (f) {
        if (mir_n > mir_cap) { mir_cap = mir_cap ? mir_cap * 2 : 4096; mir_ticks = realloc(mir_ticks, mir_cap * sizeof *mir_ticks); mir_hits = realloc(mir_hits, mir_cap * sizeof *mir_hits); }
        if (mir_ticks && mir_hits) { mir_ticks[mir_n - 1] = t; mir_hits[mir_n - 1] = 0; }
    }
}

/* Task 6.30. Harness state only: nothing here is read by game logic, only port_mirror_mode() (the cut switch) reads mirror_gate_state.pass_mode.
 * level 0 = reflection cut (mode 1), 1 = between N and M: mode 2 (furniture cut) when M is set, else the key's mode, 2 = the key's mode. */
#define GATE_HOLD 6           /* minimum drawn pass ticks between two switches */
#define GATE_LOW_NUM 4        /* lower bound = 4/5 of the threshold */
#define GATE_LOW_DEN 5
#define GATE_NB 12
static const unsigned gate_edge[GATE_NB] = { 1, 500, 1000, 1500, 2000, 2500, 3000, 4000, 6000, 10000, 20000, 0xffffffffu };   /* bucket b: area >= edge[b-1]... see gate_bucket */
static unsigned gate_bucket(unsigned a) { unsigned b = 0; while (b < GATE_NB - 1 && a >= gate_edge[b]) b++; return b; }
static void gate_report(void)
{
    static const char *nm[GATE_NB] = { "0 (empty)", "1-499", "500-999", "1000-1499", "1500-1999", "2000-2499", "2500-2999", "3000-3999", "4000-5999", "6000-9999", "10000-19999", "20000+" };
    unsigned i;
    plat_log("task 6.30 mirror gate: px %d px2 %d mode %d: %u pass ticks, %u empty windows (inverted: cut as area 0, state untouched), %u cut by the gate, %u run (%u of the run in mode 2); drawn pass ticks %u (cut %u); %u switches (hold %d drawn, off below %d/%d of the threshold)\n",
             GS.n, GS.m, mirror_base_mode(), (unsigned)GS.pass, (unsigned)GS.inv, (unsigned)GS.cut, (unsigned)GS.run, (unsigned)GS.lvl_ticks[1] * (GS.m ? 1u : 0u),
             (unsigned)GS.drawn, (unsigned)GS.cut_drawn, (unsigned)GS.sw, GATE_HOLD, GATE_LOW_NUM, GATE_LOW_DEN);
    for (i = 0; i < GATE_NB; i++) plat_log("task 6.30 mirror gate: window area %-12s px: %u pass ticks, %u of them drawn\n", nm[i], GS.hist[i], GS.hist_drawn[i]);
    if (GS.log_on) {
        FILE *o = fopen(getenv("ZERO_MIRRORPX_LOG"), "w");
        if (o) { unsigned k; for (k = 0; k < GS.log_n; k++) fprintf(o, "%u %u %d %d %d %d %u %u\n", GS.log[k * 8], GS.log[k * 8 + 1], (int)GS.log[k * 8 + 2], (int)GS.log[k * 8 + 3], (int)GS.log[k * 8 + 4], (int)GS.log[k * 8 + 5], GS.log[k * 8 + 6], GS.log[k * 8 + 7]); fclose(o); }
    }
}
/* x0 x1 y0 y1: the scissor box MirrorDraw computed, in GS pixels of the 640 x 224 field, both ends inclusive (mirror.c: (mxmin / 16) - 0x6c0 ...).
 * Output pixels of the 400 x 240 picture: area = (x1 - x0 + 1) * (y1 - y0 + 1) * (400 / 640) * (240 / 224). */
void port_mirror_gate(int x0, int x1, int y0, int y1)
{
    unsigned area = 0, tgt_up, tgt_dn; int inv = 0, lvl, mode; uint32_t t = hal_vblank_count();
    int drawn = 1;
    if (port_mlog_on) hal_mlog_pass(render_tick_drawn ? tick_drawn(t + 1) : 1, x0, x1, y0, y1);   /* task 7.19: the "mirror:" log line counts every pass (play mode only) */
    gate_init();
    if (!GS.n && !GS.log_on) return;
    if (x1 < x0 || y1 < y0) inv = 1;
    else area = (unsigned)((double)(x1 - x0 + 1) * (double)(y1 - y0 + 1) * (400.0 / 640.0) * (240.0 / 224.0) + 0.5);
    if (render_tick_drawn) drawn = tick_drawn(t + 1);      /* the pass of tick t is shown in frame t + 1 */
    if (!GS.pass) atexit(gate_report);
    GS.pass++; GS.hist[gate_bucket(area)]++; if (drawn) { GS.drawn++; GS.hist_drawn[gate_bucket(area)]++; }
    if (!GS.n) { lvl = 2; mode = mirror_base_mode(); }                          /* log only */
    else if (inv) { lvl = 0; GS.inv++; mode = 1; }
    else {
        unsigned n = (unsigned)GS.n, m = (unsigned)GS.m;
        tgt_up = m && area >= m ? 2 : area >= n ? 1 : 0;
        tgt_dn = m && area >= m * GATE_LOW_NUM / GATE_LOW_DEN ? 2 : area >= n * GATE_LOW_NUM / GATE_LOW_DEN ? 1 : 0;
        if (t != GS.prev_tick && drawn) GS.hold++;
        GS.prev_tick = t;
        if (GS.lvl < 0) GS.lvl = (int)tgt_up;                                          /* first pass: no switch counted */
        else if (GS.hold >= GATE_HOLD && ((int)tgt_up > GS.lvl || (int)tgt_dn < GS.lvl)) { GS.lvl = (int)tgt_up > GS.lvl ? (int)tgt_up : (int)tgt_dn; GS.hold = 0; GS.sw++; }
        lvl = GS.lvl;
        mode = lvl == 0 ? 1 : (lvl == 1 && m) ? 2 : mirror_base_mode();
    }
    if (GS.n) { GS.pass_mode = mode; if (mode == 1) { GS.cut++; if (drawn) GS.cut_drawn++; } else GS.run++; if (!inv) GS.lvl_ticks[lvl]++; }
    if (GS.log_on) {
        if (GS.log_n >= GS.log_cap) { GS.log_cap = GS.log_cap ? GS.log_cap * 2 : 4096; GS.log = realloc(GS.log, (size_t)GS.log_cap * 8 * sizeof *GS.log); }
        if (GS.log) { uint32_t *r = GS.log + (size_t)GS.log_n++ * 8; r[0] = t; r[1] = area; r[2] = (uint32_t)x0; r[3] = (uint32_t)x1; r[4] = (uint32_t)y0; r[5] = (uint32_t)y1; r[6] = (uint32_t)lvl; r[7] = (uint32_t)mode; }
    }
}

int port_dskip_build(void)
{
    uint32_t t;
    static int reg;
    if (mirror_cut_depth > 0) {
        if (mir_hits && mir_n) mir_hits[mir_n - 1]++;
        return 1;
    }
    if (!dskip_on())
        return 0;
    t = hal_vblank_count();
    if (tick_built(t + 1))
        return 0;
    if (!reg) { reg = 1; atexit(dskip_report); }
    if (!build_pending) { build_pending = 1; build_tick = t; n_build++; }
    return 1;
}

/* Task 6.71 (hoasync): the window in which the hand-off of a chain may run beside the game thread. Open from port_dskip_flush (the main loop's FlushModel(1) follows) to port_dskip_flush_end, and only when the chain
 * lands in a DRAWN tick and the build that runs next (GameMain, tick count + 1) lands in a dropped one: that build writes no packet, so the chain's source memory (built by the previous GameMain, kicked
 * here) is not written again before the next vblank, where the game thread joins the worker (gfxq_tick). Chains kicked anywhere else (inside GameMain: buffers reused at once) are handed over synchronously. */
static int ho_window;
int port_ho_window(void) { return ho_window; }
void port_dskip_flush_end(void) { ho_window = 0; }

void port_dskip_flush(void)
{
    uint32_t t = hal_vblank_count();
    int drop;
    ho_window = 0;
    if (!dskip_on())
        return;
    ho_window = tick_drawn(t) && !tick_built(t + 1);
    drop = !tick_drawn(t);
    if (build_pending && (!drop || build_tick + 1 != t))
        n_lost++;                                /* sorts were skipped but the chain reaches a drawn tick (or a tick boundary moved in between) */
    if (!build_pending && drop)
        n_wasted++;
    build_pending = 0;
    if (drop)
        n_submit++;
}

/* Task 6.66: run key dsrc=<mask> (env ZERO_DSRC, default 0; a bit per source, PORT_DSRC_* in port_force.h). With dskip=1 and a bit set, the game does not build / emit the GS packets of that 2D
 * source while the packet lands in a tick the renderer never draws. Only the emission is cut; the callers keep running their logic. Two landing points (as port_dskip_build / port_dskip_flush above):
 *   now = 0: the code runs in GameMain at count t, the chain is sent after the next vblank and lands in tick t + 1;
 *   now = 1: the code runs after vfunc (DrawAll2DMes_P2), the chain lands in tick t.
 * ZERO_DSRC_NEG=1 (negative control of port/tests/render/run_dsrc.sh, harness only): the answer is inverted, the packets are cut in the DRAWN ticks. */
unsigned port_dsrc_cnt[16][2];                   /* per source: [0] cut, [1] asked and not cut (a drawn tick) */
static unsigned dsrc_mask_v = 0xffffffffu, dsrc_neg, dsrc_shift;
static void dsrc_report(void)
{
    unsigned i;
    plat_log("task 6.66 dsrc: mask 0x%x%s: per source (cut / kept in a drawn tick):", dsrc_mask_v, dsrc_neg ? " NEGATIVE CONTROL" : "");
    for (i = 0; i < 16; i++) if (port_dsrc_cnt[i][0] || port_dsrc_cnt[i][1]) plat_log(" 0x%x %u/%u", 1u << i, port_dsrc_cnt[i][0], port_dsrc_cnt[i][1]);
    plat_log("\n");
}
unsigned port_dsrc_mask(void)
{
    if (dsrc_mask_v == 0xffffffffu) {
        const char *e = getenv("ZERO_DSRC");
        dsrc_mask_v = e ? (unsigned)strtoul(e, 0, 0) : 0;
        dsrc_neg = getenv("ZERO_DSRC_NEG") && atoi(getenv("ZERO_DSRC_NEG"));
        dsrc_shift = getenv("ZERO_DSRC_SHIFT") && atoi(getenv("ZERO_DSRC_SHIFT"));
        if (dsrc_mask_v && !dskip_on()) dsrc_mask_v = 0;     /* needs dskip=1 and the render sink */
        if (dsrc_mask_v) atexit(dsrc_report);
    }
    return dsrc_mask_v;
}
int port_dsrc(unsigned bit, int now)
{
    uint32_t t;
    int cut, id = 0;
    if (!(port_dsrc_mask() & bit)) return 0;
    t = hal_vblank_count() + (now ? 0u : 1u) + (dsrc_shift ? 1u : 0u);
    cut = !tick_built(t);
    if (dsrc_neg) cut = !cut;
    while (!((bit >> id) & 1)) id++;
    port_dsrc_cnt[id][cut ? 0 : 1]++;
    return cut;
}

/* Task 6.66 key warpdiv (env ZERO_WARPDIV, default 16): the ghost body warp (effect_obj.c) makes its packet of 16 x 16 patches (16) or of 8 x 8 patches (8), a picture trade, default off */
int port_warpdiv(void)
{
    static int v;
    if (!v) { const char *e = getenv("ZERO_WARPDIV"); v = e && atoi(e) == 8 ? 8 : 16; if (v == 8) plat_log("task 6.66 warpdiv: 8 x 8 patches for the ghost body warp\n"); }
    return v;
}

/* Task 6.74 key shadowrate (env ZERO_SHADOWRATE, default 0): 1 = DrawShadow builds nothing (no shadow packets, no shadow texture pass, no receiver walk) in every tick that builds 3D, a picture trade.
 * Only the emission is cut: DrawShadow is called as before (the caller's logic is untouched), the hook is at its first line.
 * shortcut: no value 2 (the previous shadow reused every second shown frame): the shadow packets and their DMA tags sit at addresses of the packet buffer that follow from the sizes of every packet emitted before them (docs/phase6/6.73
 * section 2.2), and the shadow texture pass is part of the chain; last frame's copy would need relocating tags: a second mechanism. Upgrade only if a half-rate shadow is wanted instead of none (docs/phase6/6.74-picture-trades.md). */
static unsigned shadow_cut_n;
static void shadow_report(void) { plat_log("task 6.74 shadowrate: DrawShadow cut %u times\n", shadow_cut_n); }
int port_shadow_cut(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_SHADOWRATE"); v = e && atoi(e) == 1; if (v) atexit(shadow_report); }
    if (v) shadow_cut_n++;
    return v;
}

/* Task 6.74 key skinrate (env ZERO_SKINRATE, default 0): the skinned vertices of the characters are computed in every second tick that builds 3D (a shown frame at dskip=1); in the other build ticks the vertices of the previous
 * build tick are copied into the packet instead of being computed again (calc_skinned_data in SetVUVNDataPostTo, the weighted lists in CalcVertexBuffer). 0 off, 2 girl and enemies, 3 enemies only, 4 girl only (her reflection included).
 * What is stale in a reused frame: the whole skinned mesh, pose AND position (the joint matrices include the world placement, the vertices are world coordinates): the character is drawn where and as it was one build tick before.
 * The camera, the room, the lights and everything that is not skinned are current. Game logic untouched (the compute is a pure function of the matrices; nothing in the logic reads the vertex buffers).
 * A slot is the n-th skinned job of the build tick; it is reused only if the job has the same source pointer and size and was stored in the build tick just before, else the job is computed (and stored).
 * shortcut: slots are matched by order of call, a character that appears or leaves between two build ticks can hand its slot to the next one for one frame only if source pointer and size are equal (two enemies of one model), upgrade: key on the unit's matrix
 * address; the cache holds at most PORT_SKIN_BUDGET bytes, a job that does not fit is computed. */
#define PORT_SKIN_SLOTS 160
#define PORT_SKIN_BUDGET (768u * 1024u)
int port_skin_who;                               /* 0 not a character, 1 girl, 2 enemy (set in gra3dDraw around DrawGirl / DrawEnemy / DrawFlyMove) */
static struct { const void *key; unsigned n, cap, gen; char *buf; } sk_slot[PORT_SKIN_SLOTS];
static unsigned sk_mask_v = 0xffffffffu, sk_cnt, sk_ord, sk_bytes, sk_cur_n, sk_last_t = 0xffffffffu;
static int sk_cur = -1;
static const void *sk_cur_key;
static unsigned sk_stat[3][4];                   /* per who (1 girl, 2 enemy): [0] jobs reused, [1] bytes reused, [2] jobs computed and stored, [3] jobs computed, not stored (no slot / no budget) */
static void sk_report(void)
{
    plat_log("task 6.74 skinrate: mask %u: girl: %u jobs reused (%u KB), %u computed and stored, %u computed not stored; enemy: %u reused (%u KB), %u stored, %u not stored; %u build ticks\n", sk_mask_v,
             sk_stat[1][0], sk_stat[1][1] >> 10, sk_stat[1][2], sk_stat[1][3], sk_stat[2][0], sk_stat[2][1] >> 10, sk_stat[2][2], sk_stat[2][3], sk_cnt);
}
/* 1 = dst was filled from the previous build tick (skip the compute); 0 = compute, then call port_skin_store(src) with the result */
int port_skin_reuse(const void *key, unsigned bytes, void *dst)
{
    uint32_t t;
    unsigned w = (unsigned)port_skin_who;
    sk_cur = -1;
    if (sk_mask_v == 0xffffffffu) {
        const char *e = getenv("ZERO_SKINRATE");
        sk_mask_v = e ? (unsigned)atoi(e) : 0;
        if (sk_mask_v < 2 || sk_mask_v > 4) sk_mask_v = 0;
        if (sk_mask_v) atexit(sk_report);
    }
    if (!sk_mask_v || w < 1 || w > 2 || (sk_mask_v == 3 && w != 2) || (sk_mask_v == 4 && w != 1))
        return 0;
    t = hal_vblank_count();
    if (dskip_on() && !tick_built(t + 1))
        return 0;                                /* a dropped tick builds nothing; not counted */
    if (t != sk_last_t) { sk_last_t = t; sk_cnt++; sk_ord = 0; }
    if (sk_ord >= PORT_SKIN_SLOTS) { sk_stat[w][3]++; return 0; }
    sk_cur = (int)sk_ord++;
    sk_cur_n = bytes; sk_cur_key = key;
    if ((sk_cnt & 1) == 0 && sk_slot[sk_cur].key == key && sk_slot[sk_cur].n == bytes && sk_slot[sk_cur].gen == sk_cnt - 1) {
        memcpy(dst, sk_slot[sk_cur].buf, bytes);
        sk_stat[w][0]++; sk_stat[w][1] += bytes; sk_cur = -1;
        return 1;
    }
    return 0;
}
void port_skin_store(const void *src)
{
    unsigned w = (unsigned)port_skin_who;
    if (sk_cur < 0) return;
    if (sk_slot[sk_cur].cap < sk_cur_n) {
        char *b;
        if (sk_bytes - sk_slot[sk_cur].cap + sk_cur_n > PORT_SKIN_BUDGET || !(b = realloc(sk_slot[sk_cur].buf, sk_cur_n))) { sk_slot[sk_cur].key = NULL; sk_stat[w][3]++; sk_cur = -1; return; }
        sk_bytes += sk_cur_n - sk_slot[sk_cur].cap; sk_slot[sk_cur].buf = b; sk_slot[sk_cur].cap = sk_cur_n;
    }
    memcpy(sk_slot[sk_cur].buf, src, sk_cur_n);
    sk_slot[sk_cur].key = sk_cur_key; sk_slot[sk_cur].n = sk_cur_n; sk_slot[sk_cur].gen = sk_cnt; sk_stat[w][2]++;
}

static FILE *warp_log;
int port_warp_log(void)
{
    static int init;
    if (!init) { const char *e = getenv("ZERO_WARPDIV_LOG"); init = 1; if (e && *e) warp_log = fopen(e, "w"); }
    return warp_log != NULL;
}
void port_warp_log_line(unsigned long long h)
{
    static unsigned n;
    if (warp_log) fprintf(warp_log, "%u %u %016llx\n", (unsigned)hal_vblank_count(), n++, h);
}

int port_skip_cut(int bit)
{
    static int mask = -1, parity = 1;
    static uint32_t from;
    if (mask < 0) {
        const char *e = getenv("ZERO_SKIP_DRAW"), *p = getenv("ZERO_SKIP_PARITY"), *f = getenv("ZERO_SKIP_FROM");
        mask = e ? (int)strtol(e, 0, 0) : 0;
        if (p) parity = atoi(p);
        if (f) from = (uint32_t)strtoul(f, 0, 0);
    }
    if (!(mask & bit)) return 0;
    return hal_vblank_count() >= from && (parity > 1 || (int)(hal_vblank_count() & 1) == parity);
}

/* Task 6.18: output-neutral game-thread cuts, each a 0|1 run setting (env ZERO_<NAME>, default 1 = on; 0 = the code of task 6.17). Id = PORT_CUT618_*. */
unsigned port_cut618_cnt[8];                     /* bbmat hits/calls, bbclip hits/calls, vu0cache Rot hits/calls, Mul hits/calls */
static void cut618_report(void)
{
    plat_log("task 6.18 cuts: bbmat %u of %u CheckBoundingBox calls reused the matrix products; bbclip %u of %u clip loops answered from the cache; vu0cache: %u of %u RotMatrix and %u of %u MulMatrix calls answered from the cache\n",
             port_cut618_cnt[0], port_cut618_cnt[1], port_cut618_cnt[2], port_cut618_cnt[3], port_cut618_cnt[4], port_cut618_cnt[5], port_cut618_cnt[6], port_cut618_cnt[7]);
}
int port_cut618(int id)
{
    static const char *const env[] = { "ZERO_BBMAT", "ZERO_BBCLIP", "ZERO_VU0CACHE" };
    static signed char v[sizeof env / sizeof env[0]] = { -1, -1, -1 };
    if (v[id] < 0) {
        const char *e = getenv(env[id]);
        static int reg;
        v[id] = (signed char)(!e || atoi(e));
        if (!reg) { reg = 1; atexit(cut618_report); }
    }
    return v[id];
}

/* Task 6.19: dskip2 = the cheap dropped tick (docs/phase6/6.19-cheap-dropped-tick.md). Run setting dskip2=0|1 (env ZERO_DSKIP2, default 1, only with dskip=1); one finer switch per group
 * (env ZERO_DSKIP2_<GROUP>, default 1). Group 0 SORT: a model sort in a build that lands in a dropped tick is replaced by the recorded texture-upload tags of the same call (sgdma.c port_ds2_begin);
 * ZERO_DSKIP2_REFRESH=N: a recorded call is replayed N times, then run for real again (default 4). */
extern unsigned port_ds2_cnt[8];
static int ds2_env(const char *n, int def) { const char *e = getenv(n); return e ? atoi(e) : def; }
static void ds2_report(void)
{
    plat_log("task 6.19 dskip2: sort calls in dropped builds: %u replayed, %u recorded, %u stale, %u not replayable, %u without buffer room, %u nested, %u texture-animation calls run for real\n",
             port_ds2_cnt[0], port_ds2_cnt[1], port_ds2_cnt[2], port_ds2_cnt[3], port_ds2_cnt[4], port_ds2_cnt[5], port_ds2_cnt[6]);
}
int port_dskip2_on(int grp)
{
    static const char *const env[] = { "ZERO_DSKIP2_SORT" };
    static signed char v[sizeof env / sizeof env[0]] = { -1 };
    if (v[grp] < 0) {
        static int reg;
        v[grp] = (signed char)(dskip_on() && ds2_env("ZERO_DSKIP2", 1) && ds2_env(env[grp], 1));
        if (!reg) { reg = 1; atexit(ds2_report); }
    }
    return v[grp];
}
unsigned port_ds2_refresh(void)
{
    static int ds2_refresh_v = -1;
    if (ds2_refresh_v < 0) ds2_refresh_v = ds2_env("ZERO_DSKIP2_REFRESH", 4);
    return (unsigned)ds2_refresh_v;
}

/* Task 6.20: DrawFurniture computes the matrices of a plain furniture piece (root RotMatrix chain, CalcCoordinate) only when an input changed (gra3d.c FurnMtx*).
 * Run setting furnmtx (env ZERO_FURNMTX): 1 = on, 0 = the code of task 6.19, 2 = verify (always compute, compare with what the cache would have written; mismatches are counted and reported). */
unsigned port_furnmtx_cnt[8];                    /* plain piece: root restored, calc fully restored, calc restored + workm recomputed, recorded (miss); verify compares, verify mismatches; rope: calc restored, recorded */
static void furnmtx_report(void)
{
    plat_log("task 6.20 furnmtx: plain pieces: root chain skipped %u, CalcCoordinate skipped %u (workm recomputed for a moved camera %u), computed and recorded %u; rope pieces: acsCalcCoordinate skipped %u, computed and recorded %u; verify: %u compares, %u mismatches\n",
             port_furnmtx_cnt[0], port_furnmtx_cnt[1] + port_furnmtx_cnt[2], port_furnmtx_cnt[2], port_furnmtx_cnt[3], port_furnmtx_cnt[6], port_furnmtx_cnt[7], port_furnmtx_cnt[4], port_furnmtx_cnt[5]);
}
int port_furnmtx_mode(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ZERO_FURNMTX");
        v = e ? atoi(e) : 1;
        atexit(furnmtx_report);
    }
    return v;
}

/* Task 6.21: native model draw records (docs/phase6/6.21-native-room-draws.md). Run setting native (env ZERO_NATIVE): 0 = the DMA path (default), 1 = the game's emitter for preset (static, pre-lit) meshes
 * (SetVUMeshDataP) hands the render side a record instead of the VIF packet. Active only when the render sink is selected, like dskip. Counters: gfx_native_cnt (gfx_internal.h). */
#include "gfx_internal.h"
#include "gfx_gsmem.h"
unsigned port_n2_cnt[16];       /* game side counters of native=2 (sgdma.c N2*): 0 header records, 1 material records, 2 draw records preset form, 3 draw records gather form, 4 record bytes, 5 side buffer full (fallback),
                                 * 6 material hits sent as records, 7 material hits not in the store (old tag), 8 material misses not stored (old packet), 9 header fallback, 10 draw fallback (old packets), 11 record buffer peak bytes */
extern gu64 gfx_n2_cnt[24];
static int native_v;
int port_native_on(void);
int port_n2_batch(void);
extern unsigned port_n2b[16];
static void native2_report(void)
{
    plat_log("task 6.24 nbatch=%d: %u runs (one tag each) carrying %u records, %u run bytes, %u tag slots not written; %u material references (%u of them to an earlier record with the same content; %u bytes saved), %u header deltas (%u bytes saved); record bytes per draw record %.1f (all records %u bytes / %u draw records)\n",
             port_n2_batch(), port_n2b[0], port_n2b[1], port_n2b[2], port_n2b[3], port_n2b[4], port_n2b[8], port_n2b[5], port_n2b[6], port_n2b[7], (double)port_n2_cnt[4] / (double)(port_n2_cnt[2] + port_n2_cnt[3] + 1), port_n2_cnt[4], port_n2_cnt[2] + port_n2_cnt[3]);
    plat_log("task 6.24 render side: %llu material references executed, %llu header deltas executed, mirror misses: %llu material references, %llu header qwords; classifier shortcut of the runs: %llu runs checked against the full classification, %llu differed; hand-off DMA transfers %llu (chunks and expanded records, per tick %.2f), %llu parts\n",
             (unsigned long long)gfx_n2_cnt[20], (unsigned long long)gfx_n2_cnt[21], (unsigned long long)gfx_n2_cnt[18], (unsigned long long)gfx_n2_cnt[19], (unsigned long long)gfx_n2_cnt[23], (unsigned long long)gfx_n2_cnt[22], (unsigned long long)gfxq_stats.dma_ops, (double)gfxq_stats.dma_ops / (double)(hal_vblank_count() ? hal_vblank_count() : 1), (unsigned long long)gfxq_stats.dma_parts);
    plat_log("task 6.23 native=2 (game side): records: %u header, %u material (%u of them a re-send of a cached material), %u draw preset form, %u draw gather form; %u record bytes (%.1f per record; %u header, %u material, %u draw), buffer peak %u bytes; fallbacks to the old packets: %u header, %u draw, %u material (%u store full, %u hit not stored), %u buffer full\n",
             port_n2_cnt[0], port_n2_cnt[1], port_n2_cnt[6], port_n2_cnt[2], port_n2_cnt[3], port_n2_cnt[4], (double)port_n2_cnt[4] / (double)(port_n2_cnt[0] + port_n2_cnt[1] + port_n2_cnt[2] + port_n2_cnt[3] + 1), port_n2_cnt[12], port_n2_cnt[13], port_n2_cnt[14], port_n2_cnt[11],
             port_n2_cnt[9], port_n2_cnt[10], port_n2_cnt[8] + port_n2_cnt[7], port_n2_cnt[8], port_n2_cnt[7], port_n2_cnt[5]);
    plat_log("task 6.23 native=2 misses: slot empty %llu, other identity in the slot %llu, epoch changed %llu, no identity (not static / not drawn) %llu\n", (unsigned long long)gfx_n2_cnt[12], (unsigned long long)gfx_n2_cnt[13], (unsigned long long)gfx_n2_cnt[14], (unsigned long long)gfx_n2_cnt[15]);
    plat_log("task 6.23 native=2 (render side): %llu header, %llu material, %llu draw records; draws: %llu hits (no parser, no descriptors, no hash, no interpretation), %llu misses parsed the old way, %llu stale handles, %llu VIF state differed, %llu parser not between packets; verify: %llu compared, %llu handle changed while the old entry was alive (STALE identity), %llu handle changed because the old entry was evicted, %llu not comparable (no handle); gather size mismatches %llu; hand-off: %llu records expanded into ordinary transfers, %llu record bytes handed over\n",
             (unsigned long long)gfx_n2_cnt[0], (unsigned long long)gfx_n2_cnt[1], (unsigned long long)gfx_n2_cnt[2], (unsigned long long)gfx_n2_cnt[3], (unsigned long long)gfx_n2_cnt[4], (unsigned long long)gfx_n2_cnt[5],
             (unsigned long long)gfx_n2_cnt[6], (unsigned long long)gfx_n2_cnt[10], (unsigned long long)gfx_n2_cnt[9], (unsigned long long)gfx_n2_cnt[8], (unsigned long long)gfx_n2_cnt[17], (unsigned long long)gfx_n2_cnt[16], (unsigned long long)gfx_n2_cnt[11], (unsigned long long)gfx_native_cnt[1],
             (unsigned long long)gfx_native_cnt[10]);
}
extern unsigned port_n3_cnt[24];                           /* sgsu.c */
extern gu64 gfx_n3_cnt[16], gfx_sk_cnt[16];
uint32_t vu1hle_skin_stat(uint32_t i) __attribute__((weak));
static void native3_report(void)   /* task 6.25 */
{
    plat_log("task 6.25 native=3 (game side): %u meshes produced into the skin arena (%u vertices, %u KB; %u of them morphed meshes), %u meshes reused from an earlier walk of the same interval (%u morph), %u sets made, %u sets found, %u walks without a stored set, CalcVertexBuffer run %u times; fallbacks to the old packets: %u arena refused, %u record buffer full; verify: %u meshes compared, %u differ; negative test: %u stale generations made\n",
             port_n3_cnt[0] + port_n3_cnt[7], port_n3_cnt[14], port_n3_cnt[15] / 1024, port_n3_cnt[7], port_n3_cnt[1] + port_n3_cnt[8], port_n3_cnt[8], port_n3_cnt[2], port_n3_cnt[3], port_n3_cnt[4], port_n3_cnt[11], port_n3_cnt[5], port_n3_cnt[6], port_n3_cnt[9], port_n3_cnt[10], port_n3_cnt[13]);
    plat_log("task 6.25 repeats (statistics): %u of the %u sets made have the same joint matrices as a set of the interval built before (%u meshes, %u of %u vertices produced from them), %u of the %u morph meshes produced repeat the vertices of an earlier interval\n",
             port_n3_cnt[16], port_n3_cnt[2], port_n3_cnt[17], port_n3_cnt[18], port_n3_cnt[14], port_n3_cnt[19], port_n3_cnt[7]);
    plat_log("task 6.25 skin arena: %llu allocations, %llu KB, %llu refused (ring full), %llu waits for the render side, peak %llu KB live, %llu padding bytes, %llu records handed over more than one interval after they were made (must be 0), oldest %llu intervals\n",
             (unsigned long long)gfx_sk_cnt[0], (unsigned long long)(gfx_sk_cnt[1] / 1024), (unsigned long long)gfx_sk_cnt[2], (unsigned long long)gfx_sk_cnt[3], (unsigned long long)(gfx_sk_cnt[4] / 1024), (unsigned long long)gfx_sk_cnt[5], (unsigned long long)gfx_sk_cnt[6], (unsigned long long)gfx_sk_cnt[7]);
    plat_log("task 6.25 native=3 (render side): %llu skin records: %llu drawn from the entry of their generation (nothing converted), %llu converted from the remembered descriptors (the VIF parser saw only the program start qword), %llu parsed (first sight of a key in an epoch, other VIF state, verify, not static); descriptor lists: %llu remembered, %llu refused, %llu compared with a fresh parse (%llu differ), VIF state differed %llu, bookkeeping only (tick not drawn) %llu, peak %llu KB; HLE: %u entry hits, %u conversions (%u KB), %u verified claims (%u REFUTED), %u entries swept, %u without a slot, %u live, %u hits on an entry made in an earlier frame, entry bytes peak (all mesh entries) %u KB\n",
             (unsigned long long)gfx_n3_cnt[0], (unsigned long long)gfx_n3_cnt[1], (unsigned long long)gfx_n3_cnt[2], (unsigned long long)gfx_n3_cnt[3], (unsigned long long)gfx_n3_cnt[4], (unsigned long long)gfx_n3_cnt[5], (unsigned long long)gfx_n3_cnt[7], (unsigned long long)gfx_n3_cnt[6], (unsigned long long)gfx_n3_cnt[8], (unsigned long long)gfx_n3_cnt[9], (unsigned long long)(gfx_n3_cnt[10] / 1024),
             vu1hle_skin_stat ? vu1hle_skin_stat(0) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(1) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(7) / 1024 : 0, vu1hle_skin_stat ? vu1hle_skin_stat(2) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(3) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(4) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(5) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(6) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(8) : 0, vu1hle_skin_stat ? vu1hle_skin_stat(9) / 1024 : 0);
}
static void native_report(void)
{
    plat_log("task 6.21 native %s: HAL work over the run: %llu DMA chain tags, %llu parts, %llu VIF codes parsed, %llu UNPACKs parsed, %llu bytes the chains reference\n", native_v ? "on" : "off",
             (unsigned long long)gfx_cnt.dma_tags, (unsigned long long)gfx_cnt.dma_segs, (unsigned long long)gfx_cnt.vif_codes, (unsigned long long)gfx_cnt.vif_unpacks, (unsigned long long)gfx_cnt.dma_bytes);
    if (native_v >= 2)
        native2_report();
    if (native_v == 3)
        native3_report();
    if (native_v != 1)
        return;
    plat_log("task 6.21 native: %llu native records (%llu bytes of VIF data stood for), %llu expanded into ordinary transfers (the rule for reading in place did not hold)\n",
             (unsigned long long)gfx_native_cnt[0], (unsigned long long)gfx_native_cnt[2], (unsigned long long)gfx_native_cnt[1]);
    plat_log("task 6.21 native descriptor lists: %llu taken from the remembered list (or verified against it), %llu STALE (found by ZERO_NATIVE_VERIFY), %llu parsed and remembered, %llu parsed and not remembered; classifier: %llu of the records took the remembered VIF state; peak memory of the lists %llu KiB, dropped %llu times (epoch change)\n",
             (unsigned long long)gfx_native_cnt[3], (unsigned long long)gfx_native_cnt[5], (unsigned long long)gfx_native_cnt[4], (unsigned long long)gfx_native_cnt[7], (unsigned long long)gfx_native_cnt[6], (unsigned long long)(gfx_native_cnt[8] / 1024), (unsigned long long)gfx_native_cnt[9]);
}
static void texid_report(void)
{
    plat_log("task 6.98 idfast=%d: %llu identity records executed from the remembered header, %llu headers remembered, %llu not in the canonical form (old path), %llu falls back (parser busy / sink wants the transfer); verify: %llu compared, %llu REFUTED\n", port_idfast(), (unsigned long long)gfx_idfast_cnt[0], (unsigned long long)gfx_idfast_cnt[1], (unsigned long long)gfx_idfast_cnt[2], (unsigned long long)gfx_idfast_cnt[5], (unsigned long long)gfx_idfast_cnt[3], (unsigned long long)gfx_idfast_cnt[4]);
    {
        uint64_t sk, skb, cl, bad;
        gsmem_texid_stats(&sk, &skb, &cl, &bad);
        plat_log("task 6.24 texid=%d: %llu texture tags, %llu sent as identity records (%llu KB not walked, classified, copied or compared), %llu expanded (first sight or another epoch: %llu KB), %llu not eligible; render side: %llu identity records executed; compares replaced by identity %llu (%llu KB); verify: %llu claims checked in full, %llu REFUTED\n",
                 port_texid(), (unsigned long long)gfx_texid_cnt[0], (unsigned long long)gfx_texid_cnt[1], (unsigned long long)(gfx_texid_cnt[4] / 1024), (unsigned long long)gfx_texid_cnt[2], (unsigned long long)(gfx_texid_cnt[6] / 1024), (unsigned long long)gfx_texid_cnt[3],
                 (unsigned long long)gfx_texid_cnt[5], (unsigned long long)sk, (unsigned long long)(skb / 1024), (unsigned long long)cl, (unsigned long long)bad);
    }
}
int port_texid(void)          /* task 6.24: run setting texid (env ZERO_TEXID), default 0: identity skip of repeated texture uploads; 2 = verify mode */
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ZERO_TEXID"), *s = getenv("ZERO_SINKS");
        v = e && *e ? atoi(e) : 0;
        if (v < 0 || v > 2 || !(hal_gfx_render_selected || (s && strstr(s, "render")))) v = 0;
        if (v) atexit(texid_report);
    }
    return v;
}
int port_n3_active(void) { return port_native_on() == 3; }
int port_n3_verify(void)      /* task 6.25: native=3 with ZERO_NATIVE_VERIFY=1 */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_NATIVE_VERIFY"); v = port_native_on() == 3 && e && atoi(e); }
    return v;
}
int port_n2_batch(void)       /* task 6.24: run setting nbatch (env ZERO_NBATCH): with native=2, 1 (default) = runs of records in one tag, material references, delta headers; 0 = the records of 6.23; 2 = 1, and the classifier shortcut of the hand-off is checked against the old way */
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ZERO_NBATCH");
        v = port_native_on() >= 2 ? (e && *e ? atoi(e) : 1) : 0;
        if (v < 0 || v > 2) v = 1;
    }
    return v;
}
int port_native_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ZERO_NATIVE");
        const char *s = getenv("ZERO_SINKS");
        v = e ? atoi(e) : 0;
        if (v > 3) v = 3;
        if (v < 0 || !(hal_gfx_render_selected || (s && strstr(s, "render")))) v = 0;
        native_v = v;
        atexit(native_report);
    }
    return v;
}
