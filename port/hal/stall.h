/* Task 6.26: stall clocks (run setting stall=0|1, env ZERO_STALL, default 0; independent of mprof).
 * Three clock sets that each cover 100 % of one thread: the game thread (the gt_prof.h region stack, which is forced on), the render thread (this header, ST_R_*) and the
 * backend thread (this header, ST_B_*). A clock set is a stack of exclusive regions as in gt_prof.h: entering a region stops the clock of the one that runs, leaving restores it,
 * so the regions of a thread add up to its wall time and the default region ("other") is what no hook covers. A shown frame (a present of the backend thread) whose period exceeds
 * 55 ms writes ONE log line with the split of all three threads for that frame (stall.c). Off: every hook is one test of st_on. On: two clock reads per hook (0.27 us each on the console)
 * and one stack-pointer range test that tells the render thread from the backend thread from the game thread (a hook of a shared function does nothing on the wrong thread). */
#ifndef STALL_H
#define STALL_H
#include <stdint.h>
#include <stddef.h>

#define ST_R_LIST(X) \
    X(OTHER,     "other (no hook covers it)") \
    X(W_EMPTY,   "wait: ring empty (no record from the game thread)") \
    X(REC_DMA,   "record: DMA chain (parser path)") \
    X(REC_NAT,   "record: native draw record (native=1)") \
    X(REC_N2,    "record: native batch records (native=2/3, runs)") \
    X(REC_TEXID, "record: texture identity records") \
    X(REC_FIFO,  "record: GIF FIFO / VIF reset / GS priv / event records") \
    X(REC_TICK,  "record: tick marker (sink tick, frame bookkeeping)") \
    X(REC_RB,    "record: GS read-back / check") \
    X(REC_SYNC,  "record: drain / reset request from the game thread") \
    X(TEXCACHE,  "texture cache, own part (lookup, hash, bookkeeping)") \
    X(TEXCONV,   "texture-cache convert (texconv_run)") \
    X(TEXCREATE, "texture create / update / destroy / tag enqueue (bk_texture_*)") \
    X(MESHCREATE,"mesh create / destroy enqueue (bk_mesh_*)") \
    X(BKENQ,     "other backend enqueue (state, uniforms, draws, frame, present, targets)") \
    X(UPCMP,     "upload compare against the reference (gsmem)") \
    X(GSWRITE,   "GS-model write of an upload (gsmem_write_host)") \
    X(SKIN,      "skin arena bookkeeping (sk_note_done)") \
    X(UPAPPLY,   "upload apply, own part (task 6.97: offer / deferral log / reference bookkeeping; the sinks, compare and model write are their own regions)") \
    X(UPSINK,    "upload apply: the sinks' image hook (task 6.97: invalidate targets, retained pictures)") \
    X(W_BKFULL,  "wait: backend queue full (ring space)") \
    X(W_BKSYNC,  "wait: backend answer (synchronous call, drain)") \
    X(W_TOKEN,   "wait: frame buffer set (token)") \
    X(W_SLEEP,   "wait: sleep (test delay)") \
    X(HEAP_ALLOC,"heap alloc (malloc/calloc/realloc/linearAlloc)") \
    X(HEAP_FREE, "heap free") \
    X(LOG,       "log output (plat_log)")
#define ST_B_LIST(X) \
    X(OTHER,     "other (loop between commands, no hook covers it)") \
    X(IDLE,      "wait: no command (queue empty)") \
    X(STATE,     "cmd state") \
    X(UNI,       "cmd uniforms") \
    X(DRAW,      "cmd draw (2D)") \
    X(DRAW3D,    "cmd draw3d") \
    X(DRAWMESH,  "cmd mesh draw") \
    X(PRESENT,   "cmd present, own part") \
    X(BEGIN,     "cmd frame begin, own part") \
    X(TEXC,      "cmd texture create, own part") \
    X(TEXU,      "cmd texture update, own part") \
    X(TEXD,      "cmd texture destroy / tag") \
    X(TGT,       "cmd target create / destroy / texture") \
    X(MESHC,     "cmd mesh create") \
    X(MESHD,     "cmd mesh destroy") \
    X(SNAP,      "cmd snapshot") \
    X(READ,      "cmd target read, own part") \
    X(CALL,      "cmd init / fence / call / pad / other") \
    X(W_GPU,     "wait: GPU / GX queue") \
    X(W_VBLANK,  "wait: vblank (frame sync)") \
    X(W_PACE,    "wait: present pace (vblank grid)") \
    X(HEAP_ALLOC,"heap alloc (malloc/calloc/realloc/linearAlloc)") \
    X(HEAP_FREE, "heap free") \
    X(LOG,       "log output (plat_log)")
enum {
#define X(id, t) ST_R_##id,
    ST_R_LIST(X)
#undef X
    ST_R_N
};
enum {
#define X(id, t) ST_B_##id,
    ST_B_LIST(X)
#undef X
    ST_B_N
};
#define ST_NREG 32
typedef char st_fit_r[ST_R_N <= ST_NREG ? 1 : -1];
typedef char st_fit_b[ST_B_N <= ST_NREG ? 1 : -1];

/* counters of the frame (cumulative, render thread unless noted) */
enum { ST_C_TEXCONV, ST_C_TEXCONV_KB, ST_C_MESHC, ST_C_UPLOAD, ST_C_UPLOAD_KB, ST_C_REC, ST_C_BTEXC, ST_C_N };

typedef struct { uint64_t t; uint64_t acc[ST_NREG]; uint32_t cnt[ST_NREG]; int cur; } StClk;

/* weak definitions as in gt_prof.h: a test program that compiles a file with this header but not stall.c keeps st_on 0 */
int st_on __attribute__((weak));
extern StClk st_ck[2] __attribute__((weak));               /* [0] render thread, [1] backend thread; defined in stall.c */
extern uintptr_t st_lo[2] __attribute__((weak));           /* stack ranges of those two threads */
extern uintptr_t st_hi[2] __attribute__((weak));
extern uint64_t st_ctr[ST_C_N] __attribute__((weak));
extern uint32_t st_inj_site __attribute__((weak));
extern uint32_t st_gtick __attribute__((weak));            /* game tick, set by gt_tick() */
uint64_t plat_clock(void) __attribute__((weak));

/* returns -1 when nothing was entered, else the region to restore (bits 8..: thread) */
static inline int st_in(int rid, int bid)
{
    uintptr_t sp;
    int th, id, o;
    uint64_t n;
    StClk *c;
    if (!st_on) return -1;
    sp = (uintptr_t)__builtin_frame_address(0);
    if (sp - st_lo[0] < st_hi[0] - st_lo[0]) { th = 0; id = rid; }
    else if (sp - st_lo[1] < st_hi[1] - st_lo[1]) { th = 1; id = bid; }
    else return -1;
    if (id < 0) return -1;
    c = &st_ck[th]; n = plat_clock(); o = c->cur;
    c->acc[o] += n - c->t; c->t = n; c->cur = id; c->cnt[id]++;
    return o | (th << 8);
}
static inline void st_out(int o)
{
    uint64_t n;
    StClk *c;
    if (o < 0) return;
    c = &st_ck[o >> 8]; n = plat_clock();
    c->acc[c->cur] += n - c->t; c->t = n; c->cur = o & 255;
}
/* the render-thread / backend-thread region wrapped around one statement */
#define ST_CALL(rid, bid, call) do { int _s = st_in(rid, bid); call; st_out(_s); } while (0)
#define ST_R(id) ST_R_##id
#define ST_B(id) ST_B_##id
/* a counter of the render thread (the test is the same as for a region) */
#define ST_COUNT(id, n) do { if (st_on) st_ctr[id] += (uint64_t)(n); } while (0)
/* test-only artificial delay (ZERO_STALL_INJECT=site:ms:every): site ids in stall.c; runs inside the region of the site */
void st_inject_do(uint32_t site) __attribute__((weak));        /* the functions the hooks call are weak too: a test program that links a file with this header but not stall.c never reaches them (st_on stays 0) */
#define ST_INJECT(site) do { if (st_on && st_inj_site == (uint32_t)(site)) st_inject_do(site); } while (0)
enum { ST_INJ_NONE, ST_INJ_TEXCONV, ST_INJ_UPCMP, ST_INJ_BKTEX };

void st_init(int level);                       /* after gt_init() */
void st_thread_bounds(int th, const void *near_sp, size_t stack) __attribute__((weak));   /* th 0 render, 1 backend: called by the thread itself at its start */
void st_frame_end(void) __attribute__((weak));                       /* backend thread: a frame was presented */
void st_tick_note(uint32_t render_tick) __attribute__((weak));       /* render thread: tick marker executed */
typedef void (*st_emit_fn)(const char *line);
void st_report(st_emit_fn emit);               /* end of run: stalls by dominant cause, cost */
#endif
