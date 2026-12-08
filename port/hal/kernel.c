/* EE kernel services used by the game: threads, semaphores, DIntr/EIntr, interrupt handler
 * registration (INTC vblank, DMAC), FlushCache, GS IMR, performance-counter control, and the
 * vertical-blank clock. Task 1.3.
 *
 * Model (all deterministic, one host thread):
 *  - Threads are cooperative coroutines (plat_coro_*). A switch happens only on a blocking
 *    kernel call (WaitSema, sleeping in the vblank wait), RotateThreadReadyQueue,
 *    ChangeThreadPriority, StartThread/SignalSema that readies a strictly higher priority
 *    thread, or thread exit. Lower number = higher priority, FIFO within a priority; the
 *    running thread stays at the head of its priority queue until it yields.
 *  - The game uses threads only in movie.c: one decoder thread (prio 1), the main thread
 *    switching with RotateThreadReadyQueue(1), and a semaphore guarding the ViBuf.
 *  - Vblank is the only clock (plat_vsync). hal_vblank_tick() is what sceGsSyncV calls.
 *    While a thread sits in the vblank wait, every other READY thread gets exactly one
 *    time slice (until it yields or blocks) before the tick completes: this stands in for
 *    the 16 ms the decoder gets on real hardware while the main thread waits for vsync.
 *  - Interrupt handlers run on the calling thread's stack inside hal_vblank_tick / hal_dmac_raise,
 *    with interrupts disabled, after the thread slices; a vblank that arrives while
 *    DIntr() is in force is held (one pending bit, like the INTC) until EIntr().
 * Verification: semantics taken from the call sites in movie.c, pad.c (EIntr returns the
 * previous enable state: `intr = EIntr(); ... if (!intr) DIntr();`) and the SDK headers in
 * include/; no original-binary check (these are thin kernel syscalls). */
#include <stdlib.h>
#include <string.h>

#include "typedefs.h"
#include "ee/eekernel.h"
#include "ee/kernel.h"
#include "sce/misc/diei.h"
#include "sce/libpc.h"
#include "hal.h"

#define MAX_THR 16
#define MAX_SEMA 32
#define MAX_DMACH 16
#define THR_STACK (256u * 1024u)
#define IDLE_TICK_LIMIT 200000u

enum { T_FREE, T_DORMANT, T_READY, T_WAIT_SEMA, T_WAIT_VBL };

typedef struct {
    int st;
    int prio;
    void (*entry)(void *);
    void *arg;
    plat_coro_t co;
    uint32_t seq;     /* queue stamp: smaller = earlier in its priority queue */
    uint32_t wseq;    /* semaphore wait order */
    int wsema;
    int ran;          /* got a slice during the current vblank wait */
} thr_t;

typedef struct {
    int used;
    int count, max;
    int attr_unused;
} sema_t;

static thr_t g_thr[MAX_THR];
static sema_t g_sema[MAX_SEMA];
static int g_cur;               /* index into g_thr */
static uint32_t g_seq;
static plat_coro_t g_zombie;    /* finished coroutine to free once we are off its stack */
static int g_isr;               /* >0 while a handler runs: no thread switches */
static int g_irq_on = 1;        /* EIntr/DIntr state */
static int g_pending_vbl;

void hal_sdk_log(const char *name)
{
    static int init, on;
    if (!init) { init = 1; on = getenv("HAL_SDK_LOG") != NULL; }
    if (on) plat_log("sdk: %s\n", name);
}

void hal_kernel_init(void)
{
    memset(g_thr, 0, sizeof g_thr);
    memset(g_sema, 0, sizeof g_sema);
    g_thr[0].st = T_READY;
    g_thr[0].prio = 0;  /* the main thread; movie.c lowers/raises it itself */
    g_thr[0].co = plat_coro_main();
    g_thr[0].seq = ++g_seq;
    g_cur = 0;
    g_irq_on = 1;
}

/* ------------------------------------------------------------------ scheduler */

static int g_vblwaiter = -1;    /* thread sitting in the vblank wait, or -1 */

/* Next thread to run: best READY one (during a vblank wait: only those that have not had
 * their slice yet; when none is left the waiter itself resumes). */
static int pick(void)
{
    int i, best = -1;
    for (i = 0; i < MAX_THR; i++) {
        thr_t *t = &g_thr[i];
        if (t->st != T_READY) continue;
        if (g_vblwaiter >= 0 && t->ran) continue;
        if (best < 0 || t->prio < g_thr[best].prio ||
            (t->prio == g_thr[best].prio && t->seq < g_thr[best].seq))
            best = i;
    }
    return best >= 0 ? best : g_vblwaiter;
}

static void reap(void)
{
    if (g_zombie) { plat_coro_destroy(g_zombie); g_zombie = NULL; }
}

static void switch_to(int n)
{
    if (n == g_cur) return;
    if (g_vblwaiter >= 0) g_thr[n].ran = 1;
    g_cur = n;
    plat_coro_switch(g_thr[n].co);
    reap();
}

/* Re-evaluate who runs. Called after anything that may change the ready set. */
static void resched(void)
{
    int n;
    if (g_isr) return;
    n = pick();
    if (n >= 0 && n != g_cur) switch_to(n);
}

static void tick_work(void);
static uint32_t g_ticks;

/* The current thread cannot continue (already marked non-READY). Run others; if nobody can
 * run, the machine idles: vblanks pass (their handlers may signal semaphores) until someone
 * is ready, or we declare deadlock. */
static void block_current(void)
{
    uint32_t idle = 0;
    for (;;) {
        int n = pick();
        if (n >= 0) { switch_to(n); return; }
        if (++idle > IDLE_TICK_LIMIT)
            plat_fatal("kernel: deadlock, all threads blocked for %u vblanks", IDLE_TICK_LIMIT);
        tick_work();
    }
}

static void thread_main(void *unused)
{
    thr_t *t = &g_thr[g_cur];
    reap();
    t->entry(t->arg);
    /* returning from a thread entry = ExitThread */
    t->st = T_DORMANT;
    g_zombie = t->co;
    t->co = NULL;
    block_current();
    plat_fatal("kernel: exited thread resumed");
}

/* ------------------------------------------------------------------ threads */

static int tid_ok(int tid) { return tid >= 1 && tid <= MAX_THR && g_thr[tid - 1].st != T_FREE; }

int CreateThread(ThreadParam *p)
{
    int i;
    HAL_CALL();
    for (i = 0; i < MAX_THR; i++) {
        if (g_thr[i].st == T_FREE) {
            memset(&g_thr[i], 0, sizeof g_thr[i]);
            g_thr[i].st = T_DORMANT;
            g_thr[i].prio = p->initPriority;
            g_thr[i].entry = (void (*)(void *))p->entry;
            return i + 1;
        }
    }
    return -1;
}

int StartThread(int tid, void *arg)
{
    thr_t *t;
    HAL_CALL();
    if (!tid_ok(tid)) return -1;
    t = &g_thr[tid - 1];
    if (t->st != T_DORMANT) return -1;
    t->arg = arg;
    t->ran = 0;
    t->co = plat_coro_create(thread_main, NULL, THR_STACK);
    t->st = T_READY;
    t->seq = ++g_seq;
    resched();
    return tid;
}

int GetThreadId(void)
{
    HAL_CALL();
    return g_cur + 1;
}

int ChangeThreadPriority(int tid, int prio)
{
    int old;
    thr_t *t;
    HAL_CALL();
    if (tid == 0) tid = g_cur + 1;
    if (!tid_ok(tid)) return -1;
    t = &g_thr[tid - 1];
    old = t->prio;
    t->prio = prio;
    t->seq = ++g_seq;
    resched();
    return old;
}

int RotateThreadReadyQueue(int prio)
{
    int i, head = -1;
    HAL_CALL();
    for (i = 0; i < MAX_THR; i++)
        if (g_thr[i].st == T_READY && g_thr[i].prio == prio &&
            (head < 0 || g_thr[i].seq < g_thr[head].seq))
            head = i;
    if (head >= 0) g_thr[head].seq = ++g_seq;
    resched();
    return prio;
}

int TerminateThread(int tid)
{
    thr_t *t;
    HAL_CALL();
    if (!tid_ok(tid)) return -1;
    t = &g_thr[tid - 1];
    if (tid - 1 == g_cur) return -1; /* the game never terminates itself; ExitThread is not used */
    if (t->co) { plat_coro_destroy(t->co); t->co = NULL; }
    t->st = T_DORMANT;
    return tid;
}

int DeleteThread(int tid)
{
    HAL_CALL();
    if (!tid_ok(tid) || g_thr[tid - 1].st != T_DORMANT) return -1;
    g_thr[tid - 1].st = T_FREE;
    return tid;
}

/* ------------------------------------------------------------------ semaphores */

int CreateSema(SemaParam *p)
{
    int i;
    HAL_CALL();
    for (i = 0; i < MAX_SEMA; i++) {
        if (!g_sema[i].used) {
            g_sema[i].used = 1;
            g_sema[i].count = p->initCount;
            g_sema[i].max = p->maxCount;
            return i + 1;
        }
    }
    return -1;
}

static int sema_ok(int id) { return id >= 1 && id <= MAX_SEMA && g_sema[id - 1].used; }

int DeleteSema(int id)
{
    HAL_CALL();
    if (!sema_ok(id)) return -1;
    g_sema[id - 1].used = 0;
    return id;
}

int SignalSema(int id)
{
    int i, w = -1;
    HAL_CALL();
    if (!sema_ok(id)) return -1;
    for (i = 0; i < MAX_THR; i++)
        if (g_thr[i].st == T_WAIT_SEMA && g_thr[i].wsema == id &&
            (w < 0 || g_thr[i].wseq < g_thr[w].wseq))
            w = i;
    if (w >= 0) {
        g_thr[w].st = T_READY;
        g_thr[w].seq = ++g_seq;
        resched();
    } else if (g_sema[id - 1].count < g_sema[id - 1].max) {
        g_sema[id - 1].count++;
    }
    return id;
}

int WaitSema(int id)
{
    thr_t *t = &g_thr[g_cur];
    HAL_CALL();
    if (!sema_ok(id)) return -1;
    if (g_sema[id - 1].count > 0) { g_sema[id - 1].count--; return id; }
    t->st = T_WAIT_SEMA;
    t->wsema = id;
    t->wseq = ++g_seq;
    block_current();
    return id;
}

/* ------------------------------------------------------------------ interrupts */

typedef struct { int ch, id; int (*fn)(int, void *, void *); } dmach_t;
static dmach_t g_dmah[MAX_DMACH];
static int g_dmac_on;           /* bit per channel, EnableDmac */
static int g_dmah_id;

static int (*g_vbl)(int);       /* sceGsSyncVCallback handler */
static int g_intc2_on = 1;      /* INTC cause 2 (VBLANK_START) enabled */

static void run_vbl_handler(void)
{
    int saved = g_irq_on;
    if (!g_vbl || !g_intc2_on) return;
    g_irq_on = 0; /* hardware disables interrupts inside a handler */
    g_isr++;
    g_vbl(2);
    g_isr--;
    g_irq_on = saved;
}

int DIntr(void)
{
    int prev = g_irq_on;
    HAL_CALL();
    g_irq_on = 0;
    return prev;
}

int EIntr(void)
{
    int prev = g_irq_on;
    HAL_CALL();
    g_irq_on = 1;
    if (!prev && g_pending_vbl) { g_pending_vbl = 0; run_vbl_handler(); resched(); }
    return prev;
}

void FlushCache(int mode) { HAL_CALL(); /* host memory is coherent */ }

int AddDmacHandler(int ch, int (*handler)(int, void *, void *), int next)
{
    int i;
    HAL_CALL();
    for (i = 0; i < MAX_DMACH; i++) {
        if (!g_dmah[i].fn) {
            g_dmah[i].ch = ch; g_dmah[i].fn = handler; g_dmah[i].id = ++g_dmah_id;
            return g_dmah[i].id;
        }
    }
    return -1;
}

int RemoveDmacHandler(int ch, int id)
{
    int i;
    HAL_CALL();
    for (i = 0; i < MAX_DMACH; i++)
        if (g_dmah[i].fn && g_dmah[i].ch == ch && g_dmah[i].id == id) { g_dmah[i].fn = NULL; return 0; }
    return -1;
}

int EnableDmac(int ch) { HAL_CALL(); g_dmac_on |= 1 << ch; return 0; }
int DisableDmac(int ch) { HAL_CALL(); g_dmac_on &= ~(1 << ch); return 0; }

/* INTC: only cause 2 (VBLANK_START, used through sceGsSyncVCallback) exists in the game. */
int DisableIntc(int cause)
{
    HAL_CALL();
    if (cause == 2) g_intc2_on = 0;
    else plat_log("kernel: DisableIntc(%d) ignored\n", cause);
    return 0;
}

int RemoveIntcHandler(int cause, int id)
{
    HAL_CALL();
    if (cause == 2) g_vbl = NULL;
    else plat_log("kernel: RemoveIntcHandler(%d) ignored\n", cause);
    return 0;
}

void *hal_vblank_set_handler(void *func)
{
    void *prev = (void *)g_vbl;
    g_vbl = (int (*)(int))func;
    g_intc2_on = 1; /* sceGsSyncVCallback also enables the cause */
    return prev;
}

void hal_dmac_raise(int ch)
{
    int i, saved;
    if (!(g_dmac_on & (1 << ch)) || !g_irq_on) return;
    saved = g_irq_on;
    g_irq_on = 0;
    g_isr++;
    for (i = 0; i < MAX_DMACH; i++)
        if (g_dmah[i].fn && g_dmah[i].ch == ch) g_dmah[i].fn(ch, NULL, NULL);
    g_isr--;
    g_irq_on = saved;
    resched();
}

/* GS interrupt mask register: libgraph's sceGsPutIMR returns the old value. Call sites pass
 * and receive 32-bit values (implicitly declared in movie.c), so the HAL uses u_int. */
static unsigned int g_imr = 0xff00;
unsigned int sceGsPutIMR(unsigned int imr)
{
    unsigned int old = g_imr;
    HAL_CALL();
    g_imr = imr;
    return old;
}

/* performance counters (g2d_debug.c): nothing to count on the host */
void scePcStart(int control, int counter0, int counter1) { HAL_CALL(); }
void scePcStop(void) { HAL_CALL(); }

/* ------------------------------------------------------------------ the clock */

uint32_t hal_vblank_count(void) { return g_ticks; }

extern void gfx_rthread_shutdown(void) __attribute__((weak));
extern void hal_sound_flush(void) __attribute__((weak));
void hal_exit(int code)
{
    if (hal_sound_flush)
        hal_sound_flush();                    /* task 6.36: the mixer worker's last tick (IRQ service, hash, output) is finished first */
    if (gfx_rthread_shutdown)
        gfx_rthread_shutdown();               /* task 6.5: the render thread finishes its queue before the process ends */
    exit(code);
}

/* One vertical blank elapses: clock, IOP model, vblank handler; then stop if the host asks. */
void hal_evlag_tick(uint32_t tick);       /* evlag.c (task 7.13): game thread, a no-op unless the platform asks for it */
void hal_bmap_tick(uint32_t tick);          /* bmap.c (task 7.28): game thread, returns at the first test unless key bmap is on */
void skf_tick(unsigned tick);               /* skin_fast.c (task 7.24): the skfast summary line every 200 ticks */
static void tick_work(void)
{
    g_ticks = plat_vsync();
    skf_tick(g_ticks);
    hal_evlag_tick(g_ticks);
    hal_bmap_tick(g_ticks);
    hal_iop_tick();
    if (g_irq_on) run_vbl_handler();
    else g_pending_vbl = 1;
    if (plat_should_quit()) hal_exit(0);
}

void hal_vblank_tick(void)
{
    int i, others = 0;
    if (!g_isr && g_vblwaiter < 0) {
        for (i = 0; i < MAX_THR; i++) {
            g_thr[i].ran = 0;
            if (i != g_cur && g_thr[i].st == T_READY) others = 1;
        }
        if (others) {
            int n;
            g_thr[g_cur].st = T_WAIT_VBL;
            g_vblwaiter = g_cur;
            n = pick();
            if (n >= 0 && n != g_cur) switch_to(n);
            g_vblwaiter = -1;
            g_thr[g_cur].st = T_READY;
        }
    }
    tick_work();
    resched();
}
