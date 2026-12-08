/* Task 6.15: the backend on its own thread. See bkq.h and docs/phase6/6.15-render-pipeline-split.md.
 *
 * Stage A (the thread that runs the render core: HAL parse, GS model, VU1 HLE, batching, texture cache) calls bk_*; stage B (this file's thread) calls bkr_*, the real backend,
 * in the same order, so the backend sees exactly the call sequence it sees today (the draw-list backend records the same stream; draw lists, texture contents and handles are identical).
 *
 * What crosses, per call (bytes in the ring; frame data is NOT copied: the buffer sets belong to the backend and are filled in place by stage A):
 *   state 56, draw 24, draw3d 32, mesh draw 32, uniform block 16 + 1104 (432 shadow), texture create / update 40 + pixels, mesh create 48 + vertices + indices, destroy 16, tag 56.
 * Handles: textures and meshes are created asynchronously, so stage A hands out its own ids (1..VMAX-1, bit 31 clear) and stage B maps them to the backend's handles when it executes the
 * create; BkState.texture is translated by stage B. Handles that stage B returns (targets, target textures, snapshots) come from synchronous calls and are used as they are; a texture handle
 * of that kind carries bit 31 (PASS) on stage A's side only. Synchronous calls (stage A waits until stage B has executed the call and everything before it): init, target create, the first
 * bk_target_texture of a target, snapshot, colour read-back, drain. Everything else is a plain append.
 * Flow control: the ring (allocated once) has a fixed size; a full ring makes stage A wait until stage B has released space (counted). A create whose data does not fit a quarter of the ring
 * is not copied: stage A waits until stage B has executed it (counted as "oversize"). Frame buffer sets: stage A takes a token before it begins a frame, stage B returns one when the backend
 * reports (bk_frames_done) that the GPU no longer reads a frame's buffers.
 * Task 6.17: measurement and stall report (docs/phase6/6.17-backend-thread-repair.md). Every wait of stage A is entered through a_set() (state word + wait counter), stage B keeps a state word
 * (idle / executing op); every command published is entered in a 16 record history. bkq_watch() (called every 100 ms by the 3DS watchdog thread, by a helper thread with ZERO_BKWATCH=1 on
 * Linux) writes one block to the log when nothing changed for ZERO_BKSTALL_MS (3000) ms while a thread sits in a wait. Window lines every 200 presented frames (stage A: bkq_win_a, stage B: b_window)
 * and totals at exit (bkq_report). ZERO_BKFAULT=n:ms (tests): stage B sleeps ms inside its n-th command. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bkq.h"
#include "platform.h"
#include "wcopy.h"
#include "../hal/stall.h"      /* task 6.26 */
#include "../hal/tickclock.h"  /* task 6.73 */

extern void hal_fp_init(void) __attribute__((weak));
extern __typeof__(plat_thread_create_on) plat_thread_create_on __attribute__((weak));
extern __typeof__(plat_sem_wait_ms) plat_sem_wait_ms __attribute__((weak));
extern __typeof__(plat_thread_join_ms) plat_thread_join_ms __attribute__((weak));
extern __typeof__(plat_cpu_core) plat_cpu_core __attribute__((weak));
extern uint64_t gfxq_render_idle_us(void) __attribute__((weak));     /* port/hal: the render thread's wait for the game thread (stage A's own thread calls it) */
extern uint64_t bk_c3d_wait_us(void) __attribute__((weak));          /* port/platform/3ds/bk_c3d.c: the backend's waits (GPU, vblank, transfers); called on stage B */

#define VMAX    8192u                 /* virtual texture / mesh ids */
#define PASS    0x80000000u           /* a backend texture handle that was returned by a synchronous call */
#define MAXSETS 3u
#define MAXTGT  4096u

enum { OP_PAD, OP_INIT, OP_BEGIN, OP_STATE, OP_UNI, OP_DRAW, OP_DRAW3D, OP_DRAWMESH, OP_PRESENT, OP_TEXC, OP_TEXU, OP_TEXD, OP_TEXTAG, OP_TGTC, OP_TGTD, OP_TGTTEX,
       OP_MESHC, OP_MESHD, OP_SNAP, OP_READ, OP_FENCE, OP_CALL, OP_QUIT, OP_SNAPV, OP_N };
static const char *const op_name[OP_N] = { "pad", "init", "begin", "state", "uniform", "draw", "draw3d", "meshdraw", "present", "texcreate", "texupdate", "texdestroy", "textag",
                                           "tgtcreate", "tgtdestroy", "tgttex", "meshcreate", "meshdestroy", "snapshot", "read", "fence", "call", "quit", "snapshotv" };

/* Task 7.17: why a snapshot was asked for with a wait although ZERO_BKSNAP=1 (bk_target_snapshot) */
enum { SR_NONE, SR_CAPS, SR_TGT, SR_PRES, SR_SLOTS, SR_COLD, SR_TEX, SR_BLIND, SR_DEAD, SR_N };
static const char *const sr_name[SR_N] = { "none", "no prediction", "target", "no frame presented yet", "no free slot", "slot never used", "texture table", "no virtual id", "backend gone" };

typedef struct { uint32_t op, size; } Hdr;          /* size: bytes with header, multiple of 8 */
typedef struct { uint32_t a, b, c, d, e, f; } W6;
typedef struct { volatile uint32_t val; } Res;

enum { AS_RUN, AS_FULL, AS_TOKEN, AS_SYNC };                 /* stage A: what it is doing (state word, set before every wait) */
enum { BS_START, BS_RUN, BS_EXEC, BS_IDLE, BS_DONE };        /* stage B */
static const char *const as_name[] = { "running (not in a queue wait)", "WAITING FOR RING SPACE", "WAITING FOR A FREE FRAME BUFFER SET (token)", "WAITING FOR A SYNCHRONOUS CALL" };
static const char *const bs_name[] = { "not started", "running (between commands)", "EXECUTING", "ASLEEP waiting for work (queue empty as far as it knows)", "left its loop" };
#define HIST 64u                                         /* command history (the stall block prints the last 16 and the command stage B is on, which may be older) */
#define HIST_PRINT 16u

/* Layout (task 6.17): the fields the two threads write every command sit on lines of their own (64 byte alignment; the ARM11 line is 32 bytes), so that stage A's counters and stage B's state words do not
 * bounce one cache line between the two cores: A private | published end (A writes, B reads) | consumed end and B's words (B writes, A reads rarely) | statistics of B | the rest (written rarely). */
typedef struct {
    int mode;                                   /* 0 off, 1 thread, 2 lag simulation */
    plat_sem_t items, space, ack, toks;
    plat_thread_t thr;
    uint8_t *ring;
    uint32_t cap, mask;
    uint32_t tok_avail;                         /* mode 2: tokens as a counter */
    uint32_t nsets;
    BkFrameBuf fb[MAXSETS];
    uint32_t *tmap, *mmap;                      /* virtual -> backend handle, stage B only */
    uint32_t *tnb;                              /* stage A: pixel bytes of each virtual texture (for the update) */
    uint32_t *vfree_t, *vfree_m, nvf_t, nvf_m, vnext_t, vnext_m;   /* stage A: free virtual ids */
    uint8_t *vsnap;                             /* task 7.17, stage A: 1 = virtual texture v is a snapshot that is alive (taken, not yet destroyed) */
    BkSnapCaps sc;                              /* task 7.17: constant after bk_init */
    uint32_t snap_on, a_infr, a_pres, snap_live, snap_warm, tgt_total, snap_blind, snap_async, snap_sync, snap_why[SR_N], snap_mis;   /* stage A, except snap_mis (written by stage B) */
    uint32_t *tfail;                            /* task 6.83c: 1 = stage B could not create virtual texture v (written by stage B, read by stage A: relaxed atomics; cleared by stage A before the create is queued) */
    uint32_t *ttex;                             /* stage A: bk_target_texture cache (MAXTGT + 2: [MAXTGT] display, [MAXTGT+1] previous) */
    int init_ret;
    int nomesh, down, used, pump_each, notoken;
    uint32_t to_ms;                                /* task 8.6: != 0 while shutting down / draining for a suspend: the producer's waits for the backend thread are limited to this */
    volatile int dead;                             /* a limited wait expired: the backend thread is abandoned (not joined, not asked again) */
    uint32_t stress_a, stress_b, stress_on;
    uint32_t delay_us;                          /* task 6.27 test knob ZERO_BKDELAY_US (default 0 = off): the backend thread sleeps this long before every OP_PRESENT, so it lags like on the console */
    uintptr_t b_sp;                             /* an address in the backend thread's stack, set by that thread */
    uint32_t cap_kib, b_core;
    FILE *logf;                                 /* ZERO_BKQ_LOG=file: one line per presented frame: tick, commands, ring bytes, uniform bytes, pixel bytes, mesh bytes, high-water */
    uint32_t stall_ms, w_key[5], w_since_ms, w_last_ms, w_reported, stalls, kick_n;
    uint32_t fault_n, fault_ms, watch_quit;
    plat_thread_t wthr;
    struct { uint64_t full_us, tok_us, sync_us[OP_N], idle, wall, busy, bidle, bwait, bop[OP_N]; uint32_t full_n, tok_n, sync_n[OP_N], frames, steps, started, snap_a, snap_s; } wa, wb;
    /* ---- stage A private, written at every command */
    uint32_t w __attribute__((aligned(64))), pend_w;
    uint32_t pend_op, pend_size, pend_pos, k_cmds, k_bytes, ncommit, seq, r_seen;      /* r_seen: A's copy of the consumed end (read from B's line only when the ring looks full, and every 8th command for the high-water mark) */
    uint32_t hist[HIST][5];                                    /* seq, op, size, ring position, ms of the publish; [0] is written last (read by the stall report) */
    uint64_t n_op[OP_N], by_op[OP_N], hw;
    uint32_t hw_win, frames, full_waits, tok_waits, syncs, oversize, wakes, wakes0, frame_no, a_state, a_op, a_wait_id, a_since_ms, a_cpu;
    uint64_t a_full_us, a_tok_us, a_sync_us, sync_us[OP_N], pix_bytes, mesh_bytes, lg_n, lg_by, lg_uni, lg_pix, lg_mesh, t_first, a_idle0;
    uint32_t sync_n[OP_N];
    /* ---- published end: A writes at every command, B reads; the sleep flag next to it (A reads it at every command) */
    uint32_t pub __attribute__((aligned(64)));
    uint32_t b_sleep;                           /* handshake flags (atomic) */
    /* ---- consumed end and the state words of B, written by B at every command */
    uint32_t r __attribute__((aligned(64)));
    uint32_t space_wait, tok_posted, b_state, b_op, nexec, b_steps, b_frames, b_cpu, tex_fail, mesh_fail;
    uint64_t b_t0, b_busy_us, b_idle_us, b_wall0, b_op_us[OP_N];
} Q_t;
static Q_t Q;
#define BSTACK (128u * 1024u)
/* "is this the backend thread": the address of a local lies in the backend thread's stack (no thread-local storage: the ARM replay harness has none) */
static int on_b(void)
{
    char here;
    uintptr_t a = (uintptr_t)&here;
    return Q.b_sp && a <= Q.b_sp && a + BSTACK > Q.b_sp;
}

/* ------------------------------------------------------------------ small helpers */
static uint32_t a32(uint32_t v) { return (v + 7u) & ~7u; }
static uint32_t ld(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static uint32_t lds(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }   /* the two sides of a sleep / wake handshake need a store-load fence */
static void rnd_delay(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x9e3779b9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5; *s = x;
    if (Q.stress_on && (x & 7u) == 0) plat_sleep_us((x >> 8) % 400u);
}
static void st32(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELAXED); }
static uint32_t ld32(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static void inc32(uint32_t *p) { st32(p, *p + 1u); }            /* single writer, read by bkq_watch */
static uint32_t now_ms(void) { return (uint32_t)(plat_time_us() / 1000u); }
static int cpu_now(void) { int c = plat_cpu_core ? plat_cpu_core() : -1; return c >= 0 && c < 4096 ? c : -1; }      /* -1 = unknown (Azahar returns garbage from svcGetProcessorID) */
/* stage A: about to wait (state word before the wait, AS_RUN after it) */
static void a_set(uint32_t st, uint32_t op)
{
    st32(&Q.a_op, op);
    if (st != AS_RUN) { st32(&Q.a_since_ms, now_ms()); st32(&Q.a_wait_id, Q.a_wait_id + 1u); }
    __atomic_store_n(&Q.a_state, st, __ATOMIC_RELEASE);
}
static uint32_t texel_bytes(uint32_t fmt) { return fmt == BK_FMT_RGBA8 ? 4u : 2u; }

/* ------------------------------------------------------------------ stage B: execute */
static uint32_t tx(uint32_t t)
{
    if (!t) return 0;
    if (t & PASS) return t & ~PASS;
    return t < VMAX ? Q.tmap[t] : 0;
}

static void b_tokens(void)
{
    uint32_t d = bkr_frames_done();
    while (Q.tok_posted < d) {
        inc32(&Q.tok_posted);
        if (Q.mode == 1) plat_sem_post(Q.toks);
        else Q.tok_avail++;
    }
}

static void b_ack(void) { if (Q.mode == 1) plat_sem_post(Q.ack); }

static const void *pix_of(const uint8_t *pl, uint32_t flags, uint32_t off, const void *ptr)
{
    if (!(flags & 1u)) return 0;
    return (flags & 2u) ? (const void *)(pl + off) : ptr;
}

/* returns 1 for OP_QUIT */
static int b_exec(const Hdr *h)
{
    const uint8_t *pl = (const uint8_t *)(h + 1);
    switch (h->op) {
    case OP_PAD: break;
    case OP_INIT: {
        const W6 *p = (const W6 *)pl;
        Q.init_ret = bkr_init(p->a, p->b);
        Q.nsets = Q.init_ret ? 0 : bkr_frame_sets(Q.fb, MAXSETS);
        b_ack();
        break;
    }
    case OP_BEGIN: { const W6 *p = (const W6 *)pl; bkr_frame_begin_set(p->a, p->b); break; }
    case OP_STATE: {
        BkState s;
        memcpy(&s, pl, sizeof s);
        s.texture = tx(s.texture);
        bkr_set_state(&s);
        break;
    }
    case OP_UNI: { const W6 *p = (const W6 *)pl; bkr_set_uniforms(pl + 8, p->a); break; }
    case OP_DRAW: { const W6 *p = (const W6 *)pl; bkr_draw(p->a, p->b); break; }
    case OP_DRAW3D: { const W6 *p = (const W6 *)pl; bkr_draw3d(p->a, p->b, p->c, p->d); break; }
    case OP_DRAWMESH: { const W6 *p = (const W6 *)pl; bkr_draw3d_mesh(p->a < VMAX ? Q.mmap[p->a] : 0, p->b, p->c); break; }
    case OP_PRESENT: bkr_present(); break;
    case OP_TEXC: {                              /* a vid, b w, c h, d fmt, e flags (1 has pixels, 2 inline, 4 synchronous), f pad; pointer after the W6 */
        const W6 *p = (const W6 *)pl;
        const void *ptr;
        uint32_t t;
        memcpy(&ptr, pl + sizeof(W6), sizeof ptr);
        t = bkr_texture_create(p->b, p->c, p->d, pix_of(pl, p->e, a32((uint32_t)(sizeof(W6) + sizeof ptr)), ptr));
        Q.tmap[p->a] = t;
        if (!t) { Q.tex_fail++; if (p->a < VMAX) st32(&Q.tfail[p->a], 1); }
        if (p->e & 4u) b_ack();
        break;
    }
    case OP_TEXU: {                              /* a handle, e flags, pointer after the W6 */
        const W6 *p = (const W6 *)pl;
        const void *ptr;
        memcpy(&ptr, pl + sizeof(W6), sizeof ptr);
        bkr_texture_update(tx(p->a), pix_of(pl, p->e, a32((uint32_t)(sizeof(W6) + sizeof ptr)), ptr));
        if (p->e & 4u) b_ack();
        break;
    }
    case OP_TEXD: { const W6 *p = (const W6 *)pl; bkr_texture_destroy(tx(p->a)); if (!(p->a & PASS) && p->a < VMAX) Q.tmap[p->a] = 0; break; }
    case OP_TEXTAG: { const W6 *p = (const W6 *)pl; bkr_texture_tag(tx(p->a), (const uint32_t *)(pl + 8), p->b); break; }
    case OP_TGTC: {
        const W6 *p = (const W6 *)pl;
        Res *res; memcpy(&res, pl + sizeof(W6), sizeof res);
        res->val = bkr_target_create(p->a, p->b, p->c);
        b_ack();
        break;
    }
    case OP_TGTD: { const W6 *p = (const W6 *)pl; bkr_target_destroy(p->a); break; }
    case OP_TGTTEX: {
        const W6 *p = (const W6 *)pl;
        Res *res; memcpy(&res, pl + sizeof(W6), sizeof res);
        res->val = bkr_target_texture(p->a);
        b_ack();
        break;
    }
    case OP_MESHC: {                             /* a vid, b family, c nvtx, d nidx, e flags; pointers (vtx, idx) after the W6 */
        const W6 *p = (const W6 *)pl;
        const void *vp[2];
        const uint8_t *vtx, *idx;
        uint32_t m, off = a32((uint32_t)(sizeof(W6) + sizeof vp));
        memcpy(vp, pl + sizeof(W6), sizeof vp);
        if (p->e & 2u) { vtx = pl + off; idx = pl + off + a32(p->c * bk_vtx3_stride(p->b)); }
        else { vtx = (const uint8_t *)vp[0]; idx = (const uint8_t *)vp[1]; }
        m = bkr_mesh_create(p->b, vtx, p->c, (const uint16_t *)idx, p->d);
        Q.mmap[p->a] = m;
        if (!m) Q.mesh_fail++;
        if (p->e & 4u) b_ack();
        break;
    }
    case OP_MESHD: { const W6 *p = (const W6 *)pl; bkr_mesh_destroy(p->a < VMAX ? Q.mmap[p->a] : 0); if (p->a < VMAX) Q.mmap[p->a] = 0; break; }
    case OP_SNAP: {
        const W6 *p = (const W6 *)pl;
        Res *res; memcpy(&res, pl + sizeof(W6), sizeof res);
        res->val = bkr_target_snapshot(p->a);
        b_ack();
        break;
    }
    case OP_SNAPV: {                             /* task 7.17: a target, b virtual id, c flags (1 = nobody waits: stage A has promised success); pointer to the result after the W6 when it waits */
        const W6 *p = (const W6 *)pl;
        BkTexture r = bkr_target_snapshot(p->a);
        if (p->b < VMAX) Q.tmap[p->b] = r;
        if (p->c & 1u) {
            if (!r) {                            /* the promise was wrong: the draws that use the handle are drawn without a texture. Never happens when the backend keeps its contract (backend.h). */
                if (p->b < VMAX) st32(&Q.tfail[p->b], 1);
                inc32(&Q.snap_mis);
                plat_log("bkq: SNAPSHOT PREDICTION WRONG (%u): stage A promised success for target %u (virtual texture %u), the backend refused. The picture is NOT the same as with bksnap=0. Switch bksnap off and report this line.\n", (unsigned)Q.snap_mis, (unsigned)p->a, (unsigned)p->b);
            }
        } else {
            Res *res; memcpy(&res, pl + sizeof(W6), sizeof res);
            res->val = r;
            b_ack();
        }
        break;
    }
    case OP_READ: {                              /* a t, b x, c y, d w, e h; pointers (out, res) after the W6 */
        const W6 *p = (const W6 *)pl;
        void *vp[2];
        memcpy(vp, pl + sizeof(W6), sizeof vp);
        ((Res *)vp[1])->val = (uint32_t)bkr_target_read(p->a, p->b, p->c, p->d, p->e, (uint32_t *)vp[0]);
        b_ack();
        break;
    }
    case OP_FENCE: b_ack(); break;
    case OP_CALL: { void (*fn)(void); memcpy(&fn, pl, sizeof fn); fn(); break; }
    case OP_QUIT: return 1;
    default: break;
    }
    return 0;
}

/* execute the next published command; 0 if there is none. Stage B (or stage A in the lag simulation). */
static void b_window(void);
static int b_step(int *quit)
{
    uint32_t r = Q.r;
    const Hdr *h;
    uint32_t op;
    int rare;
    uint64_t t0 = 0;
    if (r == ld(&Q.pub)) return 0;
    h = (const Hdr *)(Q.ring + (r & Q.mask));
    op = h->op;
    if (Q.stress_on && Q.mode == 1) rnd_delay(&Q.stress_b);
    st32(&Q.b_op, op);
    __atomic_store_n(&Q.b_state, BS_EXEC, __ATOMIC_RELEASE);
    if (Q.fault_ms && op != OP_PAD && Q.b_steps + 1u == Q.fault_n) { uint32_t k; for (k = 0; k < Q.fault_ms; k += 10u) plat_sleep_us(10000); }   /* test: a stuck backend call */
    if (op == OP_PRESENT && Q.delay_us) plat_sleep_us(Q.delay_us);      /* task 6.27 test knob */
    rare = !(op == OP_PAD || op == OP_STATE || op == OP_UNI || op == OP_DRAW || op == OP_DRAW3D || op == OP_DRAWMESH || op == OP_TEXTAG);    /* the frequent commands are timed as a batch only */
    if (rare) t0 = plat_time_us();
    {
        int _sb = st_in(-1, op == OP_STATE ? ST_B_STATE : op == OP_UNI ? ST_B_UNI : op == OP_DRAW ? ST_B_DRAW : op == OP_DRAW3D ? ST_B_DRAW3D : op == OP_DRAWMESH ? ST_B_DRAWMESH : op == OP_PRESENT ? ST_B_PRESENT :
                        op == OP_BEGIN ? ST_B_BEGIN : op == OP_TEXC ? ST_B_TEXC : op == OP_TEXU ? ST_B_TEXU : (op == OP_TEXD || op == OP_TEXTAG) ? ST_B_TEXD : (op == OP_TGTC || op == OP_TGTD || op == OP_TGTTEX) ? ST_B_TGT :
                        op == OP_MESHC ? ST_B_MESHC : op == OP_MESHD ? ST_B_MESHD : (op == OP_SNAP || op == OP_SNAPV) ? ST_B_SNAP : op == OP_READ ? ST_B_READ : ST_B_CALL);
        if (op == OP_TEXC) { ST_COUNT(ST_C_BTEXC, 1); ST_INJECT(ST_INJ_BKTEX); }
        if (b_exec(h)) *quit = 1;
        st_out(_sb);
    }
    if (rare) Q.b_op_us[op] += plat_time_us() - t0;
    if (op != OP_PAD) { Q.b_steps++; __atomic_store_n(&Q.nexec, Q.b_steps, __ATOMIC_RELEASE); }
    __atomic_store_n(&Q.b_state, BS_RUN, __ATOMIC_RELEASE);
    b_tokens();
    if (op == OP_PRESENT) { inc32(&Q.b_frames); if (Q.b_frames % 200u == 0) b_window(); if (st_on) st_frame_end(); }
    r += h->size;
    __atomic_store_n(&Q.r, r, __ATOMIC_SEQ_CST);
    if (Q.mode == 1 && lds(&Q.space_wait) && __atomic_exchange_n(&Q.space_wait, 0, __ATOMIC_SEQ_CST)) plat_sem_post(Q.space);
    return 1;
}

/* task 6.27 (ZERO_STACKHW=1, default off): high-water mark of the backend thread's stack (96 KB below the entry frame painted at start, scanned at the end) */
static uint32_t *hw_lo; static uint32_t hw_words; static const char *hw_top;
static void __attribute__((noinline)) hw_paint(const char *top)
{
    volatile uint32_t m = 0;
    uint32_t *lo = (uint32_t *)(((uintptr_t)top - 96u * 1024u) & ~(uintptr_t)3), *p, *hi = (uint32_t *)((uintptr_t)&m - 1024u);
    for (p = lo; p < hi; p++) *p = 0x5ac35ac3u;
    hw_lo = lo; hw_words = (uint32_t)(hi - lo); hw_top = top;
}
static void b_main(void *arg)
{
    int quit = 0;
    (void)arg;
    char here;
    Q.b_sp = (uintptr_t)&here;
    if (getenv("ZERO_STACKHW") && atoi(getenv("ZERO_STACKHW"))) hw_paint(&here);
    if (st_on) st_thread_bounds(1, &here, BSTACK);          /* task 6.26 */
    if (hal_fp_init) hal_fp_init();
    st32(&Q.b_cpu, (uint32_t)cpu_now());
    Q.b_wall0 = plat_time_us();
    __atomic_store_n(&Q.b_state, BS_RUN, __ATOMIC_RELEASE);
    while (!quit) {
        uint64_t t0 = plat_time_us(), t1, tc0 = tc_on ? plat_clock() : 0;
        int n = 0;
        Q.b_t0 = t0;
        while (!quit && b_step(&quit)) n++;
        t1 = plat_time_us();
        if (tc_on && n) tc_bk(tc0, plat_clock());
        Q.b_busy_us += t1 - t0;
        if (quit) break;
        if (n) continue;
        __atomic_store_n(&Q.b_state, BS_IDLE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&Q.b_sleep, 1, __ATOMIC_SEQ_CST);
        if (Q.r != lds(&Q.pub)) {                 /* work arrived between the last check and the flag */
            if (!__atomic_exchange_n(&Q.b_sleep, 0, __ATOMIC_SEQ_CST)) { int _w = st_in(-1, ST_B_IDLE); plat_sem_wait(Q.items); st_out(_w); }   /* the producer cleared the flag and posted: take the post */
            continue;
        }
        { int _w = st_in(-1, ST_B_IDLE); plat_sem_wait(Q.items); st_out(_w); }
        Q.b_idle_us += plat_time_us() - t1;
    }
    if (hw_lo) {
        uint32_t i = 0;
        while (i < hw_words && hw_lo[i] == 0x5ac35ac3u) i++;
        plat_log("task 6.27 backend thread stack: peak %u bytes below the entry frame (painted %u bytes of the %u KiB stack%s)\n", (unsigned)(hw_top - (const char *)(hw_lo + i)), (unsigned)(hw_words * 4u), (unsigned)(BSTACK / 1024u), i == 0 ? "; PAINT FULLY OVERWRITTEN" : "");
    }
    __atomic_store_n(&Q.b_state, BS_DONE, __ATOMIC_RELEASE);
    b_ack();                                      /* OP_QUIT is synchronous */
}

/* ------------------------------------------------------------------ stage A: append */
static void pump_one_or_die(void)
{
    int q = 0;
    if (!b_step(&q)) { plat_log("bkq: lag simulation: the queue is empty but a wait cannot be satisfied\n"); abort(); }
}

static void q_kick(void);
static int st_open = -1;      /* task 6.26: the region of the command being written (stage A only) */
static uint8_t *q_alloc(uint32_t op, uint32_t payload)
{
    uint32_t size = a32((uint32_t)sizeof(Hdr) + payload), w = Q.w, off = w & Q.mask, pad = 0, need;
    Hdr *h;
    st_open = st_in(ST_R_BKENQ + (op == OP_TEXC || op == OP_TEXU || op == OP_TEXD || op == OP_TEXTAG ? ST_R_TEXCREATE - ST_R_BKENQ : op == OP_MESHC || op == OP_MESHD ? ST_R_MESHCREATE - ST_R_BKENQ : 0), -1);
    if (op == OP_MESHC) ST_COUNT(ST_C_MESHC, 1);
    if (off + size > Q.cap) pad = Q.cap - off;
    need = size + pad;
    for (;;) {
        if (Q.cap - (w - Q.r_seen) >= need) break;
        Q.r_seen = ld(&Q.r);
        if (Q.cap - (w - Q.r_seen) >= need) break;
        if (Q.mode == 2) { pump_one_or_die(); continue; }
        {
            uint64_t t0 = plat_time_us();
            inc32(&Q.full_waits);
            q_kick();
            a_set(AS_FULL, op);
            __atomic_store_n(&Q.space_wait, 1, __ATOMIC_SEQ_CST);
            Q.r_seen = lds(&Q.r);
            if (Q.cap - (w - Q.r_seen) < need) { int _w = st_in(ST_R_W_BKFULL, -1); plat_sem_wait(Q.space); st_out(_w); }
            a_set(AS_RUN, 0);
            Q.a_full_us += plat_time_us() - t0;
        }
    }
    if (pad) { h = (Hdr *)(Q.ring + off); h->op = OP_PAD; h->size = pad; w += pad; off = 0; }
    h = (Hdr *)(Q.ring + off);
    h->op = op; h->size = size;
    Q.pend_w = w + size;
    Q.pend_op = op; Q.pend_size = size; Q.pend_pos = off;
    Q.n_op[op]++; Q.by_op[op] += size;
    return (uint8_t *)(h + 1);
}

/* Task 6.17: waking the backend thread costs the producer a kernel call (about 5 to 10 us on the 3DS) and a context switch on the other core; with a backend thread that is faster than the render
 * thread (heavy rooms: 3.4 M against 11 M instructions) it slept after every one of the 480 to 1,400 commands per frame and was woken for each. The commands are published at once (a running
 * backend thread takes them), but a sleeping one is woken only by q_kick(): every kick_n commands (ZERO_BKKICK, default 32), 48 KiB of ring, a command that opens, closes or needs an answer, and
 * before the producer itself waits for anything. */
static int kick_op(uint32_t op) { return !(op == OP_STATE || op == OP_UNI || op == OP_DRAW || op == OP_DRAW3D || op == OP_DRAWMESH || op == OP_TEXTAG || op == OP_TEXD || op == OP_MESHD || op == OP_TGTD); }
static void q_kick(void)
{
    st32(&Q.k_cmds, 0); Q.k_bytes = 0;
    if (Q.mode == 1 && lds(&Q.b_sleep) && __atomic_exchange_n(&Q.b_sleep, 0, __ATOMIC_SEQ_CST)) { plat_sem_post(Q.items); st32(&Q.wakes, Q.wakes + 1u); }
}

static void q_commit(void)
{
    uint32_t used;
    Q.w = Q.pend_w;
    if (!(Q.ncommit & 7u)) Q.r_seen = ld(&Q.r);
    used = Q.w - Q.r_seen;
    if (used > Q.hw) Q.hw = used;
    if (used > Q.hw_win) Q.hw_win = used;
    {                                                  /* the history entry is complete before the position is published */
        uint32_t seq = Q.ncommit + 1u, *e = Q.hist[seq % HIST];
        st32(&e[1], Q.pend_op); st32(&e[2], Q.pend_size); st32(&e[3], Q.pend_pos); st32(&e[4], now_ms());
        __atomic_store_n(&e[0], seq, __ATOMIC_RELEASE);
        __atomic_store_n(&Q.ncommit, seq, __ATOMIC_RELEASE);
    }
    if (Q.stress_on && Q.mode == 1) rnd_delay(&Q.stress_a);
    __atomic_store_n(&Q.pub, Q.w, __ATOMIC_SEQ_CST);
    if (Q.mode == 1) {
        st32(&Q.k_cmds, Q.k_cmds + 1u); Q.k_bytes += Q.pend_size;
        if (kick_op(Q.pend_op) || Q.k_cmds >= Q.kick_n || Q.k_bytes >= 48u * 1024u) q_kick();
    }
    st_out(st_open); st_open = -1;
}

/* wait until stage B has executed everything published so far (including this call's own command) */
static void q_sync_wait(uint32_t kind)               /* kind: the op of the command that is waited for (statistics, state word) */
{
    uint64_t t0 = plat_time_us(), d;
    int _sw = st_in(ST_R_W_BKSYNC, -1);
    inc32(&Q.syncs);
    q_kick();
    a_set(AS_SYNC, kind);
    if (Q.mode == 2) { int q = 0; while (b_step(&q)) {} }
    else if (Q.to_ms && plat_sem_wait_ms) {
        if (!Q.dead && plat_sem_wait_ms(Q.ack, Q.to_ms)) { Q.dead = 1; plat_log("bkq: TIMEOUT: waited %u ms for the backend thread; it is declared dead (abandoned, not joined)\n", (unsigned)Q.to_ms); }
    } else plat_sem_wait(Q.ack);
    a_set(AS_RUN, 0);
    st_out(_sw);
    d = plat_time_us() - t0;
    Q.a_sync_us += d;
    Q.sync_n[kind]++; Q.sync_us[kind] += d;
}

static void q_wait_token(void)
{
    uint64_t t0 = plat_time_us();
    if (Q.mode == 2) {
        while (!Q.tok_avail) pump_one_or_die();
        Q.tok_avail--;
        return;
    }
    q_kick();
    a_set(AS_TOKEN, 0);
    { int _w = st_in(ST_R_W_TOKEN, -1); plat_sem_wait(Q.toks); st_out(_w); }
    a_set(AS_RUN, 0);
    if (plat_time_us() - t0 > 50u) { Q.tok_waits++; Q.a_tok_us += plat_time_us() - t0; }
}

/* ------------------------------------------------------------------ task 6.17: measurement, stall report */
static double msf(uint64_t us) { return (double)us / 1000.0; }

/* stage B, on its own thread, at every 200th present it executed: what it did since the previous window line */
static void b_window(void)
{
    if (Q.mode != 1) return;                     /* the lag simulation has no backend thread: no busy time to report */
    uint64_t now = plat_time_us(), wall = now - (Q.wb.started ? Q.wb.wall : Q.b_wall0), busy = Q.b_busy_us + (now - Q.b_t0) - Q.wb.busy, idle = Q.b_idle_us - Q.wb.bidle;
    uint64_t wait = bk_c3d_wait_us ? bk_c3d_wait_us() - Q.wb.bwait : 0, rare = 0, o[OP_N];
    uint32_t k;
    char l[480];
    int n;
    for (k = 1; k < OP_N; k++) { o[k] = Q.b_op_us[k] - Q.wb.bop[k]; rare += o[k]; }
    if (!wall) wall = 1;
    n = snprintf(l, sizeof l, "bkq B: frames %u..%u: wall %.0f ms, busy %.1f %% (%.0f ms; backend waits GPU/vblank/transfer %.0f ms; present %.0f, begin %.0f, texture %.0f, mesh %.0f, snapshot+read %.0f, other rare %.0f, state/uniform/draw/rest %.0f ms), "
                 "waiting for work %.1f %% (%.0f ms), %u commands, core %d\n",
                 (unsigned)Q.wb.frames + 1u, (unsigned)Q.b_frames, msf(wall), 100.0 * (double)busy / (double)wall, msf(busy), msf(wait), msf(o[OP_PRESENT]), msf(o[OP_BEGIN]), msf(o[OP_TEXC] + o[OP_TEXU] + o[OP_TEXD]),
                 msf(o[OP_MESHC] + o[OP_MESHD]), msf(o[OP_SNAP] + o[OP_SNAPV] + o[OP_READ]), msf(rare - o[OP_PRESENT] - o[OP_BEGIN] - o[OP_TEXC] - o[OP_TEXU] - o[OP_TEXD] - o[OP_MESHC] - o[OP_MESHD] - o[OP_SNAP] - o[OP_SNAPV] - o[OP_READ]),
                 msf(busy > rare ? busy - rare : 0), 100.0 * (double)idle / (double)wall, msf(idle), (unsigned)(Q.b_steps - Q.wb.steps), cpu_now());
    (void)n;
    plat_log("%s", l);
    Q.wb.started = 1; Q.wb.wall = now; Q.wb.busy = Q.b_busy_us + (now - Q.b_t0); Q.wb.bidle = Q.b_idle_us; Q.wb.bwait = bk_c3d_wait_us ? bk_c3d_wait_us() : 0; Q.wb.frames = Q.b_frames; Q.wb.steps = Q.b_steps;
    for (k = 1; k < OP_N; k++) Q.wb.bop[k] = Q.b_op_us[k];
}

/* stage A, at every 200th present: its waits in the queue since the previous line, the high-water mark of the window */
static void a_window(void)
{
    uint64_t now = plat_time_us(), wall, full, tok, sync = 0, hid = gfxq_render_idle_us ? gfxq_render_idle_us() : 0, waits;
    uint32_t k;
    char l[480], kinds[200];
    int n = 0;
    if (!Q.wa.started) {                                 /* the first present only sets the baseline (everything before it is the boot) */
        Q.wa.started = 1; Q.wa.wall = now; Q.wa.frames = Q.frames; Q.t_first = now; Q.a_idle0 = hid;
        return;
    }
    wall = now - Q.wa.wall; if (!wall) wall = 1;
    full = Q.a_full_us - Q.wa.full_us; tok = Q.a_tok_us - Q.wa.tok_us;
    kinds[0] = 0;
    for (k = 1; k < OP_N; k++) {
        uint64_t d = Q.sync_us[k] - Q.wa.sync_us[k];
        uint32_t c = Q.sync_n[k] - Q.wa.sync_n[k];
        sync += d;
        if (c && n < (int)sizeof kinds - 40) n += snprintf(kinds + n, sizeof kinds - (size_t)n, " %s %ux/%.1f", op_name[k], (unsigned)c, msf(d));
    }
    waits = full + tok + sync;
    snprintf(l, sizeof l, "bkq A: frames %u..%u: wall %.0f ms, busy %.1f %% (not in a queue wait, not waiting for the game thread), queue waits %.1f %% (ring %ux/%.1f ms, frame set %ux/%.1f ms, sync %.1f ms:%s), game-thread wait %.0f ms, "
             "ring high-water %u KiB, B wake-ups %u for %u commands, core %d\n", (unsigned)Q.wa.frames + 1u, (unsigned)Q.frames, msf(wall), 100.0 * (double)(wall > waits + (hid - Q.wa.idle) ? wall - waits - (hid - Q.wa.idle) : 0) / (double)wall,
             100.0 * (double)waits / (double)wall, (unsigned)(Q.full_waits - Q.wa.full_n), msf(full), (unsigned)(Q.tok_waits - Q.wa.tok_n), msf(tok), msf(sync), kinds[0] ? kinds : " none", msf(hid - Q.wa.idle),
             (unsigned)(Q.hw_win / 1024u), (unsigned)(Q.wakes - Q.wakes0), (unsigned)(Q.ncommit - Q.wa.steps), cpu_now());
    plat_log("%s", l);
    if (Q.snap_on) plat_log("bkq A snap: frames %u..%u: snapshots without a wait %u, with a wait %u (total since start: %u / %u), predictions wrong %u\n", (unsigned)Q.wa.frames + 1u, (unsigned)Q.frames, (unsigned)(Q.snap_async - Q.wa.snap_a), (unsigned)(Q.snap_sync - Q.wa.snap_s), (unsigned)Q.snap_async, (unsigned)Q.snap_sync, (unsigned)ld32(&Q.snap_mis));
    Q.wa.snap_a = Q.snap_async; Q.wa.snap_s = Q.snap_sync;
    Q.wakes0 = Q.wakes; Q.wa.steps = Q.ncommit;
    Q.wa.wall = now; Q.wa.full_us = Q.a_full_us; Q.wa.tok_us = Q.a_tok_us; Q.wa.full_n = Q.full_waits; Q.wa.tok_n = Q.tok_waits; Q.wa.frames = Q.frames; Q.wa.idle = hid; Q.hw_win = 0;
    for (k = 1; k < OP_N; k++) { Q.wa.sync_us[k] = Q.sync_us[k]; Q.wa.sync_n[k] = Q.sync_n[k]; }
    Q.a_cpu = (uint32_t)cpu_now();
}

/* The stall block: what each thread waits on, the queue positions, the last HIST commands. Called with the sample that did not change for stall_ms. */
static void stall_block(uint32_t now, uint32_t quiet_ms, int why)
{
    uint32_t as = ld32(&Q.a_state), aop = ld32(&Q.a_op), bs = ld32(&Q.b_state), bop = ld32(&Q.b_op), nc = ld32(&Q.ncommit), ne = ld32(&Q.nexec), pub = ld(&Q.pub), r = ld(&Q.r), k, from;
    char l[500];
    int n;
    inc32(&Q.stalls);
    plat_log("bkq: STALL: no progress for %.1f s (%s)\n", (double)quiet_ms / 1000.0, why == 1 ? "stage A is in a queue wait" : why == 2 ? "stage B is inside one command" : why == 3 ? "stage B is asleep with work in the queue" : "both stages idle: nothing published or executed (a movie, a load, or stage A is blocked outside the queue)");
    plat_log("bkq:   stage A (render thread): %s%s%s, for %u ms; commands published %u, frames presented %u, frame buffer sets begun %u\n", as_name[as < 4 ? as : 0], as == AS_SYNC ? ", op " : "", as == AS_SYNC ? op_name[aop < OP_N ? aop : 0] : "",
             as == AS_RUN ? 0u : (unsigned)(now - ld32(&Q.a_since_ms)), (unsigned)nc, (unsigned)ld32(&Q.frames), (unsigned)ld32(&Q.seq));
    plat_log("bkq:   stage B (backend thread): %s%s%s; commands executed %u, frames presented %u, frame buffer set tokens posted %u (core %d)\n", bs_name[bs < 5 ? bs : 0], bs == BS_EXEC ? " op " : "", bs == BS_EXEC ? op_name[bop < OP_N ? bop : 0] : "", (unsigned)ne,
             (unsigned)ld32(&Q.b_frames), (unsigned)ld32(&Q.tok_posted), (int)ld32(&Q.b_cpu));
    plat_log("bkq:   queue: published %u, consumed %u (%u bytes pending of %u), %u commands published but not executed; ring waits %u, sync %u\n", (unsigned)pub, (unsigned)r, (unsigned)(pub - r), (unsigned)Q.cap, (unsigned)(nc - ne), (unsigned)ld32(&Q.full_waits), (unsigned)ld32(&Q.syncs));
    {                                                  /* the command stage B is on (it may be older than the last 16 published) */
        const uint32_t *e = Q.hist[(ne + 1u) % HIST];
        if (ne + 1u <= nc && ld(&e[0]) == ne + 1u) plat_log("bkq:   stage B is on command #%u: %s %uB at ring position %u, published at t%u ms (%u commands before the last published one)\n", (unsigned)(ne + 1u), op_name[ld32(&e[1]) < OP_N ? ld32(&e[1]) : 0], (unsigned)ld32(&e[2]), (unsigned)ld32(&e[3]), (unsigned)ld32(&e[4]), (unsigned)(nc - ne - 1u));
        else if (ne + 1u <= nc) plat_log("bkq:   stage B is on command #%u, no longer in the history of %u (%u commands before the last published one)\n", (unsigned)(ne + 1u), (unsigned)HIST, (unsigned)(nc - ne - 1u));
    }
    from = nc > HIST_PRINT ? nc - HIST_PRINT + 1u : 1u;
    n = 0; l[0] = 0;
    for (k = from; k <= nc; k++) {
        const uint32_t *e = Q.hist[k % HIST];
        if (ld(&e[0]) != k) continue;
        n += snprintf(l + n, sizeof l - (size_t)n, " #%u %s %uB@%u t%u %s;", (unsigned)k, op_name[ld32(&e[1]) < OP_N ? ld32(&e[1]) : 0], (unsigned)ld32(&e[2]), (unsigned)ld32(&e[3]), (unsigned)ld32(&e[4]), k <= ne ? "done" : k == ne + 1u ? "NEXT" : "queued");
        if (n > 400 || k == nc) { plat_log("bkq:   last commands (oldest first; size, ring position, publish time ms):%s\n", l); n = 0; l[0] = 0; }
    }
}

/* Called every 100 ms by a watchdog thread (any thread but A and B). Cheap when nothing is wrong. */
void bkq_watch(void)
{
    uint32_t now, key[5], as, bs, pending, why = 0;
    if (!__atomic_load_n(&Q.mode, __ATOMIC_RELAXED) || ld32((uint32_t *)&Q.down) || !Q.used) return;
    now = now_ms();
    if (now - Q.w_last_ms < 100u) return;
    Q.w_last_ms = now;
    as = ld32(&Q.a_state); bs = ld32(&Q.b_state);
    key[0] = ld32(&Q.ncommit); key[1] = ld32(&Q.nexec); key[2] = ld32(&Q.a_wait_id); key[3] = as; key[4] = bs;
    if (memcmp(key, Q.w_key, sizeof key)) { memcpy(Q.w_key, key, sizeof key); Q.w_since_ms = now; Q.w_reported = 0; return; }
    if (Q.w_reported || now - Q.w_since_ms < Q.stall_ms) return;
    pending = ld(&Q.pub) != ld(&Q.r);
    why = as != AS_RUN ? 1 : bs == BS_EXEC ? 2 : (bs == BS_IDLE && pending && !ld32(&Q.k_cmds)) ? 3 : 4;      /* asleep with work: only when every command has been kicked (the others wait for their batch) */
    if (why == 4 && (!ld32(&Q.frames) || Q.stall_ms < 3000u || (bs == BS_IDLE && pending))) return;   /* nothing published for a while is only reported with the default limit and after the first frame (boot, movies and loads are quiet) */
    Q.w_reported = 1;
    stall_block(now, now - Q.w_since_ms, (int)why);
}

static void watch_main(void *arg)
{
    (void)arg;
    while (!ld32(&Q.watch_quit)) { plat_sleep_us(50000); bkq_watch(); }
}

/* ------------------------------------------------------------------ the backend.h entry points */
int bkq_active(void) { return Q.mode != 0; }

static void q_exit(void);

int bk_init(uint32_t out_w, uint32_t out_h)
{
    const char *e;
    uint32_t kib = 2048;
    uint8_t *mem;
    size_t tabs;
    int core = 3;
    memset(&Q, 0, sizeof Q);
    Q.mode = (e = getenv("ZERO_BKSPLIT")) ? atoi(e) : 0;
    if (Q.mode < 0 || Q.mode > 2) Q.mode = 0;
    if (!Q.mode) return bkr_init(out_w, out_h);
    if ((e = getenv("ZERO_BKDELAY_US")) && atoi(e) > 0) Q.delay_us = (uint32_t)atoi(e);
    if ((e = getenv("ZERO_BKRING")) && atoi(e) > 0) kib = (uint32_t)atoi(e);
    if ((e = getenv("ZERO_BKCORE"))) core = atoi(e);
    if ((e = getenv("ZERO_BKSTRESS")) && *e) { Q.stress_on = 1; Q.stress_a = (uint32_t)atoi(e) * 2654435761u + 1u; Q.stress_b = (uint32_t)atoi(e) * 40503u + 7u; }
    if ((e = getenv("ZERO_BKQ_LOG")) && *e) Q.logf = fopen(e, "w");
    Q.kick_n = (e = getenv("ZERO_BKKICK")) && atoi(e) > 0 ? (uint32_t)atoi(e) : 32u;
    Q.stall_ms = (e = getenv("ZERO_BKSTALL_MS")) && atoi(e) > 0 ? (uint32_t)atoi(e) : 3000u;
    if ((e = getenv("ZERO_BKFAULT"))) { unsigned fn = 0, fm = 0; if (sscanf(e, "%u:%u", &fn, &fm) == 2) { Q.fault_n = fn; Q.fault_ms = fm; } }
    Q.notoken = getenv("ZERO_BKQ_NOTOKEN") != 0;        /* negative test only: do not wait for a free frame buffer set */
    Q.pump_each = getenv("ZERO_BKPUMP") != 0;            /* mode 2: execute the queue at every present (the instruction-count replay attributes the backend's work to the tick that made it) */
    if (kib < 64) kib = 64;
    for (Q.cap = 64u * 1024u; Q.cap < kib * 1024u; Q.cap <<= 1) {}
    Q.mask = Q.cap - 1u; Q.cap_kib = Q.cap / 1024u; Q.b_core = (uint32_t)core;
    Q.nomesh = getenv("ZERO_C3D_NOMESH") != 0;       /* the c3d backend answers "no mesh" to every create then: known here without asking */
    tabs = (size_t)VMAX * 6u * 4u + (size_t)(MAXTGT + 2u) * 4u + VMAX;
    mem = (uint8_t *)(ALLOC_INJ("bkq.ring") ? 0 : malloc((size_t)Q.cap + tabs));
    if (!mem) { ALLOC_FAIL("bkq.ring", (size_t)Q.cap + tabs); plat_log("bkq: no memory for the %u KiB ring, split off\n", (unsigned)Q.cap_kib); Q.mode = 0; return bkr_init(out_w, out_h); }
    Q.ring = mem;
    Q.tmap = (uint32_t *)(mem + Q.cap); Q.mmap = Q.tmap + VMAX; Q.vfree_t = Q.mmap + VMAX; Q.vfree_m = Q.vfree_t + VMAX; Q.tnb = Q.vfree_m + VMAX; Q.ttex = Q.tnb + VMAX; Q.tfail = Q.ttex + MAXTGT + 2u; Q.vsnap = (uint8_t *)(Q.tfail + VMAX);
    memset(Q.tmap, 0, tabs);
    Q.vnext_t = Q.vnext_m = 1;
    if (Q.mode == 1) {
        Q.items = plat_sem_create(0); Q.space = plat_sem_create(0); Q.ack = plat_sem_create(0); Q.toks = plat_sem_create(0);
        if (!Q.items || !Q.space || !Q.ack || !Q.toks || !plat_thread_create_on || !(Q.thr = plat_thread_create_on(b_main, 0, BSTACK, core))) {
            plat_log("bkq: no backend thread (core %d), split off\n", core);
            free(mem); Q.mode = 0;
            return bkr_init(out_w, out_h);
        }
    }
    {
        uint8_t *p = q_alloc(OP_INIT, sizeof(W6));
        W6 w6 = { out_w, out_h, 0, 0, 0, 0 };
        memcpy(p, &w6, sizeof w6);
        q_commit();
        q_sync_wait(OP_INIT);
    }
    if (Q.init_ret) return Q.init_ret;
    {
        uint32_t k;
        for (k = 0; k < Q.nsets; k++) { if (Q.mode == 1) plat_sem_post(Q.toks); else Q.tok_avail++; }
    }
    Q.used = Q.mode;
    if (Q.mode && (e = getenv("ZERO_BKSNAP")) && atoi(e) > 0) {      /* task 7.17: off unless asked for; the backend must be able to promise (BkSnapCaps) */
        if (bkr_snap_caps(&Q.sc) && Q.sc.slots) { Q.snap_on = 1; plat_log("bkq: 7.17: snapshots without a wait (bksnap=1): up to %u alive, from %u presented frames on, slots %s, texture table %u (%u held by the backend)\n", (unsigned)Q.sc.slots, (unsigned)Q.sc.min_presents, Q.sc.cold_ok ? "always usable" : "after a first successful use", (unsigned)Q.sc.ntex, (unsigned)Q.sc.ntex_other); }
        else plat_log("bkq: 7.17: bksnap=1 ignored: the backend cannot promise the result of a snapshot\n");
    }
    Q.a_cpu = (uint32_t)cpu_now();
    if (Q.mode == 1 && getenv("ZERO_BKWATCH") && plat_thread_create_on) Q.wthr = plat_thread_create_on(watch_main, 0, 64u * 1024u, -1);      /* tests: the 3DS watchdog thread calls bkq_watch itself */
    atexit(q_exit);
    plat_log("bkq: backend thread %s, ring %u KiB, %u frame buffer sets, core %d asked for, stage A on core %d, stage B on core %d, stall report after %u ms%s%s\n", Q.mode == 1 ? "on" : "simulated", (unsigned)Q.cap_kib, (unsigned)Q.nsets,
             core, (int)Q.a_cpu, Q.mode == 1 ? (int)Q.b_cpu : (int)Q.a_cpu, (unsigned)Q.stall_ms, Q.stress_on ? ", stress" : "", Q.wthr ? ", watcher thread" : "");
    return 0;
}

static void q_stop(void)
{
    uint8_t *p;
    if (!Q.mode || Q.down) return;
    if (Q.wthr) { st32(&Q.watch_quit, 1); plat_thread_join(Q.wthr); Q.wthr = 0; }
    st32((uint32_t *)&Q.down, 1);
    Q.to_ms = 4000;
    if (Q.dead) plat_log("bkq: shutdown: backend thread already dead, not asked to quit\n");
    else {
        p = q_alloc(OP_QUIT, 8);
        memset(p, 0, 8);
        q_commit();
        if (Q.mode == 2) { int q = 0; while (b_step(&q)) {} }
        else {
            q_sync_wait(OP_QUIT);                  /* the QUIT is acknowledged (limited) */
            if (!Q.dead && (plat_thread_join_ms ? plat_thread_join_ms(Q.thr, Q.to_ms) : (plat_thread_join(Q.thr), 0))) { Q.dead = 1; plat_log("bkq: TIMEOUT: backend thread did not end within %u ms after QUIT; abandoned\n", (unsigned)Q.to_ms); }
        }
    }
    { const char *rp = bkq_report(), *e2; while (*rp) { char one[500]; size_t n2; e2 = strchr(rp, '\n'); n2 = e2 ? (size_t)(e2 - rp) : strlen(rp); if (n2 > sizeof one - 2) n2 = sizeof one - 2; memcpy(one, rp, n2); one[n2] = 0; plat_log("%s\n", one); rp += n2 + (e2 ? 1 : 0); } }
    if (Q.logf) { fclose(Q.logf); Q.logf = 0; }
    free(Q.ring); Q.ring = 0; Q.tmap = Q.mmap = Q.tnb = Q.ttex = Q.tfail = 0; Q.vsnap = 0;
    __atomic_store_n(&Q.mode, 0, __ATOMIC_RELAXED);   /* what still calls bk_* (clean-up at exit) goes to the backend directly: it is idle now */
}
static void q_exit(void) { if (!on_b()) q_stop(); }

void bk_shutdown(void)
{
    if (Q.mode && !on_b()) q_stop();               /* on the backend thread (plat_fatal there) nothing can be joined */
    if (Q.dead) { plat_log("bkq: backend thread dead: the backend is not shut down (it may still be using the GPU)\n"); return; }
    bkr_shutdown();
}
int bkq_is_dead(void) { return Q.dead; }

void bk_texture_tag(BkTexture t, const uint32_t *words, uint32_t n)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_texture_tag(t, words, n); return; }
    if (n > 8) n = 8;
    p = q_alloc(OP_TEXTAG, 8 + 32);
    w6.a = t; w6.b = n; memcpy(p, &w6, 8); memset(p + 8, 0, 32); memcpy(p + 8, words, n * 4);
    q_commit();
}

static uint32_t vid_get(uint32_t *freel, uint32_t *nf, uint32_t *next)
{
    if (*nf) return freel[--*nf];
    if (*next >= VMAX) return 0;
    return (*next)++;
}

/* pixels: `nb` bytes; copied into the ring when they fit a quarter of it, else read in place while stage A waits. op OP_TEXC (a = the new virtual id) or OP_TEXU (a = the handle). */
static void tex_cmd(uint32_t op, uint32_t a, uint32_t w, uint32_t h, uint32_t fmt, const void *pixels, uint32_t nb)
{
    uint32_t flags = pixels ? 1u : 0u, hdr = a32((uint32_t)(sizeof(W6) + sizeof(void *))), inl = pixels && nb <= Q.cap / 4u;
    uint8_t *p;
    W6 w6;
    if (inl) flags |= 2u;
    else if (pixels) flags |= 4u;
    p = q_alloc(op, hdr + (inl ? a32(nb) : 0u));
    w6.a = a; w6.b = w; w6.c = h; w6.d = fmt; w6.e = flags; w6.f = 0;
    memcpy(p, &w6, sizeof w6);
    memcpy(p + sizeof w6, &pixels, sizeof pixels);
    if (inl) wcopy(p + hdr, pixels, nb);
    Q.pix_bytes += pixels ? nb : 0u;
    q_commit();
    if (flags & 4u) { Q.oversize++; q_sync_wait(op); }
}

BkTexture bk_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels)
{
    uint32_t v;
    if (!Q.mode) return bkr_texture_create(w, h, fmt, pixels);
    v = vid_get(Q.vfree_t, &Q.nvf_t, &Q.vnext_t);
    if (!v) return 0;
    Q.tnb[v] = w * h * texel_bytes(fmt);
    st32(&Q.tfail[v], 0);
    tex_cmd(OP_TEXC, v, w, h, fmt, pixels, Q.tnb[v]);
    return v;
}

int bk_texture_failed(BkTexture t)
{
    return Q.mode && !(t & PASS) && t < VMAX && ld32(&Q.tfail[t]);
}

void bk_texture_update(BkTexture t, const void *pixels)
{
    if (!Q.mode) { bkr_texture_update(t, pixels); return; }
    tex_cmd(OP_TEXU, t, 0, 0, 0, pixels, t && !(t & PASS) && t < VMAX ? Q.tnb[t] : 0xffffffffu);   /* a handle stage A does not know: read in place, synchronously */
}

void bk_texture_destroy(BkTexture t)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_texture_destroy(t); return; }
    if (!t) return;
    p = q_alloc(OP_TEXD, sizeof(W6));
    memset(&w6, 0, sizeof w6); w6.a = t; memcpy(p, &w6, sizeof w6);
    q_commit();
    if (!(t & PASS) && t < VMAX) {
        if (Q.vsnap[t]) { Q.vsnap[t] = 0; Q.snap_live--; }              /* task 7.17: the slot is free for the requests behind this destroy */
        Q.vfree_t[Q.nvf_t++] = t;       /* later commands may reuse the id: stage B runs them after this destroy */
    }
}

BkTarget bk_target_create(uint32_t w, uint32_t h, uint32_t fmt)
{
    Res res;
    uint8_t *p;
    W6 w6;
    Res *rp = &res;
    if (!Q.mode) return bkr_target_create(w, h, fmt);
    res.val = 0;
    p = q_alloc(OP_TGTC, a32((uint32_t)(sizeof(W6) + sizeof rp)));
    memset(&w6, 0, sizeof w6); w6.a = w; w6.b = h; w6.c = fmt;
    memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, &rp, sizeof rp);
    q_commit();
    q_sync_wait(OP_TGTC);
    if (res.val && res.val < MAXTGT) Q.ttex[res.val] = 0;
    if (res.val) Q.tgt_total++;                                   /* task 7.17: an upper bound of the texture entries the targets hold (never lowered) */
    return res.val;
}

BkTexture bk_target_texture(BkTarget t)
{
    Res res;
    Res *rp = &res;
    uint8_t *p;
    W6 w6;
    uint32_t slot = t == 0 ? MAXTGT : t == BK_TARGET_PREV ? MAXTGT + 1u : t;
    if (!Q.mode) return bkr_target_texture(t);
    if (slot < MAXTGT + 2u && Q.ttex[slot]) return Q.ttex[slot];
    res.val = 0;
    p = q_alloc(OP_TGTTEX, a32((uint32_t)(sizeof(W6) + sizeof rp)));
    memset(&w6, 0, sizeof w6); w6.a = t;
    memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, &rp, sizeof rp);
    q_commit();
    q_sync_wait(OP_TGTTEX);
    if (!res.val) return 0;
    if (slot < MAXTGT + 2u) Q.ttex[slot] = res.val | PASS;
    return res.val | PASS;
}

void bk_target_destroy(BkTarget t)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_target_destroy(t); return; }
    p = q_alloc(OP_TGTD, sizeof(W6));
    memset(&w6, 0, sizeof w6); w6.a = t; memcpy(p, &w6, sizeof w6);
    q_commit();
    if (t && t < MAXTGT) Q.ttex[t] = 0;
}

void bk_frame_begin(BkFrameBuf *out, uint32_t frame)
{
    uint8_t *p;
    W6 w6;
    uint32_t set;
    if (!Q.mode) { bkr_frame_begin(out, frame); return; }
    if (!Q.notoken) q_wait_token();
    set = Q.seq % Q.nsets;
    inc32(&Q.seq);
    *out = Q.fb[set];
    Q.frame_no = frame;
    Q.a_infr = 1;                                                 /* task 7.17: the backend counts a present only when a begin came before it */
    p = q_alloc(OP_BEGIN, sizeof(W6));
    memset(&w6, 0, sizeof w6); w6.a = set; w6.b = frame; memcpy(p, &w6, sizeof w6);
    q_commit();
}

void bk_set_state(const BkState *s)
{
    uint8_t *p;
    if (!Q.mode) { bkr_set_state(s); return; }
    p = q_alloc(OP_STATE, a32((uint32_t)sizeof *s));
    memcpy(p, s, sizeof *s);
    q_commit();
}

void bk_set_uniforms(const void *block, uint32_t nbytes)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_set_uniforms(block, nbytes); return; }
    p = q_alloc(OP_UNI, 8u + a32(nbytes));
    memset(&w6, 0, 8); w6.a = nbytes; memcpy(p, &w6, 8);
    wcopy(p + 8, block, nbytes);
    q_commit();
}

void bk_draw(uint32_t first, uint32_t nidx)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_draw(first, nidx); return; }
    p = q_alloc(OP_DRAW, 8);
    w6.a = first; w6.b = nidx; memcpy(p, &w6, 8);
    q_commit();
}

void bk_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_draw3d(first, nidx, vtx3_off, nvtx); return; }
    p = q_alloc(OP_DRAW3D, 16);
    w6.a = first; w6.b = nidx; w6.c = vtx3_off; w6.d = nvtx; memcpy(p, &w6, 16);
    q_commit();
}

BkMesh bk_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx)
{
    uint32_t v, vb = nvtx * bk_vtx3_stride(family), ib = nidx * 2u, flags, hdr = a32((uint32_t)(sizeof(W6) + 2u * sizeof(void *))), inl;
    uint8_t *p;
    W6 w6;
    const void *vp[2];
    if (!Q.mode) return bkr_mesh_create(family, vtx, nvtx, idx, nidx);
    if (!vb || !nidx || Q.nomesh) return 0;
    v = vid_get(Q.vfree_m, &Q.nvf_m, &Q.vnext_m);
    if (!v) return 0;
    inl = a32(vb) + ib <= Q.cap / 4u;
    flags = inl ? 2u : 4u;
    p = q_alloc(OP_MESHC, hdr + (inl ? a32(vb) + a32(ib) : 0u));
    w6.a = v; w6.b = family; w6.c = nvtx; w6.d = nidx; w6.e = flags; w6.f = 0;
    vp[0] = vtx; vp[1] = idx;
    memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, vp, sizeof vp);
    if (inl) { wcopy(p + hdr, vtx, vb); wcopy(p + hdr + a32(vb), idx, ib); }
    Q.mesh_bytes += vb + ib;
    q_commit();
    if (!inl) { Q.oversize++; q_sync_wait(OP_MESHC); }
    return v;
}

void bk_mesh_destroy(BkMesh m)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_mesh_destroy(m); return; }
    if (!m || m >= VMAX) return;
    p = q_alloc(OP_MESHD, sizeof(W6));
    memset(&w6, 0, sizeof w6); w6.a = m; memcpy(p, &w6, sizeof w6);
    q_commit();
    Q.vfree_m[Q.nvf_m++] = m;
}

void bk_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx)
{
    uint8_t *p;
    W6 w6;
    if (!Q.mode) { bkr_draw3d_mesh(m, first_idx, nidx); return; }
    p = q_alloc(OP_DRAWMESH, 16);
    w6.a = m; w6.b = first_idx; w6.c = nidx; w6.d = 0; memcpy(p, &w6, 16);
    q_commit();
}

/* depth probes read lock-free state of the backend by design (backend.h: "the game uses it once per frame"; bk_c3d.c: "any thread") */
int bk_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out) { return bkr_read_depth(t, x, y, w, h, out); }

/* Task 7.17: why this snapshot cannot be promised (SR_NONE: it can). The tests are the promise of backend.h (BkSnapCaps); everything they use is known to stage A from the stream it has written. */
static uint32_t snap_why(BkTarget t)
{
    if (!Q.snap_on) return SR_CAPS;
    if (t != 0 && t != BK_TARGET_PREV) return SR_TGT;
    if (Q.dead || Q.down) return SR_DEAD;
    if (Q.snap_blind) return SR_BLIND;
    if (Q.a_pres < Q.sc.min_presents) return SR_PRES;
    if (Q.snap_live >= Q.sc.slots) return SR_SLOTS;
    if (!Q.sc.cold_ok && Q.snap_live + 1u > Q.snap_warm) return SR_COLD;
    if ((Q.vnext_t - 1u - Q.nvf_t) + Q.tgt_total + Q.sc.ntex_other >= Q.sc.ntex) return SR_TEX;
    return SR_NONE;
}

BkTexture bk_target_snapshot(BkTarget t)
{
    Res res;
    Res *rp = &res;
    uint8_t *p;
    W6 w6;
    uint32_t why, v;
    if (!Q.mode) return bkr_target_snapshot(t);
    if (!Q.snap_on) {                                            /* bksnap=0: as before task 7.17 */
        res.val = 0;
        p = q_alloc(OP_SNAP, a32((uint32_t)(sizeof(W6) + sizeof rp)));
        memset(&w6, 0, sizeof w6); w6.a = t;
        memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, &rp, sizeof rp);
        q_commit();
        q_sync_wait(OP_SNAP);
        return res.val ? (res.val | PASS) : 0;
    }
    why = snap_why(t);
    v = why == SR_BLIND || why == SR_DEAD ? 0u : vid_get(Q.vfree_t, &Q.nvf_t, &Q.vnext_t);
    if (!v && why != SR_DEAD) {                                  /* no virtual id: the old call, and from now on stage A does not know how many snapshots are alive */
        Q.snap_blind = 1; why = SR_BLIND;
    }
    if (!v) {
        Q.snap_why[why]++; Q.snap_sync++;
        res.val = 0;
        p = q_alloc(OP_SNAP, a32((uint32_t)(sizeof(W6) + sizeof rp)));
        memset(&w6, 0, sizeof w6); w6.a = t;
        memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, &rp, sizeof rp);
        q_commit();
        q_sync_wait(OP_SNAP);
        return res.val ? (res.val | PASS) : 0;                    /* not counted in snap_live: snap_blind keeps every later request on this path */
    }
    Q.tnb[v] = 0xffffffffu;                                      /* as the handle of a snapshot of the old path: an update would be read in place, synchronously */
    st32(&Q.tfail[v], 0);
    memset(&w6, 0, sizeof w6); w6.a = t; w6.b = v;
    if (why == SR_NONE) {                                        /* promised: nobody waits */
        w6.c = 1;
        p = q_alloc(OP_SNAPV, a32((uint32_t)sizeof(W6)));
        memcpy(p, &w6, sizeof w6);
        q_commit();
        Q.snap_async++;
        Q.vsnap[v] = 1; Q.snap_live++;
        return v;
    }
    res.val = 0;
    p = q_alloc(OP_SNAPV, a32((uint32_t)(sizeof(W6) + sizeof rp)));
    memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, &rp, sizeof rp);
    q_commit();
    q_sync_wait(OP_SNAPV);
    Q.snap_why[why]++; Q.snap_sync++;
    if (!res.val) { Q.vfree_t[Q.nvf_t++] = v; return 0; }       /* stage B has set the mapping to 0 */
    Q.vsnap[v] = 1; Q.snap_live++;
    if (Q.snap_live > Q.snap_warm) Q.snap_warm = Q.snap_live;     /* that many slots have been used successfully: they exist */
    return v;
}

void bkq_snap_stats(uint32_t out[12])
{
    uint32_t k;
    memset(out, 0, 12u * sizeof out[0]);
    out[0] = Q.snap_async; out[1] = Q.snap_sync;
    for (k = 1; k < SR_N && k + 1u < 10u; k++) out[1u + k] = Q.snap_why[k];
    out[10] = ld32(&Q.snap_mis); out[11] = Q.snap_on;
}

int bk_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out)
{
    Res res;
    void *vp[2];
    uint8_t *p;
    W6 w6;
    if (!Q.mode) return bkr_target_read(t, x, y, w, h, out);
    res.val = 0;
    vp[0] = out; vp[1] = &res;
    p = q_alloc(OP_READ, a32((uint32_t)(sizeof(W6) + sizeof vp)));
    w6.a = t; w6.b = x; w6.c = y; w6.d = w; w6.e = h; w6.f = 0;
    memcpy(p, &w6, sizeof w6); memcpy(p + sizeof w6, vp, sizeof vp);
    q_commit();
    q_sync_wait(OP_READ);
    return (int)res.val;
}

void bk_present(void)
{
    uint8_t *p;
    if (!Q.mode) { bkr_present(); return; }
    p = q_alloc(OP_PRESENT, 8);
    memset(p, 0, 8);
    q_commit();
    if (Q.a_infr) { Q.a_infr = 0; Q.a_pres++; }
    inc32(&Q.frames);
    if (Q.frames == 1u || Q.frames % 200u == 0u) a_window();
    if (Q.mode == 2 && Q.pump_each) { int q = 0; while (b_step(&q)) {} }
    if (Q.logf) {                                  /* per frame byte counts (sums of the per command counters since the previous present) */
        uint64_t n = 0, by = 0, k;
        for (k = 1; k < OP_N; k++) { n += Q.n_op[k]; by += Q.by_op[k]; }
        fprintf(Q.logf, "%u %llu %llu %llu %llu %llu %u\n", (unsigned)Q.frame_no, (unsigned long long)(n - Q.lg_n), (unsigned long long)(by - Q.lg_by), (unsigned long long)(Q.by_op[OP_UNI] - Q.lg_uni),
                (unsigned long long)(Q.pix_bytes - Q.lg_pix), (unsigned long long)(Q.mesh_bytes - Q.lg_mesh), (unsigned)(Q.hw / 1024u));
        Q.lg_n = n; Q.lg_by = by; Q.lg_uni = Q.by_op[OP_UNI]; Q.lg_pix = Q.pix_bytes; Q.lg_mesh = Q.mesh_bytes;
    }
}

void bkq_drain(void)
{
    uint8_t *p;
    if (!Q.mode || Q.down || on_b()) return;
    p = q_alloc(OP_FENCE, 8);
    memset(p, 0, 8);
    q_commit();
    q_sync_wait(OP_FENCE);
}

int bkq_drain_ms(uint32_t ms)
{
    int r;
    if (!Q.mode || Q.down || on_b()) return 0;
    if (Q.dead) return -1;
    Q.to_ms = ms;
    bkq_drain();
    Q.to_ms = 0;
    r = Q.dead ? -1 : 0;
    return r;
}

/* Task 6.38: cumulative microseconds for the bench csv, read by the render thread's sampler (another thread than the writer: the counters are plain 64-bit reads, a value may be one step old). 0 render thread
 * waits for a frame buffer set of the backend (stage A, token waits over 50 us), 1 backend thread busy (a batch still running counts up to now), 2 backend thread inside present calls (the pace wait). */
uint64_t bkq_stat_us(int which)
{
    if (Q.mode != 1) return 0;
    if (which == 0) return Q.a_tok_us;
    if (which == 2) return Q.b_op_us[OP_PRESENT];
    { uint32_t bs = ld32(&Q.b_state); uint64_t t0 = Q.b_t0; return Q.b_busy_us + ((bs == BS_RUN || bs == BS_EXEC) && t0 ? plat_time_us() - t0 : 0); }
}

void bk_gpu_idle(void)
{
    if (!Q.mode) { bkr_gpu_idle(); return; }
    bkq_call(bkr_gpu_idle);
    bkq_drain();
}

/* Task 7.11: bkr_suspend_flush on the backend thread (it owns citro3d with bksplit), asked from the game thread with the render thread parked. Both waits are bounded: the call's own
 * GPU wait is ms, the drain ms + 2000; a backend thread that does not answer is declared dead (bkq_drain_ms) and -1 is returned, nothing is run on a second thread then. */
static uint32_t susp_ms; static int susp_asleep; static volatile int susp_rc;
static void susp_call(void) { susp_rc = bkr_suspend_flush(susp_ms, susp_asleep); }
int bk_suspend_flush(uint32_t ms, int asleep)
{
    if (!Q.mode || Q.down) return bkr_suspend_flush(ms, asleep);
    if (Q.dead) return -1;
    susp_ms = ms; susp_asleep = asleep; susp_rc = -1;
    bkq_call(susp_call);
    if (bkq_drain_ms(ms + 2000u)) return -1;
    return susp_rc;
}

void bkq_call(void (*fn)(void))
{
    uint8_t *p;
    if (Q.dead) return;                            /* nobody runs it, and running it here would touch the GPU from a second thread */
    if (!Q.mode || Q.down) { fn(); return; }
    p = q_alloc(OP_CALL, sizeof fn);
    memcpy(p, &fn, sizeof fn);
    q_commit();
}

const char *bkq_report(void)
{
    static char buf[4200];
    int n = 0, k;
    uint64_t wall, kus = 0;
    uint32_t kn = 0;
    if (!Q.used) { buf[0] = 0; return buf; }
    n += snprintf(buf + n, sizeof buf - (size_t)n, "bkq: mode %d, ring %u KiB high-water %u KiB, %u frames, stall blocks %u, create failures: texture %u mesh %u, pixels %u KiB meshes %u KiB, stage A on core %d, stage B on core %d (asked %u)\n",
                  Q.used, (unsigned)Q.cap_kib, (unsigned)(Q.hw / 1024u), (unsigned)Q.frames, (unsigned)Q.stalls, (unsigned)Q.tex_fail, (unsigned)Q.mesh_fail, (unsigned)(Q.pix_bytes / 1024u), (unsigned)(Q.mesh_bytes / 1024u),
                  (int)Q.a_cpu, Q.used == 1 ? (int)Q.b_cpu : (int)Q.a_cpu, (unsigned)Q.b_core);
    wall = Q.wa.started ? Q.wa.wall - Q.t_first : 0;
    for (k = 1; k < OP_N; k++) { kn += Q.sync_n[k]; kus += Q.sync_us[k]; }
    n += snprintf(buf + n, sizeof buf - (size_t)n, "bkq totals A (render thread, since the first present, %.1f s counted by the 200 frame windows): waits in the queue: full ring %u x %.1f ms, frame buffer set %u x %.1f ms (waits over 50 us), synchronous %u x %.1f ms, oversize creates %u;",
                  (double)wall / 1e6, (unsigned)Q.full_waits, msf(Q.a_full_us), (unsigned)Q.tok_waits, msf(Q.a_tok_us), (unsigned)kn, msf(kus), (unsigned)Q.oversize);
    n += snprintf(buf + n, sizeof buf - (size_t)n, " backend thread woken %u times for %u commands (kick every %u commands);", (unsigned)Q.wakes, (unsigned)Q.ncommit, (unsigned)Q.kick_n);
    n += snprintf(buf + n, sizeof buf - (size_t)n, " synchronous by kind (count x ms):");
    for (k = 1; k < OP_N; k++) if (Q.sync_n[k]) n += snprintf(buf + n, sizeof buf - (size_t)n, " %s %ux/%.1f", op_name[k], (unsigned)Q.sync_n[k], msf(Q.sync_us[k]));
    n += snprintf(buf + n, sizeof buf - (size_t)n, "\n");
    n += snprintf(buf + n, sizeof buf - (size_t)n, "bkq totals B (backend thread): busy %.1f ms, waiting for work %.1f ms (%.1f %% busy), %u frames, %u commands; rare commands (ms):", msf(Q.b_busy_us), msf(Q.b_idle_us),
                  100.0 * (double)Q.b_busy_us / (double)(Q.b_busy_us + Q.b_idle_us + 1u), (unsigned)Q.b_frames, (unsigned)Q.b_steps);
    for (k = 1; k < OP_N; k++) if (Q.b_op_us[k] >= 1000u) n += snprintf(buf + n, sizeof buf - (size_t)n, " %s %.1f", op_name[k], msf(Q.b_op_us[k]));
    if (bk_c3d_wait_us) n += snprintf(buf + n, sizeof buf - (size_t)n, "; backend waits (GPU / vblank / transfers) %.1f ms", msf(bk_c3d_wait_us()));
    if (Q.snap_on) {
        n += snprintf(buf + n, sizeof buf - (size_t)n, "\nbkq snapshots (7.17, bksnap=1): %u without a wait, %u with a wait (", (unsigned)Q.snap_async, (unsigned)Q.snap_sync);
        for (k = 1; k < SR_N; k++) n += snprintf(buf + n, sizeof buf - (size_t)n, "%s%s %u", k > 1 ? ", " : "", sr_name[k], (unsigned)Q.snap_why[k]);
        n += snprintf(buf + n, sizeof buf - (size_t)n, "), predictions wrong %u%s", (unsigned)ld32(&Q.snap_mis), ld32(&Q.snap_mis) ? "  <<< BUG: the picture differs from bksnap=0" : "");
    }
    n += snprintf(buf + n, sizeof buf - (size_t)n, "\nbkq commands:");
    for (k = 1; k < OP_N && n < (int)sizeof buf - 64; k++)
        if (Q.n_op[k]) n += snprintf(buf + n, sizeof buf - (size_t)n, " %s %llu/%llu KiB", op_name[k], (unsigned long long)Q.n_op[k], (unsigned long long)(Q.by_op[k] / 1024u));
    return buf;
}
