/* Force-included (-include) into every game TU of the native build.
 * Keep it tiny: the real work is in Himuro's include/typedefs.h under TARGET_NATIVE. */
#ifndef PORT_FORCE_H
#define PORT_FORCE_H
#ifndef TARGET_NATIVE
#error "port_force.h is only for TARGET_NATIVE builds"
#endif
#include "port_types.h"
#include "port_addr.h"
#include "port_asm.h"
#include "port_fp.h"
#include "../hal/gt_prof.h"   /* task 6.18 */
#include "../hal/mprof.h"     /* task 6.22 */

/* The game's own character-class table (Himuro include/gcc/ctype.h declares `_ctype_`; port/hal/boot.c defines and fills
 * it). newlib exports a read-only table with the same name, and with -fcommon the linker silently bound the game's
 * tentative definition to newlib's copy in .rodata: boot then wrote to read-only memory. Harmless in the emulator, a data
 * abort on a real console. Give ours a private name on every target. */
#define _ctype_ port_ctype_

/* Task 2.1: variadic functions the game calls WITHOUT a prototype (the decompiled sources leave them implicit on purpose:
 * Himuro's effect.h hides SetEffects under MATCHING_DECOMP; the game never includes <stdio.h>). On x86 and on the EE every
 * argument goes through the stack, so that works. On ARM hard-float (3DS) an unprototyped call passes `double` arguments in
 * VFP registers while a variadic callee reads them from core registers / the stack: SetEffects(..., 0.7f, 0.7f, ...) arrived
 * as zeros and shifted every later argument. Declaring the prototypes here fixes the call ABI; the types are the real ones. */
int printf(const char *, ...);
int sprintf(char *, const char *, ...);
void *SetEffects(int id, int fl, ...);
/* Task 6.0 part B: development switch (port/hal/devskip.c, env ZERO_SKIP_DRAW, off by default). PORT_STEP = one main-loop call,
 * optionally skipped on alternate ticks and wrapped in a profiler scope (prof.h; plain call without -DPORT_PROF). */
#define PORT_CUT_GRA3D 1        /* gra3dDraw() in InGameMain */
#define PORT_CUT_GRA2D 2        /* gra2dDraw(5) / gra2dDraw(6) in InGameMain */
#define PORT_CUT_SUBMIT 4       /* DrawAll2DMes_P2 + FlushModel + ClearTextureCache in the main loop */
#define PORT_CUT_ROOM 8         /* DrawRoom + DrawFurniture inside gra3dDraw */
#define PORT_CUT_GIRL 16        /* DrawGirl */
#define PORT_CUT_ROOMSHADOW 32  /* DrawRoomShadow */
#define PORT_CUT_ENEMY 64       /* DrawEnemy x4 + DrawFlyMove x3 */
#define PORT_CUT_MIRROR 128     /* MirrorDraw blocks */
#define PORT_CUT_GIRLCOORD 256  /* CalcGirlCoord (player animation step) */
#define PORT_CUT_CAMERA 512     /* SgSetRefCamera */
int port_skip_cut(int bit);
/* Task 6.66 run key dsrc (env ZERO_DSRC, bit mask, default 0; port/hal/devskip.c): the GS packets of these 2D sources are not emitted in a tick that is never drawn. Needs dskip=1.
 * port_dsrc(bit, now) = 1: cut (now = 0 in GameMain code, 1 in code that runs after vfunc, see devskip.c). */
#define PORT_DSRC_HUDSHEET 0x1   /* SetSprFile(38 / 41) in InformationDisp* */
#define PORT_DSRC_FONTTEX  0x2   /* the font texture packet in front of the message chain (DrawAll2DMes_P2) */
#define PORT_DSRC_WARP     0x4   /* MakePartsDeformPacket (ghost body warp) */
#define PORT_DSRC_HAZE     0x8   /* draw_distortion_particles: screen copy + particle packet */
#define PORT_DSRC_FINDER   0x10  /* sprite emitters called from FinderDisp */
int port_dsrc(unsigned bit, int now);
unsigned port_dsrc_mask(void);
int port_warp_log(void);   /* task 6.66: ZERO_WARPDIV_LOG=<file> */
void port_warp_log_line(unsigned long long h);
int port_warpdiv(void);   /* task 6.66 key warpdiv: 16 (default) or 8 patches per side for the ghost body warp packet */
int port_shadow_cut(void);   /* task 6.74 key shadowrate=1: DrawShadow builds nothing (picture trade, default off) */
/* Task 6.74 key skinrate: the skinned vertices of the characters are recomputed every second build tick, the build tick between copies the previous ones (picture trade, default off). port_skin_who: 1 girl, 2 enemy, 0 other. */
extern int port_skin_who;
/* task 7.24 key skfast (hal/skin_fast.c): the skinned vertices of one SetVUVNDataPost run (mbase NULL = type 2, matrices in vf4-vf11; else type 3: lcp workm base and stride). 1 = done, 0 = run the game's loop */
int port_skin_run(void *vp, const unsigned *prim, int n, const void *mbase, unsigned stride);
int skf_try(int mode, void *vp, const unsigned *prim, int n, const void *mbase, unsigned stride);
void skf_tick(unsigned tick);
int port_skin_reuse(const void *key, unsigned bytes, void *dst);
void port_skin_store(const void *src);
/* Task 6.7 product setting dskip (port/hal/devskip.c): 1 = the 3D packets of a tick the renderer drops are not built / not sent. */
int port_dskip_build(void);   /* the packets built now land in a dropped tick: skip the vertex/material/light packet emitters of the sorts and DrawShadow (uploads and visibility tests stay) */
/* Task 6.29: run key mirror=<n> (env ZERO_MIRROR), docs/phase6/6.29-mirror-keys.md. 0 = off (default); 1 = no reflection, 2 = no furniture in it, 3 = no characters in it.
 * A cut part of the reflection pass is built like a dropped tick (port_dskip_build() answers 1 inside it: the game logic runs, no vertex/material/light packet and no draw record is built). */
int port_mirror_mode(void);
void port_mirror_cut(int d);      /* +1 enter / -1 leave a cut region (nests) */
int port_mirror_cut_on(void);     /* inside a cut region */
void port_mirror_gate(int x0, int x1, int y0, int y1);   /* task 6.30: area gate, once per pass: the scissor box in GS pixels (640 x 224), both ends inclusive */
int port_mirror_noglass(void);    /* task 6.31: run key mrglass=1: MirrorDraw does not draw the glass */
void port_mirror_pass(void);      /* a reflection pass starts (statistics) */
#define PORT_MIRROR_PART(kind, stmt) do { int _mc = port_mirror_mode() == (kind); if (_mc) port_mirror_cut(1); stmt; if (_mc) port_mirror_cut(-1); } while (0)
int port_dskip2_on(int grp);   /* task 6.19: 0 SORT (1 = cut that group in a build that lands in a dropped tick; run settings dskip2, ZERO_DSKIP2_<GROUP>) */
void port_dskip_flush_end(void);   /* task 6.71: the main loop's FlushModel(1) has returned (closes the hand-off window of port_ho_window) */
int port_ho_window(void);         /* task 6.71: 1 between port_dskip_flush and port_dskip_flush_end when the chain lands in a drawn tick and the next build lands in a dropped one */
int port_savetest_hook(void);      /* task 6.76: bit 0 once at tick ZERO_SAVETEST (open the save point menu), bit 1 once at tick ZERO_SAVETEST_REPORT (port_savetest_report); 0 without the env */
void port_savetest_report(void);    /* task 6.76: src/mc/mc.c */
void port_dskip_flush(void);  /* the main loop's FlushModel(1) follows: checks that the tick the chain lands in agrees with the builds (counters only; the chain is always sent) */
/* Task 6.18: game-thread time split (port/hal/gt_prof.h). PORT_STEP also times the step (inclusive); PORT_GT_WRAP(I)_V wraps a void function in a region
 * (the definition is renamed name_body in the source under TARGET_NATIVE; I = also the inclusive time under the phase ph). */
#define PORT_CUT618_BBMAT 0     /* CheckBoundingBox: the two matrix products are reused while camera and local-world matrices are bit-identical (run setting bbmat) */
#define PORT_CUT618_BBCLIP 1    /* CheckBoundingBox: the 8-corner clip loop is answered from a content-addressed cache (bbox + vf4-vf11 are the key; run setting bbclip) */
int port_cut618(int id);
int port_native_on(void);       /* task 6.21: 1 = the preset-mesh emitter hands the render side a native record instead of a VIF packet (run setting native, default 0) */
int port_furnmtx_mode(void);   /* task 6.20: 0 off, 1 on, 2 verify (run setting furnmtx); counters in port_furnmtx_cnt, see devskip.c */
extern unsigned port_furnmtx_cnt[8];
extern unsigned port_cut618_cnt[8];
#define PORT_STEP(bit, sym, call) do { if (!port_skip_cut(bit)) { uint64_t _gt = gt_on ? plat_clock() : 0; PORT_PROF_CALL(sym, call); gt_phase(GT_PH_##sym, _gt); } } while (0)
/* task 6.22: caller context of the model-walk split (mprof.h): the base context a Draw* function sets, -1 = unchanged, MPC_MIRROR_ = count the mirror depth */
#define MPX_ROOM 1
#define MPX_FURN 2
#define MPX_GIRL 3
#define MPX_ENEMY 4
#define MPX_SHADOW 5
#define MPX_MIRROR 7
#define MPX_CODE (-1)
#define MPX_CLOTH (-1)
#define MPX_GCOORD (-1)
#define MPX_EFFECT (-1)
#define MPX_G2D (-1)
#define MPX_PRERENDER (-1)
#ifdef PORT_HC   /* task 6.65: tools/port/hostcount region hooks: the wrapped region named by ZERO_HC_REGION (GT_ id) is counted instruction by instruction */
void hc_begin_r(int), hc_end_r(int);
static inline unsigned gfx_src_enter(unsigned r) { hc_begin_r((int)r); return r; }
static inline void gfx_src_leave(unsigned r) { hc_end_r((int)r); }
#define PORT_SRC_IN(id) unsigned _s = gfx_src_enter(GT_##id);
#define PORT_SRC_OUT() gfx_src_leave(_s);
#elif defined(PORT_GFX_DIAG)   /* task 6.65: the draw function that is running is the context of the packets it builds (port/hal/gfx_src.h) */
unsigned gfx_src_enter(unsigned gt_region); void gfx_src_leave(unsigned prev);
void gfx_src_paint_ctx(const void *tag); void gfx_src_paint_bt(const void *pkt); void gfx_src_paint_named(const void *p, unsigned bytes, const char *name);
#define PORT_SRC_IN(id) unsigned _s = gfx_src_enter(GT_##id);
#define PORT_SRC_OUT() gfx_src_leave(_s);
#else
#define PORT_SRC_IN(id)
#define PORT_SRC_OUT()
#endif
#define PORT_GT_WRAP_V(id, name, decl, args) void name##_body decl; void name decl { int _c = mp_cin(MPX_##id); int _g = gt_enter(GT_##id); PORT_SRC_IN(id) name##_body args; PORT_SRC_OUT() gt_leave(_g); mp_cout(_c); }
/* Task 6.19: a sort function is wrapped in the SORT region and, in a build that lands in a dropped tick, may be replaced by the recorded upload tags of the same call (sgdma.c port_ds2_begin). id = 1..5. */
int port_ds2_begin(unsigned id, unsigned k0, unsigned k1, unsigned k2);
void port_ds2_end(void);
void port_ds2_camin(unsigned idx);
void port_ds2_workm(unsigned *prim);
#define PORT_GT_SORT_V(sid, name, decl, args, a0, a1, a2) void name##_body decl; void name decl { uint64_t _t0 = 0; int _g = mp_sort_in(&_t0); if (!port_ds2_begin(sid, (unsigned)(uintptr_t)(a0), (unsigned)(uintptr_t)(a1), (unsigned)(uintptr_t)(a2))) { name##_body args; port_ds2_end(); } mp_sort_out(_g, _t0); }
/* Task 7.19: the "mirror:" log line times MirrorDraw (id MIRROR) on the game thread, independent of gt_on; port_mlog_on is 0 except in play mode on the console */
extern int port_mlog_on;
uint64_t port_mlog_in(void);
void port_mlog_out(uint64_t t0);
#define PORT_GT_WRAPI_V(id, ph, name, decl, args) void name##_body decl; void name decl { uint64_t _t = gt_on ? plat_clock() : 0; int _c = mp_cin(MPX_##id); int _g = gt_enter(GT_##id); uint64_t _ml = (GT_##id == GT_MIRROR && port_mlog_on) ? port_mlog_in() : 0; PORT_SRC_IN(id) name##_body args; PORT_SRC_OUT() if (GT_##id == GT_MIRROR && port_mlog_on) port_mlog_out(_ml); gt_leave(_g); mp_cout(_c); gt_phase(GT_PH_##ph, _t); }
#endif
