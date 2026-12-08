/* Task 6.5: render thread hand-off. #included at the end of gfx_stream.c (it needs the parser statics; test programs that link
 * gfx_stream.c need no extra file). See docs/phase6/6.5-render-thread.md.
 *
 * Threads: the GAME thread runs the game, walks DMA chains (cheap, the registers are game-visible) and writes OPS into a record.
 * The RENDER thread runs everything that parses or draws: VIF1/GIF parser, GS model, sinks (trace, render core, backend).
 * A record holds the ops of one tick (ended by OP_TICK) or less (a readback ends it early). Records travel through a bounded
 * ring (GFXQ_SLOTS): the game blocks when none is free, so no op is ever dropped and the order is exactly the call order.
 *
 *   gfxq_mode 0  inline: every gfxq_x() calls the parser at once (the single-thread behaviour, bit for bit as before)
 *   gfxq_mode 1  render thread
 *   gfxq_mode 2  lag simulation, one thread: the records of tick N run when tick N+(slots-1) ends (the LATEST moment the real thread may
 *                read tick N's data), deterministic; used for the data-lifetime measurement and tests
 * Selected by ZERO_RTHREAD=0|1|2 (3DS run setting rthread=). ZERO_RTHREAD_VERIFY=1 keeps a copy of every part at the walk and
 * checks at the read that it is unchanged (any mode but 0). ZERO_LT_MEASURE=1 (mode 2) prints the lifetime tables at exit.
 * ZERO_RTHREAD_STRESS=<seed> random delays in both threads. ZERO_RTHREAD_SLOTS=<n> ring size (default 3, minimum 2). */
#include <stdio.h>
#include "platform.h"
#include "stall.h"            /* task 6.26 */
#include "tickclock.h"        /* task 6.73 */
#include "skin_kernels.h"      /* task 7.23: skin_bench */
#include "port_addr.h"       /* port_ee_spr: classification of scratchpad parts (lifetime measurement) */
extern __typeof__(port_ee_spr) port_ee_spr __attribute__((weak));
extern __typeof__(port_ee_ram) port_ee_ram __attribute__((weak));     /* test programs link without ee_ram.c */

extern __typeof__(plat_thread_create) plat_thread_create __attribute__((weak));
extern __typeof__(plat_thread_join) plat_thread_join __attribute__((weak));
extern __typeof__(plat_sem_create) plat_sem_create __attribute__((weak));
extern __typeof__(plat_sem_wait) plat_sem_wait __attribute__((weak));
extern __typeof__(plat_sem_post) plat_sem_post __attribute__((weak));
extern __typeof__(plat_sem_wait_ms) plat_sem_wait_ms __attribute__((weak));
extern __typeof__(plat_thread_join_ms) plat_thread_join_ms __attribute__((weak));
extern __typeof__(plat_sleep_us) plat_sleep_us __attribute__((weak));
extern void hal_fp_init(void) __attribute__((weak));
void gfx_native2_prealloc(void);                       /* task 6.23 (gfx_stream.c) */
void gfx_skin_setup(void);                             /* task 6.25 */
extern gu64 gfx_sk_cnt[16];
extern __typeof__(plat_thread_create_on_prio) plat_thread_create_on_prio __attribute__((weak));   /* task 6.71 */
extern __typeof__(plat_thread_create_on) plat_thread_create_on __attribute__((weak));
int port_ho_window(void) __attribute__((weak));

/* ---- task 6.71 (hoasync, ZERO_HOASYNC=1): the hand-off of the drawn chain on a worker thread (core 3).
 * The producer side of the render queue (rec_op, the ring, the classifier state qc_v / qc_g, the identity tables) belongs to ONE thread at a time. Normally the game thread. While jobs are
 * outstanding the worker owns it: every game-thread entry that touches it first calls HO_JOIN() (waits until the worker has finished everything handed to it). Jobs are whole gfxq_dma calls made
 * inside the main loop's FlushModel(1) of a tick that is drawn when the next build is dropped (devskip.c port_ho_window): the chain's source memory is not written again before the next vblank, where
 * gfxq_tick joins. Everything else is handed over on the game thread as before (after a join, so the order of the ops is the order of the calls). */
static int ho_on;                                   /* the worker exists and may be used */
static gu32 ho_sub;                                 /* game thread: jobs handed to the worker so far (absolute) */
static gu32 ho_done;                                /* atomic: jobs the worker has finished (absolute) */
static gu32 ho_want;                                /* atomic: 0, or the job count the game thread waits for */
static uintptr_t ho_wk_lo, ho_wk_hi;                /* stack bounds of the worker (empty until it runs): which thread am I */
static inline int ho_on_wk(void) { uintptr_t a = (uintptr_t)__builtin_frame_address(0); return a - ho_wk_lo < ho_wk_hi - ho_wk_lo; }
static void ho_join_slow(void);
static void ho_verify_window(gu32 tick);
static void ho_setup(void);
#define HO_JOIN() do { if (ho_on && !ho_on_wk() && __atomic_load_n(&ho_done, __ATOMIC_ACQUIRE) != ho_sub) ho_join_slow(); } while (0)
/* the game-thread profiler (gt_prof.h) is not thread safe and books the game thread only: the worker does not enter regions */
static inline int ho_gt_enter(int id) { return ho_on_wk() ? 0 : gt_enter(id); }
static inline void ho_gt_leave(int o) { if (!ho_on_wk()) gt_leave(o); }
#define gt_enter(id) ho_gt_enter(id)
#define gt_leave(o) ho_gt_leave(o)

int gfxq_mode;
int gfxq_readback_zero_ok = 1;
int gfxq_lt;                                   /* 1 while a lifetime note / verify is active (the readers test this) */
GfxQStats gfxq_stats;
void (*gfxq_tick_hook)(uint32_t tick, int when);
void (*gfxq_exit_hook)(void);
uint64_t gfxq_pre_exec_us;
gu64 gfxq_ho_cnt[3];

#define GFXQ_MAXSLOTS 8
enum { OP_DMA = 1, OP_FIFO, OP_VIF1_RESET, OP_GIF_RESET, OP_GSPRIV, OP_EVENT, OP_TICK, OP_READBACK, OP_RESET, OP_QUIT, OP_RBCHECK, OP_SYNC, OP_RBNODATA, OP_NATIVE, OP_NATIVE2, OP_NATIVE2RUN, OP_TEXID, OP_SRC };
enum { REC_PART = 0, REC_TICK = 1, REC_QUIT = 2 };

typedef struct { gu32 op, size; } OpHdr;
typedef struct { gu32 ch, mod, tte, nseg, nparts, total, start, shadow, ident; } DmaHdr;
typedef struct Rec {
    gu8 *b; gu32 n, cap, kind, tick;
    void **blk; gu32 nblk, cblk;               /* blocks owned by the record, freed when it has run */
    gu32 rend;                                 /* hand-off ring: q_rh when the record was handed over; the ring is released up to here when it has run */
} Rec;

static Rec q_slot[GFXQ_MAXSLOTS];
static int q_chk;                              /* ZERO_RT_CHKCOPY=1 (measurement): which copied bytes differ from their source when the render side runs the transfer */
static int q_nslots = 3, q_verify, q_measure, q_setup_done;
/* Task 6.14: the copies of parts live in ONE ring of q_ring_sz bytes, allocated once at start-up (ZERO_RTHREAD_ARENA_KB, run setting rarena=KiB). Records take space in the order they are
 * built and release it in the same order when the render side has run them (q_rt). A tick that needs more than is free hands over what it has and waits until the render thread has
 * released enough (not until it has drained everything); only a single transfer bigger than the whole ring is read in place with a full wait (counted: gfxq_stats.oversize). */
#define Q_RING_KB_DEFAULT 3072u
static gu32 q_ring_sz = Q_RING_KB_DEFAULT * 1024u;
static gu8 *q_ring;
static gu32 q_roff, q_rh;                       /* game thread: next write offset in the ring; bytes handed out so far (monotonic, wraps at 2^32, differences are exact) */
static gu32 q_rt;                               /* render thread (atomic): bytes released so far */
static int q_space_wait;                        /* atomic: the game waits on q_space for the next release */
static plat_sem_t q_space;
static gu32 q_tick_ring_hw;
static gu32 q_wr, q_rd;                         /* absolute record counters (slot = counter % q_nslots) */
static Rec *q_cur;
static plat_sem_t q_items, q_free, q_rb;
static plat_thread_t q_thread;
static volatile int q_rb_result;
static uint32_t q_stress;                       /* seed, 0 = off */
static gu32 q_lag = 2;                          /* mode 2: the records of tick N run when tick N+q_lag has ended (= record slots - 1) */
static gu32 q_game_tick;                        /* last tick submitted by the game */
static char q_select[64];
static int q_have_select;
static Rec *q_pend[64]; static gu32 q_npend;    /* mode 2: records waiting for the next tick end */
static uint64_t q_copy_acc, q_wait_acc;         /* game side, per tick */
static FILE *q_copylog, *q_biglog;               /* ZERO_RT_BIGLOG: one line per DMA transfer that needs >= ZERO_RT_BIGMIN bytes of copies, with its parts by 64 KB source region */
static gu32 q_bigmin = 65536;
static gu32 q_tick_copied, q_tick_inplace, q_tick_big, q_tick_flush;  /* + bytes of oversize transfers / arena flushes this tick */      /* bytes copied / left in place since the last tick marker */
static uint64_t q_r_exec_acc, q_r_idle_acc;     /* render side, per tick */

#define QT_MAX 20000u
static inline uint64_t q_now(void) { return plat_time_us(); }

/* Task 8.6: the game side's waits on the render thread are unbounded while the game runs (a stuck render thread is a hang, as before) but bounded once an exit or a suspend has started
 * (q_to_ms != 0): a wait that expires is logged once, marks the render thread dead (gfxq_dead: the platform must not touch the backend then) and every later wait returns at once. */
int gfxq_dead;                                  /* the render thread did not answer in time during shutdown / suspend: it is abandoned */
static volatile uint32_t q_to_ms;               /* 0: wait without limit */
static int q_down;                              /* gfx_rthread_shutdown has finished: nothing may be handed over any more */
static int q_hang;                              /* test only (ZERO_RTHREAD_HANG=1): the render thread stops answering at the first record it takes after the shutdown has started */
static void q_wait(plat_sem_t s, const char *what)
{
    if (!q_to_ms || !plat_sem_wait_ms) { plat_sem_wait(s); return; }
    if (gfxq_dead) return;
    if (plat_sem_wait_ms(s, q_to_ms)) {
        gfxq_dead = 1;
        plat_log("rthread: TIMEOUT: waited %u ms for %s; the render thread is declared dead (abandoned, not joined)\n", (unsigned)q_to_ms, what);
    }
}

static uint32_t q_rand(uint32_t *s) { uint32_t x = *s; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return *s = x; }
static uint32_t q_gs = 0x9e3779b9u, q_rs = 0x85ebca6bu;
static void q_stress_delay(uint32_t *s)
{
    uint32_t r;
    if (!q_stress)
        return;
    r = q_rand(s);
    if (plat_sleep_us) {
        if ((r & 63u) == 0) plat_sleep_us(1000u + (r >> 8) % 3000u);
        else if ((r & 7u) == 0) plat_sleep_us((r >> 8) % 300u);
    }
}

static gu32 q_delay_us, q_opdelay_us, q_delay_rs = 0x2545f491u;
static void q_delay_rec(void)                        /* render thread, before a record (test knob) */
{
    if (q_delay_us && plat_sleep_us) plat_sleep_us((q_rand(&q_delay_rs) % 3u) * q_delay_us);
}

/* ------------------------------------------------------------ lifetime tables (render side; verify and measure) */
typedef struct { const gu8 *p; gu32 n, addr, tag; const gu8 *sh; gu8 *cm; } VPart;      /* cm: per byte, 0 = not noted (VIF codes, tags), else category + 1 */
static VPart *vt; static gu32 vt_n, vt_cap, vt_base;

#define LT_OTHER LT_NCAT
static const char *const lt_catname[LT_NCAT + 1] = { "image (deferred, pointer kept)", "image (copied by the parser)", "GIF data (non-image, DMA/DIRECT)", "UNPACK FLG payload (in place)",
                                                     "UNPACK persistent payload (in place)", "UNPACK payload (copied by parser)", "UNPACK FLG payload skipped (tick not drawn)",
                                                     "other skipped words (MPG, SKIP)", "VIF codes / tags / not noted" };
static const char *const lt_idname[5] = { "REF/REFS/REFE (data elsewhere)", "CNT/NEXT/CALL/RET/END (inline)", "normal mode / FIFO", "scratchpad", "TTE tag half" };
typedef struct { gu32 key, cat; gu64 diff, tickcnt; gu32 last; } LtHist;
#define LH_N 8192u
static LtHist lh[LH_N];
static struct {
    gu64 rd[LT_NCAT + 1][5], df[LT_NCAT + 1][5];
    gu64 part_bytes, part_diff, ticks, ticks_with_diff, tick_diff_max, tick_diff_sum;
    gu64 ver_parts, ver_diff_bytes, ver_diff_parts;
    gu64 start_n, start_prev_same;
    gu32 tick_hist[12];
    gu64 imgflag[2][2];                               /* [recognised as image][byte is image data] bytes; and diff bytes in [..][..] below */
    gu64 imgflag_df[2][2];
    gu64 szh[20][2], szo[20][2];                      /* image data: bytes / diff bytes / parts by log2(part size) */
} lt;
static struct { gu64 ref, dif, nt, ref_inl; gu32 last, inl; } pg[8194];     /* 4 KB EE pages: bytes referenced / changed, ticks with a change */
static gu32 pgt[0x2000][2];
static gu32 st_prev[512], st_prev_n, st_cur[512], st_cur_n;

void gfxq_lt_note(const gu8 *p, gu32 n, gu32 cat)
{
    const VPart *v;
    if (!gfxq_lt || !n || !vt_n)
        return;
    v = &vt[vt_base + px.cur];
    if (v->cm && p >= v->p && p + n <= v->p + v->n)
        memset(v->cm + (p - v->p), (int)cat + 1, n);
}

static gu32 diff_bytes(const gu8 *a, const gu8 *b, gu32 n)
{
    gu32 i, d = 0;
    for (i = 0; i < n; i++)
        d += a[i] != b[i];
    return d;
}

static void lh_add(gu32 cat, gu32 addr, gu32 diff, gu32 tick)
{
    gu32 key = (addr >> 12) | (cat << 28), h = (key * 2654435761u) >> 19, k;
    for (k = 0; k < LH_N; k++) {
        LtHist *e = &lh[(h + k) % LH_N];
        if (!e->diff && !e->tickcnt) { e->key = key; e->cat = cat; }
        if (e->key == key && e->cat == cat) {
            e->diff += diff;
            if (e->last != tick) { e->tickcnt++; e->last = tick; }
            return;
        }
    }
}

static void vt_push(const GfxPart *p, const gu8 *sh)
{
    if (vt_n == vt_cap) {
        vt_cap = vt_cap ? vt_cap * 2 : 4096;
        vt = (VPart *)realloc(vt, vt_cap * sizeof *vt);
        if (!vt) ALLOC_DIE("gfx_rthread.vt_parts", vt_cap * sizeof *vt);   /* lifetime check / measure only */
    }
    vt[vt_n].p = p->p; vt[vt_n].n = p->n; vt[vt_n].addr = p->addr; vt[vt_n].sh = sh; vt[vt_n].tag = p->tte;
    vt[vt_n].cm = q_measure && sh ? (gu8 *)calloc(p->n ? p->n : 1, 1) : 0;
    if (q_measure && sh && !vt[vt_n].cm) ALLOC_DIE("gfx_rthread.vt_measure", p->n);
    vt_n++;
}

static gu32 lt_part_class(const VPart *v)
{
    if (!v->addr) return 4;
    { uintptr_t spr = (uintptr_t)&port_ee_spr[0], p = (uintptr_t)v->p;
      if (spr && p >= spr && p < spr + PORT_SPR_SIZE) return 3; }
    return (v->tag >> 4) & 3;
}

/* End of the tick's processing on the render thread: every byte of every part compared with the copy taken at the walk. */
static void lt_after_scan(gu32 tick)
{
    gu32 i, any = 0;
    gu64 tdiff = 0;
    for (i = 0; i < vt_n; i++) {
        VPart *v = &vt[i];
        gu32 d = 0, k, idc = lt_part_class(v), run_key = 0xffffffffu, run_n = 0, run_cat = 0;
        if (!v->sh)
            continue;
        lt.ver_parts++;
        lt.part_bytes += v->n;
        { gu32 q; for (q = 0; q < v->n; q += 1) { gu32 page = idc == 3 ? 8192u : ((v->addr + q) >> 12) & 0x1fffu; gu32 ch = q + 4096u < v->n ? 4096u : v->n - q; gu32 dd = diff_bytes(v->p + q, v->sh + q, ch);
            pg[page].ref += ch; pg[page].dif += dd; if (dd && pg[page].last != tick + 1) { pg[page].nt++; pg[page].last = tick + 1; } if (idc == 1) pg[page].ref_inl += ch; q += ch - 1; } }
        if (v->cm) {
            for (k = 0; k < v->n; k++) {
                gu32 c = v->cm[k] ? v->cm[k] - 1u : LT_OTHER;
                lt.rd[c][idc]++;
                { gu32 isimg = c == LT_IMG_BORROWED || c == LT_IMG_COPIED, fl = (v->tag >> 2) & 1; lt.imgflag[fl][isimg]++; lt.imgflag_df[fl][isimg] += v->p[k] != v->sh[k];
                  { gu32 b = 0, nn = v->n; while (nn > 1 && b < 19) { nn >>= 1; b++; } if (isimg) { lt.szh[b][0]++; lt.szh[b][1] += v->p[k] != v->sh[k]; } else if (c != LT_UNP_SKIP && c != LT_SKIPW) { lt.szo[b][0]++; lt.szo[b][1] += v->p[k] != v->sh[k]; } } }
                if (v->p[k] != v->sh[k]) {
                    gu32 key = ((v->addr + k) >> 12) | (c << 28);
                    lt.df[c][idc]++; d++;
                    if (key != run_key) { if (run_n) lh_add(run_cat, run_key & 0x0fffffffu ? (run_key & 0x0fffffffu) << 12 : 0, run_n, tick); run_key = key; run_cat = c; run_n = 0; }
                    run_n++;
                }
            }
            if (run_n) lh_add(run_cat, (run_key & 0x0fffffffu) << 12, run_n, tick);
            free(v->cm);
        } else {
            for (k = 0; k < v->n; k++)
                d += v->p[k] != v->sh[k];
        }
        if (d && v->n >= 8192 && getenv("ZERO_LT_DBG")) {
            gu32 f = 0; while (v->p[f] == v->sh[f]) f++;
            fprintf(stderr, "DBGBIG tick %u part EE %08x n=%u idc=%u: %u bytes differ, first at +%u (cat %u)\n", (unsigned)tick, (unsigned)v->addr, (unsigned)v->n, (unsigned)idc, (unsigned)d, (unsigned)f, v->cm ? (unsigned)v->cm[f] : 99u);
        }
        if (d) {
            lt.part_diff += d; lt.ver_diff_parts++; any = 1; tdiff += d;
            if (q_verify && lt.ver_diff_parts <= 8) {
                gu32 f = 0; while (f + 1 < v->n && v->p[f] == v->sh[f]) f++;     /* task 6.47: where the first difference is */
                plat_log("rthread VERIFY: tick %u: part at EE 0x%08x (%u bytes) changed by the game before the render thread finished the tick: %u bytes differ, first at +%u\n", (unsigned)tick, (unsigned)v->addr, (unsigned)v->n, (unsigned)d, (unsigned)f);
            }
        }
        free((void *)v->sh);
    }
    lt.ticks++;
    if (any) lt.ticks_with_diff++;
    lt.tick_diff_sum += tdiff;
    if (tdiff > lt.tick_diff_max) lt.tick_diff_max = tdiff;
    { gu32 b = 0, x = (gu32)(tdiff >> 10); while (x && b < 11) { x >>= 1; b++; } lt.tick_hist[b]++; }
    vt_n = 0; vt_base = 0;
    memcpy(st_prev, st_cur, st_cur_n * sizeof st_cur[0]); st_prev_n = st_cur_n; st_cur_n = 0;
}

/* A drain (OP_SYNC / flush) has made the render side run every DMA op handed over so far: static parts (bit 6) are not kept by the parser past their transfer, so a writer that drained may change
 * them for the rest of the tick; their end-of-tick comparison is dropped (the comparison at the DMA op itself stays). */
static void vt_retire(int all)           /* all: image parts too (task 6.46: nothing is kept by the render side any more, see OP_READBACK) */
{
    gu32 i;
    for (i = 0; i < vt_n; i++)
        if ((all || (vt[i].tag & 0x40u)) && vt[i].sh) { free((void *)vt[i].sh); vt[i].sh = 0; free(vt[i].cm); vt[i].cm = 0; }
}

static void lt_report(void)
{
    gu32 i, k, j, idc;
    LtHist *top[24];
    unsigned nt = 0;
    double T = (double)(lt.ticks ? lt.ticks : 1);
    plat_log("LTREPORT ticks=%llu ticks_with_changed_part_bytes=%llu\n", (unsigned long long)lt.ticks, (unsigned long long)lt.ticks_with_diff);
    plat_log("LTREPORT parts: %.1f KB/tick referenced by DMA parts; changed by the game before the end of the next tick: %.3f KB/tick (%llu bytes total); per tick changed bytes: max %.1f KB, histogram (log2 KB buckets 0,<1,<2,<4..): ",
             (double)lt.part_bytes / 1024.0 / T, (double)lt.part_diff / 1024.0 / T, (unsigned long long)lt.part_diff, (double)lt.tick_diff_max / 1024.0);
    for (i = 0; i < 12; i++) plat_log(" %u", (unsigned)lt.tick_hist[i]);
    plat_log("\n");
    for (i = 0; i <= LT_NCAT; i++) {
        gu64 r = 0, d = 0;
        for (idc = 0; idc < 5; idc++) { r += lt.rd[i][idc]; d += lt.df[i][idc]; }
        plat_log("LTREPORT cat %-46s read %9.2f KB/tick, at risk %9.4f KB/tick (%llu bytes)\n", lt_catname[i], (double)r / 1024.0 / T, (double)d / 1024.0 / T, (unsigned long long)d);
        for (idc = 0; idc < 5; idc++)
            if (lt.rd[i][idc])
                plat_log("LTREPORT     in %-34s read %9.2f KB/tick, at risk %9.4f KB/tick\n", lt_idname[idc], (double)lt.rd[i][idc] / 1024.0 / T, (double)lt.df[i][idc] / 1024.0 / T);
    }
    plat_log("LTREPORT policy 1 split: read in place (REF-type parts >= 8 KB): %.2f KB/tick image data (at risk %.4f), %.2f KB/tick other bytes (at risk %.4f); COPIED: %.2f KB/tick image data (at risk %.4f), %.2f KB/tick other bytes\n",
             (double)lt.imgflag[1][1] / 1024.0 / T, (double)lt.imgflag_df[1][1] / 1024.0 / T, (double)lt.imgflag[1][0] / 1024.0 / T, (double)lt.imgflag_df[1][0] / 1024.0 / T,
             (double)lt.imgflag[0][1] / 1024.0 / T, (double)lt.imgflag_df[0][1] / 1024.0 / T, (double)lt.imgflag[0][0] / 1024.0 / T);
    for (i = 0; i < 20; i++)
        if (lt.szh[i][0] || lt.szo[i][0])
            plat_log("LTREPORT parts of %7u..%7u bytes: image data %9.3f KB/tick (at risk %8.4f), other data read by the parser %9.3f KB/tick (at risk %8.4f)\n", 1u << i, (2u << i) - 1, (double)lt.szh[i][0] / 1024.0 / T,
                     (double)lt.szh[i][1] / 1024.0 / T, (double)lt.szo[i][0] / 1024.0 / T, (double)lt.szo[i][1] / 1024.0 / T);
    plat_log("LTREPORT dma starts: %llu transfers, %llu (%.1f %%) start at an address that also started a transfer in the previous tick\n", (unsigned long long)lt.start_n,
             (unsigned long long)lt.start_prev_same, 100.0 * (double)lt.start_prev_same / (double)(lt.start_n ? lt.start_n : 1));
    for (k = 0; k < LH_N; k++) {                      /* top regions by changed bytes */
        LtHist *e = &lh[k];
        if (!e->diff)
            continue;
        for (j = 0; j < nt && top[j]->diff >= e->diff; j++) {}
        if (j >= 24)
            continue;
        if (nt < 24) nt++;
        memmove(&top[j + 1], &top[j], (nt - j - 1) * sizeof top[0]);
        top[j] = e;
    }
    for (i = 0; i < nt; i++)
        plat_log("LTREPORT changed region EE 0x%08x..+4K cat %-40s bytes %10llu in %5llu ticks\n", (unsigned)((top[i]->key & 0x0fffffffu) << 12), lt_catname[top[i]->cat],
                 (unsigned long long)top[i]->diff, (unsigned long long)top[i]->tickcnt);
    for (i = 0; i < 8194; i++)
        if (pg[i].ref)
            plat_log("PGREPORT page %05x ref %9.3f KB/tick inline %9.3f dif %9.4f KB/tick ticks_with_dif %llu\n", (unsigned)i, (double)pg[i].ref / 1024.0 / T, (double)pg[i].ref_inl / 1024.0 / T, (double)pg[i].dif / 1024.0 / T, (unsigned long long)pg[i].nt);
    plat_log("LTREPORT verify: %llu parts checked, %llu parts differed (%llu bytes)\n", (unsigned long long)lt.ver_parts, (unsigned long long)lt.ver_diff_parts, (unsigned long long)lt.part_diff);
}

/* ------------------------------------------------------------ record building (game thread) */
static void rec_grow(Rec *r, gu32 need)
{
    if (r->n + need <= r->cap)
        return;
    r->cap = r->cap ? r->cap * 2 : 65536;
    while (r->n + need > r->cap)
        r->cap *= 2;
    r->b = (gu8 *)realloc(r->b, r->cap);
    if (!r->b)
        plat_fatal("gfx: out of memory (render queue)");
}

#ifdef PORT_GFX_DIAG
static gu32 q_src_hand;                         /* task 6.65: source id of the part the hand-off is working on; OP_SRC in the stream tells the render thread */
#define Q_SRC_HAND(pt) do { q_src_hand = ((pt)->tte >> 8) & 0x1ffu; } while (0)
static void *rec_op_raw(gu32 op, gu32 payload);
static void *rec_op(gu32 op, gu32 payload)
{
    if (gfx_src_on && op != OP_TICK && op != OP_SRC) { gu32 *m = (gu32 *)rec_op_raw(OP_SRC, 8); m[0] = q_src_hand; m[1] = 0; }
    return rec_op_raw(op, payload);
}
static void *rec_op_raw(gu32 op, gu32 payload)
#else
#define Q_SRC_HAND(pt) ((void)0)
static void *rec_op(gu32 op, gu32 payload)
#endif
{
    Rec *r;
    gu32 sz = 8u + ((payload + 7u) & ~7u);
    OpHdr *h;
    HO_JOIN();
    r = q_cur;
    gfxq_ho_cnt[1]++; gfxq_ho_cnt[2] += sz;
    rec_grow(r, sz);
    h = (OpHdr *)(r->b + r->n);
    h->op = op; h->size = sz;
    r->n += sz;
    return h + 1;
}

static void rec_own(Rec *r, void *blk)
{
    if (r->nblk == r->cblk) {
        r->cblk = r->cblk ? r->cblk * 2 : 64;
        r->blk = (void **)realloc(r->blk, r->cblk * sizeof(void *));
        if (!r->blk) ALLOC_DIE("gfx_rthread.rec_blocks", r->cblk * sizeof(void *));
    }
    r->blk[r->nblk++] = blk;
}

static void rec_reset(Rec *r)
{
    gu32 i;
    for (i = 0; i < r->nblk; i++)
        free(r->blk[i]);
    r->nblk = 0; r->n = 0; r->kind = REC_PART;
}


/* ------------------------------------------------------------ copy check (ZERO_RT_CHKCOPY, measurement only): per 4 KB source page, bytes of copied parts and bytes that changed since the walk */
typedef struct { gu32 page, nt, last; gu64 ref, dif; } ChkPg;
#define CK_N 65536u
static ChkPg ck[CK_N];
static gu64 ck_parts, ck_bytes, ck_dif_bytes, ck_dif_parts;
static gu32 ck_tick;
static gu64 ck_hn[2][20], ck_hb[2][20];            /* copied parts by log2(size): [in the game's load range / elsewhere] count, bytes */
static ChkPg *ck_get(gu32 page)
{
    gu32 h = (page * 2654435761u) >> 16, k;
    for (k = 0; k < CK_N; k++) { ChkPg *e = &ck[(h + k) % CK_N]; if (!e->ref && !e->page) { e->page = page; return e; } if (e->page == page) return e; }
    return &ck[0];
}
static void chk_note(const DmaHdr *d, const GfxPart *parts, const gu8 *const *orig)
{
    gu32 i;
    for (i = 0; i < d->nparts; i++) {
        gu32 q;
        if (!orig[i]) continue;
        ck_parts++; ck_bytes += parts[i].n;
        { gu32 b = 0, nn = parts[i].n, ld = parts[i].addr - 0x0931a000u - 0x7e0000u < 0x1820000u; while (nn > 1 && b < 19) { nn >>= 1; b++; } ck_hn[ld][b]++; ck_hb[ld][b] += parts[i].n; }
        for (q = 0; q < parts[i].n; ) {
            gu32 a = parts[i].addr + q, ch = 4096u - (a & 4095u), dd;
            ChkPg *e;
            if (ch > parts[i].n - q) ch = parts[i].n - q;
            dd = diff_bytes(orig[i] + q, parts[i].p + q, ch);
            e = ck_get(a >> 12);
            e->ref += ch; e->dif += dd;
            if (dd) { static gu32 nev; if (a - 0x0931a000u - 0x7e0000u < 0x1820000u && nev++ < 60) { gu32 f = 0; while (orig[i][q + f] == parts[i].p[q + f]) f++; plat_log("CHKEVENT tick %u start %08x part EE %08x n %u page %08x diff %u of %u first at %08x\n", (unsigned)ck_tick, (unsigned)d->start, (unsigned)parts[i].addr, (unsigned)parts[i].n, (unsigned)a, (unsigned)dd, (unsigned)ch, (unsigned)(a + f)); }
                ck_dif_bytes += dd; if (e->last != ck_tick + 1) { e->nt++; e->last = ck_tick + 1; } }
            q += ch;
        }
    }
}
static void chk_report(void)
{
    gu32 i, np = 0, npd = 0; gu64 refd = 0, refs = 0;
    for (i = 0; i < CK_N; i++) if (ck[i].ref) { np++; if (ck[i].dif) { npd++; refd += ck[i].ref; } else refs += ck[i].ref; }
    plat_log("CHKREPORT copied parts compared at run time: %llu parts, %llu bytes; %llu bytes differ from the source; %u pages seen, %u pages ever changed (%llu bytes referenced on them), %u pages never changed (%llu bytes referenced)\n",
             (unsigned long long)ck_parts, (unsigned long long)ck_bytes, (unsigned long long)ck_dif_bytes, np, npd, (unsigned long long)refd, np - npd, (unsigned long long)refs);
    for (i = 0; i < 20; i++) if (ck_hn[0][i] || ck_hn[1][i])
        plat_log("CHKSIZE %7u..%7u: load range %9llu parts %12llu bytes; elsewhere %9llu parts %12llu bytes\n", 1u << i, (2u << i) - 1, (unsigned long long)ck_hn[1][i], (unsigned long long)ck_hb[1][i], (unsigned long long)ck_hn[0][i], (unsigned long long)ck_hb[0][i]);
    for (i = 0; i < CK_N; i++) if (ck[i].ref)
        plat_log("CHKPAGE %08x ref %llu dif %llu ticks_with_dif %u\n", (unsigned)(ck[i].page << 12), (unsigned long long)ck[i].ref, (unsigned long long)ck[i].dif, (unsigned)ck[i].nt);
}

/* Task 6.17: the render thread's time spent waiting for the game thread's records so far (called on the render thread, from bkq.c's window lines; weak there) */
uint64_t gfxq_render_idle_us(void) { return gfxq_stats.r_idle_total + q_r_idle_acc; }

/* ------------------------------------------------------------ render side: run one record */
static void exec_rec(Rec *r);
static void exec_reset(void);
static void sk_note_done(gu32 tick);                 /* task 6.25 */

static void tick_stats_render(gu32 tick)
{
    if (!gfxq_stats.r_exec_us)
        return;
    if (tick < QT_MAX) {
        gfxq_stats.r_exec_us[tick] = (uint32_t)q_r_exec_acc;
        gfxq_stats.r_idle_us[tick] = (uint32_t)q_r_idle_acc;
        gfxq_stats.r_present_us[tick] = 0;
    }
    gfxq_stats.r_exec_total += q_r_exec_acc; gfxq_stats.r_idle_total += q_r_idle_acc;
    q_r_exec_acc = q_r_idle_acc = 0;
}

static void exec_n2_rec(const gu32 *w)      /* one native batch record on the render side (task 6.23; with the lifetime check of the memory a draw record points to) */
{
    if (gfxq_lt && (w[0] & 0xffu) == N2_DRAW) {     /* lifetime check of the memory a draw record points to (mesh packet; vertex list / vertex prim): the shadows taken when the record was made, compared now and at the end of the tick */
        GfxPart np[2];
        const gu8 *sh[2];
        gu32 k, gather = N2D_FORM(w) == N2_F_GATHER;
        np[0].p = (const gu8 *)(uintptr_t)(w[1] & ~15u); np[0].n = N2D_MESHQ(w) * 16u; np[0].addr = w[1]; np[0].tte = 0x48u;
        np[1].p = (const gu8 *)(uintptr_t)(w[3] & ~15u); np[1].n = gather ? 48u + 8u * N2D_VNUM(w) : N2D_VNQ(w) * 16u; np[1].addr = w[3]; np[1].tte = 0x48u;
        sh[0] = (const gu8 *)(uintptr_t)w[6]; sh[1] = (const gu8 *)(uintptr_t)w[7];
        vt_base = vt_n;
        for (k = 0; k < 2; k++) {
            gu32 dd = sh[k] && np[k].n ? diff_bytes(np[k].p, sh[k], np[k].n) : 0;
            if (dd) { static gu32 nrep; lt.ver_diff_bytes += dd; if (q_verify && nrep++ < 8) plat_log("rthread VERIFY: native2 record at read time: part EE 0x%08x differs (%u bytes)\n", (unsigned)np[k].addr, (unsigned)dd); }
            vt_push(&np[k], sh[k]);
        }
    }
    gfx_native2_exec(w);
}

/* task 6.24: a texture upload packet this render side has seen in this identity epoch, parsed from the game's memory in place (static data); its uploads carry the epoch. w: [0] EE address, [1] bytes,
 * [2] epoch, [3] part flags (the packet kind byte of mprof) */
static void exec_texid(const gu32 *w)
{
    static const gu8 nops[8];
    GfxPart tp[2];
    gu32 sg[1];
    GfxDma dm;
    if (gfx_texid_fast(w)) {                   /* task 6.98: the remembered header of this source and epoch */
        gfx_texid_cnt[5]++;
        if (mp_on) { mp_r[MPRV_UP + MPU_ID]++; mp_r[MPRV_UP + MPU_IDB] += w[1]; }
        return;
    }
    tp[0].p = nops; tp[0].n = 8; tp[0].addr = 0; tp[0].tte = 1u | (w[3] & 0x1ff00u);
    tp[1].p = GFX_ADDR(w[0]); tp[1].n = w[1]; tp[1].addr = w[0]; tp[1].tte = w[3] & 0x1ff00u;
    sg[0] = w[1] / 16u | 0x30000000u | GFX_TAG_TEXID;
    memset(&dm, 0, sizeof dm);
    dm.ch = 1; dm.mod = 1; dm.tte = 1; dm.nseg = 1; dm.segs = sg; dm.parts = tp; dm.nparts = 2; dm.total = w[1] + 8u; dm.start = 0; dm.ident = w[2];
    gfx_texid_cnt[5]++;
    if (mp_on) { mp_r[MPRV_UP + MPU_ID]++; mp_r[MPRV_UP + MPU_IDB] += w[1]; }
    gfx_dma_exec(&dm);
}

static void exec_rec(Rec *r)
{
    gu32 o = 0;
    uint64_t t0 = gfxq_mode == 1 ? q_now() : 0, tc_t0 = tc_on ? plat_clock() : 0;
    gu32 nop = 0;
    if (gfxq_mode == 1) q_delay_rec(); SP_REC(1);
    while (o < r->n) {
        const OpHdr *h = (const OpHdr *)(r->b + o);
        const gu8 *pl = (const gu8 *)(h + 1);
        int _sr;
        if (gfxq_mode == 1)
            q_stress_delay(&q_rs);
        if (q_opdelay_us && gfxq_mode == 1 && (++nop & 3u) == 0 && plat_sleep_us) plat_sleep_us(q_opdelay_us);
        _sr = st_in(h->op == OP_DMA ? ST_R_REC_DMA : h->op == OP_NATIVE ? ST_R_REC_NAT : (h->op == OP_NATIVE2 || h->op == OP_NATIVE2RUN) ? ST_R_REC_N2 : h->op == OP_TEXID ? ST_R_REC_TEXID :
                    (h->op == OP_FIFO || h->op == OP_VIF1_RESET || h->op == OP_GIF_RESET || h->op == OP_GSPRIV || h->op == OP_EVENT) ? ST_R_REC_FIFO : h->op == OP_TICK ? ST_R_REC_TICK :
                    (h->op == OP_READBACK || h->op == OP_RBCHECK || h->op == OP_RBNODATA) ? ST_R_REC_RB : ST_R_REC_SYNC, -1);
        switch (h->op) {
        case OP_DMA: {
            const DmaHdr *d = (const DmaHdr *)pl;
            const gu32 *segs = (const gu32 *)(d + 1);
            const GfxPart *parts = (const GfxPart *)((const gu8 *)segs + ((d->nseg * 4u + 7u) & ~7u));
            const gu8 *const *shadow = (const gu8 *const *)(parts + d->nparts);
            GfxDma dm;
            gu32 i;
            dm.ch = d->ch; dm.mod = d->mod; dm.tte = d->tte; dm.nseg = d->nseg; dm.nparts = d->nparts; dm.total = d->total; dm.start = d->start;
            dm.segs = segs; dm.parts = parts; dm.nnative = dm.ntex = 0; dm.ident = d->ident;
            if (gfxq_lt) {
                vt_base = vt_n;
                for (i = 0; i < d->nparts; i++) {
                    gu32 dd = 0;
                    if ((d->shadow & 1) && shadow[i] && parts[i].n)
                        dd = diff_bytes(parts[i].p, shadow[i], parts[i].n);
                    if ((d->shadow & 1) && dd) { static gu32 nrep; lt.ver_diff_bytes += dd; if (q_verify && nrep++ < 8) plat_log("rthread VERIFY: DMA op at read time: part EE 0x%08x differs (%u bytes)\n", (unsigned)parts[i].addr, (unsigned)dd); }
                    vt_push(&parts[i], (d->shadow & 1) ? shadow[i] : 0);        /* shadow NULL: copied part, not watched */
                }
                if (d->start) {
                    gu32 k, same = 0;
                    lt.start_n++;
                    for (k = 0; k < st_prev_n; k++)
                        if (st_prev[k] == d->start) { same = 1; break; }
                    lt.start_prev_same += same;
                    if (st_cur_n < 512) st_cur[st_cur_n++] = d->start;
                }
            }
            if (d->shadow & 2) chk_note(d, parts, (const gu8 *const *)(shadow + ((d->shadow & 1) ? d->nparts : 0)));
            gfx_dma_exec(&dm);
            break;
        }
        case OP_NATIVE: {                                   /* task 6.21: a native draw record (gfx_internal.h NativeRec), in the order of the packets it stands for */
            const gu32 *w = (const gu32 *)pl;
            GfxPart np[3];
            gfx_native_parts(w, np);
            np[0].tte |= 0x48u; np[1].tte |= 0x48u;          /* static data read in place, as an ordinary part (bit 6: a writer that drained may rewrite it later in the tick; bit 3: the parser keeps no pointer into it) */
            if (gfxq_lt) {                                  /* lifetime check of the memory the record points to: the shadow taken when the record was made, compared now and at the end of the tick */
                const gu8 *sh[3];
                gu32 mi = w[0] == GFX_NATIVE_MESH_FIRST ? 0 : 1, k;
                sh[mi] = (const gu8 *)(uintptr_t)w[2]; sh[1 - mi] = (const gu8 *)(uintptr_t)w[3]; sh[2] = 0;
                vt_base = vt_n;
                for (k = 0; k < 3; k++) {
                    gu32 dd = sh[k] && np[k].n ? diff_bytes(np[k].p, sh[k], np[k].n) : 0;
                    if (dd) { static gu32 nrep; lt.ver_diff_bytes += dd; if (q_verify && nrep++ < 8) plat_log("rthread VERIFY: native record at read time: part EE 0x%08x differs (%u bytes)\n", (unsigned)np[k].addr, (unsigned)dd); }
                    vt_push(&np[k], sh[k]);
                }
            }
            gfx_native_exec(np, w[1], w[0]);
            break;
        }
        case OP_NATIVE2: exec_n2_rec((const gu32 *)pl); break;      /* task 6.23: a native batch record (port_native2.h): header, material or draw, in the order of the packets it stands for */
        case OP_NATIVE2RUN: {                               /* task 6.24: a run of records, executed one after the other */
            gu32 off = 0, len = h->size - 8u;
            while (off < len) {
                const gu32 *w = (const gu32 *)(pl + off);
                exec_n2_rec(w);
                off += N2_REC_BYTES(w);
            }
            break;
        }
#ifdef PORT_GFX_DIAG
        case OP_SRC: gfx_src_set(*(const gu32 *)pl); break;
#endif
        case OP_TEXID: { gu32 off = 0, len = h->size - 8u; for (; off < len; off += 16) exec_texid((const gu32 *)(pl + off)); break; }       /* task 6.24: identity records, 16 bytes each, one op for consecutive ones */
        case OP_FIFO: {
            const gu32 *w = (const gu32 *)pl;               /* [0] nqw, [1] EE address of the original, then the qwords */
            if (gfxq_lt) vt_base = vt_n;
            gfx_fifo_exec(w + 2, w[0], w[1]);
            break;
        }
        case OP_VIF1_RESET: gfx_vif1_reset_exec(); break;
        case OP_GIF_RESET: gfx_gif_reset_exec(); break;
        case OP_GSPRIV: { const gu32 *w = (const gu32 *)pl; gfx_sink_gspriv(w[0], ((gu64)w[3] << 32) | w[2]); break; }
        case OP_EVENT: { const gu32 *w = (const gu32 *)pl; gfx_sink_event(w[0], w[1], w[2], w[3], w[4]); break; }
        case OP_TICK: {
            const gu32 *w = (const gu32 *)pl;
            if (gfxq_mode == 1) {
                uint64_t t1 = q_now();
                q_r_exec_acc += t1 - t0; t0 = t1;
            }
            gfxq_pre_exec_us = q_r_exec_acc;              /* the interval's work so far, for the platform's sampler (hook, when 0) */
            if (gfxq_tick_hook) gfxq_tick_hook(w[0], 0);
            gfx_sink_tick(w[0], w[1]);
            sk_note_done(w[0]);                           /* task 6.25: the skin arena of the intervals up to w[0] - 1 may be reused */
            ck_tick++;
            if (gfxq_lt) lt_after_scan(w[0]);
            if (gfxq_tick_hook) gfxq_tick_hook(w[0], 1);
            if (gfxq_mode == 1) {
                uint64_t t1 = q_now();
                q_r_exec_acc += t1 - t0; t0 = t1;
            }
            tick_stats_render(w[0]); SP_TICKEND(gfxq_stats.r_exec_us && w[0] < QT_MAX ? gfxq_stats.r_exec_us[w[0]] : 0);
            if (st_on) st_tick_note(w[0]);
            break;
        }
        case OP_READBACK: {
            gu8 *const *w = (gu8 *const *)pl;                /* dst, nbytes, site, ... */
            /* Task 6.46: a read-back writes GAME memory (RebuildTRI2Files stores GS memory over a room's load area, sgdma.c) and it does so HERE, in stream order, while the game thread waits on q_rb:
             * every record before it has run, and the lazy (borrowed) upload sources have been written to the model before the memory is touched (gsmem_sync_all in gfx_readback_exec), so the render side keeps no pointer into
             * game memory: the in-place parts of this tick are done with, as after OP_SYNC, and their end-of-tick comparison is dropped (the comparison at the DMA op itself stays).
             * ZERO_RT_NORBRETIRE=1 (negative test): keep them, the verifier then reports the overwrite. */
            if (gfxq_lt) { static int nr = -1; if (nr < 0) nr = getenv("ZERO_RT_NORBRETIRE") != 0; if (!nr) vt_retire(1); }
            q_rb_result = gfx_readback_exec(w[0], (gu32)(uintptr_t)w[1], w[2]);
            if (gfxq_mode == 1) plat_sem_post(q_rb);
            break;
        }
        case OP_RBCHECK: {                                    /* the game was given zeros: the GS model must agree (checked in stream order, on this thread) */
            gu8 *const *w = (gu8 *const *)pl;
            gu32 nb = (gu32)(uintptr_t)w[0], k;
            gu8 *tmp = (gu8 *)malloc(nb);
            int known;
            if (!tmp) ALLOC_DIE("gfx_rthread.rbcheck", nb);
            known = gfx_readback_exec(tmp, nb, w[1]);
            for (k = 0; k < nb && !tmp[k]; k++) {}
            if (k < nb || known)
                plat_fatal("rthread: a GS readback was answered with zeros by the game thread (never-written Z memory) but the GS model / backend returns %s: "
                           "the render thread cannot be used with this content (run with ZERO_RTHREAD_RBSYNC=1 or rthread=0)", known ? "known data" : "non-zero data");
            free(tmp);
            break;
        }
        case OP_RBNODATA: {                                   /* task 8.4: the game thread answered itself; consume the armed read-back here, no pixels fetched */
            gu8 *const *w = (gu8 *const *)pl;
            gu32 nb = (gu32)(uintptr_t)w[0];
            gu8 *tmp = (gu8 *)(ALLOC_INJ("gfx_rthread.rbnodata") ? 0 : malloc(nb));
            if (tmp) { gfx_rb_nodata = 1; gfx_readback_exec(tmp, nb, w[1]); gfx_rb_nodata = 0; free(tmp); }
            else ALLOC_FAIL("gfx_rthread.rbnodata", nb);
            break;
        }
        case OP_SYNC:
            if (gfxq_lt) vt_retire(0);
            if (gfxq_mode == 1) plat_sem_post(q_rb);
            break;
        case OP_RESET:
            exec_reset();
            if (gfxq_mode == 1) plat_sem_post(q_rb);
            break;
        default: break;
        }
        st_out(_sr);
        o += h->size;
    }
    ST_COUNT(ST_C_REC, 1); SP_REC(0);
    if (tc_on) tc_rec(tc_t0, plat_clock());
    if (gfxq_mode == 1)
        q_r_exec_acc += q_now() - t0;
}

static void exec_reset(void)
{
    gfx_stream_reset_render(q_have_select ? q_select : 0);
}

/* the ring space of every record up to `rend` is free again (render side; in mode 2 the game thread itself) */
static void q_release(gu32 rend)
{
    __atomic_store_n(&q_rt, rend, __ATOMIC_RELEASE);
    if (gfxq_mode == 1 && __atomic_exchange_n(&q_space_wait, 0, __ATOMIC_SEQ_CST))
        plat_sem_post(q_space);
}

/* ------------------------------------------------------------ the render thread */
/* Diagnostic (ZERO_RTHREAD_STACKFILL=<byte>): writes the byte over 100 KB of the render thread's stack below its entry frame before the work starts. If an output
 * changes with the fill value, some code reads an uninitialised local (a fresh thread stack holds whatever the allocator left there). */
static void __attribute__((noinline)) stack_fill(int v)
{
    volatile unsigned char buf[100000];
    unsigned i;
    for (i = 0; i < sizeof buf; i++)
        buf[i] = (unsigned char)v;
}

#ifdef __arm__
static unsigned q_fpscr(void) { unsigned v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); return v; }
static unsigned q_fpexc(void) { unsigned v; __asm__ volatile("vmrs %0, fpexc" : "=r"(v)); return v; }
#else
static unsigned q_fpscr(void) { return 0; }
static unsigned q_fpexc(void) { return 0; }
#endif
/* task 6.27 (ZERO_STACKHW=1, 3DS key stackhw=1; default off): high-water mark of the render thread's stack. The 200 KB below the entry frame are painted before the work starts and scanned at the end. */
static gu32 *hw_lo; static gu32 hw_words; static const char *hw_top;
static void __attribute__((noinline)) hw_paint(const char *top)
{
    volatile gu32 here_marker = 0;
    gu32 *lo = (gu32 *)(((uintptr_t)top - 200u * 1024u) & ~(uintptr_t)3), *p, *hi = (gu32 *)((uintptr_t)&here_marker - 1024u);
    (void)here_marker;
    for (p = lo; p < hi; p++) *p = 0x5ac35ac3u;
    hw_lo = lo; hw_words = (gu32)(hi - lo); hw_top = top;
}
static void hw_report(void)
{
    gu32 i = 0;
    if (!hw_lo) return;
    while (i < hw_words && hw_lo[i] == 0x5ac35ac3u) i++;
    plat_log("task 6.27 render thread stack: peak %u bytes below the entry frame (painted %u bytes of the 256 KiB stack%s)\n", (unsigned)((const char *)hw_top - (const char *)(hw_lo + i)), (unsigned)(hw_words * 4u), i == 0 ? "; PAINT FULLY OVERWRITTEN" : "");
}
static void render_main(void *arg)
{
    char here;
    (void)arg;
    if (getenv("ZERO_STACKHW") && atoi(getenv("ZERO_STACKHW")))
        hw_paint(&here);
    if (st_on) st_thread_bounds(0, &here, 256u * 1024u);       /* task 6.26 */
    if (getenv("ZERO_RTHREAD_STACKFILL"))
        stack_fill(atoi(getenv("ZERO_RTHREAD_STACKFILL")));
    if (getenv("ZERO_RTHREAD_FPDIAG"))
        plat_log("rthread: FPSCR on the render thread before hal_fp_init 0x%08x\n", q_fpscr());
    if (hal_fp_init)
        hal_fp_init();
    if (getenv("ZERO_RTHREAD_FPDIAG"))
        plat_log("rthread: FPSCR on the render thread after hal_fp_init 0x%08x\n", q_fpscr());                              /* a new thread does not inherit the FP mode: results must round like the game thread's */
    for (;;) {
        uint64_t t0 = q_now();
        Rec *r;
        { int _w = st_in(ST_R_W_EMPTY, -1); plat_sem_wait(q_items); st_out(_w); }
        q_r_idle_acc += q_now() - t0;
        if (q_hang && q_to_ms) {                        /* test: a render thread stuck inside the platform (a GPU wait that never ends) */
            plat_log("rthread: TEST: the render thread hangs now (first record after the shutdown started)\n");
            for (;;) plat_sleep_us(100000);
        }
        r = &q_slot[q_rd % (gu32)q_nslots];
        if (r->kind == REC_QUIT) {
            if (gfxq_lt)
                lt_after_scan(0);
            hw_report();
            if (gfxq_exit_hook)
                gfxq_exit_hook();                       /* optional: the platform may shut the backend down on this thread (the 3DS does not, see plat_3ds.c) */
            break;
        }
        exec_rec(r);
        q_stress_delay(&q_rs);
        rec_reset(r);
        q_release(r->rend);
        q_rd++;
        plat_sem_post(q_free);
    }
}

/* ------------------------------------------------------------ game side */
static void q_acquire_next(void)
{
    uint64_t t0 = q_now();
    { int g = gt_enter(GT_W_FREE); q_wait(q_free, "a free record slot"); gt_leave(g); }           /* back-pressure: the game waits until the render thread has finished an older record */
    q_wait_acc += q_now() - t0;
    q_cur = &q_slot[q_wr % (gu32)q_nslots];
}

/* hand the current record over (kind says whether it ends a tick). */
static void rec_free(Rec *r) { rec_reset(r); free(r->b); free(r->blk); free(r); }

static void q_submit(gu32 kind, gu32 tick)
{
    Rec *r = q_cur;
    if (gfxq_mode == 1 && (q_down || gfxq_dead)) {   /* after the shutdown or with a dead render thread nothing is handed over (the slot may still be read) */
        if (q_down && getenv("ZERO_RTHREAD_ASSERT_DOWN")) { fprintf(stderr, "rthread: hand-off after shutdown\n"); abort(); }
        rec_reset(r);
        return;
    }
    r->kind = kind; r->tick = tick; r->rend = q_rh;
    if (gfxq_mode == 2) {
        gu32 i;
        if (q_npend >= 63)
            plat_fatal("gfx: lag simulation queue overflow");
        q_pend[q_npend++] = r;
        q_cur = (Rec *)calloc(1, sizeof(Rec));
        if (!q_cur) ALLOC_DIE("gfx_rthread.lag_rec", sizeof(Rec));   /* lag simulation (rthread=2) only */
        if (kind == REC_TICK) {                       /* run everything up to the tick marker q_lag ticks back (lag 1: all but the tick that just ended) */
            gu32 nt = 0, k = 0, run = 0;
            for (i = 0; i < q_npend; i++)
                nt += q_pend[i]->kind == REC_TICK;
            if (nt > q_lag) {
                for (i = 0; i < q_npend && !run; i++)
                    if (q_pend[i]->kind == REC_TICK && ++k == nt - q_lag)
                        run = i + 1;
                for (i = 0; i < run; i++) { gu32 re = q_pend[i]->rend; exec_rec(q_pend[i]); rec_free(q_pend[i]); q_release(re); }
                memmove(q_pend, q_pend + run, (q_npend - run) * sizeof q_pend[0]);
                q_npend -= run;
            }
        }
        return;
    }
    q_wr++;
    plat_sem_post(q_items);
    if (kind == REC_QUIT)
        return;
    q_acquire_next();
}

/* Which parts the game thread copies at the walk (the render thread then reads the copy; a part not copied is read in place from the game's memory).
 * Task 6.11 rule: EVERY part is copied except IMAGE PAYLOAD: a REF-type part of at least Q_IMG_MIN bytes that is, in its whole length, the data of a GIF IMAGE
 * packet (texture / CLUT uploads, the bulk of the bytes), found by q_classify() below (a GIF/VIF state machine run on the walk, the same decoding as the parser).
 * Safe by construction: whatever else the game builds or rewrites (model packet buffers, pre-render meshes, vertex arrays, inline packets, small palettes) is a copy, so
 * no list of rewritten sites is needed. Not copied images stay valid only while the game does not write the buffer before the render thread has read it: that is
 * the open assumption, argued in docs/phase6/6.11-content-fixes.md (loaders drain the queue, no CPU writer found) and checked at run time by
 * ZERO_RTHREAD_VERIFY=1 (every in-place part compared at the end of its tick) and by the parser (a part flagged in place must be consumed as image data in
 * full: gfxq_stats.class_bad). ZERO_RTHREAD_COPY: 2 copies everything, 0 nothing, 3 the old 6.6 rule (negative tests of the verifier). */
static int q_copy = 1;
#define Q_STACK_WINDOW (256u * 1024u)               /* the game's coroutine stacks are 256 KiB (kernel.c THR_STACK): an array of a live frame is within this above the sp */
#define Q_IMG_MIN 4096u                             /* smaller image parts are copied: a 128 byte CLUT upload was seen rewritten within one tick */

/* image payload classifier: mirrors vif_run / vif_code / gif_qword (gfx_stream.c) for what decides the size of the data after a code or tag. State persists over transfers
 * like the parser's; any irregularity (unaligned run, TTE half on the GIF channel) sets `bad` for the rest of the transfer: nothing is then flagged. */
typedef struct { int vs; gu32 pend, cl, wl, gleft, gimg, bad, unp; } QC;
static gu64 q_kind[8], q_runb[2][2];             /* image run bytes [pure part (run starts the part) / TRI2-style (header in the same part)][< Q_IMG_MIN / >= Q_IMG_MIN] */                             /* walk statistics: bytes by what the parser will make of them (0 VIF codes, 1 UNPACK payload, 2 other VIF data, 3 DIRECT not image, 4 DIRECT image, 5 GIF channel not image, 6 GIF channel image) */
/* task 6.72 (ZERO_HOFAST, 3ds key hofast, bit mask, default 0): 1 = classification cache of static parts, 2 = VU1 microcode arrays read in place, 4 = copy runs merged (whole tag, 3 open runs), 8 = NOP tag halves skipped by the classifier.
 * ZERO_HOFAST_VERIFY=1: every cache hit is classified anyway and compared, the VU1 arrays are write-protected (interior pages) and compared at every tick marker; ZERO_HOFAST_NEG=1: negative control (halves point at the tag words). */
static gu32 q_hofast; static int q_hf_verify, q_hf_neg;
static gu64 q_hf_n[8];                             /* 0 cache hits, 1 entries stored, 2 verify mismatches, 3 NOP halves skipped, 4 VU1 parts in place, 5 copy runs, 6 verify: VU1 array changed */
typedef struct { const gu8 *p; gu32 n, epoch; QC in, out; } QHit;       /* the classification of one static part: the state of the VIF decoder it leaves behind, for the state it started in */
#define QH_N 512u
static QHit *q_hit;
static int q_static_ok(const GfxPart *p, uintptr_t base);
extern int hal_vu1_prog_range(const void *p, unsigned n) __attribute__((weak));
extern void hal_vu1_prog_watch(void) __attribute__((weak));
extern int hal_vu1_prog_check(void) __attribute__((weak));
static QC qc_v, qc_g;                              /* VIF1 (DIRECT payload feeds PATH2) and the GIF channel (PATH3) */

typedef struct { gu32 part, off, len; } QRun;      /* IMAGE data inside a part: bytes [off, off+len) */
static QRun *q_runs; static gu32 q_nruns, q_runcap, q_cpart = ~0u;      /* q_cpart: the part being walked (~0: not a DMA part, no runs recorded) */
static void q_run_add(gu32 off, gu32 len)
{
    if (q_cpart == ~0u)
        return;
    if (q_nruns && q_runs[q_nruns - 1].part == q_cpart && q_runs[q_nruns - 1].off + q_runs[q_nruns - 1].len == off) {
        q_runs[q_nruns - 1].len += len;
        return;
    }
    if (q_nruns == q_runcap) {
        q_runcap = q_runcap ? q_runcap * 2 : 256;
        q_runs = (QRun *)realloc(q_runs, q_runcap * sizeof *q_runs);
        if (!q_runs) plat_fatal("gfx: out of memory (classifier)");
    }
    q_runs[q_nruns].part = q_cpart; q_runs[q_nruns].off = off; q_runs[q_nruns].len = len;
    q_nruns++;
}

static gu32 qc_gif(QC *c, const gu8 *d, gu32 n, gu32 off)   /* n multiple of 16, off = offset of d in its part; returns the bytes that are IMAGE data */
{
    gu32 img = 0;
    while (n) {
        if (c->gleft) {
            gu32 q = n >> 4;
            if (q > c->gleft) q = c->gleft;
            if (c->gimg) { img += q * 16; q_run_add(off, q * 16); }
            c->gleft -= q; d += q * 16; n -= q * 16; off += q * 16;
        } else {
#ifdef PORT_HOSTUDY
            HS_T(d); hs_cl_gtags++;
#endif
            gu64 lo = rd64(d);
            gu32 flg = (gu32)(lo >> 58) & 3, nreg = (gu32)(lo >> 60) & 15, nloop = (gu32)lo & 0x7fff;
            if (!nreg) nreg = 16;
            c->gleft = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            c->gimg = flg >= 2;
            d += 16; n -= 16; off += 16;
        }
    }
    return img;
}

static gu32 qc_vif(QC *c, const gu8 *d, gu32 n, int tte_half)   /* returns the bytes of this run that are GIF IMAGE data */
{
    gu32 o = 0, img = 0, ncodes = 0, k1 = 0;
    if (n & 3) { c->bad = 1; return 0; }
    while (o < n) {
        if (c->vs == 0) {
            gu32 w, cmd, num, imm;
            memcpy(&w, d + o, 4);
#ifdef PORT_HOSTUDY
            HS_T(d + o);
#endif
            o += 4; ncodes++;                              /* (q_kind[0] is added at the end: a 64-bit add per code was a visible part of this loop) */
            if (!w)                                        /* NOP: a third of the codes of a room tick (qword padding) */
                continue;
            cmd = (w >> 24) & 0x7f; num = (w >> 16) & 0xff; imm = w & 0xffff;
            if (cmd == 0x01) { c->cl = imm & 0xff; c->wl = imm >> 8; }
            else if (cmd == 0x20) { c->vs = 1; c->pend = 1; c->unp = 0; }
            else if (cmd == 0x30 || cmd == 0x31) { c->vs = 1; c->pend = 4; c->unp = 0; }
            else if (cmd == 0x4a) { c->vs = 1; c->pend = (num ? num : 256) * 2; c->unp = 0; }
            else if (cmd == 0x50 || cmd == 0x51) {
                gu32 next = tte_half ? n : ((o + 15) & ~15u);
                c->vs = 2; c->pend = (imm ? imm : 65536u) * 4;
                o = next < n ? next : n;                           /* the payload begins at the next entry */
            } else if ((cmd & 0x60) == 0x60 && unp_bits[cmd & 15]) {
                gu32 k = num ? num : 256, src = (c->wl == 0 || c->wl <= c->cl) ? k : c->cl * (k / c->wl) + ((k % c->wl) < c->cl ? (k % c->wl) : c->cl);
                c->pend = (gu32)(((gu64)src * unp_bits[cmd & 15] + 31) >> 5);
                c->unp = 1;
                if (c->pend * 4u <= n - o) { o += c->pend * 4u; k1 += c->pend * 4u; c->pend = 0; c->vs = 0; }     /* the payload is inside this run (the usual case): skipped here */
                else c->vs = 1;
            }
        } else {
            gu32 words = (n - o) / 4;
            if (words > c->pend) words = c->pend;
            if (c->vs == 2) {
                gu32 im = 0;
                if ((words * 4) & 15) c->bad = 1;
                else im = qc_gif(c, d + o, words * 4, o);
                img += im; q_kind[4] += im; q_kind[3] += words * 4 - im;
            } else
                q_kind[c->unp ? 1 : 2] += words * 4;
            o += words * 4; c->pend -= words;
            if (!c->pend) c->vs = 0;
        }
    }
    q_kind[0] += (gu64)ncodes * 4u; q_kind[1] += k1;
    return c->bad ? 0 : img;
}

/* Walk the parts of a transfer in stream order and record the image runs (q_runs, only runs of Q_IMG_MIN bytes or more are kept by the caller). */
static void q_classify(const GfxDma *d)
{
    gu32 i;
    QC *c = d->ch == 1 ? &qc_v : &qc_g;
    q_nruns = 0;
    if (c->bad) { memset(c, 0, sizeof *c); }
    for (i = 0; i < d->nparts; i++) {
        const GfxPart *p = &d->parts[i];
        uint64_t mt0 = 0;
        gu32 mk = 0;
        q_cpart = i;
        if (mp_on) {                                      /* task 6.22: bytes of the part by kind; 1 part in mp_hmask+1 timed */
            static uint32_t mn;
            mk = (p->tte >> 8) & 15;
            mp_v[MPV_HM_M + MPK_N + mk] += p->n;
            if (!(mn++ & mp_hmask)) mt0 = plat_clock();
        }
#ifdef PORT_HOSTUDY
        gu32 hs_l0 = hs_cl_lines, hs_g0 = hs_cl_gtags; gu64 hs_c0 = q_kind[0];
#endif
        if ((q_hofast & 8) && d->ch == 1 && (p->tte & 1) && p->n == 8 && !c->vs && !((const gu32 *)p->p)[0] && !((const gu32 *)p->p)[1]) {   /* two NOPs in a clean decoder state change nothing */
            q_hf_n[3]++;
            continue;
        }
        if (d->ch == 1 && q_hit && !(p->tte & 1)) {       /* task 6.72 lever A: a static part (load area) leaves the decoder in a state that is a function of its bytes and the state it started in; the bytes cannot change inside one epoch */
            QHit *e = &q_hit[(gu32)(((uintptr_t)p->p >> 4) * 2654435761u) >> 23 & (QH_N - 1)];
            gu32 nr0 = q_nruns;
            QC in0 = *c;
            int hit = e->p == p->p && e->n == p->n && e->epoch == gfx_native_epoch && !memcmp(&e->in, c, sizeof *c) && q_static_ok(p, (uintptr_t)&port_ee_ram[0]);
            if (hit && !q_hf_verify) { *c = e->out; q_hf_n[0]++; }
            else {
                qc_vif(c, p->p, p->n, 0);
                if (hit) { q_hf_n[0]++; if (q_nruns != nr0 || memcmp(&e->out, c, sizeof *c)) { q_hf_n[2]++; plat_log("hofast: verify: the cached classification of a static part (%p, %u bytes) differs from a new one\n", (const void *)p->p, (unsigned)p->n); } }
                else if (!c->bad && q_nruns == nr0 && q_static_ok(p, (uintptr_t)&port_ee_ram[0])) { e->p = p->p; e->n = p->n; e->epoch = gfx_native_epoch; e->in = in0; e->out = *c; q_hf_n[1]++; }
            }
        } else if (d->ch == 1)
            qc_vif(c, p->p, p->n, (int)(p->tte & 1));
        else if ((p->n & 15) || (p->tte & 1)) c->bad = 1;
        else { gu32 img = qc_gif(c, p->p, p->n, 0); q_kind[5] += p->n - img; q_kind[6] += img; }
#ifdef PORT_HOSTUDY
        if (getenv("ZERO_HOSTUDY_L") && hs_act()) fprintf(hs_f, "L %u %u %u %08x %u %x %u %u %u\n", (unsigned)q_game_tick + 1, (unsigned)d->ch, (unsigned)i, (unsigned)p->addr, (unsigned)p->n, (unsigned)p->tte, (unsigned)(hs_cl_lines - hs_l0), (unsigned)((q_kind[0] - hs_c0) / 4), (unsigned)(hs_cl_gtags - hs_g0));
#endif
        if (mt0) { mp_v[MPV_HS_T + MPK_N + mk] += plat_clock() - mt0; mp_v[MPV_HS_M + MPK_N + mk] += p->n; mp_v[MPV_HS_N + MPK_N + mk]++; mp_v[MPV_HPAIR]++; }
        if (c->bad)
            break;
    }
    q_cpart = ~0u;
    if (c->bad) {
        static int warned;
        q_nruns = 0;                                    /* nothing is flagged in a transfer the classifier lost */
        gfxq_stats.class_lost++;
        if (!warned) { warned = 1; plat_log("rthread: image classifier lost sync in a transfer (channel %u): it is copied; counted in class_lost\n", (unsigned)d->ch); }
    }
}

static gu8 *q_xpimg;                                  /* per piece of the split list (q_xp): 1 = image run */
static GfxPart *q_xp; static gu32 q_xpcap;
static gu8 *q_keep; static gu32 q_keepcap;
static int q_run_of(const GfxDma *d, gu32 i) { return d->parts == q_xp && q_xpimg[i]; }
static int q_zero_copy(const GfxPart *p, uintptr_t sp, int image)
{
    uintptr_t a = (uintptr_t)p->p, spr = (uintptr_t)&port_ee_spr[0];
    if (q_copy == 3)                                    /* negative test: the task 6.6 rule (every REF part in place, no classification), the verifier must find the parts the game rewrites */
        image = 1;
    else if (!image || p->n < Q_IMG_MIN)
        return 0;
    if (a >= sp && a < sp + Q_STACK_WINDOW)
        return 0;
    if (spr && a + p->n > spr && a < spr + PORT_SPR_SIZE)
        return 0;
    return p->addr && ((p->tte >> 4) & 3) == 0;
}

/* Task 6.14: NON-image data read in place. A REF-type part of at least Q_STATIC_MIN bytes whose bytes lie wholly in the game's LOAD AREAS (EE 0x7e0000..32 MB, addresses.h
 * LOAD_ADDRESS_00..51: the files the loaders put there: room and model geometry) is not copied. Not a proof by address alone: what makes it safe is the list of writers into those areas,
 * each of which hands the queue back (gfxq_drain) before it writes: the HAL loaders (hal_cd_read, sceRead, memory card, sceSifSetDma), the decompressors (compress.c, pht_make.c), the
 * pre-render lighting that rewrites a model's vertex colours in place (SgPreRender / SgClearPreRender, sglight.c), the cloth (accessory.c); the face / furniture morph (mime.c) registers its vertices as volatile instead (gfxq_volatile);
 * docs/phase6/6.14-handoff-and-backlog.md section 3. Excluded: the three album picture buffers (title.c copies into them with the CPU). ZERO_RT_STATIC=0 (run setting rstatic=0) copies
 * everything as in 6.11. ZERO_RTHREAD_VERIFY=1 compares every in-place part at the end of its tick. */
static gu32 q_static_min = 256u;                /* ZERO_RT_STATIC_MIN: smaller parts are copied (cheaper than a piece of their own) */
#define Q_LOAD_LO 0x7e0000u
static int q_static = 1;
/* memory that a CPU writer rewrites in place while the game runs (the face / furniture morph, mime.c): registered by the writer when it sets up (after one drain: earlier hand-offs may have
 * read it in place); parts that overlap a registered range are copied. A full table switches the static rule off. */
#define Q_VOL_MAX 64u
static struct { uintptr_t lo, hi; } q_vol[Q_VOL_MAX];
static gu32 q_nvol; static int q_vol_full;
void gfxq_drain(void);
void gfxq_volatile(const void *p, unsigned n)
{
    gu32 i;
    if (!n) { gfxq_drain(); return; }
    for (i = 0; i < q_nvol; i++)                        /* task 6.47: already registered: nothing in place can overlap it (the registration drained), no drain and no epoch advance */
        if (q_vol[i].lo == (uintptr_t)p && q_vol[i].hi == (uintptr_t)p + n) return;
    gfxq_drain();
    if (q_nvol == Q_VOL_MAX) { q_vol_full = 1; return; }
    q_vol[q_nvol].lo = (uintptr_t)p; q_vol[q_nvol].hi = (uintptr_t)p + n; q_nvol++;
}
/* task 6.47: the cloth (accessory.c acsMoveCloth_body) rewrites its vertex array (the model's unique vertex list, in a load area) every tick, 3 calls per tick while an enemy is in view. It used to drain on every call, and
 * every drain advances gfx_native_epoch (all remembered native lists, classifier entries and texture identities of the render side die) and waits for the render thread. The array is now registered once
 * like the morph's (gfxq_volatile: parts and native gather records that overlap it are copied / expanded, never read in place), so nothing in place can overlap it and the write needs no drain.
 * ZERO_CLOTHDRAIN=1 restores the drain per call (the 6.46 behaviour, for the cost table); =2 skips both (negative test: the lifetime check / draw lists must report). */
void gfxq_cloth_write(const void *p, unsigned n)
{
    static int m = -1;
    if (m < 0) { const char *e = getenv("ZERO_CLOTHDRAIN"); m = e ? atoi(e) : 0; }
    if (m == 1) { gfxq_drain(); return; }
    if (m == 2) return;
    gfxq_volatile(p, n);
}
static int q_static_ok2(const GfxPart *p, uintptr_t base, gu32 minn)
{
    uintptr_t a = (uintptr_t)p->p;
    static const gu32 album[3] = { 0xe80000u, 0x1000000u, 0x1a90000u };
    gu32 off, end, k;
    if (!q_static || p->n < minn || !p->addr || (p->tte & 1) || ((p->tte >> 4) & 3) != 0)
        return 0;
    if (a < base || a - base >= PORT_EE_RAM_SIZE)
        return 0;
    off = (gu32)(a - base); end = off + p->n;
    if (off < Q_LOAD_LO || end > PORT_EE_RAM_SIZE || end < off || q_vol_full)
        return 0;
    for (k = 0; k < q_nvol; k++)
        if (a < q_vol[k].hi && a + p->n > q_vol[k].lo) return 0;
    for (k = 0; k < 3; k++)                         /* album picture buffers (addresses.h MEM_ALBUM_*; title.c copies into them with the CPU) */
        if (end > album[k] && off < album[k] + 0x180000u)
        return 0;
    return 1;
}
static int q_static_ok(const GfxPart *p, uintptr_t base) { return q_static_ok2(p, base, q_static_min); }
/* task 6.23: is this address in memory a CPU writer rewrites in place (registered with gfxq_volatile)? The game asks before it hands over a mesh by identity: the morph meshes stay on the old packets. */
int gfxq_n2_volatile(unsigned addr)
{
    gu32 k;
    uintptr_t a = (uintptr_t)addr & ~(uintptr_t)15u;
    if (q_vol_full)
        return 1;
    for (k = 0; k < q_nvol; k++)
        if (a < q_vol[k].hi && a + 16u > q_vol[k].lo) return 1;
    return 0;
}

/* ------------------------------------------------------------ task 6.25 (native=3): the skin arena
 * The vertex packets of skinned and morphed meshes (what SetVUVNDataPost / SetVUVNData would have written into the packet buffer) are produced by the game ONCE, here, and the records of the
 * chain name them (port_native2.h N2_F_SKIN). The render side reads them in place: the hand-off does not copy them.
 * Lifetime rule. The arena is a ring. The game thread allocates from it while it builds the interval `gfx_build_tick` (the tick marker that will end it); the chain that holds the records is handed over in that
 * interval or in the next one (the game sends what it built after the next vblank), so the render side can read what was allocated in interval t until it has executed the marker of tick t + 1 (OP_TICK, sk_done).
 * The game thread frees a whole interval's allocations (a segment) only when sk_done >= t + 1, and waits for that when the ring is full and an older interval is still live; if only the interval being built (or
 * the one before it, whose end marker is not yet handed over) is live and the ring is full, gfxq_skin_alloc returns NULL and the mesh uses the old packets (counted). The record carries the interval it was
 * made in (word 10) and the hand-off checks that it is handed over at most one interval later (counter [6]: records that were not). */
unsigned gfx_build_tick = 1;
static gu8 *sk_buf;
static gu32 sk_sz = 384u * 1024u, sk_head, sk_used;
typedef struct { gu32 tick, bytes, start; } SkSeg;
#define SK_NSEG 12
static SkSeg sk_seg[SK_NSEG];
static gu32 sk_nseg;
static gu32 sk_done;                       /* atomic: the last tick marker the render side has executed (written by the render thread, or by the game thread when there is none) */
static int sk_waiting;
static plat_sem_t sk_sem;
gu64 gfx_sk_cnt[16];                       /* 0 allocations, 1 bytes, 2 refused (ring full: old packets), 3 waits for the render side, 4 peak bytes live, 5 padding bytes at the wrap, 6 records handed over late, 7 oldest age seen (intervals) */

/* task 6.27 (test knobs, all off by default; see docs/phase6/6.27-native3-loss.md):
 *   ZERO_SKIN_SUM=1     every skin record's vertex packet is checksummed when the hand-off sees the record (game thread) and again when the render side consumes it (start and end of n2_skin);
 *                       a record whose arena slot carries another generation by then, or whose bytes changed, is a lifetime violation (counted, first ones logged, reported at shutdown)
 *   ZERO_SKIN_POISON=1  ASan builds only: the arena is poisoned when an interval is released and unpoisoned when it is allocated, so a read of released data is an ASan report with a stack
 *   ZERO_RT_DELAY_US=n  the render thread sleeps n us (random 0..2n) before every record; ZERO_RT_OPDELAY_US=n: n us before every 4th op inside a record (the lag of the console, in the render thread) */
typedef struct { gu32 gen, tick, sum, bytes; } SkSum;
static SkSum *sks;
static gu32 sks_n;
static int sk_poison;
static gu32 sk_early;                       /* NEGATIVE TEST ONLY, ZERO_SKIN_NEG_EARLY=n: an interval is freed n markers too early (the checks above must then fire) */
static gu64 sks_cnt[8];                    /* 0 noted, 1 checked at the start, 2 checked at the end, 3 slot reused (generation differs), 4 bytes changed, 5 not noted (outside the arena) */
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define SK_POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define SK_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#else
#define SK_POISON(p, n) ((void)0)
#define SK_UNPOISON(p, n) ((void)0)
#endif
static gu32 sk_sum_of(const gu8 *p, gu32 n)
{
    gu32 h = 2166136261u, i;
    for (i = 0; i + 4u <= n; i += 4u) { gu32 v; memcpy(&v, p + i, 4); h = (h ^ v) * 16777619u; }
    return h;
}
static void sk_sum_note(const gu32 *w)               /* game thread, when the hand-off sees a skin record (the data is complete) */
{
    gu32 off = (gu32)((const gu8 *)(uintptr_t)w[3] - sk_buf), bytes = N2D_VNQ(w) * 16u;
    SkSum *e;
    if (!sks || off >= sk_sz || (off & 15u) || off + bytes > sk_sz) { sks_cnt[5]++; return; }
    e = &sks[off >> 4];
    e->sum = sk_sum_of((const gu8 *)(uintptr_t)w[3], bytes); e->bytes = bytes; e->tick = w[10];
    __atomic_store_n(&e->gen, N2S_GEN(w), __ATOMIC_RELEASE);
    sks_cnt[0]++;
}
void gfxq_skin_check(const gu32 *w, int phase);      /* render side (gfx_stream.c n2_skin): phase 0 before the record is executed, 1 after */
void gfxq_skin_check(const gu32 *w, int phase)
{
    gu32 off, bytes, g0, g1, sum;
    const SkSum *e;
    static gu32 logged;
    if (!sks)
        return;
    off = (gu32)((const gu8 *)(uintptr_t)w[3] - sk_buf); bytes = N2D_VNQ(w) * 16u;
    if (off >= sk_sz || (off & 15u) || off + bytes > sk_sz)
        return;
    e = &sks[off >> 4];
    sks_cnt[1 + phase]++;
    g0 = __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE);
    sum = sk_sum_of((const gu8 *)(uintptr_t)w[3], bytes);
    g1 = __atomic_load_n(&e->gen, __ATOMIC_ACQUIRE);
    if (g0 != N2S_GEN(w) || g1 != g0) {
        __atomic_add_fetch(&sks_cnt[3], 1, __ATOMIC_RELAXED);
        if (logged++ < 8) plat_log("task 6.27 LIFETIME: skin record (interval %u, generation %u, arena offset %u) phase %d: slot holds generation %u/%u (interval %u), game thread is building interval %u\n", (unsigned)w[10], (unsigned)N2S_GEN(w), (unsigned)off, phase, (unsigned)g0, (unsigned)g1, (unsigned)e->tick, (unsigned)gfx_build_tick);
    } else if (sum != e->sum || bytes != e->bytes) {
        __atomic_add_fetch(&sks_cnt[4], 1, __ATOMIC_RELAXED);
        if (logged++ < 8) plat_log("task 6.27 LIFETIME: skin record (interval %u, generation %u, arena offset %u) phase %d: bytes changed (sum %08x, noted %08x), game thread is building interval %u\n", (unsigned)w[10], (unsigned)N2S_GEN(w), (unsigned)off, phase, (unsigned)sum, (unsigned)e->sum, (unsigned)gfx_build_tick);
    }
}

void gfx_skin_setup(void)
{
    static gu8 *raw;
    const char *e;
    if (sk_buf)
        return;
    if ((e = getenv("ZERO_SKIN_KB")) && atoi(e) > 0)
        sk_sz = ((gu32)atoi(e) * 1024u + 15u) & ~15u;
    raw = (gu8 *)malloc((size_t)sk_sz + 16u);
    if (!raw)
        plat_fatal("native=3: out of memory (skin arena of %u KiB; skinkb=KiB makes it smaller)", (unsigned)(sk_sz / 1024));
    sk_buf = (gu8 *)(((uintptr_t)raw + 15u) & ~(uintptr_t)15);
    if ((e = getenv("ZERO_SKIN_SUM")) && atoi(e)) {
        sks_n = sk_sz / 16u; sks = (SkSum *)calloc(sks_n, sizeof *sks);
        if (!sks) plat_fatal("native=3: out of memory (skin checksum table, test knob)");
    }
    if ((e = getenv("ZERO_SKIN_NEG_EARLY")) && atoi(e) > 0) sk_early = (gu32)atoi(e);
    if ((e = getenv("ZERO_SKIN_POISON")) && atoi(e)) { sk_poison = 1; SK_POISON(sk_buf, sk_sz); }
}
static void sk_note_done(gu32 tick)        /* render side (or the game thread in mode 0): the marker `tick` has been executed */
{
    int _s = st_in(ST_R_SKIN, -1);
    __atomic_store_n(&sk_done, tick, __ATOMIC_RELEASE);
    if (gfxq_mode == 1 && __atomic_exchange_n(&sk_waiting, 0, __ATOMIC_SEQ_CST))
        plat_sem_post(sk_sem);
    st_out(_s);
}
static void sk_release_done(void)          /* frees the intervals the render side is done with */
{
    gu32 done = __atomic_load_n(&sk_done, __ATOMIC_ACQUIRE);
    while (sk_nseg > 1 && sk_seg[0].tick + 1u <= done + sk_early) {
        sk_used -= sk_seg[0].bytes;
        if (sk_poison) {                                   /* the segment is the ring range [start, start + bytes), wrapping once */
            gu32 first = sk_seg[0].bytes < sk_sz - sk_seg[0].start ? sk_seg[0].bytes : sk_sz - sk_seg[0].start;
            SK_POISON(sk_buf + sk_seg[0].start, first);
            if (sk_seg[0].bytes > first) SK_POISON(sk_buf, sk_seg[0].bytes - first);
        }
        memmove(sk_seg, sk_seg + 1, (sk_nseg - 1) * sizeof sk_seg[0]);
        sk_nseg--;
    }
}
unsigned char *gfxq_skin_alloc(unsigned bytes)
{
    gu32 n = (bytes + 15u) & ~15u, pad;
    gu8 *p;
    if (!sk_buf || !n || n > sk_sz) { gfx_sk_cnt[2]++; return 0; }
    if (!sk_nseg || sk_seg[sk_nseg - 1].tick != gfx_build_tick) {
        sk_release_done();
        if (sk_nseg == SK_NSEG) { gfx_sk_cnt[2]++; return 0; }
        sk_seg[sk_nseg].tick = gfx_build_tick; sk_seg[sk_nseg].bytes = 0; sk_seg[sk_nseg].start = sk_head; sk_nseg++;
    }
    for (;;) {
        pad = sk_head + n > sk_sz ? sk_sz - sk_head : 0;
        if (sk_used + pad + n <= sk_sz)
            break;
        sk_release_done();
        pad = sk_head + n > sk_sz ? sk_sz - sk_head : 0;
        if (sk_used + pad + n <= sk_sz)
            break;
        if (sk_nseg <= 1 || gfxq_mode == 0 || sk_seg[0].tick + 1u >= gfx_build_tick) {       /* nothing older to wait for (the marker that frees the oldest interval is not handed over yet) */
            gfx_sk_cnt[2]++;
            return 0;
        }
        if (gfxq_mode == 2) {                                 /* one thread: run the oldest record */
            if (!q_npend) { gfx_sk_cnt[2]++; return 0; }
            { gu32 re = q_pend[0]->rend;
              exec_rec(q_pend[0]); rec_free(q_pend[0]);
              memmove(q_pend, q_pend + 1, (q_npend - 1) * sizeof q_pend[0]); q_npend--;
              q_release(re); }
            continue;
        }
        {
            gu32 need = sk_seg[0].tick + 1u - (sk_early < sk_seg[0].tick + 1u ? sk_early : 0u);
            gfx_sk_cnt[3]++;
            __atomic_store_n(&sk_waiting, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&sk_done, __ATOMIC_ACQUIRE) >= need)
                continue;
            { int g = gt_enter(GT_W_SKIN); q_wait(sk_sem, "skin arena space"); gt_leave(g); }
            if (gfxq_dead) { gfx_sk_cnt[2]++; return 0; }
        }
    }
    if (pad) { sk_head = 0; sk_seg[sk_nseg - 1].bytes += pad; sk_used += pad; gfx_sk_cnt[5] += pad; }
    p = sk_buf + sk_head;
    if (sk_poison) SK_UNPOISON(p, n);
    sk_head += n;
    if (sk_head == sk_sz) sk_head = 0;
    sk_used += n; sk_seg[sk_nseg - 1].bytes += n;
    gfx_sk_cnt[0]++; gfx_sk_cnt[1] += n;
    if (sk_used > gfx_sk_cnt[4]) gfx_sk_cnt[4] = sk_used;
    return p;
}

static int q_hocopy;                                  /* task 6.38 (ZERO_HOCOPY, 3ds key hocopy): 0 the loop below, 1 the same loop with a prefetch of the source two iterations ahead, 2 also of the destination */
static void q_hobench(void);
static void upbench_main(void *arg) { (void)arg; gsmem_upbench(); }                /* task 6.68 */
#define Q_HO_LA 4u                                    /* hocopy: how many parts ahead the sources are prefetched */

void gfxq_setup(void)
{
    const char *e;
    if (q_setup_done)
        return;
    q_setup_done = 1;
    if ((e = getenv("ZERO_HOCOPY"))) q_hocopy = atoi(e) < 0 || atoi(e) > 2 ? 0 : atoi(e);
    if ((e = getenv("ZERO_HOFAST"))) q_hofast = (gu32)atoi(e) & 15u;
    q_hf_verify = getenv("ZERO_HOFAST_VERIFY") && atoi(getenv("ZERO_HOFAST_VERIFY")); q_hf_neg = getenv("ZERO_HOFAST_NEG") && atoi(getenv("ZERO_HOFAST_NEG"));
    if ((e = getenv("ZERO_HOBENCH")) && atoi(e)) q_hobench();
    if ((e = getenv("ZERO_SKBENCH")) && atoi(e)) skin_bench();   /* task 7.23 */
    e = getenv("ZERO_RTHREAD");
    gfxq_mode = e ? atoi(e) : 0;
    if (gfxq_mode < 0 || gfxq_mode > 2)
        gfxq_mode = 0;
    if ((e = getenv("ZERO_UPBENCH")) && atoi(e)) {          /* task 6.68: on the render thread's core when there is a render thread (a short-lived thread created like it), else here */
        if (gfxq_mode == 1 && plat_thread_create && plat_thread_join) {
            plat_thread_t bt = plat_thread_create(upbench_main, 0, 256u * 1024u);
            if (bt) plat_thread_join(bt); else gsmem_upbench();
        } else
            gsmem_upbench();
    }
    if ((e = getenv("ZERO_RT_COPYLOG")) && *e && gfxq_mode) q_copylog = fopen(e, "w");
    if ((e = getenv("ZERO_RT_BIGLOG")) && *e && gfxq_mode) q_biglog = fopen(e, "w");
    if ((e = getenv("ZERO_RT_BIGMIN"))) q_bigmin = (gu32)atoi(e);
    if ((e = getenv("ZERO_RT_STATIC"))) q_static = atoi(e);
    if ((e = getenv("ZERO_RT_STATIC_MIN"))) q_static_min = (gu32)atoi(e);
    q_chk = (e = getenv("ZERO_RT_CHKCOPY")) && atoi(e) && gfxq_mode;
    q_verify = getenv("ZERO_RTHREAD_VERIFY") && atoi(getenv("ZERO_RTHREAD_VERIFY"));
    q_measure = getenv("ZERO_LT_MEASURE") && atoi(getenv("ZERO_LT_MEASURE"));
    q_copy = q_measure ? 0 : 1;
    if ((e = getenv("ZERO_RTHREAD_COPY")))
        q_copy = atoi(e);
    if (getenv("ZERO_RTHREAD_RBSYNC") && atoi(getenv("ZERO_RTHREAD_RBSYNC")))
        gfxq_readback_zero_ok = 0;
    if ((e = getenv("ZERO_RTHREAD_STRESS")))
        q_stress = (uint32_t)strtoul(e, 0, 0);
    if ((e = getenv("ZERO_RT_DELAY_US")) && atoi(e) > 0) q_delay_us = (gu32)atoi(e);
    if ((e = getenv("ZERO_RT_OPDELAY_US")) && atoi(e) > 0) q_opdelay_us = (gu32)atoi(e);
    q_hang = getenv("ZERO_RTHREAD_HANG") && atoi(getenv("ZERO_RTHREAD_HANG"));
    if ((e = getenv("ZERO_RTHREAD_ARENA_KB")))
        q_ring_sz = ((gu32)atoi(e) * 1024u + 15u) & ~15u;
    if ((e = getenv("ZERO_RTHREAD_SLOTS")))
        q_nslots = atoi(e);
    if (q_nslots < 2) q_nslots = 2;
    if (q_nslots > GFXQ_MAXSLOTS) q_nslots = GFXQ_MAXSLOTS;
    q_lag = (gu32)q_nslots - 1u;
    if (q_stress) { q_gs ^= q_stress * 2654435761u; q_rs ^= q_stress * 40503u; if (!q_gs) q_gs = 1; if (!q_rs) q_rs = 1; }
    if ((e = getenv("ZERO_NATIVE")) && atoi(e) == 1)
        gfx_native_prealloc();                         /* task 6.21: before the game's heap has churned */
    if ((e = getenv("ZERO_NATIVE")) && atoi(e) >= 2)
        gfx_native2_prealloc();                        /* task 6.23: the identity table, the same way */
    if ((e = getenv("ZERO_NATIVE")) && atoi(e) == 3)
        gfx_skin_setup();                              /* task 6.25: the skin arena (heap, once) and the render side's skin tables */
    if (!gfxq_mode)
        return;
    gfxq_lt = q_verify || q_measure;
    if (q_copy) {                                     /* the hand-off ring, once, here (never later: the console's heap fragments) */
        static gu8 *raw;
        raw = (gu8 *)malloc((size_t)q_ring_sz + 16u);
        if (!raw)
            plat_fatal("gfx: out of memory (render queue ring of %u KiB; rarena=KiB makes it smaller)", (unsigned)(q_ring_sz / 1024));
        q_ring = (gu8 *)(((uintptr_t)raw + 15u) & ~(uintptr_t)15);
        gfxq_stats.ring_size = q_ring_sz;
    }
    if (gfxq_mode == 1) {
        if (!plat_thread_create || !plat_sem_create || !plat_sem_wait || !plat_sem_post)
            plat_fatal("gfx: ZERO_RTHREAD=1 but this build has no thread support");
        q_items = plat_sem_create(0); q_free = plat_sem_create((uint32_t)q_nslots - 1u); q_rb = plat_sem_create(0); q_space = plat_sem_create(0); sk_sem = plat_sem_create(0);
        if (!q_items || !q_free || !q_rb || !q_space || !sk_sem)
            plat_fatal("gfx: cannot create the render queue semaphores");
    }
    if (getenv("ZERO_RTHREAD_FPDIAG"))
        plat_log("rthread: FPSCR on the game thread 0x%08x\n", q_fpscr());
    q_cur = gfxq_mode == 2 ? (Rec *)calloc(1, sizeof(Rec)) : &q_slot[0];
    if (!q_cur) ALLOC_DIE("gfx_rthread.lag_rec0", sizeof(Rec));
    gfxq_stats.g_wait_us = (uint32_t *)calloc(QT_MAX, 4); gfxq_stats.g_copy_us = (uint32_t *)calloc(QT_MAX, 4);
    gfxq_stats.r_exec_us = (uint32_t *)calloc(QT_MAX, 4); gfxq_stats.r_idle_us = (uint32_t *)calloc(QT_MAX, 4);
    gfxq_stats.r_present_us = (uint32_t *)calloc(QT_MAX, 4); gfxq_stats.g_rb_us = (uint32_t *)(ALLOC_INJ("gfx_rthread.stats") ? 0 : calloc(QT_MAX, 4));
    if (!gfxq_stats.g_wait_us || !gfxq_stats.g_copy_us || !gfxq_stats.r_exec_us || !gfxq_stats.r_idle_us || !gfxq_stats.r_present_us || !gfxq_stats.g_rb_us) ALLOC_DIE("gfx_rthread.stats", 6u * QT_MAX * 4u);
    plat_log("rthread: mode %d (%s), %d record slots, copy policy %d, verify=%d measure=%d stress=%u hocopy=%d\n", gfxq_mode, gfxq_mode == 1 ? "render thread" : "lag simulation, one thread",
             q_nslots, q_copy, q_verify, q_measure, (unsigned)q_stress, q_hocopy);
    if (gfxq_mode == 1) {
        q_thread = plat_thread_create(render_main, 0, 256u * 1024u);
        if (!q_thread)
            plat_fatal("gfx: ZERO_RTHREAD=1: the render thread could not be created");
    }
    ho_setup();
    if (q_hofast && (ho_on || q_copy != 1 || !q_static)) {
        plat_log("hofast: not used (%s)\n", ho_on ? "hoasync is on" : "needs copy policy 1 and the static rule");
        q_hofast = 0;
    }
    if (q_hofast & 1) q_hit = (QHit *)calloc(QH_N, sizeof *q_hit);
    if (q_hofast & 1 && !q_hit) { plat_log("hofast: out of memory for the classification cache, lever A off\n"); q_hofast &= ~1u; }
    if (q_hofast) plat_log("hofast: mask %u (1 classification cache, 2 VU1 arrays in place, 4 merged copy runs, 8 NOP tag halves)%s%s\n", (unsigned)q_hofast, q_hf_verify ? ", VERIFY" : "", q_hf_neg ? ", NEGATIVE CONTROL" : "");
}

/* The platform's gfx_sink_select is deferred in thread mode: the backend must be created on the render thread. */
int gfxq_defer_select(const char *list)
{
    gfxq_setup();
    if (gfxq_mode != 1)
        return 0;
    snprintf(q_select, sizeof q_select, "%s", list ? list : "");
    q_have_select = 1;
    return 1;
}

static void q_stats_tick(gu32 tick)
{
    if (!gfxq_stats.g_wait_us)
        return;
    if (tick < QT_MAX) {
        gfxq_stats.g_wait_us[tick] = (uint32_t)q_wait_acc;
        gfxq_stats.g_copy_us[tick] = (uint32_t)q_copy_acc;
    }
    gfxq_stats.g_wait_total += q_wait_acc; gfxq_stats.g_copy_total += q_copy_acc;
    if (q_tick_copied > gfxq_stats.copied_max) gfxq_stats.copied_max = q_tick_copied;
    if (q_copylog) fprintf(q_copylog, "%u %u %u %u %u\n", (unsigned)tick, (unsigned)q_tick_copied, (unsigned)q_tick_inplace, (unsigned)q_tick_big, (unsigned)q_tick_flush);   /* ZERO_RT_COPYLOG: bytes copied / left in place per tick (merged with the game mode by the session report) */
    q_wait_acc = q_copy_acc = 0; q_tick_copied = q_tick_inplace = q_tick_big = q_tick_flush = 0;
}

/* wait until the render thread has run everything handed over so far (the current record is cut short: it is not a tick end). */
static void q_flush_wait(int reg)                  /* reg: the game-thread region (gt_prof.h) the wait is booked in */
{
    uint64_t t0 = q_now();
    if (gfxq_mode == 2) {
        gu32 i;
        for (i = 0; i < q_npend; i++) { exec_rec(q_pend[i]); rec_free(q_pend[i]); }
        q_npend = 0;
        exec_rec(q_cur);
        rec_reset(q_cur);
        if (gfxq_lt) vt_retire(0);
        q_release(q_rh);
        return;
    }
    {
        int g = gt_enter(reg);
        rec_op(OP_SYNC, 0);
        q_submit(REC_PART, 0);
        q_wait(q_rb, "the render thread to run everything handed over (drain)");
        gt_leave(g);
    }
    gfxq_stats.rb_wait_total += q_now() - t0;
    gfxq_stats.arena_flushes++; q_tick_flush++;
}

/* the copy itself: both ends 16-byte aligned (parts are qword data, the ring is aligned) -> 32-byte struct moves, which gcc turns into ldm/stm of eight registers. Measured in the ARM replay: the
 * libc memcpy of the 3DS toolchain took about 1.9 instructions per byte on these runs (task 6.14, docs). */
typedef struct { gu32 w[8]; } Q32;
static inline void q_copy_loop(gu8 *dst, const gu8 *src, gu32 n, int pf)
{
    while (n >= 64) {
        Q32 a, b;
        if (pf) {                                      /* pld on ARM11 (32-byte lines: the two lines of the iteration after next); never faults, also past the end of the block */
            __builtin_prefetch(src + 128); __builtin_prefetch(src + 160);
            if (pf == 2) { __builtin_prefetch(dst + 128, 1); __builtin_prefetch(dst + 160, 1); }
        }
        a = ((const Q32 *)src)[0]; b = ((const Q32 *)src)[1];
        ((Q32 *)dst)[0] = a; ((Q32 *)dst)[1] = b;
        dst += 64; src += 64; n -= 64;
    }
    if (n) memcpy(dst, src, n);
}
static void q_copy_run(gu8 *dst, const gu8 *src, gu32 n)
{
    if (((uintptr_t)dst | (uintptr_t)src) & 15u) { memcpy(dst, src, n); return; }
    if (q_hocopy) q_copy_loop(dst, src, n, q_hocopy); else q_copy_loop(dst, src, n, 0);
}

/* task 6.38 (ZERO_HOBENCH=1, 3ds key hobench, default off): start-up micro-benchmark of the hand-off copy, one log line per block size. MB/s (bytes per us) of four routines: libc memcpy, q_copy_loop
 * (the hand-off's loop), the same with pld of the source, with pld of source and destination. Cold: the caches are first swept with a 3 MB read, then blocks are copied from distinct places of a
 * 3 MB source into a 3 MB destination (stride = block size rounded to 1 KB, at most 4096 blocks); warm: one block copied again and again. Runs once, before the ring exists; the buffers are freed. */
static void q_hobench(void)
{
    enum { REG = 3u << 20 };
    static const gu32 sz[4] = { 64, 1024, 16384, 262144 };
    gu8 *sr = (gu8 *)malloc(REG + 16), *dr = (gu8 *)malloc(REG + 16), *fl = (gu8 *)malloc(REG + 16);
    gu32 si, v, k;
    volatile gu32 sink = 0;
    if (!sr || !dr || !fl) { plat_log("hobench: out of memory, skipped\n"); free(sr); free(dr); free(fl); return; }
    sr = (gu8 *)(((uintptr_t)sr + 15u) & ~(uintptr_t)15); dr = (gu8 *)(((uintptr_t)dr + 15u) & ~(uintptr_t)15); fl = (gu8 *)(((uintptr_t)fl + 15u) & ~(uintptr_t)15);
    memset(sr, 0x5a, REG); memset(dr, 0, REG); memset(fl, 1, REG);
    for (si = 0; si < 4; si++) {
        const gu32 n = sz[si], stride = (n + 1023u) & ~1023u;
        gu32 nb = REG / stride, reps = (1u << 20) / n;
        double mb[2][4];
        char line[400];
        int len;
        if (nb > 4096) nb = 4096;
        if (reps < 4) reps = 4;
        for (v = 0; v < 4; v++) {
            uint64_t t0, t1;
            gu32 s = 0;
            for (k = 0; k < REG; k += 32) s += fl[k];             /* the sweep */
            sink += s;
            t0 = q_now();
            for (k = 0; k < nb; k++) {
                gu8 *d = dr + (size_t)k * stride; const gu8 *r = sr + (size_t)k * stride;
                if (v == 0) memcpy(d, r, n); else q_copy_loop(d, r, n, (int)v - 1);
            }
            t1 = q_now();
            mb[0][v] = t1 > t0 ? (double)nb * n / (double)(t1 - t0) : 0.0;
            if (v == 0) memcpy(dr, sr, n); else q_copy_loop(dr, sr, n, (int)v - 1);
            t0 = q_now();
            for (k = 0; k < reps; k++) { if (v == 0) memcpy(dr, sr, n); else q_copy_loop(dr, sr, n, (int)v - 1); }
            t1 = q_now();
            mb[1][v] = t1 > t0 ? (double)reps * n / (double)(t1 - t0) : 0.0;
        }
        len = snprintf(line, sizeof line, "hobench %6u B: cold MB/s memcpy %.1f loop %.1f loop+pld %.1f loop+pld(src,dst) %.1f | warm memcpy %.1f loop %.1f loop+pld %.1f loop+pld(src,dst) %.1f\n", (unsigned)n,
                       mb[0][0], mb[0][1], mb[0][2], mb[0][3], mb[1][0], mb[1][1], mb[1][2], mb[1][3]);
        (void)len;
        plat_log("%s", line);
    }
    {                                                    /* the hand-off's real pattern: runs of about 230 bytes (task 6.38 counters) from scattered places, to a contiguous destination; cold */
        enum { NB = 2048, RN = 224 };
        gu32 *off = (gu32 *)malloc(NB * sizeof *off), x = 12345u, s = 0;
        double mb[4];
        if (off) {
            for (k = 0; k < NB; k++) { x = x * 1664525u + 1013904223u; off[k] = ((x >> 8) % (REG / 16u - RN / 16u)) * 16u; }
            for (v = 0; v < 4; v++) {
                uint64_t t0, t1;
                for (k = 0; k < REG; k += 32) s += fl[k];
                sink += s;
                t0 = q_now();
                for (k = 0; k < NB; k++) {
                    if (v >= 2 && k + 4 < NB) { __builtin_prefetch(sr + off[k + 4]); __builtin_prefetch(sr + off[k + 4] + 32); }
                    if (v == 3) { __builtin_prefetch(dr + (size_t)(k + 1) * RN, 1); __builtin_prefetch(dr + (size_t)(k + 1) * RN + 32, 1); }
                    if (v == 0) memcpy(dr + (size_t)k * RN, sr + off[k], RN); else q_copy_loop(dr + (size_t)k * RN, sr + off[k], RN, v == 1 ? 0 : 1);
                }
                t1 = q_now();
                mb[v] = t1 > t0 ? (double)NB * RN / (double)(t1 - t0) : 0.0;
            }
            plat_log("hobench scattered %u x %u B: cold MB/s memcpy %.1f loop %.1f loop + prefetch of the source 4 runs ahead %.1f + destination %.1f\n", (unsigned)NB, (unsigned)RN, mb[0], mb[1], mb[2], mb[3]);
            free(off);
        }
    }
    free(sr); free(dr); free(fl);
}


static inline int q_ring_fits(gu32 need, gu32 *padp)
{
    gu32 used = q_rh - __atomic_load_n(&q_rt, __ATOMIC_ACQUIRE), pad;
    if (!used) q_roff = 0;                          /* nothing outstanding: the ring is empty, start at its beginning */
    pad = q_roff + need > q_ring_sz ? q_ring_sz - q_roff : 0;
    *padp = pad;
    return q_ring_sz - used >= pad + need;
}

/* `need` bytes (a multiple of 16, at most the ring size) of hand-off memory, contiguous. Waits (render thread) or runs older records (lag simulation) until they are free. */
static gu8 *q_ring_alloc(gu32 need)
{
    gu32 pad;
    uint64_t t0 = 0;
    int waited = 0;
    while (!q_ring_fits(need, &pad)) {
        if (!waited) { waited = 1; t0 = q_now(); gfxq_stats.ring_waits++; q_tick_flush++; }
        if (gfxq_mode == 2) {                         /* one thread: run the oldest record, or the unfinished one when nothing else is pending */
            if (q_npend) {
                gu32 re = q_pend[0]->rend;
                exec_rec(q_pend[0]); rec_free(q_pend[0]);
                memmove(q_pend, q_pend + 1, (q_npend - 1) * sizeof q_pend[0]); q_npend--;
                q_release(re);
            } else {
                exec_rec(q_cur); rec_reset(q_cur); if (gfxq_lt) vt_retire(0); q_release(q_rh);
            }
            continue;
        }
        if (q_cur->n)
            q_submit(REC_PART, 0);                    /* what this record holds can only be released once it is handed over and run */
        __atomic_store_n(&q_space_wait, 1, __ATOMIC_SEQ_CST);
        if (q_ring_fits(need, &pad))
            break;
        { int g = gt_enter(GT_W_RING); q_wait(q_space, "ring space"); gt_leave(g); }
        if (gfxq_dead)
            break;                                    /* shutting down with a dead render thread: nobody reads the ring any more */
    }
    if (waited && gfxq_mode == 1) q_wait_acc += q_now() - t0;
    if (pad) q_roff = 0;
    {
        gu8 *c = q_ring + q_roff;
        gu32 used = q_rh - __atomic_load_n(&q_rt, __ATOMIC_ACQUIRE) + pad + need;
        q_rh += pad + need; q_roff += need;
        if (q_roff == q_ring_sz) q_roff = 0;
        if (used > gfxq_stats.ring_hw) gfxq_stats.ring_hw = used;
        if (used > q_tick_ring_hw) q_tick_ring_hw = used;
        return c;
    }
}

/* task 6.22 (mprof): one copied run of source-adjacent parts; runb[kind] = bytes of each kind in it. 1 run in mp_hmask+1 is timed, its time shared out by bytes. */
static void mp_copy_run(gu8 *dst, const gu8 *src, gu32 n, gu64 *runb)
{
    static uint32_t cn;
    uint64_t t0 = 0, dt = 0;
    gu64 tot = 0;
    int k;
    gfxq_ho_cnt[0]++;
#ifdef PORT_HOSTUDY
    hs_run_n++; hs_run_bytes += n; hs_run_lines += (gu32)(((uintptr_t)src + n - 1) >> 5) - (gu32)((uintptr_t)src >> 5) + 1;
#endif
    if (!mp_on) { q_copy_run(dst, src, n); return; }
    if (!(cn++ & mp_hmask)) t0 = plat_clock();
    q_copy_run(dst, src, n);
    if (t0) { dt = plat_clock() - t0; mp_v[MPV_HPAIR]++; }
    for (k = 0; k < MPK_N; k++) tot += runb[k];
    for (k = 0; k < MPK_N; k++) {
        if (t0 && runb[k] && tot) { mp_v[MPV_HS_T + 3 * MPK_N + k] += dt * runb[k] / tot; mp_v[MPV_HS_M + 3 * MPK_N + k] += runb[k]; mp_v[MPV_HS_N + 3 * MPK_N + k]++; }
        mp_v[MPV_HM_M + 3 * MPK_N + k] += runb[k];
        runb[k] = 0;
    }
}
#define MP_COPYRUN(dst, src, n, runb) mp_copy_run(dst, src, n, runb)

/* The transfer with its parts cut where an image run of Q_IMG_MIN bytes or more begins and ends (offsets are 16-byte multiples): the pieces are parts of their own, so a
 * model's texture upload (setup qwords + IMAGE data in one REF part) is a copied head and an in-place tail. The parser sees the same byte stream (the sinks hash the
 * concatenation, VIF entry boundaries do not move: the cuts are on qword boundaries). */
static gu32 q_split(const GfxDma *d)
{
    gu32 i, r = 0, n = 0, need = d->nparts + 2 * q_nruns + 1;
    if (need > q_xpcap) {
        q_xpcap = need * 2;
        q_xp = (GfxPart *)realloc(q_xp, q_xpcap * sizeof *q_xp);
        q_xpimg = (gu8 *)realloc(q_xpimg, q_xpcap);
        if (!q_xp || !q_xpimg) plat_fatal("gfx: out of memory (parts)");
    }
    for (i = 0; i < d->nparts; i++) {
        const GfxPart *p = &d->parts[i];
        gu32 pos = 0;
        while (r < q_nruns && q_runs[r].part == i) {
            const QRun *u = &q_runs[r++];
            q_runb[u->off != 0][u->len >= Q_IMG_MIN] += u->len;
            if (u->len < Q_IMG_MIN || !p->addr || ((p->tte >> 4) & 3) != 0)
                continue;                                 /* too small (or not REF-type data): stays in the copied piece */
            if (u->off > pos) { q_xpimg[n] = 0; q_xp[n] = *p; q_xp[n].p += pos; q_xp[n].n = u->off - pos; q_xp[n].addr += pos; n++; }
            q_xpimg[n] = 1; q_xp[n] = *p; q_xp[n].p += u->off; q_xp[n].n = u->len; q_xp[n].addr += u->off; n++;
            pos = u->off + u->len;
        }
        if (pos < p->n) { q_xpimg[n] = 0; q_xp[n] = *p; q_xp[n].p += pos; q_xp[n].n = p->n - pos; q_xp[n].addr = p->addr ? p->addr + pos : 0; n++; }
        else if (!p->n) { q_xpimg[n] = 0; q_xp[n++] = *p; }
        while (r < q_nruns && q_runs[r].part == i) r++;
    }
    return n;
}

/* hal.h HAL_DRAIN_GFX: the render thread has finished every record handed over so far, and the current one is cut short and handed over (the HAL is about to write game memory
 * that an upload may still be read from in place). Cheap when the queue is empty. */
static void gfxq_drain_do(void)
{
    HO_JOIN();                                        /* task 6.71: the jobs read game memory and the epoch as it was before the writer */
    gfx_native_epoch++;                               /* task 6.21: a HAL writer is about to rewrite game memory: what a native record read before may be different after */
    { static int nd = -1; if (nd < 0) nd = getenv("ZERO_RT_NODRAIN") != 0; if (nd) return; }   /* test only: the negative test of the writer list (run_rthread.sh) */
    if (gfxq_mode == 1 && !q_cur->n && __atomic_load_n(&q_wr, __ATOMIC_ACQUIRE) == __atomic_load_n(&q_rd, __ATOMIC_ACQUIRE))
        return;
    if (gfxq_mode)
        q_flush_wait(GT_W_DRAIN);
    gfxq_stats.drains++;
    { static int dl = -1; if (dl < 0) dl = getenv("ZERO_RT_DRAINLOG") != 0; if (dl) plat_log("DRAIN tick %u from %p\n", (unsigned)q_game_tick + 1, __builtin_return_address(0)); }
}

/* task 6.47: ZERO_DRAINSTAT=file: one line per drain call ("tick caller_address waited(0/1) wait_us epoch_after"), for the per-tick counts and wait times of the cost table (no effect without the key) */
void gfxq_drain(void)
{
    static int ds = -1; static FILE *dsf;
    uint64_t t0, w0;
    if (ds < 0) { const char *e = getenv("ZERO_DRAINSTAT"); dsf = e ? fopen(e, "w") : 0; ds = dsf != 0; }
    if (!ds) { gfxq_drain_do(); return; }
    t0 = q_now(); w0 = gfxq_stats.drains;
    gfxq_drain_do();
    fprintf(dsf, "%u %p %d %u %u\n", (unsigned)q_game_tick + 1, __builtin_return_address(0), gfxq_stats.drains != w0, (unsigned)(q_now() - t0), (unsigned)gfx_native_epoch);
    fflush(dsf);
}

/* task 6.72 lever C: the copies of a transfer as few runs as the sources allow. A tag half (the two VIF words of a tag, 8 bytes) is copied as the whole 16-byte tag (the ring slot is 16 bytes either way), so the tags of a
 * tag array are source-adjacent; up to three runs stay open, so the tags and the data of two or three buffers (tag array, packet buffer) each grow into one run. The parts keep their own pointers in the ring and their
 * own lengths: the record the parser reads is the same. Returns the bytes used in the ring (the sum of the parts padded to 16, as the one-run loop gives). */
typedef struct { const gu8 *src; gu32 len, dst; } QHRun;
static QHRun *q_hf_run; static gu32 *q_hf_ro; static gu32 q_hf_cap;
static gu32 q_hf_copy(const GfxDma *d, GfxPart *parts, gu8 *c, gu64 *runb)
{
    gu32 i, nr = 0, off = 0, rr = 0;
    int slot[3] = { -1, -1, -1 };
    if (d->nparts > q_hf_cap) {
        q_hf_cap = d->nparts * 2;
        q_hf_run = (QHRun *)realloc(q_hf_run, q_hf_cap * sizeof *q_hf_run);
        q_hf_ro = (gu32 *)realloc(q_hf_ro, q_hf_cap * 2 * sizeof *q_hf_ro);
        if (!q_hf_run || !q_hf_ro) plat_fatal("gfx: out of memory (copy runs)");
    }
    for (i = 0; i < d->nparts; i++) {
        const gu8 *src; gu32 nn, pre = 0, rel; int k, hit = -1;
        if (!parts[i].n || !q_copy || q_keep[i]) continue;
        src = d->parts[i].p; nn = parts[i].n;
        if ((parts[i].tte & 1) && nn == 8 && ((uintptr_t)src & 15u) == 8u) { src -= 8; nn = 16; pre = q_hf_neg ? 0 : 8; }
        for (k = 0; k < 3; k++)
            if (slot[k] >= 0 && !(q_hf_run[slot[k]].len & 15u) && q_hf_run[slot[k]].src + q_hf_run[slot[k]].len == src) { hit = k; break; }
        if (hit >= 0) { rel = q_hf_run[slot[hit]].len; q_hf_ro[2 * i] = (gu32)slot[hit]; q_hf_run[slot[hit]].len += nn; }
        else {
            q_hf_run[nr].src = src; q_hf_run[nr].len = nn; rel = 0; q_hf_ro[2 * i] = nr;
            slot[rr++ % 3] = (int)nr; nr++;
        }
        q_hf_ro[2 * i + 1] = rel + pre;
        if (mp_on) runb[(d->parts[i].tte >> 8) & 15] += parts[i].n;
    }
    for (i = 0; i < nr; i++) { q_hf_run[i].dst = off; off += (q_hf_run[i].len + 15u) & ~15u; }
    for (i = 0; i < d->nparts; i++) {
        if (!parts[i].n || !q_copy || q_keep[i]) continue;
        parts[i].p = c + q_hf_run[q_hf_ro[2 * i]].dst + q_hf_ro[2 * i + 1];
        parts[i].tte |= 8u;
    }
    for (i = 0; i < nr; i++) MP_COPYRUN(c + q_hf_run[i].dst, q_hf_run[i].src, q_hf_run[i].len, runb);
    q_hf_n[5] += nr;
    return off;
}

static void gfxq_dma_chunk(const GfxDma *dd, int timed)       /* timed: books its copy time in q_copy_acc (the splitter below does that once for all its chunks) */
{
    DmaHdr *h;
    gu8 *pl;
    GfxPart *parts;
    GfxDma xd;
    const GfxDma *d = dd;
    gu32 i, segb = (dd->nseg * 4u + 7u) & ~7u, shadow = gfxq_lt != 0, need = 0;
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    uint64_t t0;
    int big = 0;
    gu8 *ring_c = 0;
    int gg;

    if (gfxq_mode == 0) {
        GT_CALL(HO_PARSE, gfx_dma_exec(dd));
        return;
    }
    if (gfxq_mode == 1)
        q_stress_delay(&q_gs);
    t0 = timed ? q_now() : 0;
    gg = gt_enter(GT_HO_CLASS);
#ifdef PORT_HOSTUDY
    gu64 hs_k0[8]; memcpy(hs_k0, q_kind, sizeof hs_k0); hs_cl_lines = hs_cl_gtags = 0; hs_lastl = 0; hs_run_n = hs_run_bytes = hs_run_lines = 0;
#endif
    q_classify(dd);
    if (q_nruns && q_copy == 1) {
        xd = *dd; xd.nparts = q_split(dd); xd.parts = q_xp;
        d = &xd;
    }
    if (d->nparts > q_keepcap) {
        q_keepcap = d->nparts * 2;
        q_keep = (gu8 *)realloc(q_keep, q_keepcap);
        if (!q_keep) plat_fatal("gfx: out of memory (copy decisions)");
    }
    {                                                /* q_keep[i]: 0 piece i is copied, 1 read in place (image run), 2 read in place (static model data); one pass, also the bytes to copy */
        const int decide = q_copy == 1 || q_copy == 3, stat_on = q_copy == 1 && q_static;
        const uintptr_t ee0 = (uintptr_t)&port_ee_ram[0];
        for (i = 0; i < d->nparts; i++) {
            const GfxPart *p = &d->parts[i];
            gu8 k = 0;
            uint64_t mt0 = 0;
            gu32 mk = mp_on ? (p->tte >> 8) & 15 : 0;
            if (decide) {
                if (mp_on) { static uint32_t mn; if (!(mn++ & mp_hmask)) mt0 = plat_clock(); }
                k = (gu8)q_zero_copy(p, sp, q_run_of(d, i));
                if (!k && stat_on && q_static_ok(p, ee0)) k = 2;
                if (!k && (q_hofast & 2) && p->n && p->addr && !(p->tte & 1) && ((p->tte >> 4) & 3) == 0 && hal_vu1_prog_range && hal_vu1_prog_range(p->p, p->n)) { k = 2; q_hf_n[4]++; }   /* task 6.72 lever B: the VU1 microcode arrays are written once at start (verify: write-protected and compared) */
                if (mt0) { mp_v[MPV_HS_T + 2 * MPK_N + mk] += plat_clock() - mt0; mp_v[MPV_HS_M + 2 * MPK_N + mk]++; mp_v[MPV_HS_N + 2 * MPK_N + mk]++; mp_v[MPV_HPAIR]++; }
                if (mp_on) mp_v[MPV_HM_M + 2 * MPK_N + mk]++;
            }
            q_keep[i] = k;
#ifdef PORT_GFX_DIAG
            if (gfx_src_on) gfx_src_ho((p->tte >> 8) & 0x1ffu, 0, k ? p->n : 0, 1);
#endif
            if (!q_copy || !p->n)
                continue;
            if (mp_on) mp_v[(k == 0 ? MPV_HC_COP : k == 2 ? MPV_HC_STA : MPV_HC_INP) + mk] += p->n;
            if (!k)
                need += (p->n + 15u) & ~15u;
            else {
                if (k == 2) gfxq_stats.static_bytes += p->n;
                else gfxq_stats.inplace_bytes += p->n;
                q_tick_inplace += p->n;
            }
        }
    }
#ifdef PORT_HOSTUDY
    if (hs_act()) {
        gu32 pi, nk0 = 0, nk1 = 0, nk2 = 0;
        for (pi = 0; pi < d->nparts; pi++) { nk0 += q_keep[pi] == 0; nk1 += q_keep[pi] == 1; nk2 += q_keep[pi] == 2; }
        fprintf(hs_f, "H %u %u %u %u %u %u %u %u %u %u %u %u", (unsigned)q_game_tick + 1, (unsigned)d->ch, (unsigned)dd->nparts, (unsigned)d->nparts, nk0, nk1, nk2, (unsigned)hs_cl_lines, (unsigned)hs_cl_gtags, (unsigned)q_nruns, (unsigned)d->nseg, (unsigned)d->total);
        for (pi = 0; pi < 7; pi++) fprintf(hs_f, " %llu", (unsigned long long)(q_kind[pi] - hs_k0[pi]));
        fprintf(hs_f, "\n");
        if (!getenv("ZERO_HOSTUDY_NOP")) for (pi = 0; pi < d->nparts; pi++) {
            const GfxPart *pp = &d->parts[pi]; gu32 h = 2166136261u, b;
            if (q_keep[pi] != 1 && pp->n <= 262144u) for (b = 0; b < pp->n; b++) h = (h ^ pp->p[b]) * 16777619u;
            fprintf(hs_f, "P %u %u %u %08x %u %x %u %08x %08x\n", (unsigned)q_game_tick + 1, (unsigned)d->ch, pi, (unsigned)pp->addr, (unsigned)pp->n, (unsigned)pp->tte, (unsigned)q_keep[pi], (unsigned)h, (unsigned)((uintptr_t)pp->p - (uintptr_t)&port_ee_ram[0]));
        }
    }
#endif
    gt_leave(gg); gg = gt_enter(GT_HO_COPY);
    if (q_biglog && need >= q_bigmin) {
        gu32 k, nr = 0, rg[48], rb[48], rn[48];
        fprintf(q_biglog, "tick %u ch %u start %08x need %u parts %u (ring used %u):", (unsigned)q_game_tick + 1, (unsigned)d->ch, (unsigned)d->start, (unsigned)need, (unsigned)d->nparts, (unsigned)(q_rh - __atomic_load_n(&q_rt, __ATOMIC_ACQUIRE)));
        for (k = 0; k < d->nparts; k++) {                       /* copied bytes by 64 KB source region */
            gu32 reg = d->parts[k].addr >> 16, j;
            if (!d->parts[k].n || q_keep[k]) continue;
            for (j = 0; j < nr && rg[j] != reg; j++) {}
            if (j == nr) { if (nr == 48) continue; rg[nr] = reg; rb[nr] = rn[nr] = 0; nr++; }
            rb[j] += d->parts[k].n; rn[j]++;
        }
        for (k = 0; k < nr; k++) fprintf(q_biglog, " [%08x %ux %u]", (unsigned)(rg[k] << 16), (unsigned)rn[k], (unsigned)rb[k]);
        fprintf(q_biglog, "\n");
    }
    if (need && need <= q_ring_sz)
        ring_c = q_ring_alloc(need);
    h = (DmaHdr *)rec_op(OP_DMA, (gu32)sizeof *h + segb + d->nparts * (gu32)sizeof(GfxPart) + (shadow ? d->nparts * (gu32)sizeof(gu8 *) : 0) + (q_chk ? d->nparts * (gu32)sizeof(gu8 *) : 0));
    pl = (gu8 *)(h + 1);
    h->ch = d->ch; h->mod = d->mod; h->tte = d->tte; h->nseg = d->nseg; h->nparts = d->nparts; h->total = d->total; h->start = d->start; h->shadow = (gu32)shadow | (q_chk ? 2u : 0u); h->ident = d->ident;
    memcpy(pl, d->segs, d->nseg * 4u);
    parts = (GfxPart *)(pl + segb);
    memcpy(parts, d->parts, d->nparts * sizeof(GfxPart));
    if (q_copy == 1)
        for (i = 0; i < d->nparts; i++)
            if (q_keep[i] && parts[i].n)
                parts[i].tte |= q_keep[i] == 2 ? 0x48u : 4u;   /* bit 2: image read in place, the parser checks that it is image data in full (class_bad); bit 6: static model data read in place, with bit 3 too: the parser must not keep a pointer into it past the transfer (a writer that drained may rewrite it later in the tick) */
    if (need) {
        gu8 *c;
        gu32 off = 0;
        if (need <= q_ring_sz) {
            c = ring_c;                               /* taken before the record's op was written (q_ring_alloc may hand the record over) */
        } else {                                      /* one transfer bigger than the whole ring: no copy, read in place while the game thread waits (q_flush_wait below) */
            big = 1; q_tick_big += need; gfxq_stats.oversize++;
            c = 0;
        }
        gu64 mp_runb[MPK_N];
        const gu8 *run_src = 0;                       /* a run of source-adjacent parts (83 % of the model packet parts are) is one memcpy; the copies stay adjacent (such parts are 16-byte multiples) */
        gu32 run_off = 0, run_n = 0;
        if (mp_on) memset(mp_runb, 0, sizeof mp_runb);
        if ((q_hofast & 4) && !big) {
            off = q_hf_copy(d, parts, c, mp_runb);
            if (off != need) plat_fatal("hofast: ring bytes %u, expected %u", (unsigned)off, (unsigned)need);
        } else
        for (i = 0; i < d->nparts; i++) {
            if (parts[i].n && q_copy && !q_keep[i]) {
                if (big) {
                    parts[i].tte |= 8u;               /* not copied, but the parser must not keep pointers past the transfer either */
                    continue;
                }
                if (q_hocopy && i + Q_HO_LA < d->nparts) {   /* task 6.38: the sources of the parts a few places on are read from memory the game wrote some time ago: ask for their first lines now, while this part is copied */
                    const GfxPart *la = &d->parts[i + Q_HO_LA];
                    if (la->n && !q_keep[i + Q_HO_LA]) { __builtin_prefetch(la->p); __builtin_prefetch(la->p + 32); }
                }
                if (run_n && !(run_n & 15u) && run_src + run_n == d->parts[i].p)
                    run_n += parts[i].n;
                else {
                    if (q_hocopy == 2) { __builtin_prefetch(c + off, 1); __builtin_prefetch(c + off + 32, 1); }   /* the destination lines of the run that starts here, before the run before it is copied */
                    if (run_n)
                        MP_COPYRUN(c + run_off, run_src, run_n, mp_runb);
                    run_src = d->parts[i].p; run_off = off; run_n = parts[i].n;
                }
                if (mp_on) mp_runb[(d->parts[i].tte >> 8) & 15] += parts[i].n;
                parts[i].p = c + off;
#ifdef PORT_GFX_DIAG
                if (gfx_src_on) gfx_src_ho((parts[i].tte >> 8) & 0x1ffu, (parts[i].n + 15u) & ~15u, 0, 0);
#endif
                off += (parts[i].n + 15u) & ~15u;
                parts[i].tte |= 8u;                   /* bit 3: copied (the parser does not keep pointers into a copy past the transfer) */
            }
        }
        if (run_n)
            MP_COPYRUN(c + run_off, run_src, run_n, mp_runb);
#ifdef PORT_HOSTUDY
        if (hs_act()) fprintf(hs_f, "C %u %u %u %u %u %u\n", (unsigned)q_game_tick + 1, (unsigned)d->ch, (unsigned)hs_run_n, (unsigned)hs_run_bytes, (unsigned)hs_run_lines, (unsigned)off);
#endif
        gfxq_stats.copied_bytes += off;
        q_tick_copied += off;
    }
    if (shadow) {
        for (i = 0; i < d->nparts; i++) {
            gu8 *sp = 0;
            if (!(parts[i].tte & 8u) || (parts[i].tte & 0x40u)) {   /* a copied part cannot change under the parser: only the zero-copy ones are watched */
                sp = (gu8 *)malloc(parts[i].n ? parts[i].n : 1);
                if (!sp) ALLOC_DIE("gfx_rthread.shadow_part", parts[i].n);   /* diagnostic shadow copy only */
                memcpy(sp, parts[i].p, parts[i].n);
            }
            ((const gu8 **)(parts + d->nparts))[i] = sp;
        }
    }
    if (q_chk) {                                      /* ZERO_RT_CHKCOPY: the source of every copied part, compared with its copy when the render side runs the transfer */
        const gu8 **og = (const gu8 **)(parts + d->nparts) + (shadow ? d->nparts : 0);
        for (i = 0; i < d->nparts; i++)
            og[i] = (parts[i].tte & 8u) && !(parts[i].tte & 0x40u) && parts[i].n && !big ? d->parts[i].p : 0;
    }
    gt_leave(gg);
    if (timed) q_copy_acc += q_now() - t0;
    gfxq_stats.dma_ops++;
    gfxq_stats.dma_parts += d->nparts;
    if (big)
        q_flush_wait(GT_W_BIG);                       /* the render thread has read the in-place parts before the game goes on */
}


/* ------------------------------------------------------------ task 6.21: native draw records (game thread)
 * The walker has flagged parts (GFXP_NATIVE) whose bytes are a NativeRec of the game. The transfer is cut there: what comes before is handed over as an ordinary DMA op, the record as an
 * op of its own (OP_NATIVE), then the rest, so the render thread runs everything in the order of the chain. The record stands for three parts of VIF data (gfx_native_parts):
 * the mesh and the vertex list are static data of a load area; they are read in place under the rule of task 6.14 (q_static_ok2: in a load area, not volatile, the writers drain the queue
 * first) and the record carries pointers. Where that rule does not hold (not a load area, ZERO_RT_STATIC=0, ZERO_RTHREAD_COPY != 1) the record is expanded into an ordinary
 * transfer of the same three parts, which the copy rule handles as before (the stream is the same bytes). */
/* The classifier has to follow the VIF state the parser will be in (STCYCL decides how long an UNPACK payload is). The state a static mesh and its vertex list leave behind is a function of their
 * bytes and the state they start in, so it is remembered per (mesh, vertex list) like the descriptor lists of the parser (gfx_stream.c): same epoch, same start state, no walk over the data. */
typedef struct { gu32 key[4], kind, epoch, in_cl, in_wl, out_cl, out_wl, valid; } QCT;
#define QCT_N 2048u
static QCT *qct;
static void q_native_classify(const GfxDma *d, const GfxPart *parts, const gu32 *w, int ok)
{
    QC *c = &qc_v;
    QCT *e = 0;
    GfxDma cd;
    if (ok && d->ch == 1 && c->vs == 0 && !c->pend && !c->gleft && !c->bad) {
        if (!qct) { qct = (QCT *)(ALLOC_INJ("gfx_rthread.qct") ? 0 : calloc(QCT_N, sizeof *qct)); if (!qct) ALLOC_FAIL("gfx_rthread.qct", QCT_N * sizeof *qct); }   /* no cache: every record takes the long path */
        if (qct) {
            e = &qct[((parts[0].addr * 0x9e3779b1u ^ parts[1].addr * 0x85ebca6bu ^ (parts[0].n + parts[1].n) * 0xc2b2ae35u) >> 8) & (QCT_N - 1)];
            if (e->valid && e->epoch == w[1] && e->kind == w[0] && e->key[0] == parts[0].addr && e->key[1] == parts[0].n && e->key[2] == parts[1].addr && e->key[3] == parts[1].n &&
                e->in_cl == c->cl && e->in_wl == c->wl) {
                c->cl = e->out_cl; c->wl = e->out_wl;
                gfx_native_cnt[6]++;
                return;
            }
        }
    }
    memset(&cd, 0, sizeof cd); cd.ch = d->ch; cd.mod = d->mod; cd.nparts = 3; cd.parts = parts;
    { gu32 icl = c->cl, iwl = c->wl;
      q_classify(&cd);
      if (e && c->vs == 0 && !c->bad && !c->pend && !c->gleft) {
          e->valid = 1; e->epoch = w[1]; e->kind = w[0]; e->in_cl = icl; e->in_wl = iwl; e->out_cl = c->cl; e->out_wl = c->wl;
          e->key[0] = parts[0].addr; e->key[1] = parts[0].n; e->key[2] = parts[1].addr; e->key[3] = parts[1].n;
      } else if (e) e->valid = 0; }
}

static const gu32 q_no_seg[2];                       /* the cut transfers have no tag words of their own (a non-null pointer for the memcpy of 0 words) */
/* ---- native=2 records (port_native2.h) ----
 * Header and material records have no pointers: they are copied into the ring op as they are. A draw record points to static data of a load area (rule of 6.14, plus the pointer table of a
 * gathered vertex packet: its first and last vertex and normal); where the rule does not hold, the packets the game did not build are built here and sent as an ordinary transfer. */
void gfx_native2_exec(const gu32 *w);
void gfx_native2_prealloc(void);
gu32 gfx_n2_parts(const gu32 *w, GfxPart out[3], gu32 code[4], gu8 *gbuf);
static gu8 q_n2_gbuf[(255u + 4u) * 16u] __attribute__((aligned(16)));
static int q_n2_static(const gu32 *w)
{
    const uintptr_t ee0 = (uintptr_t)&port_ee_ram[0];
    GfxPart a;
    gu32 gather = N2D_FORM(w) == N2_F_GATHER;
    if (!q_static || q_copy != 1)
        return 0;
    a.p = GFX_ADDR(w[1]); a.n = N2D_MESHQ(w) * 16u; a.addr = w[1]; a.tte = 0;
    if (!q_static_ok2(&a, ee0, 16))
        return 0;
    if (N2D_FORM(w) == N2_F_SKIN)                  /* task 6.25: the vertex packet is in the skin arena (lifetime rule there), only the mesh packet is static data */
        return 1;
    if (!gather) {
        a.p = GFX_ADDR(w[3]); a.n = N2D_VNQ(w) * 16u; a.addr = w[3];
        return q_static_ok2(&a, ee0, 16);
    }
    {
        const gu32 *vp = (const gu32 *)GFX_ADDR(w[3]);
        gu32 vnum = N2D_VNUM(w), k, idx[4], ni = 0;
        a.p = (const gu8 *)vp; a.n = 48u + 8u * vnum; a.addr = w[3];
        if (!q_static_ok2(&a, ee0, 16))
            return 0;
        if (vnum) { idx[ni++] = 12; idx[ni++] = 13; idx[ni++] = 12 + 2 * (vnum - 1); idx[ni++] = 13 + 2 * (vnum - 1); }
        for (k = 0; k < ni; k++) {
            a.p = GFX_ADDR(vp[idx[k]]); a.n = 16u; a.addr = vp[idx[k]];
            if (!q_static_ok2(&a, ee0, 16))
                return 0;
        }
    }
    return 1;
}
static void q_n2_classify(const GfxDma *d, const gu32 *w, gu32 epoch)
{
    QC *c = &qc_v;
    QCT *e = 0;
    GfxDma cd;
    GfxPart parts[3];
    gu32 code[4], np;
    if (d->ch == 1 && c->vs == 0 && !c->pend && !c->gleft && !c->bad) {
        if (!qct) { qct = (QCT *)(ALLOC_INJ("gfx_rthread.qct2") ? 0 : calloc(QCT_N, sizeof *qct)); if (!qct) ALLOC_FAIL("gfx_rthread.qct2", QCT_N * sizeof *qct); }
        if (qct) {
            gu32 k3 = N2D_FORM(w) == N2_F_SKIN ? N2S_VID(w) : w[3];       /* a skin record names its vertex packet by the vertex prim (the arena address changes every tick) */
            e = &qct[((w[1] * 0x9e3779b1u ^ k3 * 0x85ebca6bu ^ (w[2] + w[4] * 977u) * 0xc2b2ae35u) >> 8) & (QCT_N - 1)];
            if (e->valid && e->epoch == epoch && e->kind == w[0] && e->key[0] == w[1] && e->key[1] == w[2] && e->key[2] == k3 && e->key[3] == w[4] && e->in_cl == c->cl && e->in_wl == c->wl) {
                c->cl = e->out_cl; c->wl = e->out_wl;
                gfx_native_cnt[6]++;
                return;
            }
        }
    }
    np = gfx_n2_parts(w, parts, code, q_n2_gbuf);
    memset(&cd, 0, sizeof cd); cd.ch = d->ch; cd.mod = d->mod; cd.nparts = np; cd.parts = parts;
    { gu32 icl = c->cl, iwl = c->wl;
      q_classify(&cd);
      if (e && c->vs == 0 && !c->bad && !c->pend && !c->gleft) {
          e->valid = 1; e->epoch = epoch; e->kind = w[0]; e->in_cl = icl; e->in_wl = iwl; e->out_cl = c->cl; e->out_wl = c->wl;
          e->key[0] = w[1]; e->key[1] = w[2]; e->key[2] = N2D_FORM(w) == N2_F_SKIN ? N2S_VID(w) : w[3]; e->key[3] = w[4];
      } else if (e) e->valid = 0; }
}
static void q_skin_age(const gu32 *w)               /* task 6.25: the record must be handed over in the interval it was made in or the next one (the rule of the skin arena) */
{
    if (N2D_FORM(w) == N2_F_SKIN) {
        gu32 age = gfx_build_tick - w[10];
        if (age > gfx_sk_cnt[7]) gfx_sk_cnt[7] = age;
        if (age > 1) gfx_sk_cnt[6]++;
        if (sks) sk_sum_note(w);
    }
}
static void q_n2_record(const GfxDma *d, const GfxPart *np)
{
    const gu32 *w = (const gu32 *)np->p;
    gu32 type = w[0] & 0xffu, bytes = np->n, ok, gg;
    if (gfx_native_neg() == 1) { static gu32 nn; if (++nn % 50 == 0) return; }       /* negative test: a record is lost */
    gfx_native_cnt[10] += bytes;
    if (type == N2_HDR || type == N2_MAT) {
        if (gfxq_mode == 0) { GT_CALL(HO_PARSE, gfx_native2_exec(w)); gfx_native_cnt[0]++; return; }
        if (gfxq_mode == 1)
            q_stress_delay(&q_gs);
        gg = gt_enter(GT_HO_COPY);
        memcpy(rec_op(OP_NATIVE2, bytes), w, bytes);
        gt_leave(gg);
        if (qc_v.vs == 0 && !qc_v.pend) { qc_v.cl = 4; qc_v.wl = 4; }                 /* STCYCL 4,4 of the header / material packet */
        gfx_native_cnt[0]++;
        return;
    }
    if (gfxq_mode == 0) {                                         /* one thread: read now */
        gu32 rec[12];
        memcpy(rec, w, N2_REC_BYTES(w));
        rec[5] = q_n2_static(w) ? gfx_native_epoch : 0;
        q_skin_age(w);
        GT_CALL(HO_PARSE, gfx_native2_exec(rec));
        gfx_native_cnt[0]++;
        return;
    }
    if (gfxq_mode == 1)
        q_stress_delay(&q_gs);
    gg = gt_enter(GT_HO_CLASS);
    ok = q_n2_static(w);
    q_skin_age(w);
    if (ok)
        q_n2_classify(d, w, gfx_native_epoch);
    gt_leave(gg);
    if (!ok) {                                                    /* expanded: the packets the game did not build, as an ordinary transfer */
        GfxDma xd;
        GfxPart parts[3];
        gu32 code[4], np2, i, tot = 0;
        np2 = gfx_n2_parts(w, parts, code, q_n2_gbuf);
        memset(&xd, 0, sizeof xd);
        xd.ch = d->ch; xd.mod = d->mod; xd.start = d->start; xd.nparts = np2; xd.parts = parts; xd.segs = q_no_seg;
        for (i = 0; i < np2; i++) tot += parts[i].n;
        xd.total = tot;
        gfx_native_cnt[1]++;
        gfxq_dma_chunk(&xd, 0);
        return;
    }
    gg = gt_enter(GT_HO_COPY);
    {
        gu32 *rw = (gu32 *)rec_op(OP_NATIVE2, N2_REC_BYTES(w));
        memcpy(rw, w, N2_REC_BYTES(w));
        rw[5] = gfx_native_epoch;
        rw[6] = rw[7] = 0;
        if (gfxq_lt) {                                            /* lifetime check: shadow copies of the in-place memory, compared when the record runs and at the end of the tick */
            gu32 gather = N2D_FORM(w) == N2_F_GATHER, n0 = N2D_MESHQ(w) * 16u, n1 = gather ? 48u + 8u * N2D_VNUM(w) : N2D_VNQ(w) * 16u;
            gu8 *s0 = (gu8 *)malloc(n0 ? n0 : 1), *s1 = (gu8 *)malloc(n1 ? n1 : 1);
            if (!s0 || !s1) ALLOC_DIE("gfx_rthread.shadow_native", n0 + n1);   /* lifetime check only */
            memcpy(s0, GFX_ADDR(w[1]), n0); memcpy(s1, GFX_ADDR(w[3]), n1);
            rw[6] = (gu32)(uintptr_t)s0; rw[7] = (gu32)(uintptr_t)s1;
        }
        gfxq_stats.static_bytes += N2D_MESHQ(w) * 16u + (N2D_FORM(w) == N2_F_GATHER || N2D_FORM(w) == N2_F_SKIN ? 0u : N2D_VNQ(w) * 16u);
        q_tick_inplace += N2D_MESHQ(w) * 16u;
    }
    gt_leave(gg);
    gfx_native_cnt[0]++;
}

/* ---- task 6.24 (nbatch=1): a run of native records (one tag of the game, port_native2.h) is ONE hand-off item.
 * The records are walked once here (their sizes follow from their types): header / material / material reference records are copied as they are, a draw record gets the static test of
 * q_n2_static and its epoch stamp; a draw that fails the test is expanded into the packets the game did not build and sent as an ordinary transfer where it stands (the run is cut there).
 * The image classifier of the walker is not run over the records: a header or a material leaves the VIF state at STCYCL 4,4 whatever came before, so only the draws after the last header / material
 * of the run need the remembered state of q_n2_classify (usually one). nbatch=2 runs the full old classification as well and counts a run whose final state differs (gfx_n2_cnt[22]). */
#define Q_RUN_MAXDRAW 4100u
static gu32 q_rd_off[Q_RUN_MAXDRAW];                 /* offsets of the draw records of the run being handed over, in stream order */
static gu8 q_rd_ok[Q_RUN_MAXDRAW];                   /* 1 static (read in place), 0 not static (expanded), 2 lost (negative test) */
static void q_run_stamp(gu8 *c, gu32 from, gu32 to, gu32 *di, gu32 nd, gu32 epoch)     /* the draw records of [from, to) in the copy c (which starts at run offset from) */
{
    for (; *di < nd && q_rd_off[*di] < to; (*di)++) {
        gu32 *rw;
        if (q_rd_ok[*di] != 1 || q_rd_off[*di] < from) continue;
        rw = (gu32 *)(c + (q_rd_off[*di] - from));
        rw[5] = epoch; rw[6] = rw[7] = 0;
        if (gfxq_lt) {                                               /* lifetime check: shadow copies of the in-place memory, compared when the record runs and at the end of the tick */
            gu32 gather = N2D_FORM(rw) == N2_F_GATHER, n0 = N2D_MESHQ(rw) * 16u, n1 = gather ? 48u + 8u * N2D_VNUM(rw) : N2D_VNQ(rw) * 16u;
            gu8 *s0 = (gu8 *)malloc(n0 ? n0 : 1), *s1 = (gu8 *)malloc(n1 ? n1 : 1);
            if (!s0 || !s1) ALLOC_DIE("gfx_rthread.shadow_native", n0 + n1);   /* lifetime check only */
            memcpy(s0, GFX_ADDR(rw[1]), n0); memcpy(s1, GFX_ADDR(rw[3]), n1);
            rw[6] = (gu32)(uintptr_t)s0; rw[7] = (gu32)(uintptr_t)s1;
        }
        gfxq_stats.static_bytes += N2D_MESHQ(rw) * 16u + (N2D_FORM(rw) == N2_F_GATHER || N2D_FORM(rw) == N2_F_SKIN ? 0u : N2D_VNQ(rw) * 16u);
        q_tick_inplace += N2D_MESHQ(rw) * 16u;
    }
}
static void q_run_flush(const gu8 *base, gu32 from, gu32 to, gu32 *di, gu32 nd, gu32 epoch)     /* one op for the records [from, to) of the run */
{
    gu8 *c;
    int g2;
    if (to <= from) return;
    g2 = gt_enter(GT_HO_COPY);
    c = (gu8 *)rec_op(OP_NATIVE2RUN, to - from);
    memcpy(c, base + from, to - from);
    q_run_stamp(c, from, to, di, nd, epoch);
    gt_leave(g2);
}
static void q_n2_run(const GfxDma *d, const GfxPart *np)
{
    const gu8 *base = np->p;
    gu32 total = np->n, o, nd = 0, sstart = 0, di = 0, k = 0, nrec = 0, expanded = 0, hist[4] = { 0, 0, 0, 0 }, nlost = 0;
    gu32 epoch = gfx_native_epoch, pend_n = 0, pend0 = 0;        /* pend: consecutive static draws since the last header / material whose classifier state is not yet applied (first index into q_rd_*) */
    int gg;
    QC s0, s1;
    const int verify = port_n2_batch() == 2;
    static gu32 nneg;
    gfx_native_cnt[10] += total;
    if (gfxq_mode == 0) {                                         /* one thread: read now */
        for (o = 0; o < total; ) {
            const gu32 *rp = (const gu32 *)(base + o);
            gu32 w[12], sz = N2_REC_BYTES(rp);
            if (gfx_native_neg() == 1 && ++nneg % 50 == 0) { o += sz; continue; }
            if ((rp[0] & 0xffu) == N2_DRAW) {
                memcpy(w, rp, sz);
                w[5] = q_n2_static(w) ? gfx_native_epoch : 0;
                q_skin_age(w);
                GT_CALL(HO_PARSE, gfx_native2_exec(w));
            } else
                GT_CALL(HO_PARSE, gfx_native2_exec(rp));
            gfx_native_cnt[0]++;
            o += sz;
        }
        return;
    }
    if (gfxq_mode == 1)
        q_stress_delay(&q_gs);
    gg = gt_enter(GT_HO_CLASS);                                   /* pass 1: sizes, the static test of every draw, the negative test */
    for (o = 0; o < total; ) {
        const gu32 *w = (const gu32 *)(base + o);
        gu32 sz = N2_REC_BYTES(w), type = w[0] & 0xffu, lost = 0;
        if (o + sz > total) plat_fatal("native=2: a run of records ends inside a record");
        if (gfx_native_neg() == 1 && ++nneg % 50 == 0) { lost = 1; nlost++; }       /* negative test: a record is lost */
        if (type == N2_DRAW) {
            if (nd >= Q_RUN_MAXDRAW) plat_fatal("native=2: too many draw records in one run");
            q_rd_off[nd] = o; q_rd_ok[nd++] = lost ? 2 : (gu8)q_n2_static(w);
            q_skin_age(w);
        } else if (lost)
            q_rd_off[nd] = o, q_rd_ok[nd] = 3, nd++;              /* a lost non-draw record is entered as a cut: kind 3 */
        nrec++; hist[type == N2_HDR ? 0 : type == N2_MAT ? 1 : type == N2_MATREF ? 2 : 3]++;
        o += sz;
    }
    gt_leave(gg);
    if (verify) s0 = qc_v;
    for (o = 0; o < total; ) {                                    /* pass 2, stream order */
        const gu32 *w = (const gu32 *)(base + o);
        gu32 sz = N2_REC_BYTES(w), type = w[0] & 0xffu;
        gu32 j = k;                                               /* index into q_rd_* of this record if it is a draw or a lost record */
        int is_listed = type == N2_DRAW || (k < nd && q_rd_off[k] == o);
        int kind = is_listed ? q_rd_ok[j] : 1;                    /* 0 not static, 1 static / ordinary, 2 and 3 lost */
        if (is_listed) k++;
        if (kind >= 2 || (type == N2_DRAW && kind == 0)) {        /* the segment before it is closed */
            gu32 p;
            q_run_flush(base, sstart, o, &di, nd, epoch);
            sstart = o + sz;
            for (p = pend0; p < pend0 + pend_n; p++) q_n2_classify(d, (const gu32 *)(base + q_rd_off[p]), epoch);     /* the classifier state in front of the cut */
            pend_n = 0;
            if (kind == 0) {                                      /* expanded: the packets the game did not build, as an ordinary transfer */
                GfxDma xd;
                GfxPart parts[3];
                gu32 code[4], np2, i, tot = 0;
                np2 = gfx_n2_parts(w, parts, code, q_n2_gbuf);
                memset(&xd, 0, sizeof xd);
                xd.ch = d->ch; xd.mod = d->mod; xd.start = d->start; xd.nparts = np2; xd.parts = parts; xd.segs = q_no_seg;
                for (i = 0; i < np2; i++) tot += parts[i].n;
                xd.total = tot;
                gfx_native_cnt[1]++; expanded++;
                gfxq_dma_chunk(&xd, 0);
            }
        } else if (type == N2_DRAW) {
            if (!pend_n) pend0 = j;
            pend_n++;
        } else {                                                  /* header / material / reference: the VIF state is STCYCL 4,4 whatever came before */
            pend_n = 0;
            if (qc_v.vs == 0 && !qc_v.pend) { qc_v.cl = 4; qc_v.wl = 4; }
        }
        o += sz;
    }
    q_run_flush(base, sstart, total, &di, nd, epoch);
    { gu32 p; for (p = pend0; p < pend0 + pend_n; p++) q_n2_classify(d, (const gu32 *)(base + q_rd_off[p]), epoch); }
    if (verify && !expanded && !nlost) {                          /* the old way: every record in turn; the final state must be the same */
        s1 = qc_v;
        qc_v = s0;
        for (o = 0; o < total; ) {
            const gu32 *w = (const gu32 *)(base + o);
            if ((w[0] & 0xffu) == N2_DRAW) q_n2_classify(d, w, epoch);
            else if (qc_v.vs == 0 && !qc_v.pend) { qc_v.cl = 4; qc_v.wl = 4; }
            o += N2_REC_BYTES(w);
        }
        if (s1.vs != qc_v.vs || s1.pend != qc_v.pend || s1.cl != qc_v.cl || s1.wl != qc_v.wl || s1.gleft != qc_v.gleft || s1.bad != qc_v.bad || (s1.gleft && s1.gimg != qc_v.gimg)) {     /* what the classifier decides with; unp / gimg-at-rest only feed the statistics */
            static int rep;
            gfx_n2_cnt[22]++;
            if (rep++ < 5) plat_log("native=2 verify: the classifier state after a run differs: shortcut vs %u pend %u cl %u wl %u gleft %u bad %u, full vs %u pend %u cl %u wl %u gleft %u bad %u\n", (unsigned)s1.vs, (unsigned)s1.pend, (unsigned)s1.cl, (unsigned)s1.wl, (unsigned)s1.gleft, (unsigned)s1.bad, (unsigned)qc_v.vs, (unsigned)qc_v.pend, (unsigned)qc_v.cl, (unsigned)qc_v.wl, (unsigned)qc_v.gleft, (unsigned)qc_v.bad);
        }
        gfx_n2_cnt[23]++;
    }
    gfx_native_cnt[0] += nrec;
    if (mp_on) { mp_v[MPV_HX_REC] += hist[0]; mp_v[MPV_HX_REC + 1] += hist[1]; mp_v[MPV_HX_REC + 2] += hist[2]; mp_v[MPV_HX_REC + 3] += hist[3]; }
}

static void q_native_record(const GfxDma *d, const GfxPart *np)
{
    const gu32 *body = (const gu32 *)np->p;           /* 8 words in the game's tag array */
    gu32 w[GFX_NATIVE_REC_WORDS];
    if ((body[0] & 0xffu) >= N2_HDR) { if (port_n2_batch()) q_n2_run(d, np); else q_n2_record(d, np); return; }          /* task 6.23, 6.24 */
    if (gfx_native_neg() == 1) { static gu32 nn; if (++nn % 50 == 0) return; }       /* negative test: a record is lost */
    GfxPart parts[3];
    gu32 mi, ok, i;
    int gg;

    w[0] = body[0]; w[1] = gfx_native_epoch; w[2] = w[3] = 0;
    w[4] = body[2]; w[5] = body[3]; w[6] = body[4]; w[7] = body[5];
    memcpy(w + 8, GFX_ADDR(body[1]), 16);               /* the program start words, from the packet buffer */
    gfx_native_parts(w, parts);
    mi = w[0] == GFX_NATIVE_MESH_FIRST ? 0 : 1;
    gfx_native_cnt[2] += parts[0].n + parts[1].n + parts[2].n;
    if (gfxq_mode == 0) {                              /* one thread: the parts are read now */
        gu32 ep = q_static && q_static_ok2(&parts[0], (uintptr_t)&port_ee_ram[0], 16) && q_static_ok2(&parts[1], (uintptr_t)&port_ee_ram[0], 16) ? gfx_native_epoch : 0;
        GT_CALL(HO_PARSE, gfx_native_exec(parts, ep, w[0]));
        gfx_native_cnt[0]++;
        return;
    }
    if (gfxq_mode == 1)
        q_stress_delay(&q_gs);
    gg = gt_enter(GT_HO_CLASS);
    ok = q_copy == 1 && q_static && q_static_ok2(&parts[0], (uintptr_t)&port_ee_ram[0], 16) && q_static_ok2(&parts[1], (uintptr_t)&port_ee_ram[0], 16);
    q_native_classify(d, parts, w, ok);
    gt_leave(gg);
    if (!ok) {                                         /* expanded: the same three parts as an ordinary transfer (copied unless the ordinary rule reads them in place) */
        GfxDma xd;
        memset(&xd, 0, sizeof xd);
        xd.ch = d->ch; xd.mod = d->mod; xd.start = d->start; xd.nparts = 3; xd.parts = parts; xd.segs = q_no_seg;
        xd.total = parts[0].n + parts[1].n + parts[2].n;
        gfx_native_cnt[1]++;
        gfxq_dma_chunk(&xd, 0);
        return;
    }
    gg = gt_enter(GT_HO_COPY);
    {
        gu32 *rw = (gu32 *)rec_op(OP_NATIVE, GFX_NATIVE_REC_WORDS * 4);
        memcpy(rw, w, GFX_NATIVE_REC_WORDS * 4);
        if (gfxq_lt) {                                 /* lifetime check: shadow copies of the two in-place parts, compared when the record runs and at the end of the tick */
            for (i = 0; i < 2; i++) {
                gu8 *sp = (gu8 *)malloc(parts[i].n ? parts[i].n : 1);
                if (!sp) ALLOC_DIE("gfx_rthread.shadow_native2", parts[i].n);
                memcpy(sp, parts[i].p, parts[i].n);
                rw[i == mi ? 2 : 3] = (gu32)(uintptr_t)sp;
            }
        }
        gfxq_stats.static_bytes += parts[0].n + parts[1].n;
        q_tick_inplace += parts[0].n + parts[1].n;
        if (mp_on) { mp_v[MPV_HC_STA + MPK_MESHP] += parts[mi].n; mp_v[MPV_HC_STA + MPK_VERT] += parts[1 - mi].n; }
    }
    gt_leave(gg);
    gfx_native_cnt[0]++;
}

/* ---- task 6.24 (texid): texture upload packets (REF tags the game flagged GFX_TAG_TEXID: TRI2 blocks of model files, static data of a load area).
 * A packet seen before in this identity epoch (the epoch of 6.23: it changes at every HAL writer of game memory) and whose walk by the classifier left the VIF state as it found it needs no walk, no
 * classifier pass and no copy: the render side gets 16 bytes (OP_TEXID) and parses the packet in place. The first sight of a packet, and every packet while the static rule does not hold, is an ordinary
 * transfer of the tag's two parts; it is marked with the epoch when the data is static, so that the gsmem layer can tell that two uploads of one source in one epoch are equal (gfx_gsmem.c up_same). */
#define Q_TEXP_MAX 256u
static gu32 q_texp[Q_TEXP_MAX][4], q_texp_n;                     /* consecutive identity records not yet handed over: one op for all of them */
static uint64_t mph_w(void);
static void q_tex_flush(void)
{
    int gg;
    uint64_t t0 = 0;
    if (!q_texp_n) return;
    if (mp_on) t0 = plat_clock();
    if (gfxq_mode == 1) q_stress_delay(&q_gs);
    gg = gt_enter(GT_HO_COPY);
    memcpy(rec_op(OP_TEXID, 16u * q_texp_n), q_texp, 16u * q_texp_n);
    gt_leave(gg);
    q_texp_n = 0;
    if (t0) { uint64_t d = plat_clock() - t0; mp_v[MPV_HX_T + MPK_TEX] += d; mp_v[MPV_HX_PAIR]++; mph_items += d; }
}
typedef struct { gu32 addr, n, epoch, valid, stable; } QTex;
#define QTEX_N 1024u
static QTex q_texe[QTEX_N];
/* The slot of a packet: its own entry if it has one, else a free one, within 8 probes; else the first (evicted). One slot per hash value lost the claim of two packets that
 * collide for as long as both are sent (ghost6k: 8,529 of 15,060 misses in one binary, 1,847 in another: the addresses, and so the collisions, depend on the layout of the binary). */
static QTex *q_tex_slot(gu32 addr, gu32 n)
{
    gu32 h = ((((addr >> 4) * 2654435761u) >> 12) ^ (n >> 4)) & (QTEX_N - 1), k;
    for (k = 0; k < 8; k++) {
        QTex *e = &q_texe[(h + k) & (QTEX_N - 1)];
        if (!e->valid || (e->addr == addr && e->n == n)) return e;
    }
    return &q_texe[h];
}
static void q_tex_part(const GfxDma *d, const GfxPart *p)
{
    static const gu8 nops[8];
    const int mode = port_texid();
    QTex *e = q_tex_slot(p->addr, p->n);
    const QC *c = d->ch == 1 ? &qc_v : &qc_g;
    int ok = mode && q_static_ok2(p, (uintptr_t)&port_ee_ram[0], 16), clean = !c->vs && !c->pend && !c->gleft && !c->bad;
    static int neg = -1;                                    /* ZERO_TEXID_NEG (negative tests of run_texid.sh): 1 = a wrong identity, the epoch is ignored (every source counts as unchanged for ever); 2 = a source is rewritten without an epoch change (every 40th identity hit flips a byte of the packet in game memory: the claim "unchanged" is false and texid=2 must refute it) */
    static gu32 nneg;
    gu32 ep;
    if (neg < 0) { const char *ne = getenv("ZERO_TEXID_NEG"); neg = ne ? atoi(ne) : 0; }
    ep = neg == 1 ? 1u : gfx_native_epoch;
    gfx_texid_cnt[0]++;
    { static FILE *tl; static int tli;                       /* ZERO_TEXID_LOG=<file> (measurement): one line per texture tag: game tick, EE address, bytes, identity epoch, static rule holds, hit */
      if (!tli) { const char *tf = getenv("ZERO_TEXID_LOG"); tli = 1; if (tf && *tf) tl = fopen(tf, "w"); }
      if (tl) fprintf(tl, "%u %08x %u %u %d %d\n", (unsigned)q_game_tick + 1, (unsigned)p->addr, (unsigned)p->n, (unsigned)gfx_native_epoch, ok, ok && e->valid && e->addr == p->addr && e->n == p->n && e->epoch == ep && e->stable && clean); }
    if (neg == 2 && ok && e->valid && e->addr == p->addr && e->n == p->n && e->epoch == ep && e->stable && clean && ++nneg % 40 == 0 && p->n > 64)
        ((gu8 *)GFX_ADDR(p->addr))[p->n / 2 + 3] ^= 0x5a;            /* negative test: the game memory changes behind the identity's back */
    if (ok && e->valid && e->addr == p->addr && e->n == p->n && e->epoch == ep && e->stable && clean && mode == 1) {
        gu32 w[4];
        w[0] = p->addr; w[1] = p->n; w[2] = ep; w[3] = p->tte & 0x1ff00u;
        if (gfxq_mode == 0) {
            GT_CALL(HO_PARSE, exec_texid(w));
        } else {
            if (q_texp_n == Q_TEXP_MAX) q_tex_flush();
            memcpy(q_texp[q_texp_n++], w, 16);
        }
        gfx_texid_cnt[1]++; gfx_texid_cnt[4] += p->n;
        return;
    }
    {
        GfxPart parts[2];
        GfxDma xd;
        QC before = *c;
        gu32 np = 0;
        if (d->tte) { parts[np].p = nops; parts[np].n = 8; parts[np].addr = 0; parts[np].tte = 1u | (p->tte & 0x1ff00u); np++; }
        parts[np] = *p; parts[np].tte &= ~GFXP_TEX; np++;
        memset(&xd, 0, sizeof xd);
        xd.ch = d->ch; xd.mod = d->mod; xd.tte = d->tte; xd.start = d->start; xd.nparts = np; xd.parts = parts; xd.segs = q_no_seg; xd.total = p->n + (d->tte ? 8u : 0u);
        xd.ident = ok ? ep : 0;
        gfx_texid_cnt[ok ? 2 : 3]++; gfx_texid_cnt[6] += p->n;
        q_tex_flush();
        gfxq_dma_chunk(&xd, 0);
        if (ok) {
            const QC *a = d->ch == 1 ? &qc_v : &qc_g;
            e->valid = 1; e->addr = p->addr; e->n = p->n; e->epoch = ep;
            e->stable = clean && !a->vs && !a->pend && !a->gleft && !a->bad && a->cl == before.cl && a->wl == before.wl;
        }
    }
}

/* task 6.24: the hand-off meter (mprof). One item = one transfer handed over: an ordinary chunk (kind = the packet kind with most bytes in it), a native record (header, material, draw, expanded draw) or a run.
 * Its time is the wall time of the item minus the waits that ran inside it (the gt_prof W_* regions are closed when the item ends). The kick's own walk and the rest are booked by gfx_dma_start. */
static uint64_t mph_w(void) { return gt_acc[GT_W_FREE] + gt_acc[GT_W_RING] + gt_acc[GT_W_DRAIN] + gt_acc[GT_W_BIG] + gt_acc[GT_W_RB] + gt_acc[GT_W_OTHER]; }
static void mph_end(unsigned kind, uint64_t t0, uint64_t w0, gu32 bytes)
{
    uint64_t d = plat_clock() - t0, w = mph_w() - w0;
    d = d > w ? d - w : 0;
    mp_v[MPV_HX_T + kind] += d; mp_v[MPV_HX_N + kind]++; mp_v[MPV_HX_B + kind] += bytes; mp_v[MPV_HX_PAIR]++;
    mph_items += d;
}
static unsigned mph_kind_of(const GfxDma *d)
{
    gu32 i, by[MPK_N], best = 0;
    memset(by, 0, sizeof by);
    for (i = 0; i < d->nparts; i++) by[((d->parts[i].tte >> 8) & 15u) % MPK_N] += d->parts[i].n;
    for (i = 1; i < MPK_N; i++) if (by[i] > by[best]) best = i;
    return best;
}
static void mph_chunk(const GfxDma *d, int timed)
{
    uint64_t t0, w0;
    if (!mp_on) { gfxq_dma_chunk(d, timed); return; }
    t0 = plat_clock(); w0 = mph_w();
    gfxq_dma_chunk(d, timed);
    mph_end(mph_kind_of(d), t0, w0, d->total);
}
static void mph_record(const GfxDma *d, const GfxPart *np)
{
    uint64_t t0, w0, x0;
    gu32 type = ((const gu32 *)np->p)[0] & 0xffu;
    unsigned kind;
    if (!mp_on) { q_native_record(d, np); return; }
    t0 = plat_clock(); w0 = mph_w(); x0 = gfx_native_cnt[1];
    q_native_record(d, np);
    kind = type < N2_HDR ? MPH_NDRAW : port_n2_batch() ? MPH_NRUN : type == N2_HDR ? MPH_NHDR : type == N2_MAT ? MPH_NMAT : gfx_native_cnt[1] != x0 ? MPH_NEXP : MPH_NDRAW;
    if (!port_n2_batch() && type >= N2_HDR) mp_v[MPV_HX_REC + (type == N2_HDR ? 0 : type == N2_MAT ? 1 : 3)]++;
    mph_end(kind, t0, w0, np->n);
}

static void mph_tex(const GfxDma *d, const GfxPart *p)       /* a texture tag item: kind texture */
{
    uint64_t t0, w0;
    if (!mp_on) { q_tex_part(d, p); return; }
    t0 = plat_clock(); w0 = mph_w();
    q_tex_part(d, p);
    mph_end(MPK_TEX, t0, w0, p->n);
}

static void gfxq_dma_run(const GfxDma *dd)
{
    gu32 i, from = 0, tot = 0;
    uint64_t t0;
    if (!dd->nnative && !dd->ntex) {
        if (dd->nparts) Q_SRC_HAND(&dd->parts[0]);
        mph_chunk(dd, 1);
#ifdef PORT_GFX_DIAG
        q_src_hand = 0;
#endif
        return;
    }
    t0 = gfxq_mode ? q_now() : 0;
    for (i = 0; i <= dd->nparts; i++) {
        if (i < dd->nparts && !(dd->parts[i].tte & (GFXP_NATIVE | GFXP_TEX))) { tot += dd->parts[i].n; continue; }
        if (i > from) {
            GfxDma sub = *dd;
            sub.nseg = 0; sub.segs = q_no_seg; sub.parts = dd->parts + from; sub.nparts = i - from; sub.nnative = sub.ntex = 0; sub.total = tot;
            q_tex_flush();
            Q_SRC_HAND(&sub.parts[0]);
            mph_chunk(&sub, 0);
        }
        if (i == dd->nparts)
            break;
        Q_SRC_HAND(&dd->parts[i]);
        if (dd->parts[i].tte & GFXP_TEX) mph_tex(dd, &dd->parts[i]);
        else { q_tex_flush(); mph_record(dd, &dd->parts[i]); }
        from = i + 1; tot = 0;
    }
    q_tex_flush();
#ifdef PORT_GFX_DIAG
    q_src_hand = 0;
#endif
    if (gfxq_mode) q_copy_acc += q_now() - t0;
}


/* ------------------------------------------------------------ task 6.71: the hand-off worker (hoasync)
 * Job = one gfxq_dma call: the GfxDma, its segment words and its parts (the part array of the walk is reused by the next call, so it is copied into the job arena; the bytes the parts point to are
 * read by the worker later, inside the window described at the top). The worker runs gfxq_dma_run(): classifier, ring allocation, record ops, copies. Jobs run in the order they were handed over.
 * Hand-over: game thread writes the job, then publishes ho_sub with a release store of the semaphore post; the worker's finish count ho_done is the join condition. */
#define HO_MAXJ 512u
#define HO_STACK (128u * 1024u)
typedef struct { GfxDma dm; gu32 *vh; } HoJob;   /* vh: verify mode, a hash of every part's source bytes at the hand-over */
static HoJob ho_job[HO_MAXJ];
static gu8 *ho_ar; static gu32 ho_ar_sz, ho_ar_wr;   /* job arena (segs + parts), reset when nothing is outstanding */
static plat_sem_t ho_items, ho_fin, ho_ready;
static plat_thread_t ho_thr;
static volatile int ho_quit, ho_exited;
static gu32 ho_delay_us, ho_neg, ho_verify, ho_vbase, ho_vposted;     /* ho_vbase: first job of the window being verified */
static gu64 ho_st_vtte[4];            /* ZERO_HOASYNC_DELAY_US (test: the worker starts every job that long after the hand-over), ZERO_HOASYNC_NEG (negative control), ZERO_HOASYNC_VERIFY */
static gu64 ho_st_jobs, ho_st_parts, ho_st_bytes, ho_st_sync[8], ho_st_joins, ho_st_join_waits, ho_st_arena_full, ho_st_vparts, ho_st_vbytes, ho_st_vdiff, ho_st_vdiff_parts, ho_st_win_chains;
static uint64_t ho_st_wait_us, ho_st_work_us;
static void ho_stats_report(void);

static gu32 ho_hash(const gu8 *p, gu32 n)
{
    gu32 h = 2166136261u;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}
/* verify mode, game thread, at the tick marker after the join: every part of every job of the window is hashed again and compared with the hash taken at the hand-over; a difference is a source that was
 * written inside the window (the worker may have read it before or after the write: not exact). Counted by the kind of the part (tte: bit 0 TTE half, bit 2 / 3 / 6 set by the copy decision are not yet
 * known here: the kind is the tag's: GFXP_NATIVE, GFXP_TEX, other). */
static void ho_verify_window(gu32 tick)
{
    gu32 jn;
    if (ho_vposted == ho_sub) return;
    for (jn = ho_vbase; jn != ho_sub; jn++) {
        const HoJob *j = &ho_job[jn % HO_MAXJ];
        gu32 i;
        for (i = 0; i < j->dm.nparts; i++) {
            const GfxPart *p = &j->dm.parts[i];
            if (!j->vh) continue;
            if (p->tte & GFXP_NATIVE) { ho_st_vtte[1]++; continue; }     /* snapshot taken at the hand-over: the source is not read later */
            ho_st_vparts++; ho_st_vbytes += p->n;
            if (ho_hash(p->p, p->n) != j->vh[i]) {
                ho_st_vdiff_parts++; ho_st_vdiff += p->n;
                ho_st_vtte[(p->tte & GFXP_NATIVE) ? 1 : (p->tte & GFXP_TEX) ? 2 : (p->tte & 1) ? 3 : 0]++;
                { static gu32 nrep; if (nrep++ < 6000) plat_log("hoasync VERIFY: tick %u: a source changed inside the window: part %u of %u, EE 0x%08x (%p) %u bytes, tte 0x%x, chain start 0x%08x\n", (unsigned)tick, (unsigned)i, (unsigned)j->dm.nparts, (unsigned)p->addr, (const void *)p->p, (unsigned)p->n, (unsigned)p->tte, (unsigned)j->dm.start); }
                if (ho_verify == 2) plat_fatal("hoasync VERIFY: a source changed inside the hand-off window");
            }
        }
    }
    for (jn = ho_vposted; jn != ho_sub; jn++) plat_sem_post(ho_items);       /* only now does the worker see the jobs: it reads the sources as late as the deadline allows */
    ho_vposted = ho_sub;
}

static void ho_main(void *arg)
{
    const uintptr_t fa = (uintptr_t)__builtin_frame_address(0);       /* a frame address, not the address of a local: under ASan locals may live on a fake stack */
    (void)arg;
    ho_wk_lo = fa - (HO_STACK - 4096u); ho_wk_hi = fa + 64u;
    if (hal_fp_init)
        hal_fp_init();                                /* a new thread does not inherit the FP mode (as for the render thread) */
    plat_sem_post(ho_ready);
    for (;;) {
        gu32 d, w;
        HoJob *j;
        uint64_t t0;
        plat_sem_wait(ho_items);
        if (ho_quit)
            break;
        d = __atomic_load_n(&ho_done, __ATOMIC_RELAXED);
        j = &ho_job[d % HO_MAXJ];
        if (ho_delay_us && plat_sleep_us) plat_sleep_us(ho_delay_us);
        t0 = q_now();
        if (ho_verify != 3) gfxq_dma_run(&j->dm);       /* verify=3: the jobs are not run at all (a survey of what changes in the windows, the picture is not the point) */
        ho_st_work_us += q_now() - t0;
        d++;
        __atomic_store_n(&ho_done, d, __ATOMIC_SEQ_CST);
        w = __atomic_load_n(&ho_want, __ATOMIC_SEQ_CST);
        if (w && d >= w) {                            /* the game thread waits for exactly this: whoever clears ho_want posts or knows nobody will */
            gu32 e = w;
            if (__atomic_compare_exchange_n(&ho_want, &e, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                plat_sem_post(ho_fin);
        }
    }
    ho_exited = 1;
}

static void ho_join_slow(void)                        /* game thread */
{
    gu32 target = ho_sub, e;
    uint64_t t0;
    int g;
    if (__atomic_load_n(&ho_done, __ATOMIC_SEQ_CST) == target)
        return;
    t0 = q_now();
    g = gt_enter(GT_W_OTHER);
    if (ho_verify) ho_verify_window(q_game_tick + 1);
    __atomic_store_n(&ho_want, target, __ATOMIC_SEQ_CST);
    e = target;
    if (__atomic_load_n(&ho_done, __ATOMIC_SEQ_CST) >= target) {
        if (!__atomic_compare_exchange_n(&ho_want, &e, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            q_wait(ho_fin, "the hand-off worker");     /* the worker took the request: its post is coming */
    } else {
        q_wait(ho_fin, "the hand-off worker");
        ho_st_join_waits++;
    }
    gt_leave(g);
    if (ho_verify) { ho_vbase = ho_sub; ho_ar_wr = 0; }
    ho_st_joins++;
    ho_st_wait_us += q_now() - t0;
}

/* may this transfer go to the worker? 0 = no (reason in *why for the statistics) */
static int ho_eligible(const GfxDma *dd, int *why)
{
    const uintptr_t sp = (uintptr_t)__builtin_frame_address(0), spr = (uintptr_t)&port_ee_spr[0];
    gu32 i, k;
    if (!ho_neg && !(port_ho_window && port_ho_window())) { *why = 1; return 0; }
    if (mp_on) { *why = 2; return 0; }
    for (i = 0; i < dd->nparts; i++) {
        const GfxPart *p = &dd->parts[i];
        uintptr_t a = (uintptr_t)p->p;
        if (!p->n) continue;
        if (a + p->n > sp && a < sp + Q_STACK_WINDOW) { *why = 3; return 0; }            /* an array of a live frame of the game thread */
        if (spr && a + p->n > spr && a < spr + PORT_SPR_SIZE) { *why = 4; return 0; }    /* the scratchpad */
        for (k = 0; k < q_nvol; k++)
            if (a < q_vol[k].hi && a + p->n > q_vol[k].lo) { *why = 5; return 0; }      /* memory a CPU writer rewrites in place */
        if (q_vol_full) { *why = 5; return 0; }
    }
    return 1;
}

void gfxq_dma(const GfxDma *dd)
{
    int why = 0;
    if (ho_on && !ho_on_wk()) {
        if (ho_eligible(dd, &why)) {
            gu32 need = ((dd->nseg * 4u + 7u) & ~7u) + dd->nparts * (gu32)sizeof(GfxPart) + (ho_verify ? ((dd->nparts * 4u + 7u) & ~7u) : 0u), nat = 0, k;
            HoJob *j;
            gu8 *a;
            for (k = 0; k < dd->nparts; k++)            /* native records (the game's own record arrays, rewritten by the next build even when it is a dropped one: measured, ghost6k ticks 2659-3717) are copied now, 16-byte multiples */
                if (dd->parts[k].tte & GFXP_NATIVE) nat += (dd->parts[k].n + 15u) & ~15u;
            need += nat;
            if (!ho_verify && __atomic_load_n(&ho_done, __ATOMIC_ACQUIRE) == ho_sub)
                ho_ar_wr = 0;                           /* nothing outstanding: the arena is free again (verify mode keeps the jobs until the tick marker) */
            if (ho_sub - (ho_verify ? ho_vbase : __atomic_load_n(&ho_done, __ATOMIC_ACQUIRE)) >= HO_MAXJ || ho_ar_wr + need > ho_ar_sz) {
                if (ho_verify) { ho_st_sync[6]++; HO_JOIN(); gfxq_dma_run(dd); return; }     /* verify mode: no reuse inside a window */
                HO_JOIN();
                ho_ar_wr = 0;
                ho_st_arena_full++;
                if (need > ho_ar_sz) { ho_st_sync[6]++; gfxq_dma_run(dd); return; }
            }
            a = ho_ar + ho_ar_wr;
            ho_ar_wr += need;
            j = &ho_job[ho_sub % HO_MAXJ];
            j->dm = *dd;
            memcpy(a, dd->segs, dd->nseg * 4u);
            j->dm.segs = (const gu32 *)a;
            memcpy(a + ((dd->nseg * 4u + 7u) & ~7u), dd->parts, dd->nparts * sizeof(GfxPart));
            j->dm.parts = (const GfxPart *)(a + ((dd->nseg * 4u + 7u) & ~7u));
            j->vh = 0;
            if (nat) {
                GfxPart *pp = (GfxPart *)(a + ((dd->nseg * 4u + 7u) & ~7u));
                gu8 *sn = a + ((dd->nseg * 4u + 7u) & ~7u) + dd->nparts * (gu32)sizeof(GfxPart) + (ho_verify ? ((dd->nparts * 4u + 7u) & ~7u) : 0u);
                for (k = 0; k < dd->nparts; k++)
                    if (pp[k].tte & GFXP_NATIVE) { memcpy(sn, pp[k].p, pp[k].n); pp[k].p = sn; sn += (pp[k].n + 15u) & ~15u; }
            }
            if (ho_verify) {                            /* the reference: the source bytes as they are at the hand-over (the end of the window is compared with it) */
                gu32 i;
                j->vh = (gu32 *)(a + ((dd->nseg * 4u + 7u) & ~7u) + dd->nparts * (gu32)sizeof(GfxPart));
                for (i = 0; i < dd->nparts; i++) j->vh[i] = ho_hash(dd->parts[i].p, dd->parts[i].n);
            }
            ho_sub++;
            ho_st_jobs++; ho_st_parts += dd->nparts; ho_st_bytes += dd->total;
            if (!ho_verify) plat_sem_post(ho_items);
            return;
        }
        ho_st_sync[why]++;
    }
    HO_JOIN();
    gfxq_dma_run(dd);
}

static void ho_setup(void)                            /* game thread, from gfxq_setup (after the render thread exists) */
{
    const char *e = getenv("ZERO_HOASYNC");
    int core = getenv("ZERO_HOCORE") ? atoi(getenv("ZERO_HOCORE")) : getenv("ZERO_BKCORE") ? atoi(getenv("ZERO_BKCORE")) : 3, up = getenv("ZERO_HOPRIO") ? atoi(getenv("ZERO_HOPRIO")) : 1;
    gu32 kb = getenv("ZERO_HOASYNC_KB") ? (gu32)atoi(getenv("ZERO_HOASYNC_KB")) : 384u;
    if (!e || atoi(e) <= 0 || gfxq_mode != 1)
        return;
    if (q_copy != 1 || gfxq_lt || (getenv("ZERO_NATIVE") && atoi(getenv("ZERO_NATIVE")) == 3)) {
        plat_log("hoasync: not used (copy policy %d, lifetime check %d, native=3: needs copy policy 1, no lifetime check, no skin arena)\n", q_copy, gfxq_lt);
        return;
    }
#ifdef PORT_GFX_DIAG
    plat_log("hoasync: not used in a diagnostic build\n");
    return;
#endif
    ho_neg = getenv("ZERO_HOASYNC_NEG") ? (gu32)atoi(getenv("ZERO_HOASYNC_NEG")) : 0;
    ho_delay_us = getenv("ZERO_HOASYNC_DELAY_US") ? (gu32)atoi(getenv("ZERO_HOASYNC_DELAY_US")) : 0;
    ho_verify = getenv("ZERO_HOASYNC_VERIFY") ? (gu32)atoi(getenv("ZERO_HOASYNC_VERIFY")) : 0;
    if (!plat_thread_create_on || !plat_sem_create || !plat_sem_wait || !plat_sem_post) { plat_log("hoasync: no thread support\n"); return; }
    ho_ar_sz = kb * 1024u;
    ho_ar = (gu8 *)malloc(ho_ar_sz);
    ho_items = plat_sem_create(0); ho_fin = plat_sem_create(0); ho_ready = plat_sem_create(0);
    if (!ho_ar || !ho_items || !ho_fin || !ho_ready) { plat_log("hoasync: out of memory for the job arena (%u KiB), not used\n", (unsigned)kb); free(ho_ar); ho_ar = 0; return; }
    ho_thr = plat_thread_create_on_prio ? plat_thread_create_on_prio(ho_main, 0, HO_STACK, core, up) : plat_thread_create_on(ho_main, 0, HO_STACK, core);
    if (!ho_thr) { plat_log("hoasync: the worker thread could not be created on core %d: hand-off stays on the game thread\n", core); return; }
    plat_sem_wait(ho_ready);
    ho_on = 1;
    plat_log("hoasync: on, worker on core %d (%d priority steps above the game thread), job arena %u KiB%s%s\n", core, up, (unsigned)kb, ho_neg ? ", NEGATIVE CONTROL (every transfer, not only the flush window)" : "", ho_verify ? ", verify" : "");
}

static void ho_stop(void)                             /* game thread, at shutdown: everything handed over is finished first */
{
    if (!ho_on)
        return;
    HO_JOIN();
    ho_stats_report();
    ho_on = 0;
    ho_quit = 1;
    plat_sem_post(ho_items);
    { int i; for (i = 0; i < 500 && !ho_exited && plat_sleep_us; i++) plat_sleep_us(1000); }
}

static void ho_stats_report(void)
{
    plat_log("hoasync: %llu jobs (%llu parts, %llu KB walked) on the worker, %llu joins (%llu of them waited, %.1f ms in all), worker busy %.1f ms; handed over synchronously: not in the flush window %llu, mprof %llu, stack window %llu, scratchpad %llu, volatile range %llu, bigger than the arena %llu; arena full %llu times",
             (unsigned long long)ho_st_jobs, (unsigned long long)ho_st_parts, (unsigned long long)(ho_st_bytes / 1024u), (unsigned long long)ho_st_joins, (unsigned long long)ho_st_join_waits, (double)ho_st_wait_us / 1000.0,
             (double)ho_st_work_us / 1000.0, (unsigned long long)ho_st_sync[1], (unsigned long long)ho_st_sync[2], (unsigned long long)ho_st_sync[3], (unsigned long long)ho_st_sync[4], (unsigned long long)ho_st_sync[5],
             (unsigned long long)ho_st_sync[6], (unsigned long long)ho_st_arena_full);
    if (ho_verify) plat_log("; verify: %llu parts (%llu bytes) hashed at the hand-over and at the tick marker, %llu parts changed in the window (%llu bytes; texture tags %llu, tag halves %llu, other %llu); native-record parts copied at the hand-over (not compared): %llu", (unsigned long long)ho_st_vparts, (unsigned long long)ho_st_vbytes, (unsigned long long)ho_st_vdiff_parts, (unsigned long long)ho_st_vdiff, (unsigned long long)ho_st_vtte[2], (unsigned long long)ho_st_vtte[3], (unsigned long long)ho_st_vtte[0], (unsigned long long)ho_st_vtte[1]);
    plat_log("\n");
}

void gfxq_fifo(const void *qwords, gu32 nqw)
{
    gu32 *w;
    HO_JOIN();
    if (gfxq_mode == 0) {
        gfx_fifo_exec(qwords, nqw, (gu32)(uintptr_t)qwords);
        return;
    }
    qc_vif(&qc_v, (const gu8 *)qwords, nqw * 16u, 0);        /* (q_cpart is ~0 here: no runs) keeps the classifier's VIF state in step with the parser's */
    w = (gu32 *)rec_op(OP_FIFO, 8u + nqw * 16u);
    w[0] = nqw; w[1] = (gu32)(uintptr_t)qwords;
    memcpy(w + 2, qwords, nqw * 16u);                  /* the caller's array may be a stack variable: always copied (16..32 bytes) */
}

void gfxq_vif1_reset(void) { HO_JOIN(); if (gfxq_mode == 0) gfx_vif1_reset_exec(); else { qc_v.vs = 0; qc_v.pend = qc_v.cl = qc_v.wl = 0; rec_op(OP_VIF1_RESET, 0); } }
void gfxq_gif_reset(void) { HO_JOIN(); if (gfxq_mode == 0) gfx_gif_reset_exec(); else { qc_v.gleft = qc_g.gleft = 0; rec_op(OP_GIF_RESET, 0); } }

void gfxq_gspriv(gu32 addr, gu64 value)
{
    gu32 *w;
    if (gfxq_mode == 0) { gfx_sink_gspriv(addr, value); return; }
    w = (gu32 *)rec_op(OP_GSPRIV, 16);
    w[0] = addr; w[1] = 0; w[2] = (gu32)value; w[3] = (gu32)(value >> 32);
}

void gfxq_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d)
{
    gu32 *w;
    if (gfxq_mode == 0) { gfx_sink_event(code, a, b, c, d); return; }
    w = (gu32 *)rec_op(OP_EVENT, 20);
    w[0] = code; w[1] = a; w[2] = b; w[3] = c; w[4] = d;
}

/* answered here, verified there */
int gfxq_readback_zero(gu8 *dst, gu32 nbytes, const void *site)
{
    gu8 **w;
    memset(dst, 0, nbytes);
    w = (gu8 **)rec_op(OP_RBCHECK, 2 * (gu32)sizeof(void *));
    w[0] = (gu8 *)(uintptr_t)nbytes; w[1] = (gu8 *)site;
    gfxq_stats.readbacks_async++;
    return 0;
}

void gfxq_readback_nodata(gu32 nbytes, const void *site)
{
    gu8 **w;
    if (gfxq_mode == 0) {                              /* one thread: consume the armed read-back now */
        gu8 *tmp = (gu8 *)(ALLOC_INJ("gfx_rthread.rbnodata1") ? 0 : malloc(nbytes));
        if (tmp) { gfx_rb_nodata = 1; gfx_readback_exec(tmp, nbytes, site); gfx_rb_nodata = 0; free(tmp); }
        else ALLOC_FAIL("gfx_rthread.rbnodata1", nbytes);
        return;
    }
    w = (gu8 **)rec_op(OP_RBNODATA, 2 * (gu32)sizeof(void *));
    w[0] = (gu8 *)(uintptr_t)nbytes; w[1] = (gu8 *)site;
    gfxq_stats.readbacks_async++;
}

void gfxq_tick(gu32 tick, gu32 field)
{
    gu32 *w;
    gfx_build_tick = tick + 1;                         /* task 6.25 */
    { static FILE *tl; static int tl_init; static uint64_t last;       /* ZERO_TICKTIME=file: wall microseconds between two tick markers on the game thread (measurement, any mode) */
      if (!tl_init) { const char *e = getenv("ZERO_TICKTIME"); tl_init = 1; if (e && *e) tl = fopen(e, "w"); }
      if (tl) { uint64_t t = q_now(); if (last) fprintf(tl, "%u %u\n", (unsigned)tick, (unsigned)(t - last)); last = t; } }
    if (gfxq_mode == 0) {
        gfx_sink_tick(tick, field);
        __atomic_store_n(&sk_done, tick, __ATOMIC_RELEASE);
        if (gfxq_tick_hook) gfxq_tick_hook(tick, 1);   /* the platform notes the present (frame period statistics) in every mode */
        return;
    }
#ifdef PORT_GFX_DIAG
    gfx_src_game_tick(tick);
#endif
    w = (gu32 *)rec_op(OP_TICK, 8);
    w[0] = tick; w[1] = field;
    q_game_tick = tick;
    if (q_hf_verify && (q_hofast & 2) && hal_vu1_prog_check) { if (!q_hf_n[7]) { q_hf_n[7] = 1; hal_vu1_prog_watch(); } q_hf_n[6] += (gu64)hal_vu1_prog_check(); }
    if (gfxq_mode == 1)
        q_stress_delay(&q_gs);
    q_submit(REC_TICK, tick);
    q_stats_tick(tick);
}

int gfxq_readback(gu8 *dst, gu32 nbytes, const void *site)
{
    gu8 **w;
    uint64_t t0;
    int res;
    if (gfxq_mode == 0)
        return gfx_readback_exec(dst, nbytes, site);
    w = (gu8 **)rec_op(OP_READBACK, 3 * (gu32)sizeof(void *));
    w[0] = dst; w[1] = (gu8 *)(uintptr_t)nbytes; w[2] = (gu8 *)site;
    gfxq_stats.readbacks++;
    if (gfxq_mode == 2) {                              /* a sync point: everything older, then the readback itself */
        gu32 i;
        for (i = 0; i < q_npend; i++) { exec_rec(q_pend[i]); rec_free(q_pend[i]); }
        q_npend = 0;
        exec_rec(q_cur);
        rec_reset(q_cur);
        q_release(q_rh);
        return q_rb_result;
    }
    t0 = q_now();
    { int g = gt_enter(GT_W_RB);
      q_submit(REC_PART, 0);
      q_wait(q_rb, "a readback");
      gt_leave(g); }                        /* the render thread has run everything before and the readback */
    res = q_rb_result;
    gfxq_stats.rb_wait_total += q_now() - t0;
    return res;
}

/* first use / gfx_stream_reset: the render side of the reset runs on the render thread (sinks, backend and GS model are created there) */
extern unsigned gfx_n2_gen;
void gfxq_reset(void)
{
    gfx_n2_gen++;                                      /* task 6.24: the render side's mirrors of the records start again */
    gfxq_setup();
    if (gfxq_mode == 0) {
        gfx_stream_reset_render(0);
        return;
    }
    rec_op(OP_RESET, 0);
    if (gfxq_mode == 2) {
        exec_rec(q_cur);
        rec_reset(q_cur);
        return;
    }
    q_submit(REC_PART, 0);
    q_wait(q_rb, "the reset");
}

/* Task 8.6: the platform is about to take the GPU away from the render thread (HOME, sleep): run everything handed over so far and leave the render thread idle on an empty queue.
 * 0 = done (or no render thread), -1 = the render thread did not answer within ms (it is then dead for good: the caller ends the run). Game thread only. */
int gfxq_quiesce(uint32_t ms)
{
    if (gfxq_mode != 1 || !q_thread || q_down)
        return 0;
    if (gfxq_dead)
        return -1;
    q_to_ms = ms;
    q_flush_wait(GT_W_OTHER);
    q_to_ms = 0;
    return gfxq_dead ? -1 : 0;
}

void gfx_rthread_shutdown(void)
{
    static int done;
    gu32 i;
    if (done || !gfxq_mode)
        return;
    done = 1;
    if (gfxq_mode == 2) {
        for (i = 0; i < q_npend; i++) { exec_rec(q_pend[i]); rec_free(q_pend[i]); }
        q_npend = 0;
        exec_rec(q_cur);                              /* the unfinished tick: runs as a partial tick (no tick marker) */
        rec_reset(q_cur);
        if (gfxq_lt)
            lt_after_scan(q_game_tick);
    } else if (q_thread) {
        const char *e = getenv("ZERO_RTHREAD_SHUTDOWN_MS");
        uint32_t ms = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 4000u;
        uint64_t t0 = q_now();
        q_to_ms = ms;                                 /* every wait below is bounded; an expired one marks the render thread dead and the rest is skipped */
        plat_log("rthread: shutdown 1/3: last record handed over (every wait limited to %u ms)\n", (unsigned)ms);
        if (q_hofast) plat_log("hofast: mask %u: %llu classification hits, %llu stored, %llu verify mismatches, %llu NOP halves skipped, %llu VU1 parts in place (VU1 array changes seen: %llu), %llu copy runs\n", (unsigned)q_hofast, (unsigned long long)q_hf_n[0], (unsigned long long)q_hf_n[1], (unsigned long long)q_hf_n[2], (unsigned long long)q_hf_n[3], (unsigned long long)q_hf_n[4], (unsigned long long)q_hf_n[6], (unsigned long long)q_hf_n[5]);
        ho_stop();                                    /* task 6.71: the hand-off worker finishes what it holds first */
        if (q_cur->n)
            q_submit(REC_PART, 0);                    /* the ops of the unfinished tick run too, as they do in single-thread mode */
        q_submit(REC_QUIT, 0);
        plat_log("rthread: shutdown 2/3: QUIT handed over, joining the render thread\n");
        if (!gfxq_dead) {
            if (plat_thread_join_ms ? plat_thread_join_ms(q_thread, ms) : (plat_thread_join(q_thread), 0)) {
                gfxq_dead = 1;
                plat_log("rthread: TIMEOUT: the render thread did not end within %u ms after QUIT; abandoned (not joined)\n", (unsigned)ms);
            }
        }
        if (gfxq_dead)
            plat_log("rthread: shutdown 3/3: render thread DEAD, the backend must not be used from now on (%.0f ms)\n", (double)(q_now() - t0) / 1000.0);
        else
            plat_log("rthread: shutdown 3/3: render thread joined after %.1f ms\n", (double)(q_now() - t0) / 1000.0);
        q_down = 1;
        q_to_ms = 0;
        q_thread = 0;
    }
    if (q_measure)
        lt_report();
    if (q_chk)
        chk_report();
    plat_log("rthread: readbacks: %llu answered at once (zeros, verified on the render thread), %llu waited for\n", (unsigned long long)gfxq_stats.readbacks_async, (unsigned long long)gfxq_stats.readbacks);
    plat_log("rthread: shutdown: %llu dma ops, %llu parts, %llu bytes copied for the hand-off (largest tick %.1f KB, %llu flushes (oversize or drain), %llu ring waits), %llu readbacks; game waited %.1f ms for a free record, %.1f ms for readbacks, "
             "render thread idle %.1f ms, busy %.1f ms, game copied/classified parts for %.1f ms\n",
             (unsigned long long)gfxq_stats.dma_ops, (unsigned long long)gfxq_stats.dma_parts, (unsigned long long)gfxq_stats.copied_bytes,
             (double)gfxq_stats.copied_max / 1024.0, (unsigned long long)gfxq_stats.arena_flushes, (unsigned long long)gfxq_stats.ring_waits, (unsigned long long)gfxq_stats.readbacks, (double)gfxq_stats.g_wait_total / 1000.0, (double)gfxq_stats.rb_wait_total / 1000.0,
             (double)gfxq_stats.r_idle_total / 1000.0, (double)gfxq_stats.r_exec_total / 1000.0, (double)gfxq_stats.g_copy_total / 1000.0);
    plat_log("rthread: copy rule (task 6.11): %llu bytes read in place (image payload parts >= %u bytes), %llu transfers where the classifier lost sync, %llu parts flagged in place that were not image data in full, %llu HAL writes into game memory that drained the queue first\n",
             (unsigned long long)gfxq_stats.inplace_bytes, (unsigned)Q_IMG_MIN, (unsigned long long)gfxq_stats.class_lost, (unsigned long long)gfxq_stats.class_bad, (unsigned long long)gfxq_stats.drains);
    plat_log("rthread: 6.14: %llu bytes of static model data read in place (rule %d), %llu transfers bigger than the ring (%u KiB; high-water %.1f KiB), %llu waits for ring space\n",
             (unsigned long long)gfxq_stats.static_bytes, q_static, (unsigned long long)gfxq_stats.oversize, (unsigned)(q_ring_sz / 1024), (double)gfxq_stats.ring_hw / 1024.0, (unsigned long long)gfxq_stats.ring_waits);
    plat_log("rthread: walk bytes: VIF codes %llu, UNPACK payload %llu, other VIF data %llu, DIRECT not image %llu, DIRECT image %llu, GIF channel not image %llu, GIF channel image %llu\n",
             (unsigned long long)q_kind[0], (unsigned long long)q_kind[1], (unsigned long long)q_kind[2], (unsigned long long)q_kind[3], (unsigned long long)q_kind[4], (unsigned long long)q_kind[5], (unsigned long long)q_kind[6]);
    plat_log("rthread: image runs (bytes): pure parts <min %llu >=min %llu; header + data in one part (model TRI2) <min %llu >=min %llu\n", (unsigned long long)q_runb[0][0], (unsigned long long)q_runb[0][1], (unsigned long long)q_runb[1][0], (unsigned long long)q_runb[1][1]);
    if (q_copylog) { fclose(q_copylog); q_copylog = 0; }
    if (q_biglog) { fclose(q_biglog); q_biglog = 0; }
    if (sk_buf) {                                      /* task 6.27: on the console too (the atexit report of devskip.c comes after the log is closed) */
        plat_log("task 6.27 skin arena: %llu allocations, %llu KB, %llu refused (ring full), %llu waits for the render side, peak %llu KB live of %u KB, %llu records handed over more than one interval after they were made, oldest %llu intervals\n",
                 (unsigned long long)gfx_sk_cnt[0], (unsigned long long)(gfx_sk_cnt[1] / 1024), (unsigned long long)gfx_sk_cnt[2], (unsigned long long)gfx_sk_cnt[3], (unsigned long long)(gfx_sk_cnt[4] / 1024), (unsigned)(sk_sz / 1024), (unsigned long long)gfx_sk_cnt[6], (unsigned long long)gfx_sk_cnt[7]);
        if (sks)
            plat_log("task 6.27 skin sum: %llu records noted, %llu checked before / %llu after execution, %llu SLOT REUSED, %llu BYTES CHANGED, %llu outside the arena; %s\n", (unsigned long long)sks_cnt[0], (unsigned long long)sks_cnt[1], (unsigned long long)sks_cnt[2],
                     (unsigned long long)sks_cnt[3], (unsigned long long)sks_cnt[4], (unsigned long long)sks_cnt[5], sks_cnt[3] + sks_cnt[4] ? "LIFETIME VIOLATION" : "0 violations");
    }
    if (q_verify)
        plat_log("rthread: VERIFY result: %llu parts compared at the end of their tick, %llu differed; %llu bytes differed at the read; %s\n",
                 (unsigned long long)lt.ver_parts, (unsigned long long)lt.ver_diff_parts, (unsigned long long)lt.ver_diff_bytes,
                 lt.ver_diff_parts + lt.ver_diff_bytes ? "LIFETIME VIOLATION" : "0 differences");
}
