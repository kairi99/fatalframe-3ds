/* Nintendo 3DS implementation of platform.h (task 2.1). Built with the toolchain's default flags
 * (libctru ABI, short enums); never includes game or Sony headers. See docs/phase2/2.1-3ds-platform.md.
 *
 * Modes (sdmc:/zero/run.txt, key=value lines; sdmc:/zero/bench.txt present = mode=bench; no file = menu):
 *   play   real time: plat_vsync waits for vblank (gspWaitForVBlank), real pad
 *   test   correctness run: no vblank wait, scripted pad, trace hash -> sdmc:/zero/trace_hash.txt
 *   bench  like test but gfx=interp by default (no hashing); timing log -> sdmc:/zero/bench.log (appended)
 *   unit   ARM unit tests (libvu0 / software VU0 vectors), results -> sdmc:/zero/unit_results.txt
 * Remote runs (task 2.1d): the same key=value settings are accepted as argv words (3dslink passes them); if any is present run.txt is
 * not read. Started by 3dslink with a server, plat_log is mirrored to the PC and at the end the result files are sent back (see
 * link_finish); the program then returns to the Homebrew Launcher without waiting for START.
 * Task 6.5 (render thread): rthread=0|1 (default 0; 1 = parse + GS model + render core + citro3d on a second core, 2 = same split run on one thread with the render work lagging one tick, a test mode),
 *   rcore=N (core of the render thread, default 2), rcopy=0|1|2 (what the game thread copies for the hand-off, default 1: inline packets, scratchpad, tag halves, REF data on the stack, the model packet buffers; 2 = everything), rverify=1 (check at the read that the data is what the game left: lifetime check),
 *   rstress=SEED (random delays), rslots=N (record ring size, default 3), rarena=KiB (hand-off ring for the copies, allocated once at start-up, default 3072; task 6.14), rstatic=0|1 (task 6.14: static model data in the game's load areas is read in place, default 1; 0 = copy it as in 6.11), rbsync=1 (GS readbacks wait).
 * Task 6.16 (docs/phase6/6.16-render-thread-cuts.md): c3d_unifast, upalias, fastcmp, pld, snapfree = 0|1 (each default 1; 0 = the behaviour of 6.15 / 8.8).
 * Task 6.15 (backend thread, port/render/bkq.c): bksplit=0|1|2 (default 0; 1 = the citro3d backend runs on its own thread, one frame behind the render core; 2 = the same queue run on one thread, a test mode),
 *   bkcore=N (core of the backend thread, default 3: the application needs the Luma3DS exheader for core 3; if the thread cannot be created the split switches itself off and the log says so),
 *   bkring=KiB (call ring, allocated once at start-up, default 2048), bksets=2|3 (frame buffer sets; 3 costs 3.75 MiB linear memory more), bkstress=SEED (random delays, tests).
 * Task 7.17 (docs/phase7/7.17-async-snapshot.md): bksnap=0|1 (default 0; 1 = with bksplit=1, bk_target_snapshot does not wait for the backend thread when the result is certain; the log has the counters).
 * Task 7.2 (movies, movie_3ds.c): movie=off|mvd|sw (unset: either codec in play mode, off in test/bench/unit), movietest=NAME (play sdmc:/zero/movie/NAME.zmv alone, print statistics, exit).
 * Task 7.5 (relay): chain=sdmc:/path.3dsx (the program started next, through the Homebrew Launcher's loader service, when this one ends or the watchdog ends it; see zloader, the task 7.5 relay notes).
 * Other keys: lowmem_ok=1 (skip the memory guard), min_heap_kib=N, frames=N, input=PATH, gfx=trace|interp|walk|skip|render, upskip=0|1|2, texmb=N (task 2.4a: render core on the null backend), thash=0|1 (task 6.3: gfx=render without / with the trace hash, default 1), ingame_from=TICK, disc=DIR, selftest=threads|load|sdklog.
 *
 * Determinism: game logic only sees plat_vsync()'s counter; the scripted pad is a function of that counter. */
#include <3ds.h>
#include <3ds/3dslink.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "platform.h"
#include "audio_3ds.h"
#include "../../hal/gt_prof.h"   /* task 6.18: game-thread time split */
#include "../../hal/mprof.h"     /* task 6.22: model-path profile */
#include "../../hal/stall.h"     /* task 6.26: stall clocks */
#include "../../compat/port_fp.h" /* HAL_FPSCR_WANT / HAL_FPSCR_MASK */

/* The main thread's stack is the game's EE stack. libctru's stack_adjust moves it to the heap when this is non-zero. */
u32 __stacksize__ = 1u << 20;

/* HAL variables read/written through plain int/uint64 externs (no HAL header: contract). */
extern int hal_gfx_mode;                 /* gfx_stream.c: 0 interpret, 1 walk only, 2 skip */
extern uint64_t hal_prof_gfx_us;         /* gfx_stream.c: wall us inside gfx_dma_start */
extern uint64_t hal_prof_audio_us;       /* sound_iop.c: wall us inside the IOP sound module + SPU2 mixer (cumulative) */
extern int hal_prof_audio_depth;         /* >0 while inside it (a disc read then counts as audio's) */
extern void hal_boot(void);
#ifdef PORT_UNIT_TESTS
extern int zero_unit_run(const char *dir, const char *results_path);
#endif /* returns number of failed suites */   /* port/tests/arm/unit_main.c, game flags */

#include "../../hal/prof.h"   /* task 6.0: scoped timers, empty unless built with -DPORT_PROF */
#include "../../hal/gfx_gsmem.h" /* gsmem_set_upskip, gsmem_upskip_stats */
#include "../../hal/gfx_internal.h" /* task 6.3: GfxCnt work counters, GP_* timers of the HAL graphics path */
#include "../../hal/upool.h"
#include "../../hal/mirror_log.h" /* task 7.19: the "mirror:" log line */
#include "../../render/render.h" /* render_stats, texcache_set_budget, texcache_stats */
#ifdef PORT_BK_NULL
#include "../../render/backend_null.h"
#endif
static char g_fetch[256];  /* fetch=<name>[,<name>...]: extra sdmc:/zero files returned over the link */
static char g_chain[160];  /* task 7.5: chain=sdmc:/path.3dsx: the program started next when this one ends (the relay loader zloader); empty = back to the launcher as before */
static int g_sdtidy;                     /* sdtidy=1: delete the logs / csv of earlier tagged runs in sdmc:/zero at start (user request 2026-11-25) */
static void sd_tidy(void);
static int g_cardcopy;                   /* cardcopy=1|2 (task 6.81): pack sdmc:/zero/save into sdmc:/zero/card_<tag>.bin at start; 2 = then exit at once */
static void card_copy(void);
static int g_rcore = 2;                  /* rcore=N: core of the render thread (task 6.5) */
static volatile int g_rt_live;           /* the render thread exists: only it may touch the gsp / citro3d / the screens */
static volatile int g_flush_req;         /* the main thread asks the render thread to flush the console screen (screen_flush) */
static LightLock g_log_lock;
extern int gfx_sink_select(const char *list);
extern int render_drawing(void);
extern uint64_t bkq_stat_us(int which) __attribute__((weak));          /* task 6.38: backend counters for the csv (absent with the null backend) */
extern void bkq_call(void (*fn)(void)) __attribute__((weak));          /* port/render/bkq.c (absent with the null backend) */
extern const char *bkq_report(void) __attribute__((weak));
extern void bkq_drain(void) __attribute__((weak));
extern int bkq_drain_ms(uint32_t ms) __attribute__((weak));   /* task 8.6 */
extern int bk_suspend_flush(uint32_t ms, int asleep) __attribute__((weak));   /* task 7.11: port/render/bkq.c */
extern int bkq_is_dead(void) __attribute__((weak));
extern void bkq_watch(void) __attribute__((weak));            /* task 6.17: the stall report of the backend thread, polled by the watchdog thread */
static int g_upskip = -1;                /* upskip=0|1|2 (-1: library default) */
static uint32_t g_texmb;                 /* texmb=N texture cache budget in MiB (0: default) */
static int g_thash = -1;                 /* thash=0|1 (task 6.3): gfx=render writes the per-tick trace hash (1) or none (0: the trace sink does no work, as in the product); unset: 1 in test/bench, 0 in play (task 6.98: in play it cost CPU and forced the old upload path) */
static uint32_t g_prof_from = 1300, g_prof_to = 3300;
static int g_profile;
enum { M_MENU, M_PLAY, M_TEST, M_BENCH, M_UNIT };
#define ZDIR "sdmc:/zero"

static int g_mode = M_MENU;
static uint32_t g_frames;
static char g_input_path[256] = ZDIR "/input.txt";
static int g_input_set;   /* task 6.91: input= given (play mode replays it) */
static char g_disc_dir[256] = ZDIR "/disc";
static char g_gfx[16] = "";
static uint32_t g_ingame_from = 1300;
static uint32_t g_load_from = 880;
static char g_selftest[32] = "";
static char g_movietest[48] = "";        /* movietest=NAME (task 7.2): play sdmc:/zero/movie/NAME.zmv at start-up, print statistics, exit; no game */
extern void plat3ds_movie_setting(const char *v);   /* movie_3ds.c */
extern uint32_t gfx_rb_defer;                         /* task 8.4: HAL, gfx_stream.c */
extern int (*gfx_depth_hook)(uint32_t gx, uint32_t gy, uint32_t *z24);
extern int bk_c3d_depth_sample(uint32_t gx, uint32_t gy, uint32_t *z24) __attribute__((weak));   /* bk_c3d.c (absent with the null backend) */
extern void plat3ds_movie_init(int play_mode);
extern int plat3ds_movietest(const char *name);
static FILE *g_log;
static uint32_t g_ticks;
static int g_quit;
static uint32_t g_fatal_at, g_fatal_on;  /* test (task 7.10): fatal_at=TICK raises a fatal error on fatal_on=0 game, 1 render or 2 backend thread */
static void fatal_test(void) { plat_fatal("test: fatal_at=%u fatal_on=%u", (unsigned)g_fatal_at, (unsigned)g_fatal_on); }
static uint32_t g_dump_at;               /* dump_at=TICK (task 8.7): ask for the draw-list dump at this tick, as the button combination does (tests) */
static int g_dump_touch;                /* touchdump=1: touching the bottom screen asks for a draw-list dump (developer runs). Default off: a tap in play froze the game for about a minute per dump (owner, 7.30 review) */
static int g_dump_send = 1, g_dump_fired;   /* dump_send=0: the files of a dump are not returned over the link at the end of the run */
extern void bk_c3d_dump_request(void) __attribute__((weak));          /* bk_c3d.c (absent with the null backend) */
extern const char *bk_c3d_dump_file(unsigned i) __attribute__((weak));
static uint32_t g_exit_at;               /* exit_at=TICK (task 8.6): ask for the exit at this tick, as HOME does (tests) */
static const char *g_exit_why = "";      /* who asked for the exit: "" = nobody (the run ended by itself) */
static int g_apt_lost;                   /* the system took the GPU (HOME menu / sleep) and has not given it back: no GPU call may be waited for */
static volatile int g_in_apt;            /* the game thread is inside aptMainLoop (the watchdog does not judge a program that sits in the HOME menu) */
static uint64_t g_t_shut;
static int g_gfx_ready;
static int g_link, g_fatal;
static int g_link_fd = -1, g_link_dead, g_rc;   /* g_rc: reported in "@@DONE rc=" */
static u32 *g_soc_buf;
static time_t g_t0_wall;
static off_t g_bench_log_off;
static int g_lowmem_ok;
static int g_relaunch;                  /* HOME build: the exit hands over to a new start of the game (aptExit does the jump, so libctru's exit must run) */
static char g_csv_name[64], g_mp_name[64];
#ifdef PORT_EE_HEAP
static unsigned g_min_heap_kib = 60000;   /* the big emulated-memory blocks (~57 MiB) are malloc'ed at start-up */
#else
static unsigned g_min_heap_kib = 30000;   /* they are in .bss, taken out of the pool before the heap area is measured (Azahar: 32,512 KiB) */
#endif
static const char *g_trace_hash_path;
static const char *g_audio_hash_path;
static int g_audio_render = 1;
static int g_aout = -1, g_alat = 3;   /* task 5.3: aout=0|1 (default: 1 in play mode only), alat = target latency in ticks */
static char g_tag[48] = "";             /* tag=NAME: log becomes zero3ds_NAME.log, per-tick csv bench_ticks_NAME.csv */
static char g_trace_path[256] = "";

#define SYSCLOCK 268111856ull
static uint64_t ticks_now(void) { return svcGetSystemTick(); }
static uint64_t t2us(uint64_t t) { return (t / SYSCLOCK) * 1000000ull + (t % SYSCLOCK) * 1000000ull / SYSCLOCK; }
uint64_t plat_time_us(void) { return t2us(ticks_now()); }
uint64_t plat_clock(void) { return svcGetSystemTick(); }
uint64_t plat_clock_hz(void) { return SYSCLOCK; }

/* ---- link to the PC (3dslink -s). Non-blocking socket. Task 6.9: the log mirror (mirror(), every plat_log) never waits: it appends to a ring that is pushed out with
 * non-blocking sends, so a Wi-Fi / 3dslink stall of seconds can no longer freeze the thread that logs (the render thread's "c3d: frame N" line froze it for 1.7 s and 4.4 s on the
 * console, docs/phase6/6.9) and can no longer reach the 2 s give-up of link_send in the middle of the shutdown report. The result frames and "@@DONE" (link_finish) go through
 * link_send, which waits for the ring first and then gives up only after g_link_idle_ms (2 s while running, 20 s in link_finish) without progress; the link is closed with
 * shutdown + a wait for the PC's close instead of a fixed 300 ms sleep (data the soc service had not transmitted yet was discarded by close / socExit: the tail of the log,
 * the result files and "@@DONE" were lost in two of three runs). ---- */
#define LINKQ 131072u
static char g_linkq[LINKQ];
static size_t g_lq_head, g_lq_len;
static unsigned g_lq_dropped;
static LightLock g_lq_lock;
static int g_link_idle_ms = 2000;

static void lq_pump(void)                       /* g_lq_lock held; never blocks */
{
    while (g_lq_len && !g_link_dead) {
        size_t n = LINKQ - g_lq_head;
        ssize_t r;
        if (n > g_lq_len) n = g_lq_len;
        r = send(g_link_fd, g_linkq + g_lq_head, n, 0);
        if (r > 0) { g_lq_head = (g_lq_head + (size_t)r) % LINKQ; g_lq_len -= (size_t)r; continue; }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        g_link_dead = 1;
    }
}
static int link_send(const void *buf, size_t len)
{
    const char *p = buf;
    int idle = 0;
    if (g_link_fd < 0 || g_link_dead) return -1;
    for (;;) {                                  /* the ring first: order of the stream */
        size_t before;
        LightLock_Lock(&g_lq_lock);
        before = g_lq_len;
        lq_pump();
        before = before - g_lq_len;
        LightLock_Unlock(&g_lq_lock);
        if (g_link_dead) return -1;
        if (!g_lq_len) break;
        if (before) idle = 0;
        else if (++idle > g_link_idle_ms) { g_link_dead = 1; return -1; }
        svcSleepThread(1000000);
    }
    idle = 0;
    while (len) {
        ssize_t n = send(g_link_fd, p, len, 0);
        if (n > 0) { p += n; len -= (size_t)n; idle = 0; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && idle < g_link_idle_ms) { svcSleepThread(1000000); idle++; continue; }
        g_link_dead = 1;
        return -1;
    }
    return 0;
}
static int link_ok(void) { return g_link_fd >= 0 && !g_link_dead; }
static void mirror_locked(const char *s)         /* g_lq_lock held */
{
    size_t n = strlen(s), tail;
    if (!link_ok()) return;
    if (g_lq_len + n > LINKQ) lq_pump();
    if (g_lq_len + n > LINKQ) g_lq_dropped++;   /* ring full (the PC does not read): the line stays in the SD log and the bench log, the run does not wait */
    else {
        tail = (g_lq_head + g_lq_len) % LINKQ;
        if (tail + n <= LINKQ) memcpy(g_linkq + tail, s, n);
        else { memcpy(g_linkq + tail, s, LINKQ - tail); memcpy(g_linkq, s + (LINKQ - tail), n - (LINKQ - tail)); }
        g_lq_len += n;
        lq_pump();
    }
}
static void mirror(const char *s)
{
    if (!link_ok()) return;
    LightLock_Lock(&g_lq_lock);
    mirror_locked(s);
    LightLock_Unlock(&g_lq_lock);
}

/* ---- logging ---- */
static unsigned g_heapres;
/* task 6.52: size of the linear heap in MiB (libctru gives the malloc heap the rest of the application memory; 0 = libctru's own split, 32 MiB linear) */
#ifndef PORT_LINEAR_MIB
#define PORT_LINEAR_MIB 28
#endif
#if PORT_LINEAR_MIB
u32 __ctru_linear_heap_size = (u32)(PORT_LINEAR_MIB) << 20;
#endif
static unsigned g_hb_every;              /* task 6.27: key heartbeat=N, see hb_write */
/* key logsync=0 (bench only; default 1 = every line goes to the screen, the SD log with a flush, and the link at once): lines are kept in RAM and written at
 * shutdown, so the run is not disturbed by its own log. A crash loses the log of that run. */
#define LDEFER (1024u * 1024u)
static char *g_ldefer;
static size_t g_ldefer_len;
static void log_undefer_locked(void)            /* g_log_lock held */
{
    char *b = g_ldefer;
    if (!b) return;
    g_ldefer = NULL;
    fwrite(b, 1, g_ldefer_len, stdout);
    if (g_log) { fwrite(b, 1, g_ldefer_len, g_log); fflush(g_log); }
    if (link_ok()) link_send(b, g_ldefer_len);  /* waits for the ring: order of the stream */
    free(b);
}
/* task 7.32: key logthr=1 (default in play mode): plat_log only copies the line into a ring; a low-priority thread does the console, SD (with flush) and link writes, so a 20-160 ms SD flush no
 * longer stops the game or render thread. Full ring: the caller drains the ring and writes its own line, so no line is lost or reordered. plat_shutdown and the watchdog drain it first. */
#define LRING (64u * 1024u)
static char *g_lr;                               /* ring bytes, g_log_lock protects g_lr_head / g_lr_len */
static size_t g_lr_head, g_lr_len, g_lr_max;
static volatile int g_lt_on, g_lt_stop;
static int g_logthr = -1;                        /* key logthr: -1 = unset (on in play mode only) */
static unsigned g_lt_queued, g_lt_direct;
static LightLock g_io_lock;                      /* whoever writes stdout / SD log / link; taken before g_log_lock, never the other way round */
static LightEvent g_lt_ev;
static Thread g_lt_thread;
/* The screen console is never written here: plat_log prints it on the calling thread, as before. The writer thread printing it crashed the console (run t732_l1, data abort in
 * consoleDrawChar on core 1, 10 log lines into the start): another thread sets the console up again (consoleInit at the C3D start, movies) while the writer draws a character. */
static void log_out(const char *b, size_t n, int full)   /* g_io_lock held */
{
    if (g_log) { fwrite(b, 1, n, g_log); fflush(g_log); }
    if (full) mirror(b);
}
static void lr_drain(int full)                   /* g_io_lock held: writes everything queued, in order */
{
    static char c[4096];
    for (;;) {
        size_t n, k;
        LightLock_Lock(&g_log_lock);
        n = g_lr_len < sizeof c - 1 ? g_lr_len : sizeof c - 1;
        k = LRING - g_lr_head < n ? LRING - g_lr_head : n;
        memcpy(c, g_lr + g_lr_head, k); memcpy(c + k, g_lr, n - k);
        g_lr_head = (g_lr_head + n) % LRING; g_lr_len -= n;
        LightLock_Unlock(&g_log_lock);
        if (!n) return;
        c[n] = 0;
        log_out(c, n, full);
    }
}
static void lt_main(void *arg)
{
    (void)arg;
    while (!g_lt_stop) {
        LightEvent_Wait(&g_lt_ev);
        LightLock_Lock(&g_io_lock);
        lr_drain(1);
        LightLock_Unlock(&g_io_lock);
    }
}
static void log_thread_start(void)
{
    s32 prio = 0x3f;
    if (g_lt_on || g_ldefer || !(g_logthr == 1 || (g_logthr < 0 && g_mode == M_PLAY))) { plat_log("log: %s\n", g_ldefer ? "kept in RAM until the end (logsync=0)" : "written by the calling thread (logthr off)"); return; }
    if (!(g_lr = malloc(LRING))) { plat_log("log: no memory for the ring, written by the calling thread\n"); return; }
    LightLock_Init(&g_io_lock);
    LightEvent_Init(&g_lt_ev, RESET_ONESHOT);
    APT_SetAppCpuTimeLimit(30);                  /* core 1 is only open to the program with a time limit (the audio threads set the same) */
    /* core 1 (system core) and the lowest priority 0x3f: the game thread (0), render thread (2) and backend thread (3) have their own cores and the audio threads run above it, so it only ever takes idle time */
    g_lt_thread = threadCreate(lt_main, NULL, 32 * 1024, prio, 1, false);
    if (!g_lt_thread) { free(g_lr); g_lr = NULL; plat_log("log: threadCreate failed, written by the calling thread\n"); return; }
    g_lt_on = 1;
    plat_log("log: written by a writer thread (logthr, core 1, priority 0x3f, ring %u KiB), flushed to the SD card as each line arrives\n", LRING / 1024u);
}
static void log_thread_stop(void)                /* idempotent; every line queued before this is on the SD card when it returns */
{
    int was;
    LightLock_Lock(&g_log_lock);
    was = g_lt_on; g_lt_on = 0;                  /* from here on plat_log writes directly */
    LightLock_Unlock(&g_log_lock);
    if (!was) return;
    LightLock_Lock(&g_io_lock);
    lr_drain(1);
    LightLock_Unlock(&g_io_lock);
    g_lt_stop = 1;
    LightEvent_Signal(&g_lt_ev);
    threadJoin(g_lt_thread, 2000000000ull);      /* bounded: a stuck writer must not hang the exit */
    plat_log("log: writer thread ended: %u lines queued, %u written by the caller because the ring was full, largest ring fill %u of %u bytes\n", g_lt_queued, g_lt_direct, (unsigned)g_lr_max, LRING);
}
void plat_log(const char *fmt, ...)
{
    char buf[1024];                             /* task 6.26: 512 cut the stall lines */
    va_list ap;
    int _s = st_in(ST_R_LOG, ST_B_LOG);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LightLock_Lock(&g_log_lock);                /* task 6.5: both threads log */
    if (g_lt_on) {
        size_t n = strlen(buf), k;
        fputs(buf, stdout);
        if (g_lr_len + n <= LRING) {
            int wake = !g_lr_len;
            size_t t = (g_lr_head + g_lr_len) % LRING;
            k = LRING - t < n ? LRING - t : n;
            memcpy(g_lr + t, buf, k); memcpy(g_lr, buf + k, n - k);
            g_lr_len += n; g_lt_queued++;
            if (g_lr_len > g_lr_max) g_lr_max = g_lr_len;
            LightLock_Unlock(&g_log_lock);
            if (wake) LightEvent_Signal(&g_lt_ev);
            st_out(_s);
            return;
        }
        g_lt_direct++;
        LightLock_Unlock(&g_log_lock);
        LightLock_Lock(&g_io_lock);
        lr_drain(1);
        log_out(buf, n, 1);
        LightLock_Unlock(&g_io_lock);
        st_out(_s);
        return;
    }
    if (g_ldefer) {                             /* key logsync=0: run 626f showed the log call itself stalls frames (20-160 ms on the backend thread) */
        size_t n = strlen(buf);
        if (g_ldefer_len + n < LDEFER) { memcpy(g_ldefer + g_ldefer_len, buf, n); g_ldefer_len += n; LightLock_Unlock(&g_log_lock); st_out(_s); return; }
        log_undefer_locked();                   /* buffer full: back to the direct path for the rest of the run */
    }
    fputs(buf, stdout);
    if (g_log) { fputs(buf, g_log); fflush(g_log); }
    mirror(buf);
    LightLock_Unlock(&g_log_lock);
    st_out(_s);
}

/* ---- task 8.6: leaving play mode. Every way out (HOME / power button / lid close that ends in "close software", the button combination, exit_at=) goes through req_exit: the game loop
 * sees g_quit at its next tick (plat_should_quit) and hal_exit() runs the render thread's shutdown, then plat_shutdown() the rest, each stage logged ("shutdown: ...") and armed on a
 * watchdog thread: a stage that does not finish in its time logs "WATCHDOG: ..." and ends the process with svcExitProcess, so one stuck libctru call (C3D_Fini, ndspExit, socExit,
 * a join) cannot keep the console hanging any more. ---- */
static void req_exit(const char *why);
/* task 7.10: exactly one thread ends the process. A second thread that gets here stops for good (the watchdog bounds a wait for it). g_fatal_live: a fatal error while other threads
 * can still run: no GPU shutdown, no atexit handlers, no release of the heap they use. */
static void *g_main_tls;                         /* main = game thread */
static void *volatile g_end_tls;
static volatile int g_fatal_live;
static void end_claim(void)
{
    void *me = getThreadLocalStorage(), *cur = NULL;
    if (__atomic_compare_exchange_n(&g_end_tls, &cur, me, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) || cur == me) return;
    for (;;) svcSleepThread(1000000000ll);
}
static volatile uint64_t g_wd_deadline;          /* ticks_now() value, 0 = not armed */
static const char *volatile g_wd_stage = "";
static Thread g_wd_thread;
static volatile int g_wd_stop;
/* task 7.5: next program = chain=<path>. Same two calls the Homebrew Launcher makes (3ds-hbmenu source/loaders/rosalina.c, Luma3DS sysmodules/loader/source/hbldr.c): connect to the
 * Rosalina port "hb:ldr", command 2 SetTarget(path without "sdmc:"), command 3 SetArgv(0x400-byte buffer: u32 count, then the NUL-terminated words). The program then ends the usual way
 * (return from main / exit) and libctru's exit hands over to the loader, which starts the target. Not testable in the emulator (no hb:ldr). */
extern void (*__system_retAddr)(void);
static void chain_next(void)
{
    Handle h;
    u32 *cb;
    u32 argv[0x400 / 4];
    size_t n = strlen(g_chain) + 1;
    if (!g_chain[0] || R_FAILED(svcConnectToPort(&h, "hb:ldr"))) return;
    memset(argv, 0, sizeof argv);
    argv[0] = 1;
    memcpy(&argv[1], g_chain, n < sizeof argv - 4 ? n : sizeof argv - 4);
    cb = getThreadCommandBuffer();
    cb[0] = IPC_MakeHeader(2, 0, 2); cb[1] = IPC_Desc_StaticBuffer(n - 5, 0); cb[2] = (u32)(g_chain + 5);   /* "/zero/x.3dsx": without "sdmc:" */
    if (R_SUCCEEDED(svcSendSyncRequest(h))) {
        cb = getThreadCommandBuffer();
        cb[0] = IPC_MakeHeader(3, 0, 2); cb[1] = IPC_Desc_StaticBuffer(sizeof argv, 1); cb[2] = (u32)argv;
        svcSendSyncRequest(h);
    }
    svcCloseHandle(h);
}
static void wd_arm(const char *stage, unsigned ms) { g_wd_stage = stage; g_wd_deadline = ticks_now() + (uint64_t)ms * (SYSCLOCK / 1000u); }
static void wd_off(void) { g_wd_deadline = 0; }
static void wd_fire(void)
{
    char b[320];
    int i, sent = 0, link_stage = !strcmp(g_wd_stage, "link: result files and @@DONE");
    snprintf(b, sizeof b, "WATCHDOG: stage \"%s\" did not finish in time (tick %u, render thread live %d, apt lost %d); ending the process now\n", g_wd_stage, (unsigned)g_ticks, g_rt_live, g_apt_lost);
    if (g_lr && LightLock_TryLock(&g_io_lock) == 0) { lr_drain(0); LightLock_Unlock(&g_io_lock); }   /* queued lines reach the SD log before the WATCHDOG line (no console / link: they may be what is stuck) */
    if (LightLock_TryLock(&g_log_lock) == 0) { if (g_log) { fputs(b, g_log); fflush(g_log); } LightLock_Unlock(&g_log_lock); }   /* the holder may be the stuck thread: then only the link gets it */
    for (i = 0; i < 20; i++) {                    /* the ring is pushed with non-blocking sends; give the soc service up to 1 s */
        if (LightLock_TryLock(&g_lq_lock) == 0) {
            if (!sent) { sent = 1; g_rc = 6; mirror_locked(b); if (!link_stage) mirror_locked("@@DONE rc=6\n"); }
            lq_pump();
            if (!g_lq_len) i = 20;
            LightLock_Unlock(&g_lq_lock);
        }
        svcSleepThread(50000000ll);
    }
    if (g_chain[0]) {                                  /* task 7.5: the forced end also hands over to zloader. UNTESTED: finalize APT as aptExit does for a reinit and jump where libctru's exit would */
        chain_next();
        if (__system_retAddr) { APT_Finalize(envGetAptAppId()); __system_retAddr(); }
    }
    svcExitProcess();
}
static void wd_main(void *arg)
{
    uint64_t apt_since = 0;
    (void)arg;
    while (!g_wd_stop) {
        uint64_t now;
        svcSleepThread(100000000ll);
        if (g_wd_stop) break;
        now = ticks_now();
        if (bkq_watch) bkq_watch();                    /* task 6.17: one log block when the render or the backend thread has not moved for 3 s (no-op without the split) */
        if (!g_wd_deadline) {
            if (aptShouldClose()) wd_arm("the system asked the program to close but the game thread did not start the shutdown", 10000);
            else if (!g_in_apt && aptShouldJumpToHome()) {   /* HOME pressed and the game thread has not looked at it for 10 s: it is stuck somewhere else */
                if (!apt_since) apt_since = now;
                else if (now - apt_since > 10 * SYSCLOCK) wd_arm("HOME was pressed but the game thread has not polled APT for 10 s", 0);
            } else apt_since = 0;
        }
        if (g_wd_deadline && now > g_wd_deadline) wd_fire();
    }
}
static void wd_start(void)
{
    s32 prio = 0x30;
    g_main_tls = getThreadLocalStorage();
    plat_log("exit: libctru return address %s\n", __system_retAddr ? "set (the exit returns to the loader)" : "not set (the exit ends the process)");
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_wd_thread = threadCreate(wd_main, NULL, 16 * 1024, prio - 1 > 0x18 ? prio - 1 : 0x18, -2, false);
    if (!g_wd_thread) plat_log("watchdog: threadCreate failed, no shutdown watchdog\n");
}
/* The watchdog's stack is in the heap that __libctru_exit releases: a wake-up after that is a data abort (console run t0, 2026-11-25). It must still guard aptExit, so it ends after
 * __appExit, the last step before the heap goes (linked with --wrap=__appExit). The join is bounded: a stuck watchdog must not hang the exit. */
void __real___appExit(void);
void __wrap___appExit(void);
void __wrap___appExit(void)
{
    __real___appExit();
    g_wd_stop = 1;
    if (g_wd_thread) threadJoin(g_wd_thread, 2000000000ull);
}
/* task 7.10: __libctru_exit releases the linear heap and the heap, then returns to the loader or calls svcExitProcess. A thread that still runs would touch released memory. Without a
 * return address svcExitProcess ends all threads at once and the kernel reclaims the memory: the release is not needed. With one, the loader needs it, except when threads can still run
 * after a fatal error (the hand-over may be lost then, but there is no data abort). */
void __real___libctru_exit(int rc) __attribute__((noreturn));
void __wrap___libctru_exit(int rc) __attribute__((noreturn));
void __wrap___libctru_exit(int rc)
{
    if ((!__system_retAddr && !g_relaunch) || g_fatal_live) { svcExitProcess(); for (;;) { } }
    __real___libctru_exit(rc);
}
/* Stick range. The game's viewfinder turns fast only above 125 of 127 (camera.c SetFinderRot) and runs only at 127 (PlyrLeverInputChk): a DualShock reaches that
 * well before its end stop. The Circle Pad nominally ends at 156 raw units, but a real one may stop short on one side, so full deflection is g_stick_max raw units. */
static int g_stick_max = 128;
static short g_stick_ext[8];   /* raw extremes seen this session: Circle Pad left, right, down, up, then the C-Stick */

static void req_exit(const char *why)
{
    plat_log("pad: raw stick extremes this session: Circle Pad left %d right %d down %d up %d, C-Stick left %d right %d down %d up %d (full deflection at %d)\n",
             g_stick_ext[0], g_stick_ext[1], g_stick_ext[2], g_stick_ext[3], g_stick_ext[4], g_stick_ext[5], g_stick_ext[6], g_stick_ext[7], g_stick_max);
    if (g_quit) return;
    g_exit_why = why;
    g_quit = 1;
    wd_arm("game loop stop and render thread shutdown", 25000);
    plat_log("exit: requested by %s at tick %u (render thread %s)\n", why, (unsigned)g_ticks, g_rt_live ? "live" : "not running");
}

/* sleep / HOME: runs on the game thread inside aptMainLoop, in front of citro3d's and libctru's own hooks (the list is walked newest first, see apt_hook_refresh). The render thread is
 * brought to an empty queue before the system takes the GPU away; without this, citro3d's hook and the render thread's C3D_Frame* calls ran at the same time. */
extern void hal_evlag_hold(void);          /* hal/evlag.c (task 7.13): game thread */
extern uint32_t hal_evlag_speed_pm(void);
static aptHookCookie g_apt_cookie;
static int g_hooked_top = -1;
static void apt_cb(APT_HookType h, void *p)
{
    (void)p;
    if (h == APTHOOK_ONSUSPEND || h == APTHOOK_ONSLEEP) {
        int rc = 0;
        g_apt_lost = 1;
        plat_log("apt: %s at tick %u: stopping the render thread before the GPU goes (render thread %s)\n", h == APTHOOK_ONSLEEP ? "sleep (lid / power button)" : "HOME menu", (unsigned)g_ticks, g_rt_live ? "live" : "not running");
        if (g_rt_live) {
            rc = gfxq_quiesce(3000);
            if (!rc && bkq_drain_ms) rc = bkq_drain_ms(3000);
            plat_log("apt: render thread %s\n", rc ? "DID NOT ANSWER in 3 s: leaving the program" : "idle");
            if (rc) req_exit("the render thread not answering when the system asked to suspend");
        }
        if (!rc && bk_suspend_flush) {                  /* task 7.11: what the open frame recorded runs now, not after the restore */
            uint64_t t0 = plat_time_us();
            rc = bk_suspend_flush(2500, h == APTHOOK_ONSLEEP);
            plat_log("apt: GPU flush before the suspend %s (%.1f ms)\n", rc ? "FAILED: leaving the program" : "done", (double)(plat_time_us() - t0) / 1000.0);
            if (rc) req_exit("the GPU not finishing the open frame when the system asked to suspend");
        }
    } else if (h == APTHOOK_ONRESTORE || h == APTHOOK_ONWAKEUP) {
        g_apt_lost = 0;
        hal_evlag_hold();                               /* task 7.13: the stream's lag is measured again from the next tick */
        plat_log("apt: %s: GPU back at tick %u\n", h == APTHOOK_ONWAKEUP ? "wake up" : "HOME menu left", (unsigned)g_ticks);
    } else if (h == APTHOOK_ONEXIT) plat_log("apt: exit hook (the system closes the program)\n");
}
/* aptHook puts the new cookie at the head of libctru's list and aptMainLoop calls the list from the head: this hook must be registered after citro3d's (C3D_Init, on the render thread
 * when the backend starts; it sets plat3ds_top_owned) to run first. Called by the game thread every tick; moves the hook only when plat3ds_top_owned changed. */
extern int plat3ds_top_owned;
static void apt_hook_refresh(void)
{
    if (g_hooked_top == plat3ds_top_owned) return;
    if (g_hooked_top >= 0) aptUnhook(&g_apt_cookie);
    aptHook(&g_apt_cookie, apt_cb, NULL);
    g_hooked_top = plat3ds_top_owned;
}
static int apt_loop(void) { int r; g_in_apt = 1; r = aptMainLoop(); g_in_apt = 0; return r; }

int plat3ds_top_owned;   /* task 2.4b: set by the citro3d backend; the top screen is then swapped by citro3d, only the bottom console is flushed here */
static void screen_flush_now(void)
{
    if (!g_gfx_ready) return;
    gfxFlushBuffers();
    if (plat3ds_top_owned) gfxScreenSwapBuffers(GFX_BOTTOM, false);
    else gfxSwapBuffers();
}
/* task 6.5: with a render thread every gsp / gfx call is made by that thread (citro3d has no locking and the screens are shared state): the game thread only asks */
static void screen_flush(void)
{
    if (g_rt_live) { g_flush_req = 1; return; }
    screen_flush_now();
}

extern void plat3ds_bmap_release(void);   /* bmap_3ds.c (task 7.28) */
static void wait_start(const char *why)
{
    static int waited;
    if (!g_gfx_ready || waited || g_relaunch || g_chain[0] || (g_link && !g_link_dead)) return;   /* chain: zloader has the result files, no wait */   /* linked: the PC has the log, return to the launcher */
    waited = 1;
    wd_off();                                         /* the user's wait: no watchdog */
    plat3ds_bmap_release();                           /* task 7.28 */
    plat_log("%s -- press START to exit\n", why);
    screen_flush();
    while (apt_loop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
        screen_flush();
    }
}

void plat_shutdown(void);

/* task 7.10: a fatal error on another thread is ended by the main thread (console run e3: the render thread ran libctru's exit while the main thread still used HID and APT, and the
 * console froze; that this is the cause is NOT PROVEN). Main looks at g_fatal_req every tick, in the movie poll and around its semaphore waits. */
static volatile int g_fatal_req;
static LightSemaphore *volatile g_main_wait;         /* the semaphore main blocks on, or NULL */
static void fatal_end(void) __attribute__((noreturn));
static void fatal_take(void)                         /* main thread only; not when main already ends the process (the watchdog bounds that) */
{
    if (__atomic_load_n(&g_fatal_req, __ATOMIC_SEQ_CST) && g_end_tls != g_main_tls) fatal_end();
}

void plat_fatal(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fflush(stdout);
    plat3ds_bmap_release();                       /* task 7.28: the bottom screen back to the log console before the message */
    plat_log("FATAL: %s\n", buf);
    if (g_main_tls && getThreadLocalStorage() != g_main_tls) {
        LightSemaphore *s;
        __atomic_store_n(&g_fatal_req, 1, __ATOMIC_SEQ_CST);
        s = __atomic_load_n(&g_main_wait, __ATOMIC_SEQ_CST);
        if (s) LightSemaphore_Release(s, 1);         /* main re-checks g_fatal_req when it wakes */
        svcSleepThread(5000000000ll);                /* main ends the process; if it has not started to by then it is stuck: end_claim decides */
    }
    fatal_end();
}
static void fatal_end(void)
{
    end_claim();
    if (g_rt_live || g_fatal_req) g_fatal_live = 1;
    g_rt_live = 0;                                   /* task 6.5: dying: whichever thread this is flushes the console screen itself (the render thread may be gone or stuck) */
    g_fatal = 1;
    g_rc = 3;
    plat_shutdown();
    wait_start("fatal error");
    wd_arm("exit after a fatal error", 10000);       /* wait_start switches the watchdog off */
    if (g_fatal_live) { chain_next(); _exit(3); }    /* no atexit handlers (gfxExit, bkq): other threads may be in them */
    exit(3);
}

/* ---- FP environment watch: hal_fp_init() sets RunFast + RZ (FPSCR 0x03C00000); check that all of it survives everything we call ---- */
static uint32_t g_fp_drift, g_fp_checks, g_fp_last;
static uint32_t read_fpscr(void) { uint32_t v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); return v; }
static void fp_check(const char *where)
{
    uint32_t v = read_fpscr() & HAL_FPSCR_MASK; /* DN FZ RMode STRIDE LEN + the five exception enables; sticky flags excluded */
    g_fp_checks++;
    if (v != HAL_FPSCR_WANT && g_ticks > 0) {   /* want DN=1 FZ=1 RMode=11, everything else 0 */
        if (!g_fp_drift) plat_log("FPSCR drift at %s, tick %u: fpscr=0x%08x (want 0x%08x under mask 0x%08x)\n", where, (unsigned)g_ticks, (unsigned)read_fpscr(), (unsigned)HAL_FPSCR_WANT, (unsigned)HAL_FPSCR_MASK);
        g_fp_drift++;
        g_fp_last = v;
    }
}

/* ---- memory report: heap = newlib's sbrk area (libctru gives it all remaining application memory minus the linear heap) ---- */
extern char *fake_heap_start, *fake_heap_end;
static void mem_report(const char *when)
{
    struct mallinfo mi = mallinfo();
    plat_log("memory (%s): heap area %u KiB, malloc arena %u KiB (in use %u KiB, free blocks %u KiB), linear free %u KiB\n", when,
             (unsigned)((fake_heap_end - fake_heap_start) / 1024), (unsigned)(mi.arena / 1024), (unsigned)(mi.uordblks / 1024),
             (unsigned)(mi.fordblks / 1024), (unsigned)(linearSpaceFree() / 1024));
}

/* task 6.52: v[0] heap area, v[1] in use, v[2] free blocks in the arena, v[3] largest block malloc would give now (free blocks plus the unclaimed rest of the area), v[4] linear free; KiB.
 * The probe uses the real malloc (no wrapper line per refusal) and frees at once. Called for the first failed upload allocations and at the end of the run. */
extern void *__real_malloc(size_t);
void plat_heap_state(unsigned *v)
{
    struct mallinfo mi = mallinfo();
    unsigned lo = 0, hi = (unsigned)((fake_heap_end - fake_heap_start) / 1024) + 1;   /* KiB: lo succeeds (0 trivially), hi does not */
    while (hi - lo > 16) {
        unsigned mid = (lo + hi) / 2;
        void *p = __real_malloc((size_t)mid * 1024);
        if (p) { free(p); lo = mid; } else hi = mid;
    }
    v[0] = (unsigned)((fake_heap_end - fake_heap_start) / 1024); v[1] = (unsigned)(mi.uordblks / 1024); v[2] = (unsigned)(mi.fordblks / 1024); v[3] = lo; v[4] = (unsigned)(linearSpaceFree() / 1024);
}

/* task 6.96: largest linear block that can be allocated now, KiB (4 KiB steps; the probe is freed at once); the soak log calls it at each cycle start */
unsigned plat_lin_largest(void)
{
    unsigned lo = 0, hi = (unsigned)(linearSpaceFree() >> 12) + 1;
    while (hi - lo > 1) {
        unsigned m = (lo + hi) / 2;
        void *p = linearMemAlign((size_t)m << 12, 0x80);
        if (p) { linearFree(p); lo = m; } else hi = m;
    }
    return lo * 4;
}

/* ---- config ---- */
/* one "key=value" setting (a run.txt line or an argv word); line is modified. Returns 1 if it had the form key=value. */
static int cfg_line(char *line)
{
    char *k = line, *v, *e;
    while (*k == ' ' || *k == '\t') k++;
    if (*k == '#' || *k == '\n' || *k == '\r' || !*k) return 0;
    v = strchr(k, '=');
    if (!v) return 0;
    *v++ = 0;
    for (e = v + strlen(v); e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
    {
        if (!strcmp(k, "mode")) g_mode = !strcmp(v, "play") ? M_PLAY : !strcmp(v, "test") ? M_TEST
                                       : !strcmp(v, "bench") ? M_BENCH : !strcmp(v, "unit") ? M_UNIT : g_mode;
        else if (!strcmp(k, "stickmax")) { if (atoi(v) >= 60 && atoi(v) <= 160) g_stick_max = atoi(v); }   /* raw stick units that count as full deflection (default 128) */
        else if (!strcmp(k, "gyro")) setenv("ZERO_GYRO", v, 1);                      /* task 7.27: 0 off (default), 1 gyro aims the viewfinder, 2 also the flashlight (right stick) outside it */
        else if (!strcmp(k, "gyro_sens")) setenv("ZERO_GYRO_SENS", v, 1);            /* stick units per degree/s (default 2.0) */
        else if (!strcmp(k, "gyro_dead")) setenv("ZERO_GYRO_DEAD", v, 1);            /* dead zone, degrees/s (default 4) */
        else if (!strcmp(k, "gyro_invx")) setenv("ZERO_GYRO_INVX", v, 1);            /* 1 = flip the horizontal direction */
        else if (!strcmp(k, "gyro_invy")) setenv("ZERO_GYRO_INVY", v, 1);            /* 1 = flip the vertical direction */
        else if (!strcmp(k, "gyro_axes")) setenv("ZERO_GYRO_AXES", v, 1);            /* which gyro axes are yaw/pitch: 0 y/x (default, console held upright), 1 z/x, 2 y/z, 3 z/y */
        else if (!strcmp(k, "aout")) g_aout = atoi(v);                               /* task 5.3: 1 = mixer output to ndsp (default 1 in mode=play, else 0: benchmarks / hashes unaffected) */
        else if (!strcmp(k, "alat")) g_alat = atoi(v);                               /* task 5.3: target audio latency in 60 Hz ticks (2..5, default 3) */
        else if (!strcmp(k, "frames")) g_frames = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "fatal_at")) g_fatal_at = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "fatal_on")) g_fatal_on = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "dump_at")) g_dump_at = (uint32_t)strtoul(v, NULL, 0);   /* task 8.7: draw-list dump of the next 3 drawn frames from this tick (same path as L+R+SELECT) */
        else if (!strcmp(k, "touchdump")) g_dump_touch = atoi(v);
        else if (!strcmp(k, "dump_send")) g_dump_send = atoi(v);                      /* task 8.7: 0 = the dump files stay on the SD card (default: returned over the link at the end of the run) */
        else if (!strcmp(k, "c3d_noprev")) setenv("ZERO_C3D_NOPREV", v, 1);          /* task 8.7 bisect: 1 = drop every draw that samples BK_TARGET_PREV (the feedback draw) */
        else if (!strcmp(k, "c3d_nobloom")) setenv("ZERO_C3D_NOBLOOM", v, 1);        /* task 8.7 bisect: 1 = drop every draw that samples the display (and the copies they trigger) */
        else if (!strcmp(k, "c3d_copyonce")) setenv("ZERO_C3D_COPYONCE", v, 1);      /* task 8.7 bisect: 1 = later picture copies of a frame go to a second texture */
        else if (!strcmp(k, "c3d_copyfence")) setenv("ZERO_C3D_COPYFENCE", v, 1);    /* task 8.7 bisect: 1 = finish the command list on the GPU after each picture copy */
        else if (!strcmp(k, "c3d_copyclr")) setenv("ZERO_C3D_COPYCLR", v, 1);        /* task 8.7 bisect: 1 = clear the copy targets once after creation */
        else if (!strcmp(k, "c3d_unit1off")) setenv("ZERO_C3D_UNIT1OFF", v, 1);      /* task 8.7 bisect: 1 = texture unit 1 unbound for every draw that has no fog stage (c3d_unit1 is the opposite, older switch) */
        else if (!strcmp(k, "exit_at")) g_exit_at = (uint32_t)strtoul(v, NULL, 0);   /* task 8.6: ask for the exit at this tick, through the same path as HOME (play mode tests) */
        else if (!strcmp(k, "input")) { snprintf(g_input_path, sizeof g_input_path, "%s", v); g_input_set = 1; }
        else if (!strcmp(k, "disc")) snprintf(g_disc_dir, sizeof g_disc_dir, "%s", v);
        else if (!strcmp(k, "gfx")) snprintf(g_gfx, sizeof g_gfx, "%s", v);
        else if (!strcmp(k, "upskip")) g_upskip = (int)strtoul(v, NULL, 0);
        else if (!strcmp(k, "fetch") && !strchr(v, '/')) snprintf(g_fetch, sizeof g_fetch, "%s", v);   /* remote runs: also return sdmc:/zero/<name> (e.g. a captured frame) */
        else if (!strcmp(k, "capture")) setenv("ZERO_C3D_CAPTURE", v, 1);   /* task 2.4b: frame numbers to save as sdmc:/zero/frame_NNNN.ppm (c3d backend) */
        else if (!strcmp(k, "c3d_drawlog")) setenv("ZERO_C3D_DRAWLOG", v, 1);   /* task 2.4b: log every draw of the captured frames */
        else if (!strcmp(k, "c3d_cullflip")) setenv("ZERO_C3D_CULLFLIP", v, 1);  /* task 3.3 experiments: swap the 3D cull sense */
        else if (!strcmp(k, "c3d_nofog")) setenv("ZERO_C3D_NOFOG", v, 1);
        else if (!strcmp(k, "mesh")) setenv("ZERO_MESH", v, 1);                    /* task 6.4: 0 = no batch cache / persistent meshes (the 6.3 path), 1 = on (default), 2 = full compare of every hit, 3 = shadow check */
        else if (!strcmp(k, "mesh_young")) setenv("ZERO_MESH_YOUNG", v, 1);        /* task 6.4: hits before an entry is validated by the sparse sample (default 32) */
        else if (!strcmp(k, "mesh_stats")) setenv("ZERO_MESH_STATS", v, 1);       /* task 6.4: count bytes / units of the room window (adds about 3 % to stage (d)) */
        else if (!strcmp(k, "keep_unp")) setenv("ZERO_RENDER_KEEP_UNP", v, 1);     /* task 6.4: keep building VIF1 UNPACK descriptors in ticks that are not drawn (the 6.3 behaviour) */
        else if (!strcmp(k, "c3d_grain")) setenv("ZERO_C3D_GRAIN", v, 1);
        else if (!strcmp(k, "c3d_eager")) setenv("ZERO_C3D_EAGER", v, 1);        /* task 3.3: 1 = wait for the previous frame at bk_frame_begin (2.4b behaviour) */
        else if (!strcmp(k, "c3d_min")) setenv("ZERO_C3D_MIN", v, 1);              /* task 3.4 D-F console bisect: 1 clear + transfer only, 2 + present quad from a linear texture, 3 + scene clear, 4 full */
        else if (!strcmp(k, "c3d_scrdepth")) setenv("ZERO_C3D_SCRDEPTH", v, 1);    /* task 3.4 D-F bisect: screen target with a D24S8 buffer (as 2.4b) */
        else if (!strcmp(k, "c3d_unit1")) setenv("ZERO_C3D_UNIT1", v, 1);          /* ... ramp bound to texture unit 1 from init (the 3.3 behaviour) */
        else if (!strcmp(k, "c3d_oldshader")) setenv("ZERO_C3D_OLDSHADER", v, 1);  /* ... the 2.4b 2D vertex shader */
        else if (!strcmp(k, "c3d_skiptgt")) setenv("ZERO_C3D_SKIPTGT", v, 1);      /* task 3.4 D-F bisect: no draw into off-screen targets */
        else if (!strcmp(k, "c3d_nomesh")) setenv("ZERO_C3D_NOMESH", v, 1);        /* ... no persistent meshes */
        else if (!strcmp(k, "c3d_maxd3")) setenv("ZERO_C3D_MAXD3", v, 1);          /* ... at most N 3D draws per frame */
        else if (!strcmp(k, "c3d_cmdbuf")) setenv("ZERO_C3D_CMDKIB", v, 1);        /* GPU command buffer in KiB (default 512; the 2.4b build that ran on the console used 256) */
        else if (!strcmp(k, "c3d_trace")) setenv("ZERO_C3D_TRACE", v, 1);          /* task 3.4 D-F: progress lines of the c3d backend init and first frames */
        else if (!strcmp(k, "c3d_hash")) setenv("ZERO_C3D_HASH", v, 1);            /* task 3.4 diagnostics: per frame hashes of the data handed to the backend */
        else if (!strcmp(k, "c3d_dumptgt")) setenv("ZERO_C3D_DUMPTGT", v, 1);      /* task 3.4 diagnostics: write the off-screen targets of the captured frame */
        else if (!strcmp(k, "c3d_fams")) setenv("ZERO_C3D_FAMS", v, 1);            /* task 3.3 diagnostics: mask of drawn 3D families */
        else if (!strcmp(k, "c3d_screentex")) setenv("ZERO_C3D_SCREENTEX", v, 1);  /* task 3.3: draws that sample the display buffer: 0 skipped (default), 1 drawn */
        else if (!strcmp(k, "c3d_wsplit")) setenv("ZERO_C3D_WSPLIT", v, 1);        /* task 6.8: 1 = poll the GX queue / vblank counters at the frame start to split the wait into P3D, PPF, vblank (same semantics) */
        else if (!strcmp(k, "c3d_pace")) setenv("ZERO_C3D_PACE", v, 1);            /* task 6.8: N >= 1: no vblank sync at the frame start; wait before C3D_FrameEnd for N vblanks since the previous submit (2 = 30 Hz) (default 0 = SYNCDRAW) */
        else if (!strcmp(k, "c3d_split")) setenv("ZERO_C3D_SPLIT", v, 1);          /* task 6.8: N >= 1: C3D_FrameSplit + gxCmdQueueRun after every N draws (GPU draws while the CPU records), implies c3d_cmdflush (default 0) */
        else if (!strcmp(k, "c3d_cmdflush")) setenv("ZERO_C3D_CMDFLUSH", v, 1);    /* task 6.8: 1 = C3D_FrameEnd(GX_CMDLIST_FLUSH): the GSP flushes the command list instead of the CPU flushing the whole linear heap */
        else if (!strcmp(k, "c3d_stcache")) setenv("ZERO_C3D_STCACHE", v, 1);      /* task 6.8: 1 = state groups unchanged since the previous draw are not handed to citro3d again */
        else if (!strcmp(k, "c3d_snap")) setenv("ZERO_C3D_SNAP", v, 1);            /* task 8.4: 1 = bk_target_snapshot (menu / pause / finder / freeze pictures stay on the GPU); default 1 in play and bench mode, 0 in test mode */
        else if (!strcmp(k, "c3d_read")) setenv("ZERO_C3D_READ", v, 1);            /* task 8.4: 1 = bk_target_read (real pixels for the shutter read-backs: one GPU->linear transfer per picture); same defaults */
        else if (!strcmp(k, "c3d_depth")) setenv("ZERO_C3D_DEPTH", v, 1);          /* task 8.4: 1 = depth probes (CheckPointDepth, lens flare) answered from the depth buffer of an earlier frame; same defaults */
        else if (!strcmp(k, "c3d_depthtest")) setenv("ZERO_C3D_DEPTHTEST", v, 1);  /* task 8.4 diagnostics: draw three quads of known GS Z in frame 20 and compare the depth probes with them in frame 22 */
        else if (!strcmp(k, "rb_defer")) setenv("ZERO_RB_DEFER", v, 1);            /* task 8.4: 1 = display-only colour read-backs answered at once (no wait for the render thread); same defaults */
        else if (!strcmp(k, "movie_rt")) setenv("ZERO_MOVIE_RT", v, 1);            /* task 8.4: 1 = movies play with rthread=1 (the render thread is drained and parked), 0 = refused as before; default 1 */
        else if (!strcmp(k, "upcopy")) setenv("ZERO_UPCOPY", v, 1);                  /* task 6.45: 1 = a local copy that does not touch the extent of any upload of the sequence no longer voids the deferred-upload log (default 0) */
        else if (!strcmp(k, "vtxskip")) setenv("ZERO_VTXSKIP", v, 1);               /* task 6.53: 1 = in a tick that is not drawn the HAL does not build vertices for the render sink (docs/phase6/6.53-fight-render-thread.md) */
        else if (!strcmp(k, "gifskip")) setenv("ZERO_GIFSKIP", v, 1);                 /* task 6.62: 1 = in a tick that is not drawn a GIF PACKED / REGLIST tag with only vertex kicks and latch registers is not walked, the last write of each latch is applied (docs/phase6/6.62-gif-fast-path.md) */
        SP_KEYS(k, v) else if (!strcmp(k, "dsrc")) setenv("ZERO_DSRC", v, 1);                          /* task 6.66: bit mask (0x1 HUD sprite sheets, 0x2 font texture packet, 0x4 ghost body warp strips, 0x8 heat haze particle strips, 0x10 sheet in the finder), with dskip=1 the game does not emit these GS packets in a tick that is never drawn (docs/phase6/6.66-dropped-tick-source-skip.md); default 0 */
        else if (!strcmp(k, "warpdiv")) setenv("ZERO_WARPDIV", v, 1);                    /* task 6.66: 16 (default) = the ghost body warp of 16 x 16 patches as the game; 8 = 8 x 8 patches, a picture trade */
        else if (!strcmp(k, "shadowrate")) setenv("ZERO_SHADOWRATE", v, 1);                  /* task 6.74: 0 (default) = shadows as the game; 1 = no shadows (picture trade) */
        else if (!strcmp(k, "skinrate")) setenv("ZERO_SKINRATE", v, 1);                      /* task 6.74: 0 (default) = as the game; 2 = skinned vertices of girl and enemies every second shown frame, 3 = enemies only, 4 = girl only (picture trade) */
        else if (!strcmp(k, "upsamp")) setenv("ZERO_UPSAMP", v, 1);                    /* task 6.95: 0 = after a HAL write every tick compares the uploads of a kept reference again (the old behaviour); unset = 1: a compare that passed is remembered for the identity epoch */
        else if (!strcmp(k, "rpfast")) setenv("ZERO_RPFAST", v, 1);                    /* task 6.97: 0 = the row hashes of the retained pictures are the byte-at-a-time FNV (old); unset = 1: two 32 bit lanes over words (same decisions, 4-6x fewer cycles) */
        else if (!strcmp(k, "copylazy")) setenv("ZERO_COPYLAZY", v, 1);              /* task 6.48: 1 (needs upcopy=1) = a local copy that repeats the reference sequence is deferred like an upload and dropped at the tick end unless something looks at its pages (default 0) */
        else if (!strcmp(k, "hocopy")) setenv("ZERO_HOCOPY", v, 1);                /* task 6.38: 1 = the hand-off copy loop prefetches the source (pld), 2 = source and destination (default 0) */
        else if (!strcmp(k, "hobench")) setenv("ZERO_HOBENCH", v, 1);              /* task 6.38: 1 = start-up micro-benchmark of the hand-off copy, one log line per block size (default 0) */
        else if (!strcmp(k, "skfast")) setenv("ZERO_SKFAST", v, 1);                    /* task 7.24: 0 (default) = the game's skinning loop; 1 = matrices by pointer, the site's guards per vertex; 2 = FPSCR flag check per run (redone by the game's loop when a flag is set); bit exact */
        else if (!strcmp(k, "skfast_verify")) setenv("ZERO_SKFAST_VERIFY", v, 1);     /* task 7.24: 1 = run the new code and the game's loop, compare outputs and VU0 state, log "skfast: ..." every 200 ticks (the game's results are kept) */
        else if (!strcmp(k, "skbench")) setenv("ZERO_SKBENCH", v, 1);              /* task 7.23: 1 = start-up micro-benchmark of the skinning vertex loop (game-thread core), log lines "skbench ..." (default 0) */
        else if (!strcmp(k, "upbench")) setenv("ZERO_UPBENCH", v, 1);                /* task 6.68: 1 = start-up micro-benchmark of the GS-model write and upload compare kernels (old and new side by side, cold, per shape; default 0) */
        else if (!strcmp(k, "uppld")) setenv("ZERO_UPPLD", v, 1);                    /* task 6.68: prefetch hints, bit 0 write: source rows of the next block, bit 1 write: its model words, bit 2 compare of contiguous ranges (default 0) */
        else if (!strcmp(k, "clothdrain")) setenv("ZERO_CLOTHDRAIN", v, 1);        /* task 6.47: 1 = the enemy cloth drains the render thread on every call again (behaviour before 6.47), for an A/B run on hardware */
        else if (!strcmp(k, "tickclock")) setenv("ZERO_TICKCLOCK", v, 1);             /* task 6.73: 1 = console clock of the build tick (stamps of the game, render and backend threads for a window of ticks, summary at the end); default 0 */
        else if (!strcmp(k, "tickwin")) setenv("ZERO_TICKCLOCK_WIN", v, 1);           /* task 6.73: the window, a-b (default 6654-7190) */
        else if (!strcmp(k, "hofast")) setenv("ZERO_HOFAST", v, 1);                /* task 6.72: bit mask of cheaper hand-off levers, 1 = classification cache of static parts, 2 = VU1 microcode arrays read in place, 4 = merged copy runs, 8 = NOP tag halves skipped (default 0; not with hoasync=1) */
        else if (!strcmp(k, "hoasync")) setenv("ZERO_HOASYNC", v, 1);              /* task 6.71: 1 = the hand-off of the drawn chain (classify, copy) runs on a worker thread on core 3, joined at the tick marker (default 0) */
        else if (!strcmp(k, "hocore")) setenv("ZERO_HOCORE", v, 1);                /* core of the hand-off worker (default: the backend core); 1 = system core, 30 % limit */
        else if (!strcmp(k, "hoprio")) setenv("ZERO_HOPRIO", v, 1);                /* task 6.71: how many priority steps more urgent than the game thread the hand-off worker runs (default 1) */
        else if (!strcmp(k, "hoverify")) setenv("ZERO_HOASYNC_VERIFY", v, 1);      /* task 6.71: 1 = every async copy is compared with its source at the tick marker and counted (a diagnostic: it costs the copy again), 2 = a difference is fatal */
        else if (!strcmp(k, "asnd")) { setenv("ZERO_ASND", v, 1); setenv("ZERO_ASND_FREE", v, 1); }   /* task 6.75: 1 = the sound (IOP module, SPU2 mix, streams) runs on its own thread, paced by the ndsp queue, not by the game tick (default 0) */
        else if (!strcmp(k, "acore")) setenv("ZERO_ACORE", v, 1);                  /* task 6.75: core of the audio thread (default 1 = system core, 30 % app time limit; 3 = the backend's core) */
        else if (!strcmp(k, "mixcore")) setenv("ZERO_MIXCORE", v, 1);              /* task 6.36: 1 = the last SPU2 mix of every tick runs on a worker thread on core 1 (default 0) */
        else if (!strcmp(k, "rthread")) setenv("ZERO_RTHREAD", v, 1);               /* task 6.5: 0 single thread (default), 1 render thread, 2 one-thread lag simulation */
        else if (!strcmp(k, "dskip")) setenv("ZERO_DSKIP", v, 1);                  /* task 6.7: 1 = no 3D packets are built or sent for the ticks the renderer drops (default 0) */
        else if (!strcmp(k, "rcopy")) setenv("ZERO_RTHREAD_COPY", v, 1);           /* 0 copy nothing (unsafe), 1 copy small / inline parts (default), 2 copy everything */
        else if (!strcmp(k, "rverify")) setenv("ZERO_RTHREAD_VERIFY", v, 1);       /* 1: keep a copy of every in-place part and compare at the end of the tick */
        else if (!strcmp(k, "rstress")) setenv("ZERO_RTHREAD_STRESS", v, 1);       /* seed: random delays in both threads */
        else if (!strcmp(k, "rslots")) setenv("ZERO_RTHREAD_SLOTS", v, 1);
        else if (!strcmp(k, "rstackfill")) setenv("ZERO_RTHREAD_STACKFILL", v, 1);  /* diagnostic: fill the render thread's stack with this byte before it starts (detects uninitialised locals) */
        else if (!strcmp(k, "rfpdiag")) setenv("ZERO_RTHREAD_FPDIAG", v, 1);        /* diagnostic: log the FPSCR of both threads */
        else if (!strcmp(k, "rarena")) setenv("ZERO_RTHREAD_ARENA_KB", v, 1);      /* KiB of the hand-off ring (copies of parts), allocated once at start-up (default 3072) */
        else if (!strcmp(k, "rstatic")) setenv("ZERO_RT_STATIC", v, 1);            /* task 6.14: 1 (default) non-image model data in the game's load areas stays in place, 0 copies it (6.11 rule) */
        else if (!strcmp(k, "c3d_unifast")) setenv("ZERO_C3D_UNIFAST", v, 1);      /* task 6.16: 1 (default) the backend finds the changed uniform qwords while it copies the block and uploads only those, 0 = pack and compare the whole block */
        else if (!strcmp(k, "upalias")) setenv("ZERO_UPALIAS", v, 1);              /* task 6.16: 1 (default) a small upload equal to the reference is not copied (aliases the reference), 0 = copy it */
        else if (!strcmp(k, "fastcmp")) setenv("ZERO_FASTCMP", v, 1);              /* task 6.16: 1 (default) word / LDM compares for the persistent block, the texture keys and the GS state, 0 = libc memcmp and the old loops */
        else if (!strcmp(k, "pld")) setenv("ZERO_PLD", v, 1);                      /* task 6.16: 1 (default) PLD hints in the content hash and the upload sample compare, 0 = none (effect on the console NOT VERIFIED) */
        else if (!strcmp(k, "snapfree")) setenv("ZERO_SNAP_FREE", v, 1);           /* task 6.16: 1 (default) a retired snapshot picture frees its GPU slot at once, 0 = two drawn frames later (8.4 behaviour: could run out of the 4 slots) */
        else if (!strcmp(k, "rbsync")) setenv("ZERO_RTHREAD_RBSYNC", v, 1);        /* 1: GS readbacks wait for the render thread instead of being answered at once */
        else if (!strcmp(k, "rcore")) g_rcore = (int)strtol(v, NULL, 0);
        else if (!strcmp(k, "bksplit")) setenv("ZERO_BKSPLIT", v, 1);                 /* task 6.15: 1 = the backend (citro3d) on its own thread; 0 = as before */
        else if (!strcmp(k, "bksnap")) setenv("ZERO_BKSNAP", v, 1);                   /* task 7.17: 1 = bk_target_snapshot does not wait when the result is certain (needs bksplit=1; default 0) */
        else if (!strcmp(k, "bkring")) setenv("ZERO_BKRING", v, 1);                      /* task 6.17: backend thread queue ring in KiB (default 2048) */
        else if (!strcmp(k, "bkcore")) setenv("ZERO_BKCORE", v, 1);                      /* core of the backend thread (default 3) */
        else if (!strcmp(k, "bksets")) setenv("ZERO_BKSETS", v, 1);                      /* frame buffer sets, 2 or 3 */
        else if (!strcmp(k, "bkkick")) setenv("ZERO_BKKICK", v, 1);                      /* commands per wake-up of the backend thread (default 32; 1 = one per command, the 6.15 behaviour) */
        else if (!strcmp(k, "bkstall")) setenv("ZERO_BKSTALL_MS", v, 1);                 /* stall report after this many ms without progress (default 3000) */
        else if (!strcmp(k, "c3d_gxto")) setenv("ZERO_C3D_GXTO", v, 1);                  /* ms the frame start waits for the previous frame's GX commands before it reports and stops (default 4000, 0 = no limit; needs c3d_pace > 0) */
        else if (!strcmp(k, "bkcore")) setenv("ZERO_BKCORE", v, 1);                   /* task 6.15: core of the backend thread (default 3) */
        else if (!strcmp(k, "bkring")) setenv("ZERO_BKRING", v, 1);                   /* task 6.15: KiB of the call ring (default 2048) */
        else if (!strcmp(k, "bksets")) setenv("ZERO_BKSETS", v, 1);                   /* task 6.15: frame buffer sets, 2 or 3 */
        else if (!strcmp(k, "bkstress")) setenv("ZERO_BKSTRESS", v, 1);               /* task 6.15: random delays in the backend thread (tests) */
        else if (!strcmp(k, "texmb")) g_texmb = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "thash")) g_thash = (int)strtoul(v, NULL, 0);
        else if (!strcmp(k, "bbmat")) setenv("ZERO_BBMAT", v, 1);                   /* task 6.18: 1 (default) CheckBoundingBox reuses its matrix products while the inputs are bit-identical, 0 = always compute */
        else if (!strcmp(k, "bbclip")) setenv("ZERO_BBCLIP", v, 1);                 /* task 6.18: 1 (default) the 8-corner clip loop of CheckBoundingBox is answered from a content-addressed cache (0.6 MB heap), 0 = always compute */
        else if (!strcmp(k, "vu0cache")) setenv("ZERO_VU0CACHE", v, 1);             /* task 6.18: 1 (default) sceVu0MulMatrix / RotMatrixX,Y,Z answered from content-addressed caches (170 KB heap), 0 = always compute */
        else if (!strcmp(k, "dskip2")) setenv("ZERO_DSKIP2", v, 1);                 /* task 6.19: 1 (default, with dskip=1) the cheap dropped tick: sort calls replay their recorded upload tags; 0 = task 6.7 */
        else if (!strcmp(k, "dskip2_sort")) setenv("ZERO_DSKIP2_SORT", v, 1);       /* task 6.19: group switches (default 1) */
        else if (!strcmp(k, "dskip2_refresh")) setenv("ZERO_DSKIP2_REFRESH", v, 1); /* task 6.19: a recorded sort call is replayed this many times, then run for real again (default 4) */
        else if (!strcmp(k, "mirror")) setenv("ZERO_MIRROR", v, 1);                 /* task 6.29: reflection of the mirror rooms: 0 = as the game (default), 1 = no reflection (the glass stays), 2 = no furniture in it, 3 = no characters in it; game state is unchanged (the cut parts are built like a dropped tick) */
        else if (!strcmp(k, "mirrorpx")) setenv("ZERO_MIRRORPX", v, 1);             /* task 6.30: area gate: reflection cut while the mirror window is under <v> output pixels (0 = no gate, default); ignored with mirror=1 */
        else if (!strcmp(k, "mirrorpx2")) setenv("ZERO_MIRRORPX2", v, 1);           /* task 6.30: second threshold above mirrorpx: between the two the reflection is drawn without furniture, above it in full */
        /* task 6.31 (docs/phase6/6.31-console-reflection.md): diagnostics of the mirror reflection on the console, all default off; each changes one state of the reflection draws only */
        else if (!strcmp(k, "mrpaint")) setenv("ZERO_C3D_MRPAINT", v, 1);           /* 1 = the reflection draws are flat magenta/yellow constant colour, no texture, no blend */
        else if (!strcmp(k, "mrscis")) setenv("ZERO_C3D_MRSCIS", v, 1);             /* 1 = the reflection draws use the whole-picture scissor (the window depth clear keeps its window) */
        else if (!strcmp(k, "mrcull")) setenv("ZERO_C3D_MRCULL", v, 1);             /* 1 = reflection draws not culled, 2 = opposite culling */
        else if (!strcmp(k, "mrclear")) setenv("ZERO_C3D_MRCLEAR", v, 1);           /* 1 = the depth clear of the mirror window is dropped */
        else if (!strcmp(k, "mrz")) setenv("ZERO_C3D_MRZ", v, 1);                   /* 1 = reflection draws with depth test ALWAYS (depth write as before) */
        else if (!strcmp(k, "mrfix")) setenv("ZERO_C3D_MRFIX", v, 1);               /* 6.32: 1 = rescale tiny-w clip rows to w ~ 2^11, 2 = to w ~ 1 */
        else if (!strcmp(k, "mrdbg")) setenv("ZERO_C3D_MRDBG", v, 1);               /* 6.32: 1 = reflection draws as four flat-colour passes (yellow, cyan, red, green) */
        /* task 6.35 (docs/phase6/6.35-flash-fault.md): diagnostics of the camera flash, default off */
        else if (!strcmp(k, "f35z")) setenv("ZERO_C3D_F35Z", v, 1);                 /* 1 = every 2D draw tests depth ALWAYS (depth write as the game) */
        else if (!strcmp(k, "f35flash")) setenv("ZERO_C3D_F35FLASH", v, 1);         /* the flash quad: 1 = depth ALWAYS, 2 = opaque red paint, the game's depth test */
        else if (!strcmp(k, "f35q")) setenv("ZERO_C3D_F35Q", v, 1);                 /* 1 = 2D z remapped (1 - z) -> 256 (1 - z) near 1.0, kept monotone: float24 keeps the layers apart (candidate fix) */
        else if (!strcmp(k, "mrglass")) setenv("ZERO_MRGLASS", v, 1);               /* 1 = the glass (MirrorPrim) is not drawn; game side, MirrorDraw */
        else if (!strcmp(k, "skipdraw")) setenv("ZERO_SKIP_DRAW", v, 1);           /* task 6.20: dev switch of task 6.0, bit mask of PORT_CUT_* (port_force.h): ROOM 8, GIRL 16, ENEMY 64, MIRROR 128 = 216; default 0 = nothing skipped. The picture is wrong and game state diverges: a measurement only */
        else if (!strcmp(k, "skipparity")) setenv("ZERO_SKIP_PARITY", v, 1);       /* task 6.20: tick parity the mask applies to: 0, 1 (default) or 2 = every tick */
        else if (!strcmp(k, "skipfrom")) setenv("ZERO_SKIP_FROM", v, 1);           /* task 6.20: first tick the mask applies to (default 0) */
        else if (!strcmp(k, "furnmtx")) setenv("ZERO_FURNMTX", v, 1);               /* task 6.20: 1 (default) furniture matrices (plain and rope pieces) computed only when an input changed, 0 = every tick (6.19), 2 = verify (always compute and compare; slower) */
        else if (!strcmp(k, "native")) setenv("ZERO_NATIVE", v, 1);                 /* task 6.21: 1 = the emitter of preset (static) room meshes hands the render thread a record instead of a VIF packet (default 0); with the render sink only. Task 6.23: 2 = header, material and draw records of static meshes (no packets, no parser, no interpretation on a cache hit); use with canon=1. Task 6.25: 3 = native=2 plus skinned and morphed meshes as records over the skin arena (vertices produced once per walk set, shared with the mirror pass; use with canon=1 and, for the profile, mprof=1) */
        else if (!strcmp(k, "skinkb")) setenv("ZERO_SKIN_KB", v, 1);                 /* task 6.25: KiB of the skin arena of native=3 (heap, once at start-up; default 384: two heavy-room builds, with dskip=1); a full arena sends the mesh the old way (counted) */
        else if (!strcmp(k, "canon")) setenv("ZERO_CANON", v, 1);                   /* task 6.23: 1 = canonical uniform blocks (lanes no program reads are zero, unused light lanes normalised); native=2 builds the same blocks (default 0) */
        else if (!strcmp(k, "nbatch")) setenv("ZERO_NBATCH", v, 1);                   /* task 6.24: with native=2, 1 (default) = records of a model walk as runs in one tag, material references, delta headers; 0 = the 6.23 records; 2 = 1 plus a check of the hand-off classifier shortcut */
        else if (!strcmp(k, "idfast")) setenv("ZERO_IDFAST", v, 1);                   /* task 6.98: 1 (default) = identity records run from the remembered packet header, 0 = parse every packet, 2 = verify */
        else if (!strcmp(k, "texid")) setenv("ZERO_TEXID", v, 1);                     /* task 6.24: 1 = identity skip of repeated texture upload packets (no classifier, copy or compare), 2 = verify (the old work is done, every identity claim is checked); default 0 */
        else if (!strcmp(k, "native_verify")) setenv("ZERO_NATIVE_VERIFY", v, 1);   /* task 6.21: 1 = also parse every record and compare it with the remembered descriptor list (slower; stale lists are counted) */
        else if (!strcmp(k, "gtprof")) setenv("ZERO_GTPROF", v, 1);               /* task 6.18: 1 (default, except in play mode) game-thread time split in the bench report, csv and play-mode `game split:` lines, 0 = off (hook cost in the report) */
        else if (!strcmp(k, "upskipmb")) setenv("ZERO_UPSKIP_MB", v, 1);         /* task 6.27: MiB of retained upload reference copies (gfx_gsmem.c cap_bytes, default 24): fewer = more heap margin, less upload skipping */
        else if (!strcmp(k, "heapres")) g_heapres = (unsigned)atoi(v);          /* task 6.52 measurement: KiB of malloc heap taken at start and never freed (the console's 3dslink buffer takes 1024 and more; default 0) */
        else if (!strcmp(k, "heartbeat")) g_hb_every = (unsigned)atoi(v);      /* task 6.27 diagnostic: see hb_write */
        else if (!strcmp(k, "skinsum")) setenv("ZERO_SKIN_SUM", v, 1);          /* task 6.27 diagnostic: checksum of every skin record at hand-off and at execution (lifetime check) */
        else if (!strcmp(k, "stackhw")) setenv("ZERO_STACKHW", v, 1);          /* task 6.27 diagnostic: stack high-water marks of the render and backend threads */
        else if (!strcmp(k, "logsync")) { if (!atoi(v) && !g_ldefer && !(g_ldefer = malloc(LDEFER))) plat_log("zero3ds: logsync=0: out of memory for the %u KiB log buffer, the log stays synchronous\n", LDEFER / 1024u); }   /* 0 = keep the log in RAM until shutdown */
        else if (!strcmp(k, "logthr")) g_logthr = atoi(v);                       /* task 7.32: 1 = a writer thread does the log I/O (default in play mode), 0 = the calling thread does it */
        else if (!strcmp(k, "stall")) setenv("ZERO_STALL", v, 1);                    /* task 6.26: 1 = stall clocks (game / render / backend thread split, one log line per shown frame over 55 ms), 0 (default) = off */
        else if (!strcmp(k, "c3d_anchor")) setenv("ZERO_C3D_ANCHOR", v, 1);        /* task 6.26: 1 = the present grid of c3d_pace is anchored on the previous target (lost time is given back), 0 (default) = the previous submit */
        else if (!strcmp(k, "evcatch")) setenv("ZERO_EVCATCH", v, 1);               /* task 7.13: 0 = no catch-up of an event scene's lag behind its voice stream (the lag is still measured and logged, the governor still uses it); default 1 in play mode with asnd=1 and no input= */
        else if (!strcmp(k, "bmaplog")) setenv("ZERO_BMAPLOG", v, 1);                     /* 1 = a tap on the bottom map shows the log console (developer runs); default: a tap switches the map theme */
        else if (!strcmp(k, "bmap")) setenv("ZERO_BMAP", v, 1);                           /* task 7.28: 1 = the bottom screen shows the floor map (a tap on it switches to the log console and back), 2 = zoomed out; 0 = the log console (default) */
        else if (!strcmp(k, "evstretch")) setenv("ZERO_EVSTRETCH", v, 1);           /* task 7.26: 1 = an event scene whose picture cannot hold 60 ticks/s plays its sound slower (output rate of the game channel, pitch drops with it) so the lag behind the voice stream stays small; default 0 */
        else if (!strcmp(k, "evsync")) setenv("ZERO_EVSYNC", v, 1);                 /* task 6.88: 1 (default in play mode) = in-engine event scenes draw one tick in four, then one in six, while the game runs slower than real time (every drawn frame stays identical; 0 = off) */
        else if (!strcmp(k, "c3d_gov")) setenv("ZERO_C3D_GOV", v, 1);              /* task 6.28: 1 = option A governor (30 fps, or 20 fps in a 3D screen the machine cannot hold at 30; exact draw lists), 2 = the same with every 3rd tick drawn and its builds skipped (some drawn frames differ, docs 6.28); needs c3d_pace >= 1, forces c3d_anchor 1; default 0 */
        else if (!strcmp(k, "mprof")) setenv("ZERO_MPROF", v, 1);                   /* task 6.22: 1 = model-path profile (game-thread SORT split by function and caller, hand-off by packet kind, render thread by batch family), 2 = every call timed (slow), 0 (default) = off; needs gtprof=1 */
        else if (!strcmp(k, "ingame_from")) g_ingame_from = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "load_from")) g_load_from = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "trace")) snprintf(g_trace_path, sizeof g_trace_path, "%s", v);       /* full trace file (debug) */
        else if (!strcmp(k, "trace_from")) setenv("ZERO_TRACE_FROM", v, 1);
        else if (!strcmp(k, "soak")) setenv("ZERO_SOAK_LOG", v, 1);                  /* task 6.96: one soak: line per cycle of input=@soak (hal/soak_log.c) */
        else if (!strcmp(k, "dump")) setenv("ZERO_DUMP_TICKS", v, 1);            /* debug: state dumps, see hal/debug_dump.c */
        else if (!strcmp(k, "dump_lo")) setenv("ZERO_DUMP_LO", v, 1);
        else if (!strcmp(k, "photo_dump")) setenv("ZERO_PHOTO_DUMP", v, 1);        /* task 8.4: file prefix (sdmc:/zero/photo): the photo work area at the 2nd shutter read, as photo_2.bin */
        else if (!strcmp(k, "dump_ee")) setenv("ZERO_DUMP_EE", v, 1);            /* task 8.4: dump ADDR,LEN bytes of EE RAM at the dump ticks (photo work area: dump_ee=0x1e90000,98320) */
        else if (!strcmp(k, "tag")) snprintf(g_tag, sizeof g_tag, "%s", v);
        else if (!strcmp(k, "sdtidy")) g_sdtidy = atoi(v);
        else if (!strcmp(k, "cardcopy")) g_cardcopy = atoi(v);
        else if (!strcmp(k, "chain") && !strncmp(v, "sdmc:/", 6)) snprintf(g_chain, sizeof g_chain, "%s", v);   /* task 7.5 */
        else if (!strcmp(k, "audio")) g_audio_render = strcmp(v, "off") && strcmp(v, "0");   /* off: IOP module runs, no samples are generated */
        else if (!strcmp(k, "profile")) g_profile = strcmp(v, "off") && strcmp(v, "0");     /* task 6.0: needs the zero3ds_prof build */
        else if (!strcmp(k, "prof_from")) g_prof_from = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "prof_to")) g_prof_to = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "prof_site_period")) setenv("ZERO_PROF_SITE_PERIOD", v, 1);
        else if (!strcmp(k, "movie")) plat3ds_movie_setting(v);                      /* task 7.2: off|mvd|sw; unset = auto in play mode, off otherwise */
        else if (!strcmp(k, "movietest")) snprintf(g_movietest, sizeof g_movietest, "%s", v);
        else if (!strcmp(k, "selftest")) snprintf(g_selftest, sizeof g_selftest, "%s", v);
        else if (!strcmp(k, "lowmem_ok")) g_lowmem_ok = strcmp(v, "off") && strcmp(v, "0");   /* emulator script only: skip the memory guard */
        else if (!strcmp(k, "min_heap_kib")) g_min_heap_kib = (unsigned)strtoul(v, NULL, 0);
    }
    return 1;
}

static void cfg_parse(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[300];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (line[0] && line[0] != '#' && line[0] != '\n' && line[0] != '\r') plat_log("settings: %s%s", line, strchr(line, '\n') ? "" : "\n");   /* before cfg_line edits the line */
        cfg_line(line);
    }
    fclose(f);
}

static int file_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

static void menu(void)
{
    printf("zero3ds (tasks 2.1/5.1, no renderer)\n\n"
           " A  correctness run (10000 ticks, trace hash)\n"
           " B  benchmark, gfx=interp (3000 ticks), audio on\n"
           " X  benchmark, gfx=walk, audio OFF\n"
           " Y  benchmark, gfx=skip, audio OFF (game logic)\n"
           " (skip with audio on: use presets/run_bench_skip_audio.txt)\n"
           " L  ARM unit tests\n"
           " R  real-time play (vblank locked)\n"
           " START  exit\n");
    screen_flush();
    while (apt_loop()) {
        u32 k;
        hidScanInput();
        k = hidKeysDown();
        if (k & KEY_START) { g_quit = 1; return; }
        if (k & KEY_A) { g_mode = M_TEST; return; }
        if (k & KEY_B) { g_mode = M_BENCH; g_frames = 3000; snprintf(g_gfx, sizeof g_gfx, "interp"); return; }
        if (k & KEY_X) { g_mode = M_BENCH; g_audio_render = 0; snprintf(g_gfx, sizeof g_gfx, "walk"); return; }
        if (k & KEY_Y) { g_mode = M_BENCH; g_audio_render = 0; snprintf(g_gfx, sizeof g_gfx, "skip"); return; }
        if (k & KEY_L) { g_mode = M_UNIT; return; }
        if (k & KEY_R) { g_mode = M_PLAY; return; }
        gspWaitForVBlank();
        screen_flush();
    }
    g_quit = 1;
}

/* ---- scripted input (same format as the Linux driver's --input) ---- */
typedef struct { uint32_t tick; plat_pad_t pad; } input_ev_t;
static input_ev_t *g_in;
static unsigned g_in_n, g_in_cur;

/* input=@player6k: the benchmark pad script built into the program (not shipped) */
static const char g_player6k[] = {
    0 };   /* the built-in benchmark scripts are not part of the public tree: input=@name fails, input=PATH reads a file */
/* input=@ghost6k: the second benchmark, the first ghost fight (port/tests/scripts/ghost6k.input, task 6.39) */
static const char g_ghost6k[] = {
    0 };   /* the built-in benchmark scripts are not part of the public tree: input=@name fails, input=PATH reads a file */
/* input=@kimono: task 6.91 route from the user's save (file 1, Night 1) through the rope-hallway camera scene to room 3 (needs that save on the card) */
static const char g_kimono[] = {
    0 };   /* the built-in benchmark scripts are not part of the public tree: input=@name fails, input=PATH reads a file */

/* input=@soak: task 6.96 hands-off soak (route prefix as @kimono, then cycles: finder, menus, door loads, stairs, floor 2; tools/sessions/mksoak.sh; log with soak=1, docs/phase6/6.96-soak.md) */
static const char g_soak[] = {
    0 };   /* the built-in benchmark scripts are not part of the public tree: input=@name fails, input=PATH reads a file */

static int load_input(const char *path)
{
    FILE *f = !strcmp(path, "@player6k") ? fmemopen((void *)g_player6k, sizeof g_player6k - 1, "r")
            : !strcmp(path, "@ghost6k") ? fmemopen((void *)g_ghost6k, sizeof g_ghost6k - 1, "r")
            : !strcmp(path, "@kimono") ? fmemopen((void *)g_kimono, sizeof g_kimono - 1, "r")
            : !strcmp(path, "@soak") ? fmemopen((void *)g_soak, sizeof g_soak - 1, "r") : fopen(path, "r");
    char line[256];
    unsigned cap = 0, lineno = 0;
    if (!f) { plat_log("cannot open input script %s: %s\n", path, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, f)) cap++;   /* task 6.96: size the table once (the soak script has 45,000 lines; doubling would peak at 1.2 MiB) */
    g_in = malloc((cap ? cap : 1) * sizeof *g_in); if (!g_in) { fclose(f); return -1; }
    rewind(f);
    while (fgets(line, sizeof line, f)) {
        char *p = line, *e;
        unsigned long tick, btn, lx, ly, rx, ry;
        lineno++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == 0) continue;
        tick = strtoul(p, &e, 10);       if (e == p) goto bad;
        p = e; btn = strtoul(p, &e, 16); if (e == p) goto bad;
        p = e; lx = strtoul(p, &e, 0);   if (e == p) goto bad;
        p = e; ly = strtoul(p, &e, 0);   if (e == p) goto bad;
        p = e; rx = strtoul(p, &e, 0);   if (e == p) goto bad;
        p = e; ry = strtoul(p, &e, 0);   if (e == p) goto bad;
        if (g_in_n && tick < g_in[g_in_n - 1].tick) goto bad;
        g_in[g_in_n].tick = (uint32_t)tick;
        g_in[g_in_n].pad.buttons = (uint16_t)btn;
        g_in[g_in_n].pad.lx = (uint8_t)lx; g_in[g_in_n].pad.ly = (uint8_t)ly;
        g_in[g_in_n].pad.rx = (uint8_t)rx; g_in[g_in_n].pad.ry = (uint8_t)ry;
        g_in_n++;
        continue;
    bad:
        plat_log("%s:%u: bad input line\n", path, lineno);
        fclose(f);
        return -1;
    }
    fclose(f);
    if (g_in_n) g_in = realloc(g_in, g_in_n * sizeof *g_in);   /* drop the comment lines' share */
    plat_log("input script %s: %u events\n", path, g_in_n);
    return 0;
}

/* ---- stack painting (task 2.1b): the main stack (1 MiB, moved to the heap by libctru) and every coroutine stack are filled with a
 * pattern; the deepest overwritten word is reported at the end. The main stack's real bottom is not exported, so the paint stops
 * 64 KiB above the nominal bottom (computed from the stack pointer at start-up, which is within a few KiB of the top): a
 * peak that reaches the painted bottom is reported as such. ---- */
#define PAINT 0xA5C3E1F7u
static uint32_t *g_sp_lo, *g_sp_top;
static void stack_paint(void)
{
    uint32_t sp, *p;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    g_sp_top = (uint32_t *)(sp & ~7u);
    g_sp_lo = (uint32_t *)((sp & ~7u) - (__stacksize__ - 65536u));
    for (p = g_sp_lo; p < g_sp_top - 128; p++) *p = PAINT;     /* leave the live frames (128 words) alone */
}
static uint32_t paint_peak(const uint32_t *lo, const uint32_t *top)
{
    const uint32_t *p = lo;
    while (p < top && *p == PAINT) p++;
    return (uint32_t)((const uint8_t *)top - (const uint8_t *)p);
}

/* ---- init / shutdown ---- */
static void ensure_dir(const char *p) { mkdir(p, 0777); }

static void gyro_init(void);
void plat_init(int argc, char **argv)
{
    LightLock_Init(&g_log_lock);
    LightLock_Init(&g_lq_lock);
    osSetSpeedupEnable(true);                  /* New 3DS: 804 MHz + L2 cache (no-op on the old model) */
    gfxInitDefault();
    atexit(gfxExit);                                 /* stops the GSP event thread before libctru releases the heap its stack lives in (data abort in gspEventThreadMain at exit, console 2026-11-11) */
    consoleInit(GFX_TOP, NULL);
    g_gfx_ready = 1;
    /* linked = libctru found the PC's address in the arguments the network loader appended (argv[0]'s form is not relied on) */
    if (__3dslink_host.s_addr != 0) {
        g_soc_buf = memalign(0x1000, 0x100000);
        /* no stdout redirection: the screen keeps its console, plat_log mirrors to the socket itself. Fails (g_link_fd < 0) when
         * 3dslink was run without -s. */
        if (g_soc_buf && R_SUCCEEDED(socInit(g_soc_buf, 0x100000))) g_link_fd = link3dsConnectToHost(false, false);
        else plat_log("early: link not started: soc buffer %p (1 MiB memalign), socInit failed or no memory\n", g_soc_buf);   /* task 3.4 D-F: visible on the console screen / SD log only */
        if (g_link_fd >= 0) { g_link = 1; fcntl(g_link_fd, F_SETFL, fcntl(g_link_fd, F_GETFL, 0) | O_NONBLOCK); }
    }
    g_t0_wall = time(NULL);
    ensure_dir(ZDIR); ensure_dir(ZDIR "/save");
    int rot;
    {   /* play mode without tag= and without argv settings: keep the two previous logs (startup only, no cost while playing) */
        int i;
        rot = 0;
        for (i = 1; i < argc && argv; i++) if (strchr(argv[i], '=')) rot = -1;
        if (rot == 0 && !file_exists(ZDIR "/bench.txt")) {
            FILE *rf = fopen(ZDIR "/run.txt", "r");
            char l[300];
            int play = 0, tag = 0;
#ifdef ZERO_CIA
            play = !rf;   /* no run.txt in a CIA install = the built-in play settings = play mode */
#endif
            while (rf && fgets(l, sizeof l, rf)) { play |= !strncmp(l, "mode=play", 9); tag |= !strncmp(l, "tag=", 4); }
            if (rf) fclose(rf);
            rot = play && !tag;
        }
        if (rot > 0) {
            unlink(ZDIR "/zero3ds_prev2.log");
            rename(ZDIR "/zero3ds_prev.log", ZDIR "/zero3ds_prev2.log");
            rename(ZDIR "/zero3ds.log", ZDIR "/zero3ds_prev.log");   /* sdmc rename() fails if the target exists: prev2 was removed above, prev was just renamed away */
        }
    }
    g_log = fopen(ZDIR "/zero3ds.log", "w");
    plat_log("zero3ds: start (speedup requested)\n");
    {   /* header: build, console, firmware, and the fate of the previous session */
        u8 model = 0xff;
        char tail[4097];
        size_t n = 0;
        FILE *pf = rot > 0 ? fopen(ZDIR "/zero3ds_prev.log", "rb") : NULL;
        static const char *const mn[] = { "Old 3DS", "Old 3DS XL", "New 3DS", "Old 2DS", "New 3DS XL", "New 2DS XL" };
        if (R_SUCCEEDED(cfguInit())) { CFGU_GetSystemModel(&model); cfguExit(); }
        plat_log("zero3ds: build %s (%s %s), console %s, FIRM %lu.%lu.%lu, kernel %lu.%lu.%lu\n", ZERO_BUILD_ID, __DATE__, __TIME__,
                 model < 6 ? mn[model] : "unknown", (unsigned long)GET_VERSION_MAJOR(osGetFirmVersion()), (unsigned long)GET_VERSION_MINOR(osGetFirmVersion()),
                 (unsigned long)GET_VERSION_REVISION(osGetFirmVersion()), (unsigned long)GET_VERSION_MAJOR(osGetKernelVersion()),
                 (unsigned long)GET_VERSION_MINOR(osGetKernelVersion()), (unsigned long)GET_VERSION_REVISION(osGetKernelVersion()));
        if (pf) {
            if (fseek(pf, 0, SEEK_END) == 0) { long sz = ftell(pf); fseek(pf, sz > 4096 ? sz - 4096 : 0, SEEK_SET); }
            n = fread(tail, 1, 4096, pf);
            tail[n] = 0;
            fclose(pf);
            if (!strstr(tail, "zero3ds: session ended normally"))
                plat_log("zero3ds: the previous session did not end normally (crash, freeze or power off): see zero3ds_prev.log\n");
        }
    }
    wd_start();
    mem_report("start");
    plat_log("link: argc=%d argv0=%s host=%08lx fd=%d errno=%d\n", argc, (argc > 0 && argv && argv[0]) ? argv[0] : "-", (unsigned long)__3dslink_host.s_addr, g_link_fd, g_link_fd < 0 ? errno : 0);
    if (file_exists(ZDIR "/bench.txt")) { g_mode = M_BENCH; cfg_parse(ZDIR "/bench.txt"); }
    setenv("ZERO_C3D_MRFIX", "1", 0);                /* 6.32: default on the console: without it the PICA200 draws no reflection (clip w of the mirrored camera is ~1e-12); mrfix=0 turns it off */
    setenv("ZERO_DSRC", "0xc", 0);                   /* 6.66: default on the console: warp and haze packets are not built for a tick that is never drawn (console only: host hashes stay) */
    {   /* argv settings override run.txt; any of them present = run.txt is not read */
        int i, any = 0;
        for (i = 1; i < argc && argv; i++) { char w[300]; snprintf(w, sizeof w, "%s", argv[i]); any |= cfg_line(w); }
        if (!any && file_exists(ZDIR "/run.txt")) cfg_parse(ZDIR "/run.txt");
#ifdef ZERO_CIA
        else if (!any) {   /* task 7.30: installed from the HOME menu there is no argv and normally no run.txt: the recommended play settings (docs/run.txt.example of the public branch) */
            static const char *const cia_set[] = { "mode=play", "gfx=render", "audio=on", "dskip=1", "rthread=1", "c3d_wsplit=1", "c3d_split=20", "c3d_pace=2",
                "c3d_stcache=1", "bksplit=1", "canon=1", "native=2", "texid=1", "logsync=1", "upcopy=1", "copylazy=1", "sdtidy=1", "asnd=1", "evsync=1", "idfast=1",
                "skfast=2", "evcatch=1", "evstretch=1", "bmap=1", "gyro=1", "bksnap=1", "rslots=6" };
            unsigned j;
            for (j = 0; j < sizeof cia_set / sizeof *cia_set; j++) { char w[64]; snprintf(w, sizeof w, "%s", cia_set[j]); cfg_line(w); }
            plat_log("CIA: no run.txt, built-in play settings\n");
        }
#endif
        if (any) plat_log("settings from argv (run.txt not read)\n");
    }
    if (g_tag[0] && g_log) {                      /* one log file per preset */
        char np[128];
        snprintf(np, sizeof np, ZDIR "/zero3ds_%s.log", g_tag);
        fclose(g_log);
        unlink(np);
        if (rename(ZDIR "/zero3ds.log", np) == 0) g_log = fopen(np, "a"); else g_log = fopen(ZDIR "/zero3ds.log", "a");
    }
    if (g_sdtidy && g_tag[0]) sd_tidy();
    if (g_cardcopy) { card_copy(); if (g_cardcopy == 2) g_quit = 1; }
    if (g_chain[0]) atexit(chain_next);              /* task 7.5: runs on every exit() / return from main; registered after gfxExit, so before it */
    prof_config(g_prof_from, g_prof_to);
    /* The 6.0 sampler probe (svcDebugActiveProcess on our own process) was removed: on real hardware the attach succeeds and
     * the kernel suspends every thread of the process until a debugger continues it, i.e. the run hangs at start-up. */
    if (g_movietest[0] && g_mode == M_MENU) g_mode = M_PLAY;   /* movietest needs no menu: real pad, real time */
    if (g_mode == M_MENU && !g_quit) menu();   /* task 6.84: cardcopy=2 already set g_quit: no menu, rc 0 */
    if (g_quit) return;
    log_thread_start();
    plat3ds_movie_init(g_mode == M_PLAY);
    /* play mode: the profiler costs about 0.7 ms per shown frame in heavy rooms and 800 KiB of heap (console h1/h0); the tools below need it */
    if (g_mode == M_PLAY && !getenv("ZERO_GTPROF") && !getenv("ZERO_MPROF") && !getenv("ZERO_STALL") && !getenv("ZERO_TICKCLOCK")) setenv("ZERO_GTPROF", "0", 1);
    {   /* task 8.4: real pixels and real depth make game DATA depend on the GPU; test mode (the deterministic identity) keeps zeros unless a setting asks, play and bench mode read them */
        static const char *const k84[] = { "ZERO_C3D_SNAP", "ZERO_C3D_READ", "ZERO_C3D_DEPTH", "ZERO_RB_DEFER" };
        unsigned i;
        for (i = 0; i < 4; i++) if (!getenv(k84[i])) setenv(k84[i], g_mode == M_PLAY || g_mode == M_BENCH ? "1" : "0", 1);
        gfx_rb_defer = (uint32_t)atoi(getenv("ZERO_RB_DEFER"));
        if (bk_c3d_depth_sample && atoi(getenv("ZERO_C3D_DEPTH"))) gfx_depth_hook = bk_c3d_depth_sample;
    }
    {   /* memory guard: the game needs g_min_heap_kib; mode=unit needs only a few hundred KiB (small calloc tables, a 16-byte-aligned
         * buffer per vector argument, results via stdio) and always runs. A smaller heap area means the loader gave the program less
         * memory than the earlier runs had (a different way of starting the Homebrew Launcher). */
        unsigned heap = (unsigned)((fake_heap_end - fake_heap_start) / 1024);
#ifdef ZERO_CIA
        /* The first start after another program (an install with FBI, the Homebrew Launcher) can get the 64 MB mode; the owner's console: starting the game
         * again is enough. So the game starts itself again, once: the flag file stops a loop if the second start is small too. */
        if (g_mode != M_UNIT && !g_movietest[0] && !g_lowmem_ok && heap < g_min_heap_kib && !file_exists(ZDIR "/relaunch.flag")) {
            FILE *rf = fopen(ZDIR "/relaunch.flag", "w");
            if (rf) {
                fclose(rf);
                plat_log("zero3ds: started in the small memory mode (heap area %u KiB, needed %u KiB): the game starts itself again, once\n", heap, g_min_heap_kib);
                aptSetChainloaderToSelf();
                g_relaunch = 1; g_mode = M_MENU; g_frames = 0; g_profile = 0; g_rc = 0; g_quit = 1;
                return;
            }
        }
        unlink(ZDIR "/relaunch.flag");            /* enough memory, or the second start was small too (message below): the next start may try again */
#endif
        if (g_mode != M_UNIT && !g_movietest[0] && !g_lowmem_ok && heap < g_min_heap_kib) {
            plat_log("zero3ds: LOW-MEMORY MODE: started with a heap area of %u KiB, the game needs at least %u KiB. Nothing was run. "
#ifdef ZERO_CIA
                     "Start the game again. If this screen comes back, turn the console fully off (hold POWER, Power off) and on first.\n", heap, g_min_heap_kib);
#else
                     "Open the Homebrew Launcher the same way as earlier runs and start the program again.\n", heap, g_min_heap_kib);
#endif
            g_mode = M_MENU; g_frames = 0; g_profile = 0;   /* so shutdown writes no report */
            g_rc = 4; g_quit = 1;
            return;
        }
    }
    if (g_link_fd >= 0 && g_mode == M_BENCH) { struct stat st; g_bench_log_off = stat(ZDIR "/bench.log", &st) == 0 ? st.st_size : 0; }
    if (g_mode == M_TEST) { if (!g_frames) g_frames = 10000; if (!*g_gfx) snprintf(g_gfx, sizeof g_gfx, "trace"); }
    if (g_mode == M_BENCH) { if (!g_frames) g_frames = 10000; if (!*g_gfx) snprintf(g_gfx, sizeof g_gfx, "interp"); }
    if (g_thash < 0) g_thash = g_mode != M_PLAY;
    if (!strcmp(g_gfx, "trace") || (!strcmp(g_gfx, "render") && g_thash)) g_trace_hash_path = ZDIR "/trace_hash.txt";
    else if (!strcmp(g_gfx, "walk")) hal_gfx_mode = 1;
    else if (!strcmp(g_gfx, "skip")) hal_gfx_mode = 2;
    if (g_upskip >= 0) gsmem_set_upskip((uint32_t)g_upskip);
    if (g_texmb) texcache_set_budget((g_texmb > 64 ? 64u : g_texmb) << 20);
    if (g_mode == M_TEST && g_audio_render) g_audio_hash_path = ZDIR "/audio_hash.txt";
    if (!g_audio_render) setenv("HAL_AUDIO_RENDER", "0", 1);
    a3ds_config(g_audio_render && (g_aout < 0 ? g_mode == M_PLAY : g_aout), g_alat);
    plat_log("mode=%d frames=%u gfx=%s audio=%s input=%s disc=%s\n", g_mode, (unsigned)g_frames, g_gfx, g_audio_render ? "on" : "off", g_input_path, g_disc_dir);
    stack_paint();
    if (g_mode == M_TEST || g_mode == M_BENCH || (g_mode == M_PLAY && g_input_set)) {   /* task 6.91: play mode replays a script when input= is given (real-time pacing, scripted pad) */
        if (load_input(g_input_path)) { g_quit = 1; g_rc = 2; return; }
    }
    if (getenv("ZERO_DUMP_TICKS")) setenv("ZERO_DUMP_FILE", ZDIR "/state", 1);
    if (!strcmp(g_selftest, "threads")) setenv("HAL_SELFTEST_THREADS", "1", 1);
    else if (!strcmp(g_selftest, "load")) setenv("HAL_SELFTEST_LOAD", "1", 1);
    else if (!strcmp(g_selftest, "sdklog")) setenv("HAL_SDK_LOG", "1", 1);
    irrstInit();
    gyro_init();
}

/* ---- per-tick timing (bench) ---- */
#define MAXT 20000u
static uint32_t g_dt[MAXT];          /* 268 MHz ticks between consecutive plat_vsync entries */
static uint32_t g_gfx_us[MAXT];
static uint32_t g_io_us[MAXT];
static uint32_t g_au_us[MAXT];       /* IOP sound module + SPU2 mixer, net of disc reads inside it */
static uint32_t g_vs_us[MAXT];       /* time inside plat_vsync itself */
static uint64_t g_t_start, g_t_last, g_gfx_last, g_io_total_us, g_io_bytes, g_io_calls, g_io_last;
static uint64_t g_t_boot_done, g_au_last, g_ioa_last, g_io_in_audio_us;
static uint32_t g_io_max_read_us;

static plat_pad_t g_real_pad;

/* ---- task 7.27: gyro aim (docs/phase7/7.27-gyro.md). Rate in degrees/s -> stick deflection added to the real stick, once per tick in real_pad_scan (game thread).
 * Mode 1: only while the viewfinder is up (left stick: the game's finder reads analog[2], analog[3]); mode 2: also outside it, on the right stick (flashlight). ---- */
int hal_finder_up(void) __attribute__((weak));
static int g_gy_mode, g_gy_invx = 1, g_gy_invy, g_gy_axes;   /* invx 1: the direction the user confirmed on play714 */
static float g_gy_sens = 3.0f, g_gy_dead = 4.0f, g_gy_coef = 1.0f / 14.375f;
static float g_gy_bias[3];
/* GYBIAS-BEGIN (the host check tools/3ds/gybias_test.sh compiles this block)
 * Rest offset of the gyro. The console is still when every axis stays inside a 3 dps band and under 20 dps for 30 ticks; the bias then moves a quarter of the way
 * to the middle of that band. Until 2026-12-13 the bias started at the first reading and followed only readings within 2 dps of itself: a console that was moving
 * at the first reading kept a wrong bias for the whole session (owner's logs: -26.8 and -36.1 dps), which pushed the viewfinder one way. */
static float g_gy_lo[3], g_gy_hi[3];
static int g_gy_still;
static void gyro_bias(const float raw[3], float coef)   /* raw units; coef = dps per raw unit */
{
    int i, moved = 0;
    for (i = 0; i < 3; i++) {
        if (!g_gy_still || raw[i] < g_gy_lo[i]) g_gy_lo[i] = raw[i];
        if (!g_gy_still || raw[i] > g_gy_hi[i]) g_gy_hi[i] = raw[i];
        if ((g_gy_hi[i] - g_gy_lo[i]) * coef > 3.0f || fabsf(raw[i]) * coef > 20.0f) moved = 1;
    }
    if (moved) { g_gy_still = 0; return; }
    if (++g_gy_still < 30) return;
    for (i = 0; i < 3; i++) g_gy_bias[i] += ((g_gy_lo[i] + g_gy_hi[i]) * 0.5f - g_gy_bias[i]) * 0.25f;
    g_gy_still = 0;
}
/* GYBIAS-END */
static uint32_t g_gy_n, g_gy_act; static int g_gy_max;

static void gyro_init(void)
{
    const char *e;
    if ((e = getenv("ZERO_GYRO"))) g_gy_mode = atoi(e);
    if ((e = getenv("ZERO_GYRO_SENS"))) g_gy_sens = (float)atof(e);
    if ((e = getenv("ZERO_GYRO_DEAD"))) g_gy_dead = (float)atof(e);
    if ((e = getenv("ZERO_GYRO_INVX"))) g_gy_invx = atoi(e);
    if ((e = getenv("ZERO_GYRO_INVY"))) g_gy_invy = atoi(e);
    if ((e = getenv("ZERO_GYRO_AXES"))) g_gy_axes = atoi(e) & 3;
    if (g_gy_mode <= 0) { g_gy_mode = 0; return; }
    if (g_gy_mode > 2) g_gy_mode = 2;
    if (!hal_finder_up) { plat_log("gyro: no hal_finder_up in this build, off\n"); g_gy_mode = 0; return; }
    {
        Result r = HIDUSER_EnableGyroscope(), c;
        float k = 0;
        c = HIDUSER_GetGyroscopeRawToDpsCoefficient(&k);
        if (R_SUCCEEDED(c) && k > 0.0f) g_gy_coef = k > 1.0f ? 1.0f / k : k;   /* unit of k unclear (raw per dps ~14.4 or dps per raw ~0.07): both end up as dps per raw */
        plat_log("gyro: mode %d sens %.2f dead %.1f invx %d invy %d axes %d coef %.5f dps/raw (enable %08lx, coef %08lx)\n", g_gy_mode, g_gy_sens, g_gy_dead, g_gy_invx, g_gy_invy,
                 g_gy_axes, g_gy_coef, (unsigned long)r, (unsigned long)c);
        if (R_FAILED(r)) g_gy_mode = 0;
    }
}

/* adds the gyro to g_real_pad; cheap: one shared-memory read, a few float operations */
static void gyro_apply(void)
{
    angularRate gr;
    float raw[3], d[3], yaw, pit, dx, dy;
    int i, finder, ix, iy;
    uint8_t *px, *py;
    hidGyroRead(&gr);
    raw[0] = gr.x; raw[1] = gr.y; raw[2] = gr.z;
    gyro_bias(raw, g_gy_coef);
    for (i = 0; i < 3; i++) d[i] = raw[i] - g_gy_bias[i];
    {   static const unsigned char ya[4] = { 1, 2, 1, 2 }, pa[4] = { 0, 0, 2, 1 };   /* axis index in raw[]: 0 x, 1 y, 2 z */
        yaw = d[ya[g_gy_axes]] * g_gy_coef; pit = d[pa[g_gy_axes]] * g_gy_coef;
    }
#define GDZ(v) ((v) > g_gy_dead ? (v) - g_gy_dead : (v) < -g_gy_dead ? (v) + g_gy_dead : 0.0f)
    dx = GDZ(yaw) * g_gy_sens * (g_gy_invx ? -1 : 1);
    dy = GDZ(pit) * g_gy_sens * (g_gy_invy ? -1 : 1);
    g_gy_n++;
    if (dx == 0.0f && dy == 0.0f) goto log;
    finder = hal_finder_up();
    if (finder) { px = &g_real_pad.lx; py = &g_real_pad.ly; }
    else if (g_gy_mode == 2) { px = &g_real_pad.rx; py = &g_real_pad.ry; }
    else goto log;
    ix = *px + (int)dx; iy = *py + (int)dy;
    *px = (uint8_t)(ix < 0 ? 0 : ix > 255 ? 255 : ix);
    *py = (uint8_t)(iy < 0 ? 0 : iy > 255 ? 255 : iy);
    g_gy_act++;
    { int m = (int)fmaxf(fabsf(dx), fabsf(dy)); if (m > 127) m = 127; if (m > g_gy_max) g_gy_max = m; }
log:
    if (g_gy_n % 200 == 0) {
        plat_log("gyro: tick %u: %u ticks with input in the last 200, max deflection %d, bias %.1f %.1f %.1f dps\n", (unsigned)g_ticks, (unsigned)g_gy_act, g_gy_max,
                 g_gy_bias[0] * g_gy_coef, g_gy_bias[1] * g_gy_coef, g_gy_bias[2] * g_gy_coef);
        g_gy_act = 0; g_gy_max = 0;
    }
}

static void real_pad_scan(void)
{
    u32 h;
    circlePosition cp, cs;
    uint16_t b = 0xffff;
    int v;
    hidScanInput();
    irrstScanInput();
    h = hidKeysHeld() | irrstKeysHeld();
    /* PS2 layout, active low. A/B/X/Y are mapped by position: A right = Circle, B bottom = Cross, X top = Triangle, Y left = Square */
    if (h & KEY_SELECT) b &= ~0x0001;
    if (h & KEY_START)  b &= ~0x0008;
    if (h & KEY_DUP)    b &= ~0x0010;
    if (h & KEY_DRIGHT) b &= ~0x0020;
    if (h & KEY_DDOWN)  b &= ~0x0040;
    if (h & KEY_DLEFT)  b &= ~0x0080;
    if (h & KEY_ZL)     b &= ~0x0100;
    if (h & KEY_ZR)     b &= ~0x0200;
    if (h & KEY_L)      b &= ~0x0400;
    if (h & KEY_R)      b &= ~0x0800;
    if (h & KEY_X)      b &= ~0x1000;
    if (h & KEY_A)      b &= ~0x2000;
    if (h & KEY_B)      b &= ~0x4000;
    if (h & KEY_Y)      b &= ~0x8000;
    g_real_pad.buttons = b;
    hidCircleRead(&cp);
    irrstCstickRead(&cs);
#define EXT(i, x) do { if ((x) < g_stick_ext[i]) g_stick_ext[i] = (x); if ((x) > g_stick_ext[(i) + 1]) g_stick_ext[(i) + 1] = (x); } while (0)
    EXT(0, cp.dx); EXT(2, cp.dy); EXT(4, cs.dx); EXT(6, cs.dy);
#define AX(x) ((uint8_t)((v = 128 + ((x) * 128) / g_stick_max) < 0 ? 0 : v > 255 ? 255 : v))
    g_real_pad.lx = AX(cp.dx); g_real_pad.ly = AX(-cp.dy);
    g_real_pad.rx = AX(cs.dx); g_real_pad.ry = AX(-cs.dy);
    if (g_gy_mode && g_mode == M_PLAY) gyro_apply();
    if (g_mode == M_PLAY || g_movietest[0]) {   /* START alone is a game button, START+SELECT a game combination: leave on L+R+START+SELECT held for 1 s */
        static uint64_t since;
        const u32 want = KEY_L | KEY_R | KEY_START | KEY_SELECT;
        if ((h & want) != want) since = 0;
        else if (!since) { since = ticks_now(); plat_log("exit combination held: keep holding L+R+START+SELECT for 1 s to leave\n"); }
        else if (ticks_now() - since >= SYSCLOCK) req_exit("the button combination L+R+START+SELECT");
        {   /* task 8.7: L+R+SELECT without START held for 0.5 s asks for a draw-list dump; from then on until the three are released the game does not see them */
            static uint64_t dsince;
            static int dlatch;
            const u32 dw = KEY_L | KEY_R | KEY_SELECT;
#ifdef ZERO_CIA
            if (!g_dump_touch) { dsince = 0; dlatch = 0; }   /* HOME install: no dump from the buttons either unless touchdump=1 (a late START in the exit combination would start one) */
            else
#endif
            if ((h & (dw | KEY_START)) != dw) { dsince = 0; dlatch = 0; }
            else if (!dlatch) {
                if (!dsince) dsince = ticks_now();
                else if (ticks_now() - dsince >= SYSCLOCK / 2) { dlatch = 1; plat_log("dump: L+R+SELECT held: dump requested\n"); if (bk_c3d_dump_request) bk_c3d_dump_request(); }
            }
            if (dlatch) g_real_pad.buttons |= 0x0001 | 0x0400 | 0x0800;
        }
        {   /* touching the bottom screen asks for the same dump at once: no game button is involved (SELECT opened the map before the L+R+SELECT trigger fired) */
            static int touched;
            int t = (h & KEY_TOUCH) != 0;
            if (t && !touched && g_dump_touch) { plat_log("dump: bottom screen touched: dump requested\n"); if (bk_c3d_dump_request) bk_c3d_dump_request(); }
            touched = t;
        }
    } else if ((h & KEY_START) && (h & KEY_SELECT)) req_exit("START+SELECT");
}

static void status(void)
{
    printf("\rtick %u  %llu ms  ", (unsigned)g_ticks, (unsigned long long)((plat_time_us() - g_t_start) / 1000));
    fflush(stdout);
    if (link_ok()) { char b[64]; snprintf(b, sizeof b, "tick %u  %llu ms\n", (unsigned)g_ticks, (unsigned long long)((plat_time_us() - g_t_start) / 1000)); mirror(b); }
    screen_flush();
}

/* ---- task 2.4a: render front-end timing (gfx=render). Records per tick, see render/rtime.h and docs/phase2/2.4a-null-backend.md ---- */
static uint32_t *g_rt[4];                /* us per tick: [0] total (dma + tick callback), [1] texture cache, [2] VU1 HLE + batching, [3] backend */
static uint8_t *g_rt_drawn;
static uint32_t *g_rx[3];                /* task 6.38, us per tick: [0] render thread waiting for the backend, [1] backend thread busy, [2] backend thread inside present (the pace wait) */
#define HO_N 10
static uint32_t *g_ho[HO_N];             /* task 6.38, per tick, game thread: DMA transfers, parts, ring copy runs, bytes copied, static bytes read in place, image bytes read in place, bytes skipped (texid identity), native record bytes, record ops, record body bytes */
static unsigned g_mem_base, g_mem_peak, g_lin_min = 0xffffffffu, g_arena_max;   /* task 6.52: peak heap in use, smallest linear free, largest arena (sampled every 8 ticks) */
static struct { uint32_t frames, draws, tris, verts, conv, creates; } g_rt_s0;
static uint32_t *g_gp[GP_N - 1];         /* task 6.3: us per tick of the HAL regions GP_REST..GP_TICK (gfx_internal.h); [GP_TICK] is attributed like rt_tk */
static GfxCnt g_cnt0;                    /* work counters at ingame_from */
static void rt_snap(void *p)
{
    uint32_t *s = p;
    s[0] = render_stats()->frames_drawn; s[1] = render_stats()->draws; s[2] = render_stats()->tris;
#ifdef PORT_BK_NULL
    s[3] = bk_null_stats.verts;
#endif
    s[4] = texcache_stats()->converts; s[5] = texcache_stats()->creates;
}
static void rt_start(void)
{
    unsigned k;
    for (k = 0; k < 4; k++) if (!(g_rt[k] = calloc(MAXT, sizeof(uint32_t)))) ALLOC_DIE("plat_3ds.rt_tables", MAXT * sizeof(uint32_t));
    for (k = 0; k < 3; k++) if (!(g_rx[k] = calloc(MAXT, sizeof(uint32_t)))) ALLOC_DIE("plat_3ds.rt_tables", MAXT * sizeof(uint32_t));
    for (k = 0; k < HO_N; k++) if (!(g_ho[k] = calloc(MAXT, sizeof(uint32_t)))) ALLOC_DIE("plat_3ds.rt_tables", MAXT * sizeof(uint32_t));
    for (k = 0; k < GP_N - 1; k++) if (!(g_gp[k] = calloc(MAXT, sizeof(uint32_t)))) ALLOC_DIE("plat_3ds.rt_tables", MAXT * sizeof(uint32_t));
    gp_en = 1; SP_START();
    g_rt_drawn = calloc(MAXT, 1);
    if (!g_rt_drawn) ALLOC_DIE("plat_3ds.rt_tables", MAXT);
    g_mem_base = (unsigned)mallinfo().uordblks;
    if (gfx_sink_select("render")) plat_log("zero3ds: render sink not available\n");
    plat_log("task 6.16 switches: c3d_unifast %s, upalias %s, fastcmp %s, pld %s, snapfree %s (unset = 1)\n", getenv("ZERO_C3D_UNIFAST") ? getenv("ZERO_C3D_UNIFAST") : "1", getenv("ZERO_UPALIAS") ? getenv("ZERO_UPALIAS") : "1",
             getenv("ZERO_FASTCMP") ? getenv("ZERO_FASTCMP") : "1", getenv("ZERO_PLD") ? getenv("ZERO_PLD") : "1", getenv("ZERO_SNAP_FREE") ? getenv("ZERO_SNAP_FREE") : "1");
    plat_log("task 6.18 switches: gtprof %s, bbmat %s, bbclip %s, vu0cache %s (unset = 1; gtprof 0 in play mode)\n", getenv("ZERO_GTPROF") ? getenv("ZERO_GTPROF") : "1", getenv("ZERO_BBMAT") ? getenv("ZERO_BBMAT") : "1",
             getenv("ZERO_BBCLIP") ? getenv("ZERO_BBCLIP") : "1", getenv("ZERO_VU0CACHE") ? getenv("ZERO_VU0CACHE") : "1");
    plat_log("task 6.19 switches: dskip2 %s, dskip2_sort %s, dskip2_refresh %s (unset = 1, 1, 4; only with dskip=1)\n", getenv("ZERO_DSKIP2") ? getenv("ZERO_DSKIP2") : "1", getenv("ZERO_DSKIP2_SORT") ? getenv("ZERO_DSKIP2_SORT") : "1",
             getenv("ZERO_DSKIP2_REFRESH") ? getenv("ZERO_DSKIP2_REFRESH") : "4");
    plat_log("task 6.20 switches: furnmtx %s (unset = 1; 2 = verify)\n", getenv("ZERO_FURNMTX") ? getenv("ZERO_FURNMTX") : "1");
    plat_log("task 6.23 switches: native %s (0 = DMA packets, 1 = stage 1 preset records, 2 = batch records), canon %s (unset = 0)\n", getenv("ZERO_NATIVE") ? getenv("ZERO_NATIVE") : "0", getenv("ZERO_CANON") ? getenv("ZERO_CANON") : "0");
    plat_log("task 6.25 switches: native %s (3 = skinned and morphed meshes as records over the skin arena), skinkb %s (unset = 384 KiB), native_verify %s (unset = 0)\n", getenv("ZERO_NATIVE") ? getenv("ZERO_NATIVE") : "0", getenv("ZERO_SKIN_KB") ? getenv("ZERO_SKIN_KB") : "384", getenv("ZERO_NATIVE_VERIFY") ? getenv("ZERO_NATIVE_VERIFY") : "0");
    plat_log("task 6.24 switches: nbatch %s (unset = 1 with native=2; 0 = the 6.23 records, 2 = checked), texid %s (unset = 0; 1 = identity skip of repeated texture uploads, 2 = verify)\n", getenv("ZERO_NBATCH") ? getenv("ZERO_NBATCH") : "unset", getenv("ZERO_TEXID") ? getenv("ZERO_TEXID") : "0");
    plat_log("task 6.45 switches: upcopy %s (unset = 0; 1 = local copies and the uploads that overlap them stay in the upload skipping log)\n", getenv("ZERO_UPCOPY") ? getenv("ZERO_UPCOPY") : "0");
    plat_log("task 6.62 switches: gifskip %s (unset = 0; 1 = GIF tags of a dropped tick that hold only vertex kicks and latches are skipped)\n", getenv("ZERO_GIFSKIP") ? getenv("ZERO_GIFSKIP") : "0");
    plat_log("task 6.66 switches: dsrc %s (unset = 0; bit mask, with dskip=1 the GS packets of the chosen 2D sources are not emitted in a dropped tick: 1 HUD sheets, 2 font texture, 4 warp strips, 8 haze particles, 0x10 finder sheet), warpdiv %s (unset = 16; 8 = coarser ghost warp)\n", getenv("ZERO_DSRC") ? getenv("ZERO_DSRC") : "0", getenv("ZERO_WARPDIV") ? getenv("ZERO_WARPDIV") : "16");
    plat_log("task 6.74 switches: shadowrate %s (unset = 0; 1 = no shadows), skinrate %s (unset = 0; 2 = skinned vertices of girl and enemies recomputed every second shown frame, 3 = enemies only, 4 = girl only)\n", getenv("ZERO_SHADOWRATE") ? getenv("ZERO_SHADOWRATE") : "0", getenv("ZERO_SKINRATE") ? getenv("ZERO_SKINRATE") : "0");
    plat_log("task 6.95 switches: upsamp %s (unset = 1; 0 = the upload compares of a kept reference are repeated every tick after a HAL write; log: 'compares replaced by identity' rises)\n", getenv("ZERO_UPSAMP") ? getenv("ZERO_UPSAMP") : "1");
    plat_log("task 6.97 switches: rpfast %s (unset = 1; 0 = byte-at-a-time FNV for the retained-picture row hashes)\n", getenv("ZERO_RPFAST") ? getenv("ZERO_RPFAST") : "1");
    plat_log("task 6.98 switches: idfast %s (unset = 1; 0 = every texture packet parsed, 2 = remembered headers checked against the live ones)\n", getenv("ZERO_IDFAST") ? getenv("ZERO_IDFAST") : "1");
    plat_log("task 6.48 switches: copylazy %s (unset = 0; 1 with upcopy=1 = deferred local copies, the strips of the finder effect are not made while nothing reads them)\n", getenv("ZERO_COPYLAZY") ? getenv("ZERO_COPYLAZY") : "0");
    plat_log("task 6.21 switches: native %s, native_verify %s (unset = 0, 0)\n", getenv("ZERO_NATIVE") ? getenv("ZERO_NATIVE") : "0", getenv("ZERO_NATIVE_VERIFY") ? getenv("ZERO_NATIVE_VERIFY") : "0");
    plat_log("task 6.26 switches: stall %s (unset = 0; 1 = stall clocks), c3d_anchor %s (unset = 0; 1 = pace grid anchored on the previous target)\n", getenv("ZERO_STALL") ? getenv("ZERO_STALL") : "0", getenv("ZERO_C3D_ANCHOR") ? getenv("ZERO_C3D_ANCHOR") : "0");
    plat_log("task 6.28 switches: c3d_gov %s (unset = 0; 1 = option A governor, 2 = with builds skipped at 20 fps)\n", getenv("ZERO_C3D_GOV") ? getenv("ZERO_C3D_GOV") : "0");
    plat_log("task 6.27 switches: heartbeat %u (0 = off; every N intervals one line appended to sdmc:/zero/hb.txt), stackhw %s, skinsum %s, upskipmb %s (unset = 0, 0, 0, 24)\n", g_hb_every, getenv("ZERO_STACKHW") ? getenv("ZERO_STACKHW") : "0",
             getenv("ZERO_SKIN_SUM") ? getenv("ZERO_SKIN_SUM") : "0", getenv("ZERO_UPSKIP_MB") ? getenv("ZERO_UPSKIP_MB") : "24");
    plat_log("task 6.22 switches: mprof %s (unset = 0; 1 = model-path profile, 2 = every call timed)\n", getenv("ZERO_MPROF") ? getenv("ZERO_MPROF") : "0");
    plat_log("task 6.20 skip-draw (dev measurement): skipdraw %s, skipparity %s, skipfrom %s (unset = 0, 1, 0; mask 0 = off)\n", getenv("ZERO_SKIP_DRAW") ? getenv("ZERO_SKIP_DRAW") : "0", getenv("ZERO_SKIP_PARITY") ? getenv("ZERO_SKIP_PARITY") : "1",
             getenv("ZERO_SKIP_FROM") ? getenv("ZERO_SKIP_FROM") : "0");
    plat_log("render core selected (%s backend), upskip=%u, texture budget %u MiB\n",
#ifdef PORT_BK_C3D
             "c3d",
#else
             "null",
#endif
             (unsigned)gsmem_get_upskip(), (unsigned)(texcache_budget() >> 20));
}
#ifdef PORT_RENDER_TIMING
extern uint64_t rt_acc[8], rt_tk[5];
extern uint32_t rt_calls;
extern int rt_on;
/* task 6.27 diagnostic, key heartbeat=N (default 0 = off): every N intervals one line is appended to sdmc:/zero/hb.txt (fopen, write, fclose: the data is on the card when the process dies): interval, heap in use / arena / free
 * bytes, linear memory free, lowest linear and highest arena seen, skin arena counters. After a lost run the last line says how far the run came and what memory looked like. */
static unsigned g_hb_lin_min = 0xffffffffu, g_hb_arena_max;
extern uint64_t gfx_sk_cnt[16];
extern unsigned gfx_build_tick;
static void hb_write(uint32_t i)
{
    struct mallinfo mi = mallinfo();
    unsigned lin = (unsigned)linearSpaceFree();
    FILE *f;
    if (lin < g_hb_lin_min) g_hb_lin_min = lin;
    if ((unsigned)mi.arena > g_hb_arena_max) g_hb_arena_max = (unsigned)mi.arena;
    f = fopen(ZDIR "/hb.txt", "a");
    if (!f) return;
    fprintf(f, "interval %u build_tick %u heap_in_use_KiB %u arena_KiB %u arena_max_KiB %u free_blocks_KiB %u linear_free_KiB %u linear_min_KiB %u skin allocs %llu waits %llu refused %llu peak_KiB %llu late %llu\n",
            (unsigned)i, gfx_build_tick, (unsigned)(mi.uordblks / 1024), (unsigned)(mi.arena / 1024), g_hb_arena_max / 1024, (unsigned)(mi.fordblks / 1024), lin / 1024, g_hb_lin_min / 1024,
            (unsigned long long)gfx_sk_cnt[0], (unsigned long long)gfx_sk_cnt[3], (unsigned long long)gfx_sk_cnt[2], (unsigned long long)(gfx_sk_cnt[4] / 1024), (unsigned long long)gfx_sk_cnt[6]);
    fclose(f);
}
static void rt_sample(uint32_t i)        /* at the vsync that ends interval i */
{
    static const uint8_t ix[4] = { 4, 1, 2, 3 };     /* rt_acc slots of total, tex, vu, bk */
    static uint64_t la[4], lb[4];
    uint32_t k, tgt;
    g_rt_drawn[i] = (uint8_t)(render_drawing() != 0);
    tgt = g_rt_drawn[i] ? i : (i ? i - 1 : i);       /* the tick callback just before closed the previous frame (cost of that one) and opened this one */
    g_rt[0][i] = gfxq_mode == 1 ? (uint32_t)gfxq_pre_exec_us : (uint32_t)g_gfx_us[i];   /* task 6.5: with a render thread, the interval's work on that thread */
    for (k = 0; k < 4; k++) {
        uint64_t a = rt_tk[ix[k]], b = rt_acc[ix[k]] - a;
        g_rt[k][tgt] += (uint32_t)t2us(a - la[k]);
        if (k) g_rt[k][i] += (uint32_t)t2us(b - lb[k]);
        la[k] = a; lb[k] = b;
    }
    for (k = 0; k < GP_N - 1; k++) {                 /* task 6.3: HAL regions; GP_TICK is the tick callback only, the others are DMA time */
        static uint64_t lg[GP_N - 1];
        uint32_t t = (k == GP_TICK) ? tgt : i;
        if (g_gp[k]) g_gp[k][t] += (uint32_t)t2us(gp_acc[k] - lg[k]);
        lg[k] = gp_acc[k];
    }
    for (k = 0; k < 3; k++) {                        /* task 6.38 */
        static uint64_t lx[3];
        uint64_t v = bkq_stat_us ? bkq_stat_us((int)k) : 0;
        g_rx[k][i] = v > lx[k] ? (uint32_t)(v - lx[k]) : 0;
        lx[k] = v;
    }
    mp_tick_render(i, g_rt_drawn[i], g_rt[0][i]);        /* task 6.22 (no-op unless mprof) */
    if (i + 1 == g_ingame_from) { rt_snap(&g_rt_s0); g_cnt0 = gfx_cnt; }
    if (!(i & 7)) {
        struct mallinfo mi = mallinfo(); unsigned lf = (unsigned)linearSpaceFree();
        if ((unsigned)mi.uordblks > g_mem_peak) g_mem_peak = (unsigned)mi.uordblks;
        if ((unsigned)mi.arena > g_arena_max) g_arena_max = (unsigned)mi.arena;
        if (lf < g_lin_min) g_lin_min = lf;
    }
    if (g_hb_every && i % g_hb_every == 0) hb_write(i);
}
#endif

/* Game-thread time per 200 shown frames in play mode (same blocks as `bkq A`, up to the hand-off depth). The clock is read only when the thread really blocks
 * (a semaphore without a free count, the pacing sleep, a disc read), never per region. "Busy" is the rest of the wall time: it includes LightLock waits,
 * preemption and the movie player. */
enum { GW_SEM, GW_PACE, GW_IO, GW_N };
static uint64_t g_gw[GW_N];
static uint32_t g_gw_n[GW_N];
static int on_game(void) { return g_main_tls && getThreadLocalStorage() == g_main_tls; }
static void gw_add(int k, uint64_t t) { g_gw[k] += t; g_gw_n[k]++; }
static uint64_t gw_wait_clock(void) { return g_gw[GW_SEM] + g_gw[GW_IO]; }   /* task 7.19: blocked time of the game thread, read around MirrorDraw */
static void gw_emit(const char *l) { plat_log("%s", l); }
/* The gt_prof regions of the same block (gtprof=1, the default): no extra clock read, the running totals are only read here. Exclusive regions, so "sum" is the
 * wall time. The phases are inclusive (MirrorDraw holds the walk, the hand-off and the waits inside it). Called right after gt_tick closed the open region. */
static void gw_split(uint32_t f)
{
    static uint64_t la[GT_N], lp[GT_PH_N];
    static uint32_t lc;
    static int first = 1;
    static const char *const id[GT_N] = {
#define X(i, t) #i,
        GT_REGION_LIST(X)
#undef X
    };
    static const uint8_t ph[] = { GT_PH_MirrorDraw, GT_PH_DrawRoom, GT_PH_DrawFurniture, GT_PH_DrawGirl, GT_PH_DrawEnemy, GT_PH_gra3dDraw };
    static const char *const pn[] = { "MirrorDraw", "DrawRoom", "DrawFurniture", "DrawGirl", "DrawEnemy", "gra3dDraw" };
    char b[900];
    double sum = 0, k = f ? 1000.0 / SYSCLOCK / f : 0;
    int n = 0, i;
    if (!gt_on) return;
    if (f) {
        if (first) { first = 0; gt_report_cost(gw_emit, g_ticks); }
        for (i = 0; i < GT_N; i++) {
            double v = (double)(gt_acc[i] - la[i]) * k;
            sum += v;
            if (v >= 0.1 && n < (int)sizeof b - 40) n += snprintf(b + n, sizeof b - (size_t)n, " %s %.2f", id[i], v);
        }
        n += snprintf(b + n, sizeof b - (size_t)n, " |");
        for (i = 0; i < (int)(sizeof ph); i++) n += snprintf(b + n, sizeof b - (size_t)n, " %s %.2f", pn[i], (double)(gt_phacc[ph[i]] - lp[ph[i]]) * k);
        plat_log("game split: per shown frame ms: sum %.2f, hooks %.0f |%s\n", sum, (double)(gt_calls - lc) / f, b);
    }
    for (i = 0; i < GT_N; i++) la[i] = gt_acc[i];
    for (i = 0; i < GT_PH_N; i++) lp[i] = gt_phacc[i];
    lc = gt_calls;
}
static void gw_block(uint32_t frames)
{
    static uint64_t w0, l[GW_N];
    static uint32_t f0, n0, ln[GW_N];
    uint64_t now, wall, wait = 0;
    uint32_t k, f;
    double ms[GW_N];
    if (w0 && frames / 200u == f0 / 200u) return;
    { static int ml; if (!ml) { ml = 1; hal_mlog_enable(gw_wait_clock); } }   /* task 7.19 */
    now = ticks_now();
    if (w0 && frames > f0) {
        f = frames - f0; wall = now - w0;
        for (k = 0; k < GW_N; k++) { wait += g_gw[k] - l[k]; ms[k] = (double)(g_gw[k] - l[k]) * 1000.0 / SYSCLOCK / f; }
        plat_log("game: frames %u..%u: ticks %u..%u, per shown frame: wall %.2f ms, busy %.2f, waits: other threads %.2f (%ux), pacing %.2f (%ux), disc %.2f (%ux)\n",
                 (unsigned)f0 + 1u, (unsigned)frames, (unsigned)n0, (unsigned)g_ticks, (double)wall * 1000.0 / SYSCLOCK / f,
                 (double)(wall > wait ? wall - wait : 0) * 1000.0 / SYSCLOCK / f, ms[GW_SEM], (unsigned)(g_gw_n[GW_SEM] - ln[GW_SEM]),
                 ms[GW_PACE], (unsigned)(g_gw_n[GW_PACE] - ln[GW_PACE]), ms[GW_IO], (unsigned)(g_gw_n[GW_IO] - ln[GW_IO]));
        hal_mlog_flush((unsigned)f0 + 1u, (unsigned)frames, (unsigned)n0, (unsigned)g_ticks, SYSCLOCK);   /* task 7.19: the mirror: line, every block */
    }
    gw_split(w0 ? frames - f0 : 0);
    hal_mlog_flush(1, 0, 0, 0, 0);   /* task 7.19: new block (no line when the block was not printed) */
    w0 = now; f0 = frames; n0 = g_ticks;
    for (k = 0; k < GW_N; k++) { l[k] = g_gw[k]; ln[k] = g_gw_n[k]; }
}

/* task 6.5: 60 Hz pacing by the clock for the game thread while a render thread exists */
static void pace_soft(void)
{
    static uint64_t next;
    uint64_t now = ticks_now(), step = SYSCLOCK / 60;
    uint32_t sp = hal_evlag_speed_pm();     /* task 7.13: per mille; 0 = the old rule exactly. Set by the game thread itself (this thread) at the end of the previous tick */
    if (!next) next = now;
    if (sp) {                               /* an event scene is behind its voice stream: shorter slots, and no burst of more than 2 ticks to repay a late one (the speed stays <= cap) */
        step = step * 1000u / (1000u + sp);
        if (now > next && now - next > 2 * (SYSCLOCK / 60)) next = now - 2 * (SYSCLOCK / 60);
    }
    next += step;
    if (next > now) { svcSleepThread((s64)((next - now) * 1000000000ull / SYSCLOCK)); gw_add(GW_PACE, ticks_now() - now); }
    else if (now - next > SYSCLOCK / 10) next = now;
}

/* task 7.13 (read by hal/evlag.c at its first tick): 0 = off. Play mode without input= (a scripted route and the test and bench modes are untouched): 1 = measure and log, 2 = also catch up (key evcatch, default 1) */
int plat_evlag_mode(void)
{
    const char *e = getenv("ZERO_EVCATCH");
    if (g_mode != M_PLAY || g_input_set) return 0;
    return e && atoi(e) == 0 ? 1 : 2;
}

/* task 7.26 (read by hal/evlag.c at its first tick): key evstretch, default 0 */
int plat_evlag_stretch(void) { const char *e = getenv("ZERO_EVSTRETCH"); return e && atoi(e) != 0; }

/* Render thread, once per tick marker: when 0 before the marker is processed (the sample of the interval that ended), 1 after (a frame may have been presented) */
static uint32_t *g_present_t, *g_present_tick, g_npresent, g_last_drawn;     /* allocated when the render thread mode starts (not .bss: the heap pool) */
static void rt_tick_hook(uint32_t tick, int when)
{
    if (when == 0) {
        if (gfxq_mode != 1) return;                     /* single thread: only the present is noted (when 1) */
        if (g_fatal_at && g_fatal_on && tick >= g_fatal_at) {
            static int fired;
            if (!fired) { fired = 1; if (g_fatal_on == 2 && bkq_call) bkq_call(fatal_test); else fatal_test(); }
        }
        if (g_flush_req) { g_flush_req = 0; if (bkq_call) bkq_call(screen_flush_now); else screen_flush_now(); }   /* task 6.15: with the backend thread, the gsp calls are made by it */
#ifdef PORT_RENDER_TIMING
        if (g_rt[0] && tick >= 2 && tick - 2 < MAXT) rt_sample(tick - 2);
#endif
    } else {
        uint32_t fd = render_stats()->frames_drawn;
        if (fd != g_last_drawn) {
            g_last_drawn = fd;
            if (g_present_t && g_npresent < MAXT) { g_present_t[g_npresent] = (uint32_t)plat_time_us(); g_present_tick[g_npresent++] = tick; }
        }
    }
}
/* Not installed (gfxq_exit_hook): tearing citro3d down on the render thread right after the last present hung in Azahar (room test, c3d; inside bk_shutdown after
 * its summary line), where the single-thread order (plat_shutdown, after the bench report) never does. bk_shutdown therefore still runs from plat_shutdown on the
 * game thread, after the render thread has been joined: nothing runs concurrently. Cause not found. */

/* MEASUREMENT (task 7.31, only while gtprof is on): clock stamps around the parts of plat_vsync, one `vsync parts:` log line per 200 ticks (mean us per tick). The stamps
 * cost two clock reads per part; they change no game state. total = the whole call from t0 to the end (the PACE sleep inside it is its own region, listed as pace). */
enum { VP_FATAL, VP_MLOG, VP_GWBLK, VP_PACE, VP_PAD, VP_APT, VP_STATUS, VP_TOTAL, VP_N };
static uint64_t g_vp[VP_N];
#define VP(i, stmt) do { uint64_t _vp = gt_on ? ticks_now() : 0; stmt; if (gt_on) g_vp[i] += ticks_now() - _vp; } while (0)
static void vp_report(void)
{
    static const char *const nm[VP_N] = { "fatal_take", "mlog_tick", "gw_block", "pace", "pad_scan", "apt", "status", "total" };
    char b[256];
    int n = 0, i;
    for (i = 0; i < VP_N; i++) { n += snprintf(b + n, sizeof b - (size_t)n, " %s %.0f", nm[i], (double)t2us(g_vp[i]) / 200.0); g_vp[i] = 0; }
    plat_log("vsync parts (task 7.31, us per tick over 200 ticks):%s\n", b);
}

uint32_t plat_vsync(void)
{
    uint64_t t0;
    int gv;
    VP(VP_FATAL, fatal_take());
    if (g_ticks && g_ticks <= MAXT) gt_tick(g_ticks - 1);   /* task 6.18: the interval of this tick ends here */
    gv = gt_enter(GT_VSYNC);
    t0 = ticks_now();
    if (!g_t_start) { g_t_start = t0; g_t_last = t0; g_t_boot_done = t0; }
    if (g_ticks) {                                 /* interval ending now = work of tick g_ticks */
        if (g_ticks <= MAXT) {
            uint32_t i = g_ticks - 1;
            g_dt[i] = (uint32_t)(t0 - g_t_last);
            g_gfx_us[i] = (uint32_t)(hal_prof_gfx_us - g_gfx_last);
            g_io_us[i] = (uint32_t)(g_io_total_us - g_io_last);
            if (g_ho[0]) {                                 /* task 6.38: hand-off counters of this tick (game thread counters, read on the game thread) */
                static uint64_t lh[HO_N];
                uint64_t v[HO_N] = { gfxq_stats.dma_ops, gfxq_stats.dma_parts, gfxq_ho_cnt[0], gfxq_stats.copied_bytes, gfxq_stats.static_bytes, gfxq_stats.inplace_bytes, gfx_texid_cnt[4], gfx_native_cnt[10], gfxq_ho_cnt[1], gfxq_ho_cnt[2] };
                unsigned k;
                for (k = 0; k < HO_N; k++) { g_ho[k][i] = (uint32_t)(v[k] - lh[k]); lh[k] = v[k]; }
            }
            { uint64_t a = hal_prof_audio_us - g_au_last, io = g_io_in_audio_us - g_ioa_last; g_au_us[i] = (uint32_t)(a > io ? a - io : 0); }
#ifdef PORT_RENDER_TIMING
            if (g_rt[0] && gfxq_mode != 1) rt_sample(i);          /* thread mode: sampled by rt_tick_hook on the render thread */
#endif
        }
    }
    g_gfx_last = hal_prof_gfx_us; g_io_last = g_io_total_us; g_au_last = hal_prof_audio_us; g_ioa_last = g_io_in_audio_us; g_t_last = t0;
    fp_check("plat_vsync");
    if (g_mode == M_PLAY) {
        VP(VP_MLOG, hal_mlog_tick());   /* task 7.19 */
        VP(VP_GWBLK, gw_block(render_stats()->frames_drawn));
        /* Task 5.3: clock pacing in every play configuration. It sleeps only when the tick is early against the absolute 60 Hz schedule, so a wait the
         * backend already did (SYNCDRAW, c3d_pace) is not waited twice, and a late tick (slow game, slow renderer) is never delayed. With the render thread
         * the gsp events belong to it (vblank waits of two threads would steal each other's wakeups). */
        VP(VP_PACE, GT_CALL(PACE, pace_soft()));
        VP(VP_PAD, real_pad_scan());
        {   /* achieved tick rate, every 10 s: below 60 the game runs in slow motion (ticks are never skipped, audio gets underruns) */
            static uint64_t w0; static uint32_t n0, f0;
            uint64_t now = ticks_now();
            if (!w0) { w0 = now; n0 = g_ticks; f0 = render_stats()->frames_drawn; }
            else if (now - w0 >= 10 * SYSCLOCK) {
                double s = (double)(now - w0) / SYSCLOCK;
                plat_log("play: tick %u: %.1f ticks/s over %.1f s (60 = real time%s), frames drawn %.1f/s\n", (unsigned)g_ticks, (g_ticks - n0) / s, s,
                         (g_ticks - n0) / s < 58.0 ? "; SLOW MOTION" : "", (render_stats()->frames_drawn - f0) / s);
                w0 = now; n0 = g_ticks; f0 = render_stats()->frames_drawn;
            }
        }
    } else {
        hidScanInput();
        if ((hidKeysHeld() & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT)) req_exit("START+SELECT");
    }
    VP(VP_APT, apt_hook_refresh(); if (!apt_loop()) req_exit("the system (HOME menu: close software, power button, lid)"));
    if (g_quit && !g_rc && g_mode != M_PLAY) g_rc = 5;   /* stopped by START+SELECT or the system in a test / bench run (a user's exit from play mode is rc 0) */
    ++g_ticks;
    if (g_exit_at && g_ticks >= g_exit_at) req_exit("exit_at");
    if (g_fatal_at && g_fatal_on == 0 && g_ticks >= g_fatal_at) fatal_test();
    if (g_dump_at && !g_dump_fired && g_ticks >= g_dump_at) { g_dump_fired = 1; plat_log("dump: dump_at=%u reached: dump requested\n", (unsigned)g_dump_at); if (bk_c3d_dump_request) bk_c3d_dump_request(); }
    prof_tick(g_ticks);
    if ((g_ticks % (g_mode == M_PLAY ? 30u : 250u)) == 0) VP(VP_STATUS, status());
    if (g_ticks <= MAXT) g_vs_us[g_ticks - 1] = (uint32_t)t2us(ticks_now() - t0);
    if (gt_on) g_vp[VP_TOTAL] += ticks_now() - t0;
    gt_leave(gv);
    if (gt_on && g_ticks % 200 == 0) vp_report();
    return g_ticks;
}

/* task 7.2: the movie player's view of the platform. Skip (START) only in play mode / movietest: scripted runs stay deterministic. */
int32_t plat3ds_movie_poll(void)
{
    int32_t r = 0;
    fatal_take();
    real_pad_scan();
    if ((g_mode == M_PLAY || g_movietest[0]) && !(g_real_pad.buttons & 0x0008)) r |= 1;
    if (g_quit || !apt_loop()) r |= 2;
    return r;
}
int32_t plat3ds_movie_env(void)
{
    return (plat3ds_top_owned ? 1 : 0) | (g_rt_live ? 2 : 0);
}

int32_t plat_should_quit(void)
{
    if (g_quit) return 1;
    return g_frames && g_ticks >= g_frames;
}

const char *plat_trace_path(void) { return g_trace_path[0] ? g_trace_path : NULL; }
const char *plat_trace_hash_path(void) { return g_trace_hash_path; }
const char *plat_audio_hash_path(void) { return g_audio_hash_path; }

/* ---- pad ---- */
int32_t plat_pad_read(int32_t port, plat_pad_t *out)
{
    if (port != 0) return 0;
    if (g_mode == M_PLAY && !g_in_n) { *out = g_real_pad; return 1; }
    out->buttons = 0xffff; out->lx = out->ly = out->rx = out->ry = 0x80;
    while (g_in_cur < g_in_n && g_in[g_in_cur].tick <= g_ticks) g_in_cur++;
    if (g_in_cur) *out = g_in[g_in_cur - 1].pad;
    return 1;
}

/* ---- disc ---- */
#define MAX_DISC 64
static int g_disc_fd[MAX_DISC];
static int64_t g_disc_size[MAX_DISC];
static int g_disc_used[MAX_DISC];
static int64_t g_disc_pos[MAX_DISC];   /* avoid redundant lseek on sequential reads */

int32_t plat_disc_open(const char *disc_path)
{
    char full[512];
    int fd, i;
    struct stat st;
    if (!disc_path || strstr(disc_path, "..")) return -1;
    while (*disc_path == '/') disc_path++;
    if (snprintf(full, sizeof full, "%s/%s", g_disc_dir, disc_path) >= (int)sizeof full) return -1;
    fd = open(full, O_RDONLY);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    for (i = 0; i < MAX_DISC; i++) {
        if (!g_disc_used[i]) {
            g_disc_used[i] = 1; g_disc_fd[i] = fd; g_disc_size[i] = st.st_size; g_disc_pos[i] = 0;
            return i;
        }
    }
    close(fd);
    return -1;
}

int64_t plat_disc_size(int32_t h)
{
    return (h >= 0 && h < MAX_DISC && g_disc_used[h]) ? g_disc_size[h] : -1;
}

/* Reads go straight into the caller's buffer: the HAL asks for large runs (200 KB per IOP step), so a stdio
 * buffer would only add a copy. Files are < 2 GiB, so 32-bit lseek offsets suffice. */
extern int hal_snd_on_audio_thread(void);   /* hal.h, task 6.75 */
int32_t plat_disc_read(int32_t h, uint64_t offset, void *dst, uint32_t len)
{
    uint8_t *d = dst;
    uint32_t got = 0;
    uint64_t t0 = ticks_now();
    int aud = hal_snd_on_audio_thread();                 /* task 6.75: the audio thread has no game-thread profile stack */
    int gg = aud ? 0 : gt_enter(GT_IO);
    if (h < 0 || h >= MAX_DISC || !g_disc_used[h] || offset > 0x7fffffffull) { if (!aud) gt_leave(gg); return -1; }
    if (g_disc_pos[h] != (int64_t)offset) {
        if (lseek(g_disc_fd[h], (off_t)offset, SEEK_SET) < 0) { g_disc_pos[h] = -1; { if (!aud) gt_leave(gg); return -1; } }
    }
    while (got < len) {
        int n = read(g_disc_fd[h], d + got, len - got);
        if (n < 0) { g_disc_pos[h] = -1; { if (!aud) gt_leave(gg); return -1; } }
        if (n == 0) break;
        got += (uint32_t)n;
    }
    g_disc_pos[h] = (int64_t)offset + got;
    {
        uint32_t us = (uint32_t)t2us(ticks_now() - t0);
        g_io_total_us += us; g_io_bytes += got; g_io_calls++;
        if (on_game()) gw_add(GW_IO, ticks_now() - t0);
        if (hal_prof_audio_depth) g_io_in_audio_us += us;
        if (us > g_io_max_read_us) g_io_max_read_us = us;
    }
    if (!aud) gt_leave(gg);
    fp_check("plat_disc_read");
    return (int32_t)got;
}

void plat_disc_close(int32_t h)
{
    if (h >= 0 && h < MAX_DISC && g_disc_used[h]) { close(g_disc_fd[h]); g_disc_used[h] = 0; }
}

/* ---- saves: sdmc:/zero/save/<name>. sdmc rename() fails when the target exists, so replace = unlink + rename
 * (not atomic; a power loss between the two leaves the temp file behind, plat_save_read renames it back).
 * The temp name is ".tmp_<name>": no save name starts with '.', so it cannot collide with one. ---- */
static int save_path(char *out, size_t n, const char *name, const char *prefix)
{
    if (!name || !*name || strchr(name, '/') || name[0] == '.') return -1;
    return snprintf(out, n, ZDIR "/save/%s%s", prefix, name) >= (int)n ? -1 : 0;
}

int32_t plat_save_read(const char *name, void *dst, uint32_t max_len)
{
    char p[300], t[310];
    FILE *f;
    size_t n;
    if (save_path(p, sizeof p, name, "") || save_path(t, sizeof t, name, ".tmp_")) return -1;
    f = fopen(p, "rb");
    if (!f && !rename(t, p)) f = fopen(p, "rb");   /* cut between unlink and rename: only the complete temp file is left */
    if (!f) return -1;
    n = fread(dst, 1, max_len, f);
    fclose(f);
    return (int32_t)n;
}

int32_t plat_save_write(const char *name, const void *src, uint32_t len)
{
    char p[300], t[310];
    FILE *f;
    int ok;
    if (save_path(p, sizeof p, name, "") || save_path(t, sizeof t, name, ".tmp_")) return -1;
    f = fopen(t, "wb");
    if (!f) return -1;
    ok = fwrite(src, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    if (ok) { unlink(p); ok = rename(t, p) == 0; }
    if (!ok) { unlink(t); return -1; }
    return (int32_t)len;
}

int32_t plat_save_delete(const char *name)
{
    char p[300];
    if (save_path(p, sizeof p, name, "")) return -1;
    return unlink(p) ? -1 : 0;
}

/* ---- task 6.5: threads (the HAL's render thread) ----
 * Core: New 3DS application threads can use cores 0 and 2 always; core 3 and the system core 1 need the exheader / APT_SetAppCpuTimeLimit
 * (libctru thread.h: "Processor #2 is New3DS exclusive. Normal applications can create threads on this core if the exheader kernel flags bitmask has 0x2000 set";
 * "Processes in the BASE memory region can always create threads on processors #2 and #3"). A 3dsx started from the Homebrew Launcher runs in the application region
 * with Luma3DS's patched exheader, where cores 2 and 3 are usable; core 2 is the default, rcore=3 is the alternative, rcore=1 enables APT_SetAppCpuTimeLimit(30).
 * Priority: the main thread's (svcGetThreadPriority): both threads run on different cores, so no priority inversion between them; the audio thread of a later
 * task should use a higher priority (lower number) on the game's core. Stack 256 KiB (the render core keeps about 20 KiB of locals at its deepest). */
typedef struct { Thread t; int rt; } plat_thr;   /* rt: the render thread (task 6.75: joining another thread, e.g. the audio thread, must not clear g_rt_live) */
/* task 6.15: the backend thread (bkq.c) is created with an explicit core; it is not the render thread (g_rt_live stays as it is) */
plat_thread_t plat_thread_create_on_prio(void (*entry)(void *), void *arg, uint32_t stack_bytes, int core, int prio_up)
{
    plat_thr *h = calloc(1, sizeof *h);
    s32 prio = 0x30;
    if (!h) return NULL;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio_up) { s32 np = prio - prio_up; prio = np < 0x18 ? 0x18 : np > 0x3f ? 0x3f : np; }     /* task 6.71: prio_up > 0 = more urgent than the game thread's priority (the backend thread has that one): the worker runs as soon as it is woken; < 0 = less urgent */
    if (core == 1) { Result r = APT_SetAppCpuTimeLimit(30); plat_log("thread: APT_SetAppCpuTimeLimit(30) -> 0x%08lx\n", (unsigned long)r); }
    h->t = threadCreate((ThreadFunc)entry, arg, stack_bytes ? stack_bytes : 256u * 1024u, prio, core, false);
    if (!h->t) { plat_log("thread: threadCreate failed for core %d (priority 0x%x)\n", core, (unsigned)prio); free(h); return NULL; }
    plat_log("thread: created on core %d, priority 0x%x, stack %u KiB\n", core, (unsigned)prio, (unsigned)((stack_bytes ? stack_bytes : 256u * 1024u) / 1024));
    return h;
}
plat_thread_t plat_thread_create_on(void (*entry)(void *), void *arg, uint32_t stack_bytes, int core)
{
    plat_thr *h = calloc(1, sizeof *h);
    s32 prio = 0x30;
    if (!h) return NULL;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (core == 1) { Result r = APT_SetAppCpuTimeLimit(30); plat_log("thread: APT_SetAppCpuTimeLimit(30) -> 0x%08lx\n", (unsigned long)r); }   /* task 6.36: core 1 is the system core */
    h->t = threadCreate((ThreadFunc)entry, arg, stack_bytes ? stack_bytes : 256u * 1024u, prio, core, false);
    if (!h->t) { plat_log("thread: threadCreate failed for core %d (priority 0x%x)\n", core, (unsigned)prio); free(h); return NULL; }
    plat_log("thread: created on core %d, priority 0x%x, stack %u KiB\n", core, (unsigned)prio, (unsigned)((stack_bytes ? stack_bytes : 256u * 1024u) / 1024));
    return h;
}
plat_thread_t plat_thread_create(void (*entry)(void *), void *arg, uint32_t stack_bytes)
{
    plat_thr *h = calloc(1, sizeof *h);
    s32 prio = 0x30;
    if (!h) return NULL;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (g_rcore == 1) { Result r = APT_SetAppCpuTimeLimit(30); plat_log("rthread: APT_SetAppCpuTimeLimit(30) -> 0x%08lx\n", (unsigned long)r); }
    h->t = threadCreate((ThreadFunc)entry, arg, stack_bytes ? stack_bytes : 256u * 1024u, prio, g_rcore, false);
    if (!h->t) { plat_log("rthread: threadCreate failed for core %d (priority 0x%x); try rcore=3 or rcore=0\n", g_rcore, (unsigned)prio); free(h); return NULL; }
    g_rt_live = 1; h->rt = 1;
    plat_log("rthread: render thread created on core %d, priority 0x%x, stack %u KiB\n", g_rcore, (unsigned)prio, (unsigned)((stack_bytes ? stack_bytes : 256u * 1024u) / 1024));
    return h;
}
void plat_thread_join(plat_thread_t t)
{
    plat_thr *h = t;
    if (!h) return;
    threadJoin(h->t, U64_MAX);
    threadFree(h->t);
    if (h->rt) g_rt_live = 0;
    free(h);
}
int plat_thread_join_ms(plat_thread_t t, uint32_t ms)
{
    plat_thr *h = t;
    if (!h) return 0;
    if (R_FAILED(threadJoin(h->t, (u64)ms * 1000000ull))) return -1;
    threadFree(h->t);
    if (h->rt) g_rt_live = 0;
    free(h);
    return 0;
}
plat_sem_t plat_sem_create(uint32_t initial)
{
    LightSemaphore *s = malloc(sizeof *s);
    if (!s) return NULL;
    LightSemaphore_Init(s, (s16)initial, 1024);
    return s;
}
void plat_sem_wait(plat_sem_t s)
{
    uint64_t t0;
    if (!on_game()) { LightSemaphore_Acquire((LightSemaphore *)s, 1); return; }
    if (LightSemaphore_TryAcquire((LightSemaphore *)s, 1) == 0) return;
    t0 = ticks_now();
    __atomic_store_n(&g_main_wait, (LightSemaphore *)s, __ATOMIC_SEQ_CST);   /* published before the check: the failing thread sets g_fatal_req, then reads this */
    fatal_take();
    LightSemaphore_Acquire((LightSemaphore *)s, 1);
    __atomic_store_n(&g_main_wait, NULL, __ATOMIC_SEQ_CST);
    fatal_take();
    gw_add(GW_SEM, ticks_now() - t0);
}
void plat_sem_post(plat_sem_t s) { LightSemaphore_Release((LightSemaphore *)s, 1); }
int plat_sem_wait_ms(plat_sem_t s, uint32_t ms)    /* task 8.6: LightSemaphore has no timeout: poll, 0.2 ms apart (shutdown paths only) */
{
    uint32_t n;
    for (n = 0; n <= ms * 5u; n++) {
        if (LightSemaphore_TryAcquire((LightSemaphore *)s, 1) == 0) return 0;
        if (on_game()) fatal_take();
        svcSleepThread(200000);
    }
    return -1;
}
void plat_sleep_us(uint32_t us) { svcSleepThread((s64)us * 1000); }
int plat_cpu_core(void) { return (int)svcGetProcessorID(); }

/* ---- coroutines: hand-written context switch ----
 * Chosen over libctru threads: a cooperative switch is ~25 instructions and needs no kernel thread, no
 * synchronisation objects and no per-thread FPSCR (the FP mode set by hal_fp_init() must be the same in every
 * context). Saves r4-r11, lr and d8-d15 (the callee-saved set of the AAPCS hard-float ABI); FPSCR is not switched,
 * it is global to the one kernel thread that runs all coroutines. */
extern void plat3ds_coro_swap(void **save_sp, void *new_sp);
extern void plat3ds_coro_start(void);
__asm__(
    ".text\n.arm\n.align 2\n"
    ".global plat3ds_coro_swap\n.type plat3ds_coro_swap, %function\n"
    "plat3ds_coro_swap:\n"
    "    push {r4-r11, lr}\n"
    "    vpush {d8-d15}\n"
    "    str sp, [r0]\n"
    "    mov sp, r1\n"
    "    vpop {d8-d15}\n"
    "    pop {r4-r11, pc}\n"
    ".global plat3ds_coro_start\n.type plat3ds_coro_start, %function\n"
    "plat3ds_coro_start:\n"          /* r4 = entry, r5 = arg (restored by the pops above) */
    "    mov r0, r5\n"
    "    blx r4\n"
    "    bkpt #0\n");

typedef struct co { void *sp; void *stack; uint32_t size; } co_t;
static co_t *g_co_list[16];
static uint32_t g_co_peak_max, g_co_count;
static co_t g_main_co;
static co_t *g_cur = &g_main_co;

plat_coro_t plat_coro_main(void) { return &g_main_co; }

plat_coro_t plat_coro_create(void (*entry)(void *), void *arg, uint32_t stack_bytes)
{
    co_t *c = calloc(1, sizeof *c);
    uint32_t *top, *sp;
    if (!c) plat_fatal("out of memory (coroutine)");
    c->stack = memalign(8, stack_bytes);
    if (!c->stack) plat_fatal("out of memory (coroutine stack, %u bytes)", (unsigned)stack_bytes);
    c->size = stack_bytes;
    { uint32_t *q; for (q = c->stack; q < (uint32_t *)((uint8_t *)c->stack + stack_bytes); q++) *q = PAINT; }
    { unsigned i; for (i = 0; i < 16; i++) if (!g_co_list[i]) { g_co_list[i] = c; break; } }
    g_co_count++;
    top = (uint32_t *)(((uintptr_t)c->stack + stack_bytes) & ~7u);
    sp = top - 25;                           /* d8-d15 (16 words), r4-r11 (8), pc (1) */
    memset(sp, 0, 25 * 4);
    sp[16] = (uint32_t)(uintptr_t)entry;     /* r4 */
    sp[17] = (uint32_t)(uintptr_t)arg;       /* r5 */
    sp[24] = (uint32_t)(uintptr_t)plat3ds_coro_start;
    c->sp = sp;
    return c;
}

void plat_coro_switch(plat_coro_t to)
{
    co_t *from = g_cur, *t = to;
    if (from == t) return;
    g_cur = t;
    plat3ds_coro_swap(&from->sp, t->sp);
}

void plat_coro_destroy(plat_coro_t co)
{
    co_t *c = co;
    if (!c || c == &g_main_co || c == g_cur) return;
    { unsigned i; uint32_t u = paint_peak(c->stack, (uint32_t *)((uint8_t *)c->stack + c->size));
      if (u > g_co_peak_max) g_co_peak_max = u;
      for (i = 0; i < 16; i++) if (g_co_list[i] == c) g_co_list[i] = NULL; }
    free(c->stack);
    free(c);
}

/* SD read throughput by request size (bench mode, before the game starts): sequential 8 MiB reads at different chunk sizes from
 * different parts of IMG_BD.BIN (so no run re-reads what the previous one cached), plus 200 random 2 KiB reads for latency. */
static char g_iob[600];
static void iob(const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    plat_log("%s", b);
    strncat(g_iob, b, sizeof g_iob - strlen(g_iob) - 1);
}

static void io_bench(void)
{
    static const uint32_t chunks[] = { 4096, 32768, 204800, 1048576 };
    int h = plat_disc_open("IMG_BD.BIN");
    uint8_t *buf = malloc(1048576);
    unsigned i;
    uint64_t save_us = g_io_total_us, save_b = g_io_bytes, save_c = g_io_calls;
    uint32_t save_max = g_io_max_read_us;
    if (h < 0 || !buf) { plat_log("io bench: cannot run (IMG_BD.BIN missing?)\n"); free(buf); return; }
    for (i = 0; i < sizeof chunks / sizeof chunks[0]; i++) {
        uint64_t off = (uint64_t)(i + 1) * 64u * 1048576u, t0 = ticks_now();
        uint32_t done = 0;
        while (done < 8u * 1048576u) {
            if (plat_disc_read(h, off + done, buf, chunks[i]) != (int32_t)chunks[i]) break;
            done += chunks[i];
        }
        {
            uint64_t us = t2us(ticks_now() - t0);
            iob("io bench: sequential %7u-byte reads: %u KiB in %u ms = %.2f MB/s\n", (unsigned)chunks[i], (unsigned)(done / 1024),
                     (unsigned)(us / 1000), us ? (double)done / (double)us : 0.0);
        }
    }
    {
        uint64_t t0 = ticks_now(), x = 12345;
        unsigned n;
        for (n = 0; n < 200; n++) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            plat_disc_read(h, ((x >> 33) % (1000u * 1048576u)) & ~2047ull, buf, 2048);
        }
        iob("io bench: 200 random 2048-byte reads: %.2f ms each\n", (double)t2us(ticks_now() - t0) / 200.0 / 1000.0);
    }
    plat_disc_close(h);
    free(buf);
    g_io_total_us = save_us; g_io_bytes = save_b; g_io_calls = save_c; g_io_max_read_us = save_max;
}

/* ---- bench report ---- */
static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void stat3(FILE *bf, const char *name, uint32_t *v, uint32_t m, double *avg_out)
{
    uint64_t sum = 0;
    uint32_t i;
    char line[200];
    qsort(v, m, sizeof *v, cmp_u32);
    for (i = 0; i < m; i++) sum += v[i];
    if (avg_out) *avg_out = (double)sum / m / 1000.0;
    snprintf(line, sizeof line, "  %-26s avg %8.3f  p50 %8.3f  p95 %8.3f  p99 %8.3f  max %8.3f ms\n", name, (double)sum / m / 1000.0,
             v[m / 2] / 1000.0, v[(m * 95) / 100] / 1000.0, v[(m * 99) / 100] / 1000.0, v[m - 1] / 1000.0);
    fputs(line, stdout);
    if (g_log) fputs(line, g_log);
    if (bf) fputs(line, bf);
    mirror(line);
}

/* task 2.4a: the render front end per tick, drawn and dropped ticks apart, then per-drawn-frame counters */
static void rt_report(FILE *b, uint32_t from, uint32_t n)
{
    static const char *const nm[5] = { "gfx total (a)", "  parse + GS model (b)", "  texture cache (c)", "  VU1 HLE + batching (d)", "  backend calls (e)" };
    uint32_t *v[5], cls, i, k, cnt;
    char line[900];
#define RL(...) do { snprintf(line, sizeof line, __VA_ARGS__); fputs(line, stdout); if (g_log) fputs(line, g_log); if (b) fputs(line, b); mirror(line); } while (0)
    for (k = 0; k < 5; k++) v[k] = malloc(n * sizeof **v);
    for (k = 0; k < 5; k++) if (!v[k]) { for (i = 0; i < 5; i++) free(v[i]); return; }
    for (cls = 1; cls <= 1; cls--) {
        for (i = 0, cnt = 0; i + 1 < n; i++) {
            uint32_t t = g_rt[0][i], o = g_rt[1][i] + g_rt[2][i] + g_rt[3][i];
            if (i + 1 < from || g_rt_drawn[i] != cls) continue;
            v[0][cnt] = t; v[1][cnt] = t > o ? t - o : 0; v[2][cnt] = g_rt[1][i]; v[3][cnt] = g_rt[2][i]; v[4][cnt] = g_rt[3][i];
            cnt++;
        }
        RL("render front end, %s ticks (%u in-game ticks; drawn = primitives of this tick are drawn):\n", cls ? "DRAWN" : "DROPPED", (unsigned)cnt);
        if (cnt) for (k = 0; k < 5; k++) stat3(b, nm[k], v[k], cnt, NULL);
        if (cnt) {                                       /* task 6.3: what (b) is made of */
            static const char *const gn[GP_N - 1] = { "chain walk (tags, parts, free)", "trace hash fold (dma records)", "VIF1 decode, UNPACK, MSCAL dispatch",
                                                      "GIF tags, registers, reg/vertex callbacks", "IMAGE data: upload handling", "other sink calls (image, xfer)", "tick end (rotation compare, trace line)" };
            double sum[GP_N - 1] = { 0 }, cde = 0, all = 0;
            for (i = 0; i + 1 < n; i++) {
                if (i + 1 < from || g_rt_drawn[i] != cls) continue;
                for (k = 0; k < GP_N - 1; k++) sum[k] += g_gp[k] ? g_gp[k][i] : 0;
                cde += g_rt[1][i] + g_rt[2][i] + g_rt[3][i];
            }
            RL("  (b) sub-stages, avg ms per tick (HAL clock regions, exclusive of each other, each INCLUDING the (c)(d)(e) time that ran inside it):\n");
            for (k = 0; k < GP_N - 1; k++) { RL("    %-46s %8.3f\n", gn[k], sum[k] / cnt / 1000.0); all += sum[k]; }
            RL("    %-46s %8.3f\n", "sum of the regions", all / cnt / 1000.0);
            RL("    %-46s %8.3f\n", "(c)+(d)+(e) inside them", cde / cnt / 1000.0);
            RL("    %-46s %8.3f\n", "regions minus (c)(d)(e)  vs  (b) above", (all - cde) / cnt / 1000.0);
        }
        if (!cls) break;
    }
    for (k = 0; k < 5; k++) free(v[k]);
    {
        const RenderStats *rs = render_stats();
        const TexStats *ts = texcache_stats();
        GsUpStats us;
        uint32_t s1[6], fr;
        double upct;
        rt_snap(s1);
        fr = s1[0] - g_rt_s0.frames;
        gsmem_upskip_stats(&us);
        upct = us.bytes ? 100.0 * (double)us.skipped_bytes / (double)us.bytes : 0.0;
        RL("per drawn frame (in-game, %u frames): draw calls %.1f, triangles %.1f", (unsigned)fr, fr ? (double)(s1[1] - g_rt_s0.draws) / fr : 0.0,
           fr ? (double)(s1[2] - g_rt_s0.tris) / fr : 0.0);
#ifdef PORT_BK_NULL
        RL(", vertices %.1f (max draws %u, max vertices %u)", fr ? (double)(s1[3] - g_rt_s0.verts) / fr : 0.0, (unsigned)bk_null_stats.max_frame_draws,
           (unsigned)bk_null_stats.max_frame_verts);
#endif
        RL(", texture conversions %.2f (creates %.2f)\n", fr ? (double)(s1[4] - g_rt_s0.conv) / fr : 0.0, fr ? (double)(s1[5] - g_rt_s0.creates) / fr : 0.0);
        RL("texture cache: peak %u KiB (%u KiB with the retired ones), budget %u MiB, %u lookups, %u hits, %u converts, %u evictions (%u reconverted), %u over-budget, %u refused; upload skipping (mode %u): %.1f%% of %llu upload bytes skipped\n",
           (unsigned)(ts->bytes_peak / 1024), (unsigned)(ts->bytes_peak_all / 1024), (unsigned)(texcache_budget() >> 20), (unsigned)ts->lookups, (unsigned)ts->hits, (unsigned)ts->converts,
           (unsigned)ts->evictions, (unsigned)ts->reconverts, (unsigned)ts->over_budget, (unsigned)ts->refused, (unsigned)gsmem_get_upskip(), upct, (unsigned long long)us.bytes);
        RL("render totals: frames drawn %u, dropped %u, draws %u, tris %u, dropped prims %u\n", (unsigned)rs->frames_drawn, (unsigned)rs->frames_dropped,
           (unsigned)rs->draws, (unsigned)rs->tris, (unsigned)rs->dropped_prims);
        {   /* task 6.3: work counters, per in-game tick */
            const GfxCnt *c = &gfx_cnt, *z = &g_cnt0;
            double nt = n > from ? (double)(n - from) : 1.0;
#define D(f) ((double)(c->f - z->f) / nt)
            RL("work per in-game tick (counters, %u ticks): DMA %.1f calls, %.0f tags, %.0f parts, %.0f KB referenced; copied into a flat buffer %.0f KB (+ realloc moves %.0f KB); trace hash fold %.0f KB\n",
               (unsigned)nt, D(dma_calls), D(dma_tags), D(dma_segs), D(dma_bytes) / 1024, D(flat_bytes) / 1024, D(flat_realloc_bytes) / 1024, D(trace_bytes) / 1024);
            RL("  VIF1: %.0f codes, %.0f UNPACKs, %.0f MSCALs, DIRECT %.0f KB | GIF: %.0f tags, %.0f qwords of registers, %.0f register writes, %.0f IMAGE qwords\n",
               D(vif_codes), D(vif_unpacks), D(vif_mscals), D(vif_direct_bytes) / 1024, D(gif_tags), D(gif_qw_regs), D(gif_regs), D(gif_img_qw));
            RL("  uploads: %.1f (%.0f KB); copied into an upload buffer %.0f KB (malloc'ed %.0f KB); sample compared %.0f KB, fully compared %.0f KB (each against a stored copy: read twice); written into the model %.0f KB\n",
               D(up_n), D(up_bytes) / 1024, D(up_copy_bytes) / 1024, D(up_malloc_bytes) / 1024, D(up_sample_bytes) / 1024, D(up_full_cmp_bytes) / 1024, D(up_write_bytes) / 1024);
            RL("  sink calls: reg %.0f, vertex %.1f, image %.1f, xfer %.1f, event %.1f, mscal %.0f, unpack %.0f, mpg %.1f, dma %.1f, gspriv %.1f, tick %.1f | texture sampling of the model: %.1f KB hashed, %.0f pixels unswizzled\n",
               D(s_reg), D(s_vertex), D(s_image), D(s_xfer), D(s_event), D(s_mscal), D(s_unpack), D(s_mpg), D(s_dma), D(s_gspriv), D(s_tick), D(tex_hash_bytes) / 1024, D(tex_read_px));
            RL("  bytes touched by the HAL per tick: copied %.0f KB + compared %.0f KB x2 + hashed %.0f KB + written to the model %.0f KB\n",
               (D(flat_bytes) + D(flat_realloc_bytes) + D(up_copy_bytes)) / 1024, (D(up_sample_bytes) + D(up_full_cmp_bytes)) / 1024, D(trace_bytes) / 1024, D(up_write_bytes) / 1024);
#undef D
        }
#ifdef PORT_BK_NULL
        RL("null backend: %u draws, %u vertices, %u texture creates (%llu KiB), %u updates (vertices = indices of 2D draws + vertices of 3D draws)\n",
           (unsigned)bk_null_stats.draws, (unsigned)bk_null_stats.verts, (unsigned)bk_null_stats.tex_creates, (unsigned long long)(bk_null_stats.tex_bytes / 1024),
           (unsigned)bk_null_stats.tex_updates);
#endif
    }
#ifdef PORT_RENDER_TIMING
    {   /* the hooks cost something: price one clock read and say how many the run made */
        uint64_t t0 = ticks_now(), t1, s = 0;
        unsigned j;
        double rd;
        for (j = 0; j < 1000; j++) s += ticks_now();
        t1 = ticks_now();
        rd = (double)t2us(t1 - t0) / 1000.0;
        if (!rt_on) RL("timing hooks: off (play mode without gtprof)\n"); else
        RL("timing hooks: %u hook calls (%.1f per tick), one clock read %.2f us => about %.3f ms per tick of hook overhead inside the numbers above%s\n",
           (unsigned)rt_calls, g_ticks ? (double)rt_calls / g_ticks : 0.0, rd, g_ticks ? (double)rt_calls * 2.0 * rd / 1000.0 / g_ticks : 0.0, s ? "" : "!");
        RL("HAL region hooks (task 6.3): %u calls (%.1f per tick) => about %.3f ms per tick, spread over the regions (each call is one clock read)\n",
           (unsigned)gp_calls, g_ticks ? (double)gp_calls / g_ticks : 0.0, g_ticks ? (double)gp_calls * rd / 1000.0 / g_ticks : 0.0);
    }
#endif
    {
        unsigned now = (unsigned)mallinfo().uordblks;
        if (now > g_mem_peak) g_mem_peak = now;
        RL("memory: heap in use grew by at most %u KiB after the render sink was selected (render core + null backend buffers + gfx HAL buffers, sampled every 8 ticks); end: %u KiB\n",
           (unsigned)((g_mem_peak > g_mem_base ? g_mem_peak - g_mem_base : 0) / 1024), (unsigned)((now > g_mem_base ? now - g_mem_base : 0) / 1024));
        {   /* task 6.52: the heap budget at the end and at its worst sampled point, and the upload allocations that failed (each one voids upload skipping for a tick) */
            unsigned v[5];
            GsUpStats us2;
            plat_heap_state(v);
            gsmem_upskip_stats(&us2);
            RL("memory (task 6.52): heap area %u KiB; end: in use %u KiB, free blocks %u KiB, largest free block %u KiB, linear free %u KiB; worst of the run (sampled every 8 ticks): in use %u KiB (= %u KiB of the area free), arena %u KiB, linear free %u KiB\n",
               v[0], v[1], v[2], v[3], v[4], g_mem_peak / 1024, v[0] - g_mem_peak / 1024, g_arena_max / 1024, g_lin_min == 0xffffffffu ? v[4] : g_lin_min / 1024);
            { char ab[300]; hal_alloc_line(ab, sizeof ab); RL("%s", ab); }
            { unsigned q[5]; up_pool_state(q); RL("upload arena (task 6.82): %u KiB, peak live %u KiB, end live %u KiB, largest free %u KiB, %u asks fell back to malloc\n", q[0], q[2], q[1], q[3], q[4]); }   /* task 6.58: all run-time allocation failures with a degraded path, one counter set (hal/allocfail.c) */
            RL("upload allocation failures (task 6.52): %u failed, %llu bytes asked for, first at tick %u, last at tick %u (0 = every upload copy was made)\n", (unsigned)us2.oom_n, (unsigned long long)us2.oom_bytes,
               (unsigned)us2.oom_first_tick, (unsigned)us2.oom_last_tick);
        }
    }
#undef RL
}

/* task 6.18: the game-thread split goes to the console, the log, bench.log and the PC mirror like the other bench lines */
static FILE *g_gt_b;
static void gt_emit(const char *l) { fputs(l, stdout); if (g_log) fputs(l, g_log); if (g_gt_b) fputs(l, g_gt_b); mirror(l); }
static void gt_ranges(FILE *b, uint32_t ticks)
{
    static const uint32_t rg[5][2] = { { 1300, 2400 }, { 2500, 3000 }, { 3700, 4400 }, { 4500, 5100 }, { 5200, 6000 } };
    char lab[40];
    unsigned k;
    g_gt_b = b;
    gt_report_cost(gt_emit, ticks);
    mp_report(gt_emit); SP_REPORT();                      /* task 6.22: model-path profile (nothing unless mprof=1) */
    st_report(gt_emit);                                   /* task 6.26: stall table (one line when off) */
    tc_report();                                          /* task 6.73: nothing unless tickclock=1 */
    for (k = 0; k < 5; k++) {
        snprintf(lab, sizeof lab, "ticks %u-%u", (unsigned)rg[k][0], (unsigned)rg[k][1]);
        gt_report(gt_emit, rg[k][0], rg[k][1] < ticks - 1 ? rg[k][1] : ticks - 1, lab);   /* a shorter run: what exists of the range */
    }
    if (g_ingame_from < 1300 || ticks < 1300) gt_report(gt_emit, g_ingame_from, ticks - 1, "whole in-game window");
    g_gt_b = NULL;
}

/* task 6.5: both threads of the render-thread mode; per in-game tick (index = the tick marker's tick) */
static void rthread_report(FILE *b, uint32_t from, uint32_t n)
{
    uint32_t *v = malloc((n + 1) * sizeof *v), *w = malloc((n + 1) * sizeof *w), m, i, k;
    char line[400];
    double avg;
    static const char *const nm[4] = { "game: wait for a free record", "game: copy parts for the hand-off", "render thread: busy", "render thread: waiting for work" };
    uint32_t *src[4] = { gfxq_stats.g_wait_us, gfxq_stats.g_copy_us, gfxq_stats.r_exec_us, gfxq_stats.r_idle_us };
#define TL(...) do { snprintf(line, sizeof line, __VA_ARGS__); fputs(line, stdout); if (g_log) fputs(line, g_log); if (b) fputs(line, b); mirror(line); } while (0)
    if (!v || !w) { free(v); free(w); return; }
    TL("render thread mode (task 6.5): core %d, %llu DMA transfers, %llu parts, copied for the hand-off %.1f KB per tick (all ticks, largest tick %.1f KB, %llu full waits: HAL drains and oversize transfers), GS readbacks answered at once %llu, waited for %llu (%.1f ms)\n",
       g_rcore, (unsigned long long)gfxq_stats.dma_ops, (unsigned long long)gfxq_stats.dma_parts,
       g_ticks ? (double)gfxq_stats.copied_bytes / 1024.0 / g_ticks : 0.0, (double)gfxq_stats.copied_max / 1024.0, (unsigned long long)gfxq_stats.arena_flushes, (unsigned long long)gfxq_stats.readbacks_async, (unsigned long long)gfxq_stats.readbacks,
       (double)gfxq_stats.rb_wait_total / 1000.0);
    TL("render thread copy rule (task 6.11): image payload read in place %.1f KB per tick, classifier lost sync %llu transfers, %llu parts flagged in place that were not image data, %llu HAL writes drained the queue\n",
       g_ticks ? (double)gfxq_stats.inplace_bytes / 1024.0 / g_ticks : 0.0, (unsigned long long)gfxq_stats.class_lost, (unsigned long long)gfxq_stats.class_bad, (unsigned long long)gfxq_stats.drains);
    TL("render thread hand-off (task 6.14): static model data read in place %.1f KB per tick, ring %u KiB (high-water %.1f KiB), %llu waits for ring space, %llu transfers bigger than the ring\n",
       g_ticks ? (double)gfxq_stats.static_bytes / 1024.0 / g_ticks : 0.0, (unsigned)(gfxq_stats.ring_size / 1024), (double)gfxq_stats.ring_hw / 1024.0, (unsigned long long)gfxq_stats.ring_waits, (unsigned long long)gfxq_stats.oversize);
    for (k = 0; k < 4; k++) {
        if (!src[k]) continue;
        for (i = from, m = 0; i < n; i++) v[m++] = src[k][i];
        if (m) stat3(b, nm[k], v, m, &avg);
    }
    TL("  totals over the run: game waited %.1f ms for a free record, %.1f ms for readbacks, %.1f ms copying; render thread busy %.1f ms, idle %.1f ms (%.1f %% busy)\n",
       (double)gfxq_stats.g_wait_total / 1000.0, (double)gfxq_stats.rb_wait_total / 1000.0, (double)gfxq_stats.g_copy_total / 1000.0, (double)gfxq_stats.r_exec_total / 1000.0,
       (double)gfxq_stats.r_idle_total / 1000.0, 100.0 * (double)gfxq_stats.r_exec_total / (double)(gfxq_stats.r_exec_total + gfxq_stats.r_idle_total + 1));
#undef TL
    free(v); free(w);
}

/* all modes: milliseconds between presented frames (render sink drawing every second tick: about 33.3 ms at full speed) over the in-game ticks */
static void period_report(FILE *b, uint32_t from)
{
    uint32_t *w = malloc((g_npresent + 1) * sizeof *w), m = 0, i;
    double avg;
    char line[200];
    if (!w) return;
    for (i = 1; i < g_npresent; i++)
        if (g_present_tick[i - 1] >= from) w[m++] = g_present_t[i] - g_present_t[i - 1];
    if (m) {
        stat3(b, "frame period (presents)", w, m, &avg);
        snprintf(line, sizeof line, "  frame period: %u presents, %.2f fps average (%s)\n", (unsigned)m + 1, avg > 0 ? 1000.0 / avg : 0.0, gfxq_mode == 1 ? "render thread" : "single thread");
    } else
        snprintf(line, sizeof line, "  frame period: no presents recorded in the in-game window\n");
    fputs(line, stdout); if (g_log) fputs(line, g_log); if (b) fputs(line, b); mirror(line);
    free(w);
}

extern const char *bk_c3d_wait_report(void) __attribute__((weak));     /* bk_c3d.c only */
static void bench_report(void)
{
    uint32_t n = g_ticks < MAXT ? g_ticks : MAXT, i, from = g_ingame_from, m = 0, ld = 0;
    uint64_t wall = (ticks_now() - g_t_start), ltot = 0, lio = 0;
    uint32_t *tot, *lg, *au, *tmp;
    FILE *b = fopen(ZDIR "/bench.log", "a");
    char cpath[128];
    FILE *c;
    snprintf(cpath, sizeof cpath, g_tag[0] ? ZDIR "/bench_ticks_%s.csv" : ZDIR "/bench_ticks.csv%s", g_tag[0] ? g_tag : "");
    c = fopen(cpath, "w");
    snprintf(g_csv_name, sizeof g_csv_name, "%s", strrchr(cpath, '/') + 1);
    char line[700];
#define BL(...) do { snprintf(line, sizeof line, __VA_ARGS__); fputs(line, stdout); if (g_log) fputs(line, g_log); if (b) fputs(line, b); mirror(line); } while (0)
    if (n < 2) { if (b) fclose(b); if (c) fclose(c); return; }
    tot = malloc(n * sizeof *tot); lg = malloc(n * sizeof *lg); au = malloc(n * sizeof *au); tmp = malloc(n * sizeof *tmp);
    if (!tot || !lg || !au || !tmp) return;
    if (c) { char gh[1200], mh[2400]; gt_csv_header(gh, sizeof gh); mp_csv_header(mh, sizeof mh); fprintf(c, "tick,us,gfx_us,io_us,audio_us,vsync_us,logic_us%s%s,rt_exec_us,rt_tex_us,rt_vu_us,rt_bkcall_us,rt_tokwait_us,bk_busy_us,bk_present_us,ho_dma,ho_parts,ho_runs,ho_bcopy,ho_bstat,ho_binpl,ho_bskip,ho_bnat,ho_recops,ho_recbytes\n", gh, mh); }
    for (i = 0; i + 1 < n; i++) {           /* g_dt[i] = work of tick i+1 */
        uint32_t tick = i + 1, us = (uint32_t)t2us(g_dt[i]);
        /* io_us counts every disc read, including those the sound module's file loader makes; audio_us has them taken out */
        int64_t l = (int64_t)us - g_gfx_us[i] - g_io_us[i] - g_au_us[i] - g_vs_us[i];
        if (l < 0) l = 0;
        if (c) { char gr[1200], mr[3200]; gt_csv_row(gr, sizeof gr, i); mp_csv_row(mr, sizeof mr, i); fprintf(c, "%u,%u,%u,%u,%u,%u,%u%s%s", (unsigned)tick, (unsigned)us, (unsigned)g_gfx_us[i], (unsigned)g_io_us[i],
                       (unsigned)g_au_us[i], (unsigned)g_vs_us[i], (unsigned)l, gr, mr);
                       for (unsigned k = 0; k < 4; k++) fprintf(c, ",%u", g_rt[0] ? (unsigned)g_rt[k][i] : 0u);          /* task 6.38: columns appended at the end of the row */
                       for (unsigned k = 0; k < 3; k++) fprintf(c, ",%u", g_rx[0] ? (unsigned)g_rx[k][i] : 0u);
                       for (unsigned k = 0; k < HO_N; k++) fprintf(c, ",%u", g_ho[0] ? (unsigned)g_ho[k][i] : 0u);
                       fputc('\n', c); }
        if (tick >= g_load_from && tick < from) { ltot += us; lio += g_io_us[i]; ld++; }
        if (tick >= from) { tot[m] = us; lg[m] = (uint32_t)l; au[m] = g_au_us[i]; m++; }
    }
    BL("---- BENCH %s audio=%s ----\n", g_gfx, g_audio_render ? "on" : "off");
    BL("config: gfx=%s audio=%s frames=%u ingame_from=%u load_from=%u speedup=on\n", g_gfx, g_audio_render ? "on" : "off", (unsigned)g_frames, (unsigned)from, (unsigned)g_load_from);
    BL("total: %u ticks, wall %llu ms\n", (unsigned)g_ticks, (unsigned long long)(t2us(wall) / 1000));
    BL("%s", g_iob);
    BL("disc I/O: %llu calls, %llu bytes, %llu ms in read(), %.2f MB/s, slowest read %u us\n",
       (unsigned long long)g_io_calls, (unsigned long long)g_io_bytes, (unsigned long long)(g_io_total_us / 1000),
       g_io_total_us ? (double)g_io_bytes / (double)g_io_total_us : 0.0, (unsigned)g_io_max_read_us);
    BL("load phase (ticks %u..%u): %u ticks, %llu ms wall, %llu ms of it disc I/O\n", (unsigned)g_load_from, (unsigned)from - 1,
       (unsigned)ld, (unsigned long long)(ltot / 1000), (unsigned long long)(lio / 1000));
    if (m) {
        double ag = 0, aa = 0, al = 0, at = 0, ai = 0, av = 0;
        uint64_t sg = 0, si = 0, sv = 0;
        for (i = 0; i + 1 < n; i++) if (i + 1 >= from) { sg += g_gfx_us[i]; si += g_io_us[i]; sv += g_vs_us[i]; }
        ag = (double)sg / m / 1000.0; ai = (double)si / m / 1000.0; av = (double)sv / m / 1000.0;
        BL("in-game (ticks %u..%u, %u ticks), per tick:\n", (unsigned)from, (unsigned)g_ticks - 1, (unsigned)m);
        memcpy(tmp, lg, m * sizeof *tmp);
        stat3(b, "GAME LOGIC + packets", tmp, m, &al);
        stat3(b, "sound: IOP module + mixer", au, m, &aa);
        stat3(b, "total tick", tot, m, &at);
        BL("  other (avg): gfx capture %.3f ms, disc I/O %.3f ms (all reads, incl. the sound loader's), plat_vsync %.3f ms\n", ag, ai, av);
        BL("  audio rendering is %s: the sound line is %s\n", g_audio_render ? "ON" : "OFF",
           g_audio_render ? "IOP steps + RPC + mixer (will run on another core later; do not add it to the game-logic line)"
                          : "IOP module steps + RPC + SPU2 bookkeeping only (no sample generation)");
        { extern const char *hal_mixcore_report(void); if (hal_mixcore_report()[0]) BL("  %s\n", hal_mixcore_report()); }   /* task 6.36 */
        { extern const char *hal_asnd_report(void); if (hal_asnd_report()[0]) BL("  %s\n", hal_asnd_report()); }       /* task 6.75 */
        BL("budget: 2 ticks per 33.3 ms frame => GAME LOGIC + packets must stay under ~16.6 ms per tick before rendering\n");
        gt_ranges(b, g_ticks);
        if (mp_on) {                                    /* task 6.22: the bulk of the model-path profile (range x parity x context x sub-region) */
            snprintf(cpath, sizeof cpath, g_tag[0] ? ZDIR "/bench_mprof_%s.csv" : ZDIR "/bench_mprof.csv%s", g_tag[0] ? g_tag : "");
            snprintf(g_mp_name, sizeof g_mp_name, "%s", strrchr(cpath, '/') + 1);
            mp_write_matrix(cpath);
        }
        (void)ag; (void)at;
        if (g_rt[0]) rt_report(b, from, n);
        if (gfxq_mode == 1 || gfxq_mode == 2) rthread_report(b, from, n);
        if (g_present_t) period_report(b, from);
        if (bkq_report && *bkq_report()) {              /* task 6.17: several lines */
            const char *q = bkq_report(), *e;
            while (q && *q) { size_t l; char one[680]; e = strchr(q, '\n'); l = e ? (size_t)(e - q) : strlen(q); if (l > sizeof one - 2) l = sizeof one - 2; memcpy(one, q, l); one[l] = '\n'; one[l + 1] = 0; BL("%s", one); q += e ? (size_t)(e - q) + 1 : l; }
        }
        if (bk_c3d_wait_report) {                       /* task 6.8: the c3d backend's wait split (vblank / P3D / PPF), C3D_FrameEnd, frame period, state / uniform counters */
            const char *w = bk_c3d_wait_report(), *e;
            while (w && *w) { size_t l; char one[680]; e = strchr(w, '\n'); l = e ? (size_t)(e - w) : strlen(w); if (l > sizeof one - 2) l = sizeof one - 2; memcpy(one, w, l); one[l] = '\n'; one[l + 1] = 0; BL("%s", one); w += e ? (e - w) + 1 : l; }
        }
    } else {
        BL("in-game section not reached (ticks < %u)\n", (unsigned)from);
    }
    { const char *ar = a3ds_report(); if (ar) BL("%s\n", ar); }
    BL("fpscr: %u checks, %u drifts\n", (unsigned)g_fp_checks, (unsigned)g_fp_drift);
    BL("-------------------\n");
    free(tot); free(lg); free(au); free(tmp);
    if (b) fclose(b);
    if (c) fclose(c);
}

/* Result files this run wrote -> the PC. Framing: "@@FILE <name> <size>\n", the bytes as hex text (lines of up to 2048 hex digits), "@@END\n";
 * then "@@DONE rc=<n>\n". Hex, not raw: 3dslink's server relays the stream as text (NULs, newline translation, buffering are its business).
 * "Written by this run" = mtime within 2 s of the start (FAT granularity) of the program; bench.log is append-only, so only the part
 * after its size at start is sent. shortcut: a wrong RTC date would hide files, fix the clock if the PC reports none. */
static void send_file(const char *name, off_t from)
{
    char path[160], hdr[200], buf[1024], hex[2 * sizeof buf + 2];
    struct stat st;
    FILE *f;
    off_t left;
    snprintf(path, sizeof path, ZDIR "/%s", name);
    if (stat(path, &st) || st.st_size <= from || !(f = fopen(path, "rb"))) return;
    fseek(f, from, SEEK_SET);
    left = st.st_size - from;
    snprintf(hdr, sizeof hdr, "@@FILE %s %lld\n", name, (long long)left);
    link_send(hdr, strlen(hdr));
    while (left > 0 && link_ok()) {
        size_t n = fread(buf, 1, left < (off_t)sizeof buf ? (size_t)left : sizeof buf, f);
        if (!n) break;                                  /* file shrank: the PC sees a short frame and reports it */
        { size_t j; for (j = 0; j < n; j++) { hex[2 * j] = "0123456789abcdef"[buf[j] >> 4 & 15]; hex[2 * j + 1] = "0123456789abcdef"[buf[j] & 15]; } hex[2 * n] = '\n'; }
        link_send(hex, 2 * n + 1);
        left -= (off_t)n;
    }
    fclose(f);
    link_send("@@END\n", 6);
}

static void link_finish(void)
{
    static const char *const names[] = { "profile.txt", "profile.csv", "unit_results.txt", "trace_hash.txt", "audio_hash.txt" };
    unsigned i;
    char b[32];
    if (!link_ok()) { plat_log("@@DONE rc=%d (no link: written to the log only)\n", g_rc); return; }   /* the emulator tests look for this line */
    g_link_idle_ms = 20000;                             /* the report, the files and DONE must get out: wait for a slow PC / Wi-Fi up to 20 s without progress */
    if (g_lq_dropped) plat_log("link: %u log lines did not fit the 128 KiB mirror ring (the PC did not read); they are in the SD log\n", g_lq_dropped);
    send_file("bench.log", g_bench_log_off);
    if (g_csv_name[0]) send_file(g_csv_name, 0);
    if (g_mp_name[0]) send_file(g_mp_name, 0);
    for (i = 0; i < sizeof names / sizeof *names; i++) {
        /* file times on the console's SD proved unusable (unit_results.txt was never returned): choose by what this run writes */
        int want = i < 2 ? g_profile : i == 2 ? g_mode == M_UNIT : i == 3 ? g_trace_hash_path != NULL : g_audio_hash_path != NULL;
        if (want) send_file(names[i], 0);
    }
    if (g_fetch[0]) { char fb[sizeof g_fetch], *fp, *fs = 0; memcpy(fb, g_fetch, sizeof fb); for (fp = strtok_r(fb, ",", &fs); fp; fp = strtok_r(0, ",", &fs)) send_file(fp, 0); }
    if (g_dump_send && bk_c3d_dump_file) { unsigned i; const char *n; for (i = 0; (n = bk_c3d_dump_file(i)); i++) send_file(n, 0); }     /* task 8.7: dump_NN.txt and the pictures of every dump of the run */
    snprintf(b, sizeof b, "@@DONE rc=%d\n", g_rc);
    link_send(b, strlen(b));
    if (link_send("", 0) == 0) {                        /* the ring is empty; FIN after the last byte, then wait (up to 5 s) for the PC to close its side: close() / socExit() right after
                                                         * the last send discarded what the soc service had not transmitted yet (task 6.9) */
        char t[64];
        int i;
        shutdown(g_link_fd, SHUT_WR);
        for (i = 0; i < 500; i++) {
            ssize_t r = recv(g_link_fd, t, sizeof t, 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) break;
            svcSleepThread(10000000ll);
        }
    }
    svcSleepThread(100000000ll);
    close(g_link_fd);
    g_link_fd = -1;
    socExit();
}

void plat_shutdown(void)
{
    LightLock_Lock(&g_log_lock); log_undefer_locked(); LightLock_Unlock(&g_log_lock);   /* key logsync=0 */
    log_thread_stop();                                 /* task 7.32: the report, fatal, @@DONE and every later line go out on the calling thread */
    static int done;
    end_claim();
    if (done) return;
    done = 1;
    g_t_shut = ticks_now();
    wd_arm("shutdown start", 10000);
    plat_log("shutdown: 1 begin (reason: %s; tick %u; render thread %s%s; apt: lost %d, close requested %d)\n", g_exit_why[0] ? g_exit_why : g_fatal ? "fatal error" : "the run ended by itself", (unsigned)g_ticks,
             g_rt_live ? "still live" : "stopped", gfxq_dead ? " DEAD" : "", g_apt_lost, aptShouldClose());
    fflush(stdout);
    mem_report("end");
#ifdef PORT_HEAPCENSUS
    { extern void heapcensus_dump(const char *); heapcensus_dump("end"); }   /* task 6.52 */
#endif
    wd_arm("audio: ndspExit", 10000);
    plat_log("shutdown: 2 audio stop, ndspExit\n");
    a3ds_shutdown();
    plat_log("shutdown: 2 audio stopped\n");
    if (g_sp_lo) {
        unsigned i;
        uint32_t cmax = g_co_peak_max;
        for (i = 0; i < 16; i++) if (g_co_list[i]) { uint32_t u = paint_peak(g_co_list[i]->stack, (uint32_t *)((uint8_t *)g_co_list[i]->stack + g_co_list[i]->size)); if (u > cmax) cmax = u; }
        plat_log("stack: main peak %u bytes of %u (painted %u bytes, bottom 64 KiB not painted; %s); coroutines created %u, deepest %u bytes\n",
                 (unsigned)paint_peak(g_sp_lo, g_sp_top), (unsigned)__stacksize__, (unsigned)((uint8_t *)g_sp_top - (uint8_t *)g_sp_lo),
                 paint_peak(g_sp_lo, g_sp_top) >= (uint32_t)((uint8_t *)g_sp_top - (uint8_t *)g_sp_lo) ? "REACHED THE PAINT LIMIT" : "below the limit", (unsigned)g_co_count, (unsigned)cmax);
    }
    wd_arm("backend thread drain", 10000);
    if (!g_fatal && bkq_drain_ms && !gfxq_dead) {         /* task 6.15: the backend thread has executed the last frames before the counters are read */
        plat_log("shutdown: 3 backend thread drain\n");
        if (bkq_drain_ms(4000)) plat_log("shutdown: 3 backend thread DID NOT ANSWER in 4 s (continuing)\n");
    }
    wd_arm("report", 180000);   /* 60 s was not enough for the mprof=1 report over the link (run g652c) */
    if (g_mode == M_BENCH) bench_report();
    if (g_profile) {
#ifdef PORT_PROF
        int rc = prof_report(ZDIR);
        plat_log("profile: report %s (window %u..%u, rc=%d)\n", rc == 0 ? "written to " ZDIR "/profile.txt and profile.csv" : "NOT written", (unsigned)g_prof_from, (unsigned)g_prof_to, rc);
#else
        plat_log("profile: this build has no instrumentation (use zero3ds_prof.3dsx)\n");
#endif
    }
    if (g_mode == M_TEST || g_mode == M_BENCH)
        plat_log("zero3ds: === done: %u ticks, %llu ms wall, fpscr drifts %u\n", (unsigned)g_ticks,
                 (unsigned long long)(g_t_start ? (plat_time_us() - t2us(g_t_start)) / 1000 : 0), (unsigned)g_fp_drift);
    if (g_log) { fflush(g_log); }
#ifdef PORT_BK_C3D
    {   /* task 2.4b: C3D_Fini before the final console screen. Task 8.6: not when a thread that owns the GPU is dead, nor when the system has taken the GPU (HOME / sleep without a restore,
         * or it asked the program to close): citro3d's C3D_Fini waits for GPU events that no longer come then (the most likely hang of the 2026-11 console runs, NOT VERIFIED) */
        extern void bk_shutdown(void);
        if (gfxq_dead || (bkq_is_dead && bkq_is_dead())) plat_log("shutdown: 4 GPU shutdown SKIPPED: the render / backend thread is dead\n");
        else if (g_fatal_live) plat_log("shutdown: 4 GPU shutdown SKIPPED: fatal error, other threads can still run\n");
        else if (g_apt_lost || aptShouldClose()) plat_log("shutdown: 4 GPU shutdown SKIPPED: the system has taken or is taking the GPU (apt lost %d, close requested %d); the process ends right after\n", g_apt_lost, aptShouldClose());
        else {
            wd_arm("GPU: backend thread stop and C3D_Fini", 10000);
            plat_log("shutdown: 4 GPU shutdown (backend thread stop, C3D_Fini)\n");
            bk_shutdown();
            plat_log("shutdown: 4 GPU shutdown done\n");
        }
        plat3ds_top_owned = 0;
    }
#endif
    wd_off();                                          /* the wait for START is the user's */
    if (!g_fatal && !g_exit_why[0]) wait_start(g_mode == M_TEST || g_mode == M_BENCH || g_mode == M_UNIT ? "finished" : "stopped");
    if (g_log) { fflush(g_log); }
    wd_arm("link: result files and @@DONE", 90000);
    plat_log("shutdown: 5 link: result files, @@DONE rc=%d, close\n", g_rc);
    link_finish();
    wd_arm("libctru exit (gfxExit, aptExit)", 10000);
    if (g_mode == M_PLAY)
        plat_log("zero3ds: === done: play mode left (%s) after %u ticks, rc=%d, shutdown took %llu ms; now returning to the launcher\n", g_exit_why[0] ? g_exit_why : "the run ended", (unsigned)g_ticks, g_rc,
                 (unsigned long long)((ticks_now() - g_t_shut) * 1000ull / SYSCLOCK));
    else plat_log("shutdown: 6 complete (%llu ms), returning to the launcher\n", (unsigned long long)((ticks_now() - g_t_shut) * 1000ull / SYSCLOCK));
    plat_log("zero3ds: session ended normally\n");   /* the next start looks for this line in zero3ds_prev.log */
    if (g_log) { fflush(g_log); }
}

extern void port_ee_alloc(void);   /* ee_ram.c: heap variant allocates here, else nothing */

/* sdtidy=1: removes zero3ds_<tag>.log and bench_ticks_<tag>.csv of earlier runs from sdmc:/zero (regular files with exactly these name shapes only; never the
 * current run's files, never game data, never bench.log / run.txt / relay config). */
static void sd_tidy(void)
{
    DIR *d = opendir(ZDIR);
    struct dirent *e;
    char keep_log[96], keep_csv[96], p[320];
    unsigned n = 0, kb = 0;
    if (!d) return;
    snprintf(keep_log, sizeof keep_log, "zero3ds_%s.log", g_tag);
    snprintf(keep_csv, sizeof keep_csv, "bench_ticks_%s.csv", g_tag);
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        struct stat st;
        int hit = (l > 12 && !strncmp(e->d_name, "zero3ds_", 8) && !strcmp(e->d_name + l - 4, ".log")) ||
                  (l > 16 && !strncmp(e->d_name, "bench_ticks_", 12) && !strcmp(e->d_name + l - 4, ".csv"));
        if (!hit || !strcmp(e->d_name, keep_log) || !strcmp(e->d_name, keep_csv)) continue;
        snprintf(p, sizeof p, ZDIR "/%s", e->d_name);
        if (stat(p, &st) || !S_ISREG(st.st_mode)) continue;
        if (!unlink(p)) { n++; kb += (unsigned)(st.st_size / 1024); }
    }
    closedir(d);
    plat_log("sdtidy: %u old run files deleted from " ZDIR " (%u KiB)\n", n, kb);
}

/* cardcopy: read-only pack of the flat card directory (tools/3ds/card_unpack.py reads it): "ZCARD1\n", then per regular file u16 name length, name, u32 size, bytes (little endian). */
static void card_copy(void)
{
    DIR *d;
    struct dirent *e;
    FILE *o;
    char op[128], p[320];
    unsigned n = 0, bad = 0;
    unsigned long tot = 0;
    static unsigned char buf[16384];
    if (!g_tag[0]) { plat_log("cardcopy: needs tag=NAME (the file is card_<tag>.bin)\n"); return; }
    snprintf(op, sizeof op, ZDIR "/card_%s.bin", g_tag);
    if (!(d = opendir(ZDIR "/save"))) { plat_log("cardcopy: no " ZDIR "/save (no card yet)\n"); }
    o = fopen(op, "wb");
    if (!o) { plat_log("cardcopy: cannot write %s\n", op); if (d) closedir(d); return; }
    if (fwrite("ZCARD1\n", 1, 7, o) != 7) bad++;
    while (d && (e = readdir(d))) {
        size_t l = strlen(e->d_name), r;
        struct stat st;
        FILE *f;
        unsigned char h[2], z[4];
        if (e->d_name[0] == '.' || l > 255) continue;   /* '.': the ".tmp_" files of plat_save_write */
        snprintf(p, sizeof p, ZDIR "/save/%s", e->d_name);
        if (stat(p, &st) || !S_ISREG(st.st_mode)) continue;
        if (!(f = fopen(p, "rb"))) { bad++; plat_log("cardcopy: cannot read %s\n", e->d_name); continue; }
        h[0] = (unsigned char)l; h[1] = (unsigned char)(l >> 8);
        z[0] = (unsigned char)st.st_size; z[1] = (unsigned char)(st.st_size >> 8); z[2] = (unsigned char)(st.st_size >> 16); z[3] = (unsigned char)(st.st_size >> 24);
        if (fwrite(h, 1, 2, o) != 2 || fwrite(e->d_name, 1, l, o) != l || fwrite(z, 1, 4, o) != 4) bad++;
        for (l = (size_t)st.st_size; l; l -= r) {   /* the size was fixed above: a file that shrinks meanwhile is padded */
            r = fread(buf, 1, l < sizeof buf ? l : sizeof buf, f);
            if (!r) { memset(buf, 0, sizeof buf); r = l < sizeof buf ? l : sizeof buf; }
            if (fwrite(buf, 1, r, o) != r) bad++;
        }
        fclose(f);
        n++; tot += (unsigned long)st.st_size;
    }
    if (d) closedir(d);
    if (ferror(o)) bad++;
    if (fclose(o)) bad++;
    if (bad) plat_log("cardcopy: FAILED: %u errors, %u card files, %lu bytes in %s are not a complete copy\n", bad, n, tot, op);
    else plat_log("cardcopy: %u card files, %lu bytes packed into %s\n", n, tot, op);
}

int main(int argc, char **argv)
{
    plat_init(argc, argv);
    if (!g_quit && g_movietest[0]) {   /* task 7.2: no game, no big allocations */
        int r = plat3ds_movietest(g_movietest);
        g_rc = r == 0 ? 0 : 1;
        plat_log("zero3ds: === done: movietest %s rc=%d\n", g_movietest, r);
        plat_shutdown();
        return 0;
    }
    /* task 6.15: bksplit stays off unless asked for (bksplit=1): the first console run hung at tick 5057 of player6k (build/remote/615a) */
    if (g_heapres) { void *r = memalign(0x1000, (size_t)g_heapres * 1024); plat_log("zero3ds: heapres %u KiB: %s\n", g_heapres, r ? "taken" : "FAILED"); if (r) memset(r, 1, (size_t)g_heapres * 1024); }   /* touched: the emulator maps lazily */
    port_ee_alloc();
    if (!getenv("ZERO_GTPROF") || atoi(getenv("ZERO_GTPROF"))) gt_init();   /* task 6.18 */
    if (getenv("ZERO_MPROF") && atoi(getenv("ZERO_MPROF")) > 0) mp_init(atoi(getenv("ZERO_MPROF")), g_ingame_from);   /* task 6.22 */
    if (getenv("ZERO_STALL") && atoi(getenv("ZERO_STALL")) > 0) { if (!gt_on) gt_init(); st_init(atoi(getenv("ZERO_STALL"))); }   /* task 6.26: needs the game-thread split */
    if (getenv("ZERO_TICKCLOCK") && atoi(getenv("ZERO_TICKCLOCK"))) { if (!gt_on) gt_init(); tc_init(); }   /* task 6.73 */
    if (g_mode == M_PLAY && !gt_on) rt_on = 0;   /* task 7.31: the render-thread hooks (a clock syscall each) follow gtprof */
    if (!g_quit && !strcmp(g_gfx, "render")) rt_start();   /* after the big blocks: the baseline is what the game already holds */
    if (!g_quit) {
        if (g_mode == M_UNIT) {
#ifdef PORT_UNIT_TESTS
            int bad = zero_unit_run(ZDIR "/unit", ZDIR "/unit_results.txt");
#else
            int bad = 0;
            plat_log("zero3ds: unit tests not built (configure with -DPORT_UNIT_TESTS=ON)\n");
#endif
#ifdef PORT_UNIT_TESTS
            plat_log("zero3ds: === unit tests %s\n", bad ? "FAILED" : "passed");
#endif
            if (bad) g_rc = 1;
        } else {
            if (g_mode == M_BENCH) io_bench();
            if (!strcmp(g_gfx, "render") || (getenv("ZERO_RTHREAD") && atoi(getenv("ZERO_RTHREAD")) == 1)) {
                g_present_t = calloc(MAXT, sizeof(uint32_t)); g_present_tick = calloc(MAXT, sizeof(uint32_t));
                if (!g_present_t || !g_present_tick) { ALLOC_FAIL("plat_3ds.present_tables", 2u * MAXT * sizeof(uint32_t)); free(g_present_t); free(g_present_tick); g_present_t = g_present_tick = 0; }   /* no frame period report; the hook tests g_present_t */
                gfxq_tick_hook = rt_tick_hook;
            }
            if (g_mode == M_PLAY && !getenv("ZERO_ASND")) { setenv("ZERO_ASND", "1", 1); setenv("ZERO_ASND_FREE", "1", 1); }   /* 6.75-6.78: default (here, after argv / run.txt and the menu decided the mode; p9: set before argv was read, it never applied) in play mode: sound on its own thread (user p8: no stutter, no crash); asnd=0 turns it off; bench / test keep lockstep sound */
            if (g_mode == M_PLAY && !getenv("ZERO_EVSYNC")) setenv("ZERO_EVSYNC", "1", 1);   /* task 6.88 */
            plat_log("task 6.88 switches: evsync %s (unset = 1 in play mode; 0 = off; needs dskip=1 and the render sink to have an effect; log lines: gov: tick N: event scene begins / -> 15 fps / -> 10 fps / ends)\n", getenv("ZERO_EVSYNC") ? getenv("ZERO_EVSYNC") : "0");
            hal_boot();
        }
    }
    plat_shutdown();
    return 0;
}
