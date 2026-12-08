/* Task 7.13: lag of an event scene's picture behind its voice stream (play mode, asnd=1), the catch-up speed, and the log lines. The rule is in port/render/evlag.h (pure, tested on the host).
 *
 * Threads: everything here runs on the GAME thread (hal_evlag_tick from kernel.c tick_work right after plat_vsync; hal_evlag_hold from the movie hook and the apt hook, also the game thread;
 * hal_evlag_speed_pm from plat_vsync's pace_soft, also the game thread): the EvLag state has one thread and needs no lock. Reads: the game's own variables (same thread as the game), the audio
 * tick counter (hal_sound_audio_ticks: a relaxed 32-bit atomic, one writer = the audio thread). The only value another thread reads is g_pub_lag (the render thread's governor, port_evlag_lag):
 * one relaxed 32-bit atomic store per tick here, one relaxed load per tick marker there; a stale value moves a governor switch by a tick, never the content of a tick.
 * Not active (plat_evlag_mode() absent or 0: Linux, headless, test and bench modes, scripted play with input=, asnd=0): nothing is read or written, the call returns at the first test.
 * Read-only on the game: the game's state, its packets and its audio are the same whether this runs or not; only plat_3ds.c's pace_soft may change WHEN a tick runs (mode 2). */
#include <stdint.h>
#include <stdio.h>
#include "platform.h"
#include "../render/evlag.h"

extern int plat_evlag_stretch(void) __attribute__((weak));              /* plat_3ds.c: key evstretch (task 7.26) */
extern void plat_audio_speed(uint32_t pm) __attribute__((weak));      /* audio_3ds.c: output rate of the game channel, per mille of 48 kHz (task 7.26) */
extern int plat_evlag_mode(void) __attribute__((weak));                 /* plat_3ds.c: 0 off, 1 measure and log (the governor uses the lag), 2 also catch up */
extern int hal_sound_audio_ticks(uint32_t *t);                          /* sound_iop.c */
extern int port_event_active(void);                                     /* devskip.c */
extern void port_event_where(int *room, int *msn);                      /* devskip.c */
extern int port_event_scene_of(int tune);                               /* devskip.c */
extern short EAGetRetStat(void), EAGetRetTune(void);                    /* the game (os/eeiop/adpcm/ea_cmd.c): the IOP's last reply */
extern void render_gov_state(uint32_t *period, uint32_t *switches) __attribute__((weak));   /* render.c: the governor's rate class (2..5) and switch count, read on this thread (relaxed) */

static EvLag g_e;
static int g_mode = -1;
static volatile int32_t g_pub_lag = EVLAG_NONE;
static uint32_t g_snd_pm = 1000;
static uint32_t g_tick, g_movie_end, g_have_movie, g_sw0, g_scene_n;
static uint64_t g_w0, g_wline;

/* the governor's input: the lag in ticks of the stream that plays in the running event scene, else EVLAG_NONE. Any thread. */
int32_t port_evlag_lag(void) { return __atomic_load_n(&g_pub_lag, __ATOMIC_RELAXED); }
/* the speed-up for the next tick, per mille (0 when off). Game thread. */
uint32_t hal_evlag_speed_pm(void) { return g_mode == 2 ? g_e.speed_pm : 0; }
/* a movie ran, or HOME / sleep happened: what the stream did meanwhile is no lag */
void hal_evlag_hold(void) { if (g_mode > 0) evlag_hold(&g_e); }
void hal_evlag_movie_end(void) { g_movie_end = g_tick; g_have_movie = 1; hal_evlag_hold(); }

static unsigned fps_of(uint32_t cls) { return cls == 2 ? 30u : cls == 3 ? 20u : cls == 4 ? 15u : cls == 5 ? 10u : 0u; }

void hal_evlag_tick(uint32_t tick)
{
    EvLagIn in;
    uint32_t a = 0, r, gp = 0, gs = 0;
    int ok;
    if (g_mode < 0) { uint32_t t0; g_mode = plat_evlag_mode ? plat_evlag_mode() : 0; if (g_mode > 0 && !hal_sound_audio_ticks(&t0)) { g_mode = 0; plat_log("evlag: off (the sound is not on its own thread: no drift, nothing to measure; asnd=1 needed)\n"); } if (g_mode > 0) { evlag_init(&g_e); g_e.stretch = plat_evlag_stretch && plat_evlag_stretch() && plat_audio_speed; plat_log("evlag: lag measurement on, catch-up %s (cap %u per mille, on at %d ticks, off at %d ticks), sound stretch %s\n", g_mode == 2 ? "on" : "off", (unsigned)g_e.cap_pm, (int)g_e.on, (int)g_e.off, g_e.stretch ? "on" : "off"); } }
    if (g_mode <= 0) return;
    g_tick = tick;
    ok = hal_sound_audio_ticks(&a);
    in.tick = tick; in.atick = a; in.a_ok = ok; in.ev = port_event_active();
    in.stream = EAGetRetStat() >= 6 && EAGetRetStat() <= 8;       /* ADPCM_STAT_PLAY, LTRANS, RTRANS; 9 = pause, below 6 = not playing (third_party iopadpcm.h) */
    in.tune = EAGetRetTune();
    r = evlag_tick(&g_e, &in);
    if (r) {
        uint64_t now = plat_time_us();
        if (render_gov_state) render_gov_state(&gp, &gs);
        if (r & EVLAG_E_BEGIN) {
            g_w0 = g_wline = now; g_sw0 = gs; g_scene_n = 0;
            int room, msn;
            port_event_where(&room, &msn);
            if (g_have_movie && tick - g_movie_end < 1800u) plat_log("evlag: scene begin: tick %u (first event tick %u), room %d, mission %d, a movie ended %u ticks before\n", (unsigned)tick, (unsigned)(tick - g_e.begin_n + 1u), room, msn, (unsigned)(tick - g_movie_end));
            else plat_log("evlag: scene begin: tick %u (first event tick %u), room %d, mission %d, no movie shortly before\n", (unsigned)tick, (unsigned)(tick - g_e.begin_n + 1u), room, msn);
        }
        if (r & EVLAG_E_STREAM) {
            int sc = port_event_scene_of(g_e.tune);
            if (g_e.active || in.ev) {
                if (sc >= 0) plat_log("evlag: stream %u starts: tick %u (scene tick %u), tune %d = scene stream %d, audio tick %u, zero point here\n", (unsigned)g_e.streams, (unsigned)tick, (unsigned)(tick - g_e.t_begin), (int)g_e.tune, (int)sc, (unsigned)a);
                else plat_log("evlag: stream %u starts: tick %u (scene tick %u), tune %d (not a scene stream), audio tick %u, zero point here\n", (unsigned)g_e.streams, (unsigned)tick, (unsigned)(tick - g_e.t_begin), (int)g_e.tune, (unsigned)a);
            }
        }
        if (r & EVLAG_E_LINE) {
            double s = (double)(now - g_wline) / 1e6;
            plat_log("evlag: tick %u (scene tick %u): lag %d ticks = %.0f ms (+ = sound ahead), speed +%u.%u %%, sound %u per mille, %.1f ticks/s over %u ticks, gov %u fps\n", (unsigned)tick, (unsigned)(tick - g_e.t_begin), (int)g_e.lag, (double)g_e.lag * 1000.0 / 60.0,
                     (unsigned)g_e.speed_pm / 10u, (unsigned)g_e.speed_pm % 10u, (unsigned)g_e.snd_pm, s > 0 ? (double)g_e.log_every / s : 0.0, (unsigned)g_e.log_every, fps_of(gp));
            g_wline = now;
        }
        if (r & EVLAG_E_END) {
            uint32_t n = tick - g_e.t_begin;
            double s = (double)(now - g_w0) / 1e6;
            plat_log("evlag: scene end: tick %u: %u ticks, %.2f s wall (%.1f ticks/s), %u stream(s), max lag %d ticks = %.0f ms, final lag %d ticks = %.0f ms, recovered by catch-up %.0f ms, governor changes %u\n", (unsigned)tick, (unsigned)n, s,
                     s > 0 ? (double)n / s : 0.0, (unsigned)g_e.streams, (int)g_e.lag_max, (double)g_e.lag_max * 1000.0 / 60.0, (int)g_e.lag_fin, (double)g_e.lag_fin * 1000.0 / 60.0, (double)evlag_recovered(&g_e) * 1000.0 / 60.0, (unsigned)(gs - g_sw0));
        }
    }
    if (g_e.snd_pm != g_snd_pm) { g_snd_pm = g_e.snd_pm; if (plat_audio_speed) plat_audio_speed(g_snd_pm); }   /* task 7.26 */
    __atomic_store_n(&g_pub_lag, evlag_value(&g_e), __ATOMIC_RELAXED);
}
