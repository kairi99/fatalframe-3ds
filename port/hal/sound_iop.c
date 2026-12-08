/* IOP kernel shims + deterministic stepping of the game's own IOP sound module (task 5.1).
 *
 * The reference sources of IOPSYS.IRX (third_party/Himuro/src/os/iop: iopmain, se/, adpcm/, cdvd/) are compiled
 * natively (port/CMakeLists.txt, target `iopsound`) against the shim headers in port/hal/iopinc/. This file provides the
 * IOP kernel services they call and decides WHEN each piece of the module runs. See docs/phase5/5.1-audio.md section 3.
 *
 * Stepping model
 *   The module's timer (iopmain.c IopSetTimer: USec2SysClock(0x1047) = 4167 us) wakes the "IopMain" thread (priority 32:
 *   ISeMain, ICdvdMain, IAdpcmMain2) and the "IAdpcmMain" thread (priority 30: volume fades) 240 times per second.
 *   Here one step = 200 output frames at 48 kHz = exactly 1/240 s, so 4 steps per 60 Hz tick (800 frames). A step runs
 *   (1) the timer handler, (2) pending SPU2 DMA-completion callbacks, (3) the threads that have a wakeup pending, highest
 *   priority (lowest number) first, each run to completion, then mixes 200 frames, then (4) delivers an SPU2 IRQ, if the
 *   mixer raised one, to the module's handler (which wakes the stream-refill thread IAdpcmReadCh0/1, priority 31).
 *   All module threads have the shape `while (1) { SleepThread(); body; }` and never block elsewhere, so a thread is run
 *   as "call entry; SleepThread() with no wakeup pending longjmps back to the scheduler". Real preemption of a running
 *   body by an interrupt is not modelled: interrupts (timer, SPU2 IRQ, DMA completion) are delivered between bodies.
 *   The result is a pure function of the command stream; no host threads, no wall clock.
 * SPU2 DMA (sceSdVoiceTrans) copies at once; its completion callback fires at the next interrupt point.
 * sceCdRead copies at once and reports busy for 1 + sectors/22 sceCdSync polls (22 sectors per 1/240 s = 10.8 MB/s,
 * about the DVD drive's sustained rate) so streaming and file loads take plausible time.
 * Reference-vs-binary notes are in the doc; nothing here follows the source where the binary differs. */
#include <stdarg.h>
#include "gt_prof.h"   /* task 6.18 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "typedefs.h"
#include "sce/libcdvd.h"
#include "hal.h"
#include "spu2.h"

/* the module (iopmain.c, compiled with TARGET_NATIVE: exports the dispatcher) */
extern void *IopDrvFuncNative(unsigned int command, void *data, int size);
extern void *iop_GetIopStatP(void);

void *hal_iop_alloc(uint32_t size);
int hal_iop_free(void *p);

/* ------------------------------------------------------------------ IOP kernel */

#define MAX_TH 8
typedef struct {
    int (*entry)(void);
    int prio, wake, started, used;
} th_t;
static th_t g_th[MAX_TH];
static int g_cur_th = -1;
static jmp_buf g_sched;

struct ThreadParam { unsigned int attr, option; int (*entry)(void); unsigned int stackSize, initPriority; };
struct SysClock { unsigned int low, hi; };

int iop_CreateThread(struct ThreadParam *p)
{
    int i;
    for (i = 0; i < MAX_TH; i++) {
        if (!g_th[i].used) {
            g_th[i].used = 1; g_th[i].entry = p->entry; g_th[i].prio = (int)p->initPriority;
            g_th[i].wake = 0; g_th[i].started = 0;
            return i + 1;
        }
    }
    plat_fatal("IOP model: too many threads");
}

int iop_StartThread(int id, unsigned long arg) { g_th[id - 1].started = 1; return 0; }
int iop_GetThreadId(void) { return g_cur_th + 1; }

int iop_iWakeupThread(int id)
{
    if (id >= 1 && id <= MAX_TH && g_th[id - 1].used) g_th[id - 1].wake++;
    return 0;
}

/* Shape of every module thread: loop { SleepThread(); body }. Consume a pending wakeup, else give the CPU back. */
int iop_SleepThread(void)
{
    th_t *t = &g_th[g_cur_th];
    if (t->wake > 0) { t->wake--; return 0; }
    longjmp(g_sched, 1);
}

static void sd_service(void);
static void sched_run(void)
{
    for (;;) {
        int i, best = -1;
        for (i = 0; i < MAX_TH; i++)
            if (g_th[i].used && g_th[i].started && g_th[i].wake > 0 && (best < 0 || g_th[i].prio < g_th[best].prio)) best = i;
        if (best < 0) return;
        g_cur_th = best;
        if (setjmp(g_sched) == 0) g_th[best].entry();
        g_cur_th = -1;
        sd_service();
    }
}

int CpuEnableIntr(void) { return 0; }
int EnableIntr(int n) { return 0; }
int CpuSuspendIntr(int *s) { if (s) *s = 0; return 0; }
int CpuResumeIntr(int s) { return 0; }

void *AllocSysMemory(int mode, int size, void *ptr) { return hal_iop_alloc((uint32_t)size); }
int QueryMemSize(void) { return 0x200000; }
int QueryTotalFreeMemSize(void) { return 0x100000; }
int QueryMaxFreeMemSize(void) { return 0x100000; }
void FlushDcache(void) {}

/* the single hardware timer the module allocates */
static unsigned int (*g_timer_fn)(void *);
static void *g_timer_arg;
void USec2SysClock(unsigned int usec, struct SysClock *c) { c->low = usec * 37u; c->hi = 0; }
int AllocHardTimer(int source, int size, int prescale) { return 1; }
int SetTimerHandler(int id, unsigned long cmp, unsigned int (*fn)(void *), void *arg) { g_timer_fn = fn; g_timer_arg = arg; return 0; }
int SetupHardTimer(int id, int source, int mode, int prescale) { return 0; }
int StartHardTimer(int id) { return 0; }

/* the RPC server thread (IopMainLoop) is not run: the EE side calls the dispatcher through sif.c */
void sceSifSetRpcQueue(void *q, int thid) {}
void sceSifRegisterRpc(void *sd, unsigned int id, void *f, void *buf, void *cf, void *cb, void *q) {}
void sceSifRpcLoop(void *q) {}

/* ------------------------------------------------------------------ libcdvd (IOP side) */

static int g_cd_busy;

/* Task 6.77, free asnd mode: the module's sceCdRead (an SD read of up to 200 KB, 20 ms typical, 60 ms slow, in the p4 log) must not run inside the audio thread's step: it holds the
 * sound lock and the mix for that long. The module already polls the drive (sceCdSync(1) in ICdvdMain: a state machine that touches the buffer only after the sync says done), so
 * the read is posted to a reader thread, which reads straight into the module's IOP RAM buffer, and sceCdSync(1) answers "busy" until it is finished. The reader takes no sound lock.
 * Waits for the reader (blocking sceCdSync(0), sceCdBreak, a second sceCdRead, IOP reboot, exit) are polls of g_rd_busy. det mode and ZERO_ACDASYNC=0 read synchronously as before. */
static __thread int t_depth, t_audio;
static int g_cd_async, g_rd_busy, g_rd_err, g_rd_stop;
static struct { uint32_t lsn, sectors; void *buf; } g_rd_job;
static plat_sem_t g_rd_go, g_rd_exit;
static uint64_t g_rd_n, g_rd_inflight_ticks;
extern void hal_fp_init(void);

void hal_snd_hold_part(int site, uint64_t us);
static uint64_t g_gcd_us;                        /* task 6.79, game thread: time in module disc reads / waits inside the current RPC */
static void rd_wait(void)
{
    uint64_t t0 = 0;
    if (!t_audio && __atomic_load_n(&g_rd_busy, __ATOMIC_ACQUIRE)) t0 = plat_time_us();
    while (__atomic_load_n(&g_rd_busy, __ATOMIC_ACQUIRE)) plat_sleep_us(200);
    if (t0) { hal_snd_hold_part(HAL_SL_RDWAIT, plat_time_us() - t0); g_gcd_us += plat_time_us() - t0; }   /* task 6.78: the game thread waiting for the module's read, inside the lock unless it is the reset's pre-wait */
}

static void rd_main(void *arg)
{
    (void)arg;
    hal_fp_init();
    t_audio = 1;                                         /* the audio side's rules: no game-thread profile stack, no render-queue drain, destination must be IOP RAM */
    for (;;) {
        plat_sem_wait(g_rd_go);
        if (g_rd_stop) break;
        g_rd_err = hal_cd_read(g_rd_job.lsn, g_rd_job.sectors, g_rd_job.buf) < 0;
        __atomic_store_n(&g_rd_busy, 0, __ATOMIC_RELEASE);
    }
    plat_sem_post(g_rd_exit);
}

int sceCdRead(u_int lsn, u_int sectors, void *buf, sceCdRMode *mode)
{
    if (g_cd_async && t_audio) {
        rd_wait();
        g_rd_job.lsn = lsn; g_rd_job.sectors = sectors; g_rd_job.buf = buf; g_rd_err = 0; g_rd_n++;
        __atomic_store_n(&g_rd_busy, 1, __ATOMIC_RELEASE);
        plat_sem_post(g_rd_go);
        return 1;
    }
    {   /* task 6.79: a read made by the game thread inside an RPC runs under the sound lock; its time is charged to the RPC's commands */
        uint64_t t0 = t_audio ? 0 : plat_time_us();
        int r = hal_cd_read(lsn, sectors, buf);
        if (t0) g_gcd_us += plat_time_us() - t0;
        if (r < 0) return 0;
    }
    g_cd_busy = 1 + (int)(sectors / 22u);
    return 1;
}
int sceCdSync(int mode)
{
    if (g_cd_async) {
        if (mode == 0) rd_wait();
        else if (__atomic_load_n(&g_rd_busy, __ATOMIC_ACQUIRE)) { g_rd_inflight_ticks++; return 1; }
    }
    if (mode == 0) { g_cd_busy = 0; return 0; }
    if (g_cd_busy > 0) { g_cd_busy--; return 1; }
    return 0;
}
int sceCdBreak(void) { if (g_cd_async) rd_wait(); g_cd_busy = 0; return 1; }
int sceCdGetError(void) { return g_cd_async ? g_rd_err : 0; }

/* ------------------------------------------------------------------ libsd (IOP side) over spu2.c */

#include "sound_libsd.h"

/* SPU2 DMA completion and IRQ callbacks */
typedef struct { int pending; sd_trans_cb fn; void *data; } trans_t;
static trans_t g_trans[2];
static sd_irq_cb g_irq_fn;
static void *g_irq_data;

void sd_trans_start(int ch) { g_trans[ch & 1].pending = 1; }
int sd_trans_pending(int ch) { return g_trans[ch & 1].pending; }
void sd_trans_set(int ch, sd_trans_cb fn, void *data) { g_trans[ch & 1].fn = fn; g_trans[ch & 1].data = data; }
void sd_irq_set(sd_irq_cb fn, void *data) { g_irq_fn = fn; g_irq_data = data; }

/* complete a transfer: clear busy, then run the callback (as the DMA-end interrupt does) */
void sd_trans_complete(int ch)
{
    trans_t *t = &g_trans[ch & 1];
    if (!t->pending) return;
    t->pending = 0;
    if (t->fn) t->fn(ch & 1, t->data);
}

static void sd_service(void)
{
    int guard;
    for (guard = 0; guard < 16; guard++) { /* callbacks may start the next transfer */
        int any = 0, c;
        for (c = 0; c < 2; c++)
            if (g_trans[c].pending) { sd_trans_complete(c); any = 1; }
        if (!any) break;
    }
}

/* ------------------------------------------------------------------ stepping, rendering */

#define STEP_FRAMES 200
static uint32_t g_phase;
static int g_external_pull;
static uint64_t g_prof_us, g_prof_ticks, g_prof_voices;
static uint64_t g_split_us[4];   /* 6.2 profile split, wall us: IOP steps (timer+DMA callbacks+threads), spu2_mix, SPU2-IRQ service, RPC dispatch */
uint64_t hal_prof_audio_us;
int hal_prof_audio_depth;
static int g_render = 1;
static void mix_join(void);
void hal_audio_set_render(int on) { mix_join(); hal_snd_lock_at(HAL_SL_RENDER); g_render = on != 0; spu2_set_render(g_render); hal_snd_unlock(); }

static void spu_irq_service(void)
{
    uint32_t m = spu2_irq_take();
    if (m && g_irq_fn) {
        g_irq_fn((int)m, g_irq_data);
        sched_run();
    }
}

/* Task 6.36 (mixcore=1): the LAST mix of a tick (the 4th 200-frame step) runs on a worker thread; everything else stays on the game thread.
 * Why only that one: IOP step k+1 reads what mix k produced (ENDX, NAX, envelopes, the IRQ record), so mixes 1..3 are joined at once. The 4th mix is
 * followed by the SPU2-IRQ service and the output, which are DEFERRED to the join: mix_join() runs at the start of the next tick, of the next RPC
 * (hal_sound_rpc), of a reset / render switch / report / exit, i.e. before anything can read or write the module's or the SPU2's state. The game thread
 * does not touch them in between, so the result is the same as the synchronous version. Map: docs/phase6/6.36-mixer-core1.md. */
static int g_mixcore;              /* 1 = worker thread exists (key mixcore, env ZERO_MIXCORE) */
static plat_thread_t g_mix_thr;
static plat_sem_t g_mix_go, g_mix_done;
static int16_t *g_mj_out;
static uint32_t g_mj_n;
static uint64_t g_mj_us;           /* worker: mix time of the last job (written before g_mix_done is posted) */
static int g_mix_pend, g_async_ok;
static uint32_t g_mix_vb;          /* tick number of the pending tick */
static uint64_t g_mx_job_us, g_mx_wait_us, g_mx_n, g_mx_wait_max, g_mx_kick_t, g_mx_win_us;   /* kick time, sum of kick-to-join windows */
static int16_t g_tickbuf[800 * 2];

static void mix_worker(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t t0;
        plat_sem_wait(g_mix_go);
        if (!g_mj_n) return;
        t0 = plat_time_us();
        spu2_mix(g_mj_out, g_mj_n);
        g_mj_us = plat_time_us() - t0;
        plat_sem_post(g_mix_done);
    }
}

static void tick_finish(uint32_t vb);

static void mix_join(void)
{
    uint64_t t0, t1;
    if (!g_mix_pend) return;
    g_mix_pend = 0;
    t0 = plat_time_us();
    g_mx_win_us += t0 - g_mx_kick_t;
    hal_prof_audio_depth++;
    GT_CALL(SND_MIX, plat_sem_wait(g_mix_done));
    t1 = plat_time_us();
    g_mx_job_us += g_mj_us; g_mx_wait_us += t1 - t0; g_mx_n++;
    if (t1 - t0 > g_mx_wait_max) g_mx_wait_max = t1 - t0;
    GT_CALL(SND_IRQ, spu_irq_service());
    g_split_us[1] += g_mj_us; g_split_us[2] += plat_time_us() - t1;
    hal_prof_audio_depth--;
    g_prof_us += plat_time_us() - t0;
    hal_prof_audio_us += plat_time_us() - t0;
    tick_finish(g_mix_vb);
}

static void mix_start(void)
{
    const char *e = getenv("ZERO_MIXCORE");
    const char *a = getenv("ZERO_ASND");
    if (!e || e[0] != '1' || g_external_pull || g_mix_thr || (a && a[0] == '1')) return;   /* asnd=1 replaces mixcore */
    g_mix_go = plat_sem_create(0); g_mix_done = plat_sem_create(0);
    if (g_mix_go && g_mix_done) g_mix_thr = plat_thread_create_on(mix_worker, NULL, 128u * 1024u, 1);
    if (g_mix_thr) g_mixcore = 1;
    else plat_log("mixcore: no worker thread (core 1 not available), mixing on the game thread\n");
}

/* ------------------------------------------------------------------ task 6.75: asnd=1, the sound side on its own thread
 * One thread (core `acore`) runs the IOP steps, the SPU2 mix, the IRQ service and the output, 4 steps per 800-frame tick, each step under the sound lock
 * (g_a_lock: the module, spu2.c, the sceCd* state, the IOP heap). Game thread entry points (RPC, reset, report, SIF DMA, IOP heap) take the same lock.
 * Two pacings, same code otherwise (docs/phase6/6.75-audio-thread.md):
 *   det  (ZERO_ASND=1 alone, the host): the game thread posts one tick job in hal_sound_tick and joins it before anything that touches sound state, so the output,
 *        the module's state at every RPC and the game trace equal the lockstep ones bit for bit; the thread only moves the work off the game thread's critical path.
 *   free (ZERO_ASND_FREE=1, set by the console key asnd=1): the thread makes one tick whenever the output wants one (plat_audio_wants: ndsp queue below target) or,
 *        without that hook, by the wall clock; the game thread does not wait for it. Sound runs at real time whatever the tick rate; RPC replies see the module
 *        at whatever step the thread has reached (so game logic that polls sound status is timing dependent in this mode, by design).
 * The IOP-to-EE copies of the module's file loads must not run on this thread (they write game memory behind the render queue): hal_snd_defer_dma queues a copy
 * and the game thread performs it (dq_flush) at its next sound call. */
extern int plat_audio_wants(void) __attribute__((weak));
extern void hal_fp_init(void);
#define DQ_MAX 16
#define DQ_STALL 300000u             /* free mode: the module steps wait while this many bytes of EE copies are queued (the mix goes on) */
typedef struct { void *dst; uint32_t n; unsigned char *data; } dq_t;
static dq_t g_dq[DQ_MAX];
static int g_dq_n;
static uint32_t g_dq_bytes;
static int g_asnd, g_afree, g_a_jit, g_a_hold, g_a_speed = 100;
static uint32_t g_a_t32;   /* task 7.13: the audio ticks made, low 32 bits. ONE writer (a_tick, audio thread), read by the game thread (hal_sound_audio_ticks): a relaxed 32-bit atomic, A.ticks itself is 64 bit (torn on ARM) */
static plat_thread_t g_a_thr;
static plat_sem_t g_a_lock, g_a_go, g_a_done, g_a_exit;   /* g_a_exit: the thread is done (the prio variant of the thread call cannot be joined on Linux) */
static volatile int g_a_stop, g_a_gwait;
static int g_a_pend;                 /* det: a tick job is posted (game thread only) */
static uint32_t g_a_vb;              /* det: tick number of the posted job */
static int16_t g_a_buf[800 * 2];
static uint64_t g_a_t0, g_a_t1;
static struct { uint64_t ticks, busy_us, max_us, over, stall, resync, lock_n, lock_wait_us, lock_wait_max, dma_n, dma_bytes, sleeps;
               /* task 6.77, audio thread only: sound-lock wait (sum, max), longest hold of the sound lock, ticks over 16.7 ms by dominant cause, ticks over 50 ms */
               uint64_t alw_us, alw_max, ahold_max, over_disc, over_lock, over_read, over_mix, over_ee, over50, slow_logged, slow_quiet; } A;
static uint64_t t_hold0;                                          /* audio thread: when it took the sound lock */
/* task 6.78, game thread only: longest hold of the sound lock per call site (hal.h HAL_SL_*), plus the parts inside the rpc site */
static const char *const g_gh_name[HAL_SL_N] = { "other", "InitIopHeap", "AllocIopHeap", "FreeIopHeap", "SifSetDma", "render-switch", "reset", "rpc", "report", "join-flush", "tick-flush",
                                                 "rpc:dq_flush", "rpc:module", "SifSetDma:memmove", "drain-in-lock", "rd_wait(game)" };
static uint64_t g_gh_max[HAL_SL_N], g_gh_n[HAL_SL_N], g_gh_tick[HAL_SL_N], g_gh_over10;
static uint64_t g_gh0, g_gh_quiet;
/* task 6.79: which sound-RPC commands (bit n = cmd_no n of sif.c's table) were in the last RPC, and what its module work and its disc reads / waits cost; worst per command */
uint64_t hal_snd_rpc_mask;
static uint64_t g_last_log_us, g_last_mask, g_last_mod_us, g_last_cd_us, g_cmd_mod_max[40], g_cmd_cd_max[40], g_cmd_n[40];
static void cmd_names(uint64_t m, char *o, size_t n)
{
    int i; size_t k = 0;
    o[0] = 0;
    for (i = 0; i < 40; i++) if ((m >> i) & 1u) k += (size_t)snprintf(o + k, k < n ? n - k : 0, "%s%s", k ? "+" : "", hal_sif_cmd_name(i));
    if (!m) snprintf(o, n, "none");
}
static int g_gsite;
static char g_gh_msg[320];                                          /* the long-hold line, printed after the lock is let go (task 6.79: plat_log can take 20-160 ms on the console) */
static void gh_note(int site, uint64_t h)
{
    g_gh_n[site]++;
    if (h > g_gh_max[site]) { g_gh_max[site] = h; g_gh_tick[site] = hal_vblank_count(); }
    if (h > 10000u && site < HAL_SL_PARTS) {
        g_gh_over10++;
        if (!g_gh_quiet || g_gh0 - g_gh_quiet > 200000u) {
            char cn[160]; cmd_names(g_last_mask, cn, sizeof cn); g_gh_quiet = g_gh0;
            snprintf(g_gh_msg, sizeof g_gh_msg, "asnd: long game hold: %u us at %s, tick %u (last rpc %s: module %u us, of it disc read/wait %u us, log lines in the lock %u us)\n", (unsigned)h, g_gh_name[site],
                     (unsigned)hal_vblank_count(), cn, (unsigned)g_last_mod_us, (unsigned)g_last_cd_us, (unsigned)g_last_log_us);
        }
    }
}

/* Task 6.79: a log line written by module code under the sound lock (sceSdSetEffectAttr on every SE_INIT / ADPCM_INIT) is kept and printed after the lock is let go (free mode). */
static char g_plog[2][320];
static uint64_t g_glog_us;
void hal_snd_log(const char *fmt, ...)
{
    va_list ap;
    char b[320];
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    static int old = -1;
    if (old < 0) old = getenv("ZERO_ASND_OLDLOCK") != NULL;       /* test only: the 6.78 behaviour for before/after numbers */
    if (g_afree && !old && t_depth && !t_audio) {
        size_t n = strlen(g_plog[0]);
        if (n + strlen(b) < sizeof g_plog[0]) { strcpy(g_plog[0] + n, b); return; }
    }
    { uint64_t l0 = plat_time_us(); plat_log("%s", b); if (g_asnd && t_depth && !t_audio) g_glog_us += plat_time_us() - l0; }   /* in the lock: charged to the RPC */
}

int hal_snd_on_audio_thread(void) { return t_audio; }
static void asnd_join(void);

void hal_snd_lock(void) { hal_snd_lock_at(HAL_SL_OTHER); }

void hal_snd_lock_at(int site)
{
    uint64_t t0, w;
    if (!g_asnd) return;
    if (!t_audio && !t_depth && g_a_pend) asnd_join();            /* det: the posted tick is finished before the game thread looks at sound state */
    if (t_depth++) return;
    if (t_audio) {
        t0 = plat_time_us();
        plat_sem_wait(g_a_lock);
        t_hold0 = plat_time_us();
        w = t_hold0 - t0;
        A.alw_us += w;
        if (w > A.alw_max) A.alw_max = w;
        return;
    }
    t0 = plat_time_us();
    __atomic_add_fetch(&g_a_gwait, 1, __ATOMIC_RELAXED);
    plat_sem_wait(g_a_lock);
    __atomic_sub_fetch(&g_a_gwait, 1, __ATOMIC_RELAXED);
    g_gh0 = plat_time_us(); g_gsite = site;
    w = g_gh0 - t0;
    A.lock_n++; A.lock_wait_us += w;
    if (w > A.lock_wait_max) A.lock_wait_max = w;
}

void hal_snd_hold_part(int site, uint64_t us) { if (g_asnd && !t_audio) gh_note(site, us); }

void hal_snd_unlock(void)
{
    if (!g_asnd || --t_depth) return;
    if (t_audio) { uint64_t h = plat_time_us() - t_hold0; if (h > A.ahold_max) A.ahold_max = h; }
    else gh_note(g_gsite, plat_time_us() - g_gh0);
    if (!t_audio && (g_plog[0][0] || g_gh_msg[0])) {
        char m[640]; snprintf(m, sizeof m, "%s%s", g_plog[0], g_gh_msg); g_plog[0][0] = 0; g_gh_msg[0] = 0;
        plat_sem_post(g_a_lock);
        plat_log("%s", m);
        return;
    }
    plat_sem_post(g_a_lock);
    /* semaphores are not fair: let a waiting game thread in before the next step */
    if (t_audio) while (__atomic_load_n(&g_a_gwait, __ATOMIC_RELAXED) > 0 && !g_a_stop) { plat_sleep_us(100); A.sleeps++; }
}

int hal_snd_defer_dma(void *dst, const void *src, uint32_t n)
{
    unsigned char *p;
    if (!t_audio || !n) return 0;
    if (g_dq_n >= DQ_MAX) plat_fatal("asnd: more than %d queued IOP-to-EE copies", DQ_MAX);
    p = malloc(n);
    if (!p) plat_fatal("asnd: out of memory (%u bytes queued copy)", (unsigned)n);
    memcpy(p, src, n);
    g_dq[g_dq_n].dst = dst; g_dq[g_dq_n].n = n; g_dq[g_dq_n].data = p; g_dq_n++;
    g_dq_bytes += n; A.dma_n++; A.dma_bytes += n;
    return 1;
}

/* the render queue handed back (hal.h HAL_DRAIN_GFX). Test only: ZERO_DRAIN_DELAY_US models the render thread finishing a frame: the first drain after a game tick waits that long
 * (the host has no render thread in headless runs). */
static int g_drain_dirty;
static void snd_drain(void)
{
    static int dd = -1;
    if (dd < 0) { const char *e = getenv("ZERO_DRAIN_DELAY_US"); dd = e ? atoi(e) : 0; }
    HAL_DRAIN_GFX();
    if (dd > 0 && g_drain_dirty) { g_drain_dirty = 0; plat_sleep_us((uint32_t)dd); }
}
void hal_snd_drain(void) { snd_drain(); }
/* sif.c: before sceSifSetDma takes the lock, when a transfer lands in EE RAM (free mode only) */
void hal_snd_prep_drain(void) { if (g_afree && !t_audio) snd_drain(); }

/* game thread, lock held: perform the queued copies in order (the drain hands the render queue back first, as sceSifSetDma does) */
/* game thread, sound lock NOT held: hand the render queue back before taking the lock (HAL_DRAIN_GFX can wait for the render thread for many ms in a load; inside the lock
 * that wait stops the audio thread's steps). The game thread is the queue's only producer, so the drain inside dq_flush then finds nothing to wait for. Task 6.77. */
static void dq_prep(void)
{
    if (g_asnd && __atomic_load_n(&g_dq_n, __ATOMIC_RELAXED)) snd_drain();
}

/* Task 6.78, game thread: take the sound lock for a call that may flush the EE copies. The audio thread can queue a copy while we wait for the lock (it holds it for a step), after
 * dq_prep looked: the drain inside dq_flush then waited for the render thread (a frame, 44-50 ms on the console) with the lock held, and the audio thread's steps stopped. In free mode
 * the lock is let go for that drain; the game thread is the render queue's only producer, so the drain inside the lock then finds nothing to wait for. */
static void dq_lock(int site)
{
    static int old = -1;                       /* test only: ZERO_ASND_OLDLOCK=1 keeps the 6.77 behaviour (the drain inside the lock) for before/after numbers */
    int pre = g_afree && __atomic_load_n(&g_dq_n, __ATOMIC_RELAXED);
    if (old < 0) old = getenv("ZERO_ASND_OLDLOCK") != NULL;
    dq_prep();
    hal_snd_lock_at(site);
    if (g_afree && !old && !pre && g_dq_n) { hal_snd_unlock(); snd_drain(); hal_snd_lock_at(site); }
}

static void dq_flush(void)
{
    int i;
    if (!g_dq_n) return;
    { uint64_t d0 = plat_time_us(); snd_drain(); hal_snd_hold_part(HAL_SL_DRAIN, plat_time_us() - d0); }
    for (i = 0; i < g_dq_n; i++) { memmove(g_dq[i].dst, g_dq[i].data, g_dq[i].n); free(g_dq[i].data); }
    g_dq_n = 0; g_dq_bytes = 0;
}

static void a_step(int16_t *out)
{
    hal_snd_lock();
    if (g_a_hold) plat_sleep_us((uint32_t)g_a_hold);   /* test only: ZERO_ASND_HOLD_US lengthens a step to the console's (the host does one in 0.2 ms); before the module work, so a copy it queues appears after a waiting game thread looked */
    if (g_afree && (g_dq_bytes >= DQ_STALL || g_dq_n >= DQ_MAX / 2)) A.stall++;   /* count rule: a step can queue several copies, DQ_MAX is fatal */
    else { if (g_timer_fn) g_timer_fn(g_timer_arg); sd_service(); sched_run(); }
    spu2_mix(out, STEP_FRAMES);
    spu_irq_service();
    hal_snd_unlock();
}

static void a_tick(void)
{
    uint64_t t0 = plat_time_us(), idle = 0, d;
    static uint32_t rnd = 12345u;
    uint32_t vb;
    int k;
    uint64_t dw0, dr0, dwm, drm, lw0 = A.alw_us, st0 = A.stall;
    dw0 = dr0 = 0;
    if (!g_cd_async) hal_cd_audio_counts(&dw0, &dr0, &dwm, &drm);   /* async: the reader thread writes these, the audio thread never waits for the disc */
    for (k = 0; k < 4; k++) {
        a_step(g_a_buf + 400 * k);
        if (g_a_jit > 0) { uint32_t us; rnd = rnd * 1664525u + 1013904223u; us = (rnd >> 8) % (uint32_t)g_a_jit; idle += us; plat_sleep_us(us); }
    }
    vb = g_afree ? (uint32_t)(A.ticks + 1) : g_a_vb;
    if (g_render) { hal_audio_hash_tick(g_a_buf, 800, vb); plat_audio_write(g_a_buf, 800); }
    d = plat_time_us() - t0 - idle;
    A.ticks++; A.busy_us += d;
    __atomic_store_n(&g_a_t32, (uint32_t)A.ticks, __ATOMIC_RELAXED);
    if (d > A.max_us) A.max_us = d;
    if (d > 16667u) {
        uint64_t dw, dr, lw = A.alw_us - lw0, mix, big;
        const char *why;
        dw = dr = 0;
        if (!g_cd_async) { hal_cd_audio_counts(&dw, &dr, &dwm, &drm); dw -= dw0; dr -= dr0; }
        mix = d > dw + dr + lw ? d - dw - dr - lw : 0;
        A.over++;
        /* dominant part of the tick; a mostly-mix tick that had stalled module steps is blamed on the EE copy queue */
        big = dw; why = "disc wait";
        if (lw > big) { big = lw; why = "sound-lock wait"; }
        if (dr > big) { big = dr; why = "own sd read"; }
        if (mix >= big) why = A.stall > st0 ? "EE copy stall" : "mix work";
        if (why[0] == 'd') A.over_disc++; else if (why[0] == 's') A.over_lock++; else if (why[0] == 'o') A.over_read++; else if (why[1] == 'E') A.over_ee++; else A.over_mix++;
        if (d > 50000u) {
            A.over50++;
            if (t0 - A.slow_quiet > 200000u || !A.slow_quiet) {
                A.slow_quiet = t0; A.slow_logged++;
                plat_log("asnd: slow tick %u: %u us (disc lock wait %u, sound lock wait %u, own sd read %u, mix/other %u, stalled steps %u): %s\n", (unsigned)A.ticks, (unsigned)d,
                         (unsigned)dw, (unsigned)lw, (unsigned)dr, (unsigned)mix, (unsigned)(A.stall - st0), why);
            }
        }
    }
}

static void a_main(void *arg)
{
    uint64_t made = 0, t0;
    (void)arg;
    hal_fp_init();
    t_audio = 1;
    g_a_t0 = t0 = plat_time_us();
    for (;;) {
        if (g_afree) {
            int w = plat_audio_wants ? plat_audio_wants() : -1;
            if (g_a_stop) break;
            if (w < 0) {                                         /* no output pacing: wall clock, one tick ahead */
                uint64_t due = (plat_time_us() - t0) * (uint64_t)g_a_speed / 100u * 3u / 50000u + 1u;
                if (due > made + 8) { made = due - 1; A.resync++; }   /* fell behind by more than 8 ticks: skip, do not burst */
                w = due > made;
            }
            if (w <= 0) { plat_sleep_us(1000); continue; }
        } else {
            plat_sem_wait(g_a_go);
            if (g_a_stop) break;
        }
        a_tick();
        made++;
        if (!g_afree) plat_sem_post(g_a_done);
    }
    g_a_t1 = plat_time_us();
    plat_sem_post(g_a_exit);
}

/* task 7.13: the audio clock for the event-scene lag (port/hal/evlag.c). 1 and *t = audio ticks made (1 per 1/60 s of output) when the sound runs on its own thread (asnd=1), else 0 (the sound is paced by the game tick: no drift). */
int hal_sound_audio_ticks(uint32_t *t)
{
    if (!g_afree) return 0;
    *t = __atomic_load_n(&g_a_t32, __ATOMIC_RELAXED);
    return 1;
}

/* det: wait for the posted tick, then perform its queued EE copies */
static void asnd_join(void)
{
    if (!g_a_pend) return;
    plat_sem_wait(g_a_done);
    g_a_pend = 0;
    dq_lock(HAL_SL_JOINFLUSH); dq_flush(); hal_snd_unlock();
}

static void asnd_tick(void)                                      /* game thread, once per tick, instead of the lockstep render */
{
    { extern void hal_cd_test_gameread(uint32_t tick); hal_cd_test_gameread(hal_vblank_count()); }   /* test only */
    g_drain_dirty = 1;
    if (g_afree) { if (g_dq_n) { dq_lock(HAL_SL_TICKFLUSH); dq_flush(); hal_snd_unlock(); } return; }
    asnd_join();
    g_a_vb = hal_vblank_count();
    g_a_pend = 1;
    plat_sem_post(g_a_go);
}

static void asnd_start(void)
{
    const char *e = getenv("ZERO_ASND"), *f;
    int core = 1;
    if (!e || e[0] != '1' || g_external_pull || g_asnd) return;
    if ((f = getenv("ZERO_ACORE")) && *f) core = atoi(f);
    g_afree = (f = getenv("ZERO_ASND_FREE")) && f[0] == '1';
    if ((f = getenv("ZERO_ASND_SPEED")) && atoi(f) > 0) g_a_speed = atoi(f);       /* test: wall clock x percent */
    if ((f = getenv("ZERO_ASND_HOLD_US"))) g_a_hold = atoi(f);
    if ((f = getenv("ZERO_ASND_JITTER"))) g_a_jit = atoi(f);                        /* test: random sleep (us, max) after every step */
    hal_cd_lock_enable();
    g_a_lock = plat_sem_create(1); g_a_go = plat_sem_create(0); g_a_done = plat_sem_create(0); g_a_exit = plat_sem_create(0);
    if (!g_a_lock || !g_a_go || !g_a_done || !g_a_exit) { plat_log("asnd: no semaphores, sound stays in lockstep\n"); return; }
    g_asnd = 1;
    if (g_afree && !((f = getenv("ZERO_ACDASYNC")) && f[0] == '0')) {
        g_rd_go = plat_sem_create(0); g_rd_exit = plat_sem_create(0);
        if (g_rd_go && g_rd_exit && plat_thread_create_on_prio(rd_main, NULL, 64u * 1024u, core, 8)) g_cd_async = 1;
        else plat_log("asnd: no reader thread, the module's disc reads stay in the audio step\n");
    }
    g_a_thr = plat_thread_create_on_prio(a_main, NULL, 192u * 1024u, core, 8);
    if (!g_a_thr) {
        g_asnd = 0; plat_log("asnd: no audio thread (core %d not available), sound stays in lockstep\n", core);
        if (g_cd_async) { g_cd_async = 0; g_rd_stop = 1; plat_sem_post(g_rd_go); plat_sem_wait(g_rd_exit); }
        return;
    }
    plat_log("asnd: audio thread on core %d, %s pacing%s, module disc reads %s\n", core, g_afree ? "free (ndsp demand / wall clock)" : "deterministic (one job per game tick)",
             g_afree && !plat_audio_wants ? ", wall clock" : "", g_cd_async ? "on a reader thread" : "in the audio step");
}

/* snprintf returns the would-be length: clamp the running offset so sizeof b - n never wraps */
static int rep_adv(int n, int w, size_t cap) { n += w < 0 ? 0 : w; return n < (int)cap - 1 ? n : (int)cap - 1; }

const char *hal_asnd_report(void)
{
    static char b[2600];
    uint64_t life = g_a_t1 > g_a_t0 ? g_a_t1 - g_a_t0 : 0, dw, dr, dwm, drm;
    int n, i;
    b[0] = 0;
    if (!A.ticks && !A.lock_n) return b;
    hal_cd_audio_counts(&dw, &dr, &dwm, &drm);
    snprintf(b, sizeof b, "asnd: %s, %u ticks made, thread busy %.1f%% (max %u us per tick, %u ticks over 16.7 ms, %u module steps stalled by EE copies, %u resyncs, %u copies %u KiB), "
             "game thread lock waits %u (total %u us, max %u us), audio-thread yields %u",
             g_afree ? "free" : "det", (unsigned)A.ticks, life ? 100.0 * (double)A.busy_us / (double)life : 0.0, (unsigned)A.max_us, (unsigned)A.over,
             (unsigned)A.stall, (unsigned)A.resync, (unsigned)A.dma_n, (unsigned)(A.dma_bytes >> 10), (unsigned)A.lock_n, (unsigned)A.lock_wait_us,
             (unsigned)A.lock_wait_max, (unsigned)A.sleeps);
    n = (int)strlen(b);
    { uint32_t gn, gm; uint64_t gb; hal_cd_game_counts(&gn, &gm, &gb);
      n = rep_adv(n, snprintf(b + n, sizeof b - (size_t)n, "\nasnd game disc reads: %u, %u KiB, largest %u KiB", (unsigned)gn, (unsigned)(gb >> 10), (unsigned)(gm >> 10)), sizeof b); }
    snprintf(b + n, sizeof b - (size_t)n, "\nasnd stalls: module sd reads %s: %u reads, max disc-lock wait %u us, max read %u us, %u module polls found a read in flight; audio thread max sound-lock wait %u us, max sound-lock hold %u us; "
             "ticks over 16.7 ms by cause: disc wait %u, sound-lock wait %u, own sd read %u, mix work %u, EE copy stall %u; ticks over 50 ms %u (%u logged)",
             g_cd_async ? "on the reader thread (the audio thread never waits for them)" : "in the audio thread", (unsigned)(g_cd_async ? g_rd_n : 0), (unsigned)dwm, (unsigned)drm,
             (unsigned)g_rd_inflight_ticks, (unsigned)A.alw_max, (unsigned)A.ahold_max, (unsigned)A.over_disc, (unsigned)A.over_lock, (unsigned)A.over_read, (unsigned)A.over_mix,
             (unsigned)A.over_ee, (unsigned)A.over50, (unsigned)A.slow_logged);
    n = (int)strlen(b);
    n = rep_adv(n, snprintf(b + n, sizeof b - (size_t)n, "\nasnd game holds of the sound lock (task 6.78): %u over 10 ms; max us per site (count, tick of the max):", (unsigned)g_gh_over10), sizeof b);
    for (i = 0; i < HAL_SL_N; i++)
        if (g_gh_n[i] && n < (int)sizeof b) n = rep_adv(n, snprintf(b + n, sizeof b - (size_t)n, " %s %u (%u, t%u);", g_gh_name[i], (unsigned)g_gh_max[i], (unsigned)g_gh_n[i], (unsigned)g_gh_tick[i]), sizeof b);
    n = rep_adv(n, snprintf(b + n, sizeof b - (size_t)n, "\nasnd rpc module work per command (task 6.79), max us (of it disc read/wait, count):"), sizeof b);
    for (i = 0; i < 40; i++)
        if (g_cmd_n[i] && n < (int)sizeof b) n = rep_adv(n, snprintf(b + n, sizeof b - (size_t)n, " %s %u (%u, %u);", hal_sif_cmd_name(i), (unsigned)g_cmd_mod_max[i], (unsigned)g_cmd_cd_max[i], (unsigned)g_cmd_n[i]), sizeof b);
    return b;
}

static void asnd_stop(void)
{
    int i;
    asnd_join();
    g_a_stop = 1;
    if (!g_afree) plat_sem_post(g_a_go);
    plat_sem_wait(g_a_exit);
    if (g_cd_async) { rd_wait(); g_rd_stop = 1; plat_sem_post(g_rd_go); plat_sem_wait(g_rd_exit); }   /* the reader is stopped before the final report reads its counters */
    g_a_thr = NULL; g_asnd = 0;
    for (i = 0; i < g_dq_n; i++) free(g_dq[i].data);
    g_dq_n = 0; g_dq_bytes = 0;
    plat_log("%s\n", hal_asnd_report());
}

/* flush and stop (exit path) */
void hal_sound_flush(void)
{
    mix_join();
    if (g_asnd) asnd_stop();
    if (g_mix_thr) { g_mj_n = 0; plat_sem_post(g_mix_go); plat_thread_join(g_mix_thr); g_mix_thr = NULL; g_mixcore = 0; }
}

void hal_audio_render(int16_t *out, uint32_t frames)
{
    while (frames) {
        uint32_t n = STEP_FRAMES - g_phase;
        if (n > frames) n = frames;
        uint64_t t0 = plat_time_us(), t1, t2;
        int last = g_async_ok && g_mixcore && n == frames && g_phase + n == STEP_FRAMES;
        if (g_phase == 0) {
            int gg = gt_enter(GT_SND_IOP);              /* task 6.18: game-thread time split */
            if (g_timer_fn) { g_timer_fn(g_timer_arg); }
            sd_service();
            sched_run();
            gt_leave(gg);
        }
        t1 = plat_time_us();
        if (last) {
            g_mj_out = out; g_mj_n = n; g_mix_pend = 1; g_mx_kick_t = t1;
            GT_CALL(SND_MIX, plat_sem_post(g_mix_go));
            g_split_us[0] += t1 - t0;
            g_phase = 0;
            return;                                     /* mix_join finishes this step: IRQ service, accounting */
        }
        GT_CALL(SND_MIX, spu2_mix(out, n));
        t2 = plat_time_us();
        out += 2 * n;
        frames -= n;
        g_phase += n;
        if (g_phase == STEP_FRAMES) g_phase = 0;
        GT_CALL(SND_IRQ, spu_irq_service());
        g_split_us[0] += t1 - t0; g_split_us[1] += t2 - t1; g_split_us[2] += plat_time_us() - t2;
    }
}

void hal_audio_set_external_pull(int on) { g_external_pull = on; }

void hal_sound_tick(void)
{
    uint64_t t0;
    if (g_external_pull) return;
    if (g_asnd) { asnd_tick(); g_prof_ticks++; return; }
    mix_join();
    t0 = plat_time_us(); /* profiling only */
    hal_prof_audio_depth++;
    g_async_ok = 1;
    hal_audio_render(g_tickbuf, 800);
    g_async_ok = 0;
    hal_prof_audio_depth--;
    g_prof_us += plat_time_us() - t0;
    hal_prof_audio_us += plat_time_us() - t0;
    g_prof_ticks++;
    g_mix_vb = hal_vblank_count();
    if (!g_mix_pend) tick_finish(g_mix_vb);
}

/* the rest of a tick: profile lines, hash, output. vb = the tick's number (the join may run after the clock has moved on) */
static void tick_finish(uint32_t vb)
{
    int16_t *buf = g_tickbuf;
    { /* 6.2: wall-time split over the room window (ticks 1300..3300, as the 6.0 profile) */
        static uint64_t at1300[4];
        static uint32_t n1300;
        if (vb == 1300) { memcpy(at1300, g_split_us, sizeof at1300); n1300 = (uint32_t)g_prof_ticks; }
        if (vb == 3300 && n1300)
            plat_log("audio-split: window 1300..3300, us/tick: IOP steps %u, spu2_mix %u, SPU2-IRQ service %u, RPC %u (clock reads included)\n",
                     (unsigned)((g_split_us[0] - at1300[0]) / (g_prof_ticks - n1300)), (unsigned)((g_split_us[1] - at1300[1]) / (g_prof_ticks - n1300)),
                     (unsigned)((g_split_us[2] - at1300[2]) / (g_prof_ticks - n1300)), (unsigned)((g_split_us[3] - at1300[3]) / (g_prof_ticks - n1300)));
    }
    if (hal_audio_log_on()) { /* per-100-tick cost line: host microseconds for IOP steps + SPU2 mix, mean active voices x100 */
        static uint64_t last_us, last_vs, last_fr;
        const spu2_stats_t *st = spu2_stats();
        if (g_prof_ticks % 100 == 0) {
            uint64_t df = st->frames - last_fr;
            plat_log("audio-prof: tick %u us/tick %u active-voices x100 %u\n", hal_vblank_count(),
                     (unsigned)((g_prof_us - last_us) / 100u), df ? (unsigned)(((st->voices_active_sum - last_vs) * 100u) / df) : 0u);
            last_us = g_prof_us; last_vs = st->voices_active_sum; last_fr = st->frames;
        }
    }
    if (!g_render) return;
    { int gg = gt_enter(GT_SND_OUT);
      hal_audio_hash_tick(buf, 800, vb);
      plat_audio_write(buf, 800);
      gt_leave(gg); }
}

/* HAL_AUDIO_LOG=1: log every sound command (sif.c) and every voice key-on (below), with the tick number */
int hal_audio_log_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("HAL_AUDIO_LOG") != NULL;
    return on;
}

static void kon_trace(int core, int voice, uint32_t ssa, uint16_t pitch, uint16_t vl, uint16_t vr, uint16_t a1, uint16_t a2)
{
    plat_log("audio-kon: tick %u core %d voice %2d ssa 0x%06x pitch 0x%04x vol %04x/%04x adsr %04x %04x\n", hal_vblank_count(),
             core, voice, (unsigned)ssa, pitch, vl, vr, a1, a2);
}

void hal_sound_init(void)
{
    spu2_init();
    if (getenv("HAL_AUDIO_RENDER") && getenv("HAL_AUDIO_RENDER")[0] == '0') hal_audio_set_render(0);
    if (hal_audio_log_on()) spu2_set_kon_trace(kon_trace);
    mix_start();
    plat_audio_start(PLAT_AUDIO_RATE);
    asnd_start();                    /* after the output is up: the thread's first plat_audio_wants / plat_audio_write */
}

/* IOP reboot (sceSifRebootIop): the module is gone, a later load starts from scratch */
void hal_sound_reset(void)
{
    int i;
    mix_join();
    if (g_cd_async) rd_wait();       /* task 6.78: a read in flight finishes before the lock is taken, not inside it (the audio thread's steps wait for the lock) */
    hal_snd_lock_at(HAL_SL_RESET);
    if (g_cd_async) rd_wait();       /* a posted read still writes into the module's IOP RAM buffer */
    memset(g_th, 0, sizeof g_th);
    g_cur_th = -1;
    g_timer_fn = NULL;
    memset(g_trans, 0, sizeof g_trans);
    g_irq_fn = NULL;
    g_phase = 0;
    g_cd_busy = 0;
    spu2_init();
    if (g_asnd) { for (i = 0; i < g_dq_n; i++) free(g_dq[i].data); g_dq_n = 0; g_dq_bytes = 0; }   /* the module that queued them is gone */
    hal_snd_unlock();
}

/* The reply (the module's iop_stat) is copied into `out` while the lock is held: the audio thread keeps stepping the module after this returns. */
void *hal_sound_rpc(uint32_t fn, void *send, int ssize, void *out, int osize)
{
    uint64_t t0;
    mix_join();                      /* the module and the SPU2 are read and written below */
    dq_lock(HAL_SL_RPC);     /* asnd det: also joins the posted tick */
    if (g_asnd) { uint64_t d0 = plat_time_us(); dq_flush(); hal_snd_hold_part(HAL_SL_RPC_DQ, plat_time_us() - d0); }          /* finished file loads land in game memory before the reply says so */
    t0 = plat_time_us(); g_gcd_us = 0; g_glog_us = 0;
    hal_prof_audio_depth++;
    GT_CALL(SND_RPC, IopDrvFuncNative(fn, send, ssize));
    hal_snd_hold_part(HAL_SL_RPC_MOD, plat_time_us() - t0);
    if (g_asnd) {
        int i; uint64_t mu = plat_time_us() - t0;
        g_last_mask = hal_snd_rpc_mask; g_last_mod_us = mu; g_last_cd_us = g_gcd_us; g_last_log_us = g_glog_us;
        for (i = 0; i < 40; i++) if ((g_last_mask >> i) & 1u) {
            g_cmd_n[i]++;
            if (mu > g_cmd_mod_max[i]) g_cmd_mod_max[i] = mu;
            if (g_gcd_us > g_cmd_cd_max[i]) g_cmd_cd_max[i] = g_gcd_us;
        }
    }
    hal_prof_audio_depth--;
    hal_prof_audio_us += plat_time_us() - t0;
    g_split_us[3] += plat_time_us() - t0;
    memcpy(out, iop_GetIopStatP(), (size_t)osize);
    hal_snd_unlock();
    return out;
}

void hal_sound_report(void)
{
    const spu2_stats_t *s;
    mix_join();
    hal_snd_lock_at(HAL_SL_REPORT);
    s = spu2_stats();
    if (!g_prof_ticks) { hal_snd_unlock(); return; }
    plat_log("audio: %u ticks, mixer+IOP %u us/tick avg (host), kon core0=%u core1=%u, avg active voices x100 = %u, peak %d, clipped %u\n",
             (unsigned)g_prof_ticks, (unsigned)(g_prof_us / g_prof_ticks), (unsigned)s->kon_count[0], (unsigned)s->kon_count[1],
             s->frames ? (unsigned)((s->voices_active_sum * 100u) / s->frames) : 0u, (int)s->peak, (unsigned)s->clipped);
    hal_snd_unlock();
    if (hal_mixcore_report()[0]) plat_log("%s\n", hal_mixcore_report());
}

/* task 6.36: "" when mixcore is off or has not run; the bench log prints it under the sound line */
const char *hal_mixcore_report(void)
{
    static char b[320];
    b[0] = 0;
    if (g_mx_n)   /* per tick, over the ticks whose last mix ran on the worker */
        snprintf(b, sizeof b, "mixcore: %u ticks, worker mix %u us/tick (last quarter of the tick's mix), game thread wait at join %u us/tick (max %u), kick-to-join window %u us/tick, worker minus wait = %d us/tick",
                 (unsigned)g_mx_n, (unsigned)(g_mx_job_us / g_mx_n), (unsigned)(g_mx_wait_us / g_mx_n), (unsigned)g_mx_wait_max, (unsigned)(g_mx_win_us / g_mx_n),
                 (int)((int64_t)(g_mx_job_us - g_mx_wait_us) / (int64_t)g_mx_n));
    return b;
}
