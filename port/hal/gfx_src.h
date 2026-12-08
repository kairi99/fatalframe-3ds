/* Task 6.65 (diagnostic, -DPORT_GFX_DIAG only, run key ZERO_SRC=<file prefix>): cost attribution of the graphics path by the game call site that builds a packet.
 * Game thread: the top-level draw function that is running (a context, set by the PORT_GT_WRAP wrappers) and, for a 2D packet (Reserve2DPacket*), the call stack of
 * the code that reserves it, give a source id (1..511). The id is painted on the 16-byte granule of the first tag of the packet (the model chain: each tag; the 2D list:
 * each Reserve2DPacket; messages and the font packet: a range); the chain walker looks it up per tag and carries it in bits 8..16 of GfxPart.tte (the field the mprof kind
 * byte uses; mprof is off in this build) to the render thread, where each part (and, ahead of every other record, an OP_SRC marker) sets the current source. The counters of the
 * render side are read as differences at every change of the source, so no counter site has to know about sources. Off (no ZERO_SRC): every entry point returns at once. */
#ifndef GFX_SRC_H
#define GFX_SRC_H
#ifdef PORT_GFX_DIAG
#include <stdint.h>
extern int gfx_src_on;                       /* ZERO_SRC set (read once, by gfx_src_init) */
void gfx_src_init(void);
/* game thread */
unsigned gfx_src_enter(unsigned gt_region);  /* a draw function starts: returns what to give to gfx_src_leave */
void gfx_src_leave(unsigned prev);
void gfx_src_paint_ctx(const void *tag);     /* a model-chain tag: source = the context */
void gfx_src_paint_bt(const void *pkt);      /* a 2D packet: source = context + call stack */
void gfx_src_paint_named(const void *p, unsigned bytes, const char *name);
unsigned gfx_src_lookup(unsigned tadr);      /* walker: source of the tag at this address (0 = none) */
void gfx_src_walk(unsigned id, unsigned bytes);
void gfx_src_ho(unsigned id, unsigned copied, unsigned inplace, unsigned parts);
void gfx_src_game_tick(unsigned tick);
/* render thread */
extern unsigned gfx_src_cur;
void gfx_src_set(unsigned id);
unsigned gfx_src_swap(unsigned id);          /* for a deferred write made on behalf of another source; swap back with the returned value */
void gfx_src_tick_end(unsigned tick, int drawn);
extern uint64_t gfx_src_x[4];                /* [0] local copies, [1] their pixels, [2] part bytes parsed */
#define GFX_SRC_PART(pt) do { if (gfx_src_on) { gfx_src_set(((pt)->tte >> 8) & 0x1ffu); gfx_src_x[2] += (pt)->n; } } while (0)
#define GFX_SRC_X(i, v) do { if (gfx_src_on) gfx_src_x[i] += (v); } while (0)
/* task 6.67: render thread clock by source and region (key srcprof=1 / ZERO_SRCPROF=1). Regions are exclusive: one explicit stack, driven by the existing gp_in/gp_out and rt_in/rt_out hooks (same clock
 * reads) and by SP_V brackets at the sub-regions. Active only inside the tick window and while the render thread executes a record. */
enum { SPR_VIF, SPR_GIF, SPR_VERT, SPR_TRX, SPR_FEED, SPR_UAPP, SPR_USINK, SPR_CMP, SPR_WR, SPR_COPY, SPR_TEXL, SPR_TEXC, SPR_VU, SPR_BAT, SPR_B2D, SPR_BK, SPR_BKF, SPR_WALK, SPR_SNK, SPR_TICK, SPR_OTH, SPR_N };
extern int sp_on, sp_act;
void sp_push(uint64_t n, unsigned region);   /* n = a clock value just read by the caller, 0 = read here */
void sp_pop(uint64_t n);
void sp_retag(unsigned region);              /* the open interval (just opened by sp_push) belongs to this region */
void gfx_src_prof_start(void);               /* reads ZERO_SRCPROF, ZERO_SRCPROF_FROM, ZERO_SRCPROF_TO; idempotent */
void gfx_src_prof_calibrate(void);           /* render thread, before the work starts */
void gfx_src_prof_rec(int begin);            /* render thread: a record starts / ends */
void gfx_src_prof_tick(unsigned exec_us);    /* render thread: after the OP_TICK work (exec_us = the interval's render exec time of the existing clock) */
void gfx_src_prof_report(void);              /* log section; the platform calls it at exit (the host build registers atexit) */
static const unsigned char sp_gpmap[8] = { SPR_WALK, SPR_WALK, SPR_VIF, SPR_GIF, SPR_FEED, SPR_SNK, SPR_TICK, SPR_OTH };   /* GP_REST .. GP_OUT */
static const unsigned char sp_rtmap[8] = { SPR_OTH, SPR_TEXL, SPR_VU, SPR_BK, SPR_OTH, SPR_OTH, SPR_OTH, SPR_OTH };        /* RT_TEX, RT_VU, RT_BK */
#define SP_V(r, call) do { if (sp_act) sp_push(0, (r)); call; if (sp_act) sp_pop(0); } while (0)
#define SP_REC(b) do { if (sp_on && gfxq_mode == 1) gfx_src_prof_rec(b); } while (0)
#define SP_TICKEND(us) do { if (sp_on && gfxq_mode == 1) gfx_src_prof_tick(us); } while (0)
#define SP_KEYS(k, v) else if (!strcmp((k), "srcprof")) setenv("ZERO_SRCPROF", (v), 1); else if (!strcmp((k), "srcprof_from")) setenv("ZERO_SRCPROF_FROM", (v), 1); else if (!strcmp((k), "srcprof_to")) setenv("ZERO_SRCPROF_TO", (v), 1);
#define SP_START() gfx_src_prof_start()
#define SP_REPORT() gfx_src_prof_report()
extern int gfxq_mode;
#else
#define GFX_SRC_PART(pt) ((void)0)
#define GFX_SRC_X(i, v) ((void)0)
#define SP_V(r, call) call
#define SP_REC(b) ((void)0)
#define SP_TICKEND(us) ((void)0)
#define SP_KEYS(k, v)
#define SP_START() ((void)0)
#define SP_REPORT() ((void)0)
#endif
#endif
