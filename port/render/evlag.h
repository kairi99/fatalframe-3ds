/* Task 7.13: how far an event scene's picture is behind its voice stream, and how fast the ticks may run to close the gap. Pure functions (no platform, no game headers), unit-tested on the host
 * (port/tests/render/test_evlag.c, run by run_gov.sh). Used by port/hal/evlag.c on the GAME thread only; the result goes to the governor (pace_gov.h) and to plat_3ds.c's pace_soft.
 * Documented in docs/phase7/7.13-cutscene-sound.md.
 *
 * Clock of the picture: the game tick (one FodNextFrame per tick). Clock of the sound: the audio thread's tick (800 frames = 1/60 s, one per ndsp buffer, so it runs on wall time and stops
 * when the output stops: HOME, sleep, an underrun). Both are counted in ticks, so no wall time is needed:   lag = (audio ticks - game ticks) since the stream's zero point.
 * lag > 0: the sound is ahead of the picture. The lag is summed per tick, only while a stream plays during an event (a stream that is stopped, paused (stat 9) or replaced, a movie, HOME or
 * sleep (`hold`) ends the run: the zero point is taken again at the next tick with a running stream, so a stall that the stream did not play through is never lag).
 * Task 7.26: snd_pm = the speed the sound should play at (key evstretch); only the output rate of the sound changes.
 * Speed: while lag >= on, up to cap_pm per mille more ticks per second, in proportion to the lag (slope_pm per tick), until lag <= off. Only the pacing changes, never a tick's content. */
#ifndef EVLAG_H
#define EVLAG_H
#include <stdint.h>

#define EVLAG_NONE INT32_MIN              /* "no lag": no stream running in a scene, or no measurement (what the governor is told) */
enum { EVLAG_E_BEGIN = 1, EVLAG_E_END = 2, EVLAG_E_STREAM = 4, EVLAG_E_LINE = 8 };      /* what evlag_tick did this tick (for the log) */

typedef struct {
    uint32_t begin_n, end_n;      /* a scene begins after begin_n consecutive event ticks, ends after end_n ticks without (the governor's debounce: render.c gov_marker) */
    int32_t on, off;              /* catch-up starts at lag >= on (ticks), ends at lag <= off */
    uint32_t cap_pm, slope_pm;    /* speed-up cap, per mille; per mille per tick of lag */
    uint32_t log_every;           /* ticks between two progress lines */
    int32_t log_lag;              /* a progress line only while |lag| >= this or the lag moved this much since the last line */
    /* state */
    uint32_t ev_run, ev_gap, t_prev, a_prev, t_line, t_begin, streams;
    int active, run, hold, catching;
    int32_t tune, lag, lag_fin, lag_logged, lag_max, peak;   /* lag_fin: the last lag of a running stream (the scene's final lag, the stream may have ended before the scene)*/
    uint32_t speed_pm, rec;       /* recovered by catch-up so far, ticks (finished episodes) */
    /* task 7.26: sound stretch (key evstretch). The sound plays slower while the picture cannot hold 60 ticks/s: snd_pm = speed of the sound, per mille (1000 = normal). */
    int stretch, str_on;          /* stretch: the key; str_on: engaged (lag >= on until lag <= st_off) */
    int32_t st_off;
    uint32_t st_base, st_slope, st_cap, st_slew, snd_pm;   /* slow-down = st_base + st_slope * lag per mille, capped at st_cap; snd_pm moves by at most st_slew per tick */
} EvLag;

typedef struct { uint32_t tick, atick; int ev, stream, a_ok; int32_t tune; } EvLagIn;     /* ev: mode is EVENT now; stream: status 6..8 (playing); a_ok: the audio ticks are valid */

static inline void evlag_init(EvLag *e)
{
    *e = (EvLag){ 0 };
    e->begin_n = 12; e->end_n = 30; e->on = 6; e->off = 2; e->cap_pm = 100; e->slope_pm = 25; e->log_every = 120; e->log_lag = 3;
    e->tune = -1;
    e->st_off = 1; e->st_base = 20; e->st_slope = 10; e->st_cap = 200; e->st_slew = 5; e->snd_pm = 1000;
}
static inline int32_t evlag_abs(int32_t v) { return v < 0 ? -v : v; }
static inline void evlag_hold(EvLag *e) { e->hold = 1; }                       /* a movie ran, HOME or sleep happened: the next tick takes a new zero point */
static inline int32_t evlag_value(const EvLag *e) { return e->active && e->run ? e->lag : EVLAG_NONE; }   /* for the governor */
static inline uint32_t evlag_recovered(const EvLag *e) { return e->rec + (e->catching && e->peak > e->lag ? (uint32_t)(e->peak - e->lag) : 0u); }
static inline void evlag_end_episode(EvLag *e)
{
    if (e->catching && e->peak > e->lag) e->rec += (uint32_t)(e->peak - e->lag);
    e->catching = 0;
}

/* One game tick. Returns EVLAG_E_* bits. e->speed_pm is the speed-up for the next tick (0 when there is nothing to catch up). */
static inline uint32_t evlag_tick(EvLag *e, const EvLagIn *in)
{
    uint32_t r = 0, dt = in->tick - e->t_prev;
    int32_t da = (int32_t)(in->atick - e->a_prev);
    int run = in->a_ok && in->stream && (in->ev || e->active);
    if (in->ev) { e->ev_run++; e->ev_gap = 0; } else { e->ev_run = 0; e->ev_gap++; }
    if (!e->active && e->ev_run >= e->begin_n) { e->active = 1; e->t_begin = in->tick; e->t_line = in->tick; e->lag_max = 0; e->lag_fin = 0; e->rec = 0; e->streams = e->run ? 1u : 0u; e->lag_logged = 0; r |= EVLAG_E_BEGIN; }
    else if (e->active && e->ev_gap >= e->end_n) { evlag_end_episode(e); r |= EVLAG_E_END; e->active = 0; }
    if (!run) {                                   /* no stream, or no event: the run ends, nothing is caught up */
        evlag_end_episode(e); e->run = 0; e->lag = 0; e->speed_pm = 0;
    } else if (!e->run || e->hold || in->tune != e->tune || dt == 0 || dt > 1000u || da < 0 || da > 1000) {   /* a start, a new stream, a discontinuity: zero point here (dt/da guards: a counter that jumped) */
        evlag_end_episode(e); e->run = 1; e->tune = in->tune; e->lag = 0; e->streams++; e->peak = 0; r |= EVLAG_E_STREAM;
    } else {
        e->lag += da - (int32_t)dt;               /* the sound advanced da ticks while the picture advanced dt (normally 1) */
    }
    if (e->run) e->lag_fin = e->lag;
    e->hold = 0; e->t_prev = in->tick; e->a_prev = in->atick;
    if (e->active && e->run && e->lag > e->lag_max) e->lag_max = e->lag;
    if (e->run && e->active && in->ev) {          /* the speed: hysteresis between on and off, in proportion to the lag, capped */
        if (!e->catching && e->lag >= e->on) { e->catching = 1; e->peak = e->lag; }
        else if (e->catching && e->lag <= e->off) evlag_end_episode(e);
        if (e->catching) {
            uint32_t s = (uint32_t)e->lag * e->slope_pm;
            if (e->lag > e->peak) e->peak = e->lag;
            e->speed_pm = s > e->cap_pm ? e->cap_pm : s;
        } else e->speed_pm = 0;
    } else { evlag_end_episode(e); e->speed_pm = 0; }
    if (e->active && e->run && in->tick - e->t_line >= e->log_every && (evlag_abs(e->lag) >= e->log_lag || evlag_abs(e->lag - e->lag_logged) >= e->log_lag || e->catching)) {
        e->t_line = in->tick; e->lag_logged = e->lag; r |= EVLAG_E_LINE;
    } else if (e->active && in->tick - e->t_line >= e->log_every) e->t_line = in->tick;
    {   /* task 7.26: the sound runs at the speed of the picture: slower than normal by base + slope * lag (so a lag that the game cannot close by catch-up shrinks, and a steady slowdown settles at a small lag) */
        uint32_t tgt = 1000;
        if (e->stretch && e->run && e->active && in->ev) {
            if (!e->str_on && e->lag >= e->on) e->str_on = 1; else if (e->str_on && e->lag <= e->st_off) e->str_on = 0;
        } else e->str_on = 0;
        if (e->str_on) { uint32_t d = e->st_base + e->st_slope * (uint32_t)(e->lag > 0 ? e->lag : 0); tgt = 1000u - (d > e->st_cap ? e->st_cap : d); }
        if (e->snd_pm < tgt) e->snd_pm = tgt - e->snd_pm > e->st_slew ? e->snd_pm + e->st_slew : tgt;
        else if (e->snd_pm > tgt) e->snd_pm = e->snd_pm - tgt > e->st_slew ? e->snd_pm - e->st_slew : tgt;
    }
    return r;
}
#endif
