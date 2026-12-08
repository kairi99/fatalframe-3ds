/* Task 6.28: the option A pace governor as pure functions (no platform, no libctru, no game headers), so the rule is unit-tested on Linux (port/tests/render/test_gov.c, run_gov.sh) and
 * replayed over console tick logs (tools/port/gov_replay.py loads this header through ctypes: ONE copy of the rule). Documented in docs/phase6/6.28-option-a-governor.md.
 *
 * Two parts:
 *  GovSched  which ticks are drawn. A short history of entries {from, period, base, mask, pace}: tick T is drawn iff bit (T - base) % period of mask is set, for the entry with the
 *            largest from <= T. Rate 30: period 2, mask 1 (every 2nd tick), pace 2. Rate 20: period 6, mask 5 (ticks 0 and 2 of every 6), pace 3: the drawn ticks keep the parity
 *            of today's rule on purpose (the game reads stale contents of its two packet buffers: a drawn build must find the buffer of the same parity two ticks back as
 *            a drawn build wrote it, docs 6.6 / 6.7), and the backend presents them on an even 3 vblank grid (the picture of the second tick of a pair is shown one tick late).
 *            ONE writer (the render thread, at its tick marker), any number of readers (the render thread at the marker of tick T, the game thread asking about tick t+1).
 *            Both read the same table with the same function, so they agree on every tick; an entry always starts ahead of every tick any reader has asked about
 *            (`asked` + GOV_LEAD), so a tick that was already answered is never answered differently. Default entry: period 2, base = the draw field (today's rule).
 *  Gov       the decision. Fed once per tick marker with the wall time since the previous marker and the number of VU1 microprogram calls (MSCAL) seen in that interval.
 *            Rate class: 2 = 30 fps (2 ticks per frame), 3 = 20 fps (3 ticks per frame on average).
 *
 * Rule (defaults in gov_cfg_default; the values come from the replay over run 627a, docs section 3):
 *   3D gate     a screen is 3D when the MSCAL count of the last m3d_win ticks is at least m3d_min. Without 3D the rate is 30 (menus, 2D screens, movies draw no MSCAL).
 *   30 -> 20    3D, at least `win` ticks since the last switch, and the mean tick interval over the last `win` ticks (each interval clipped to clip_us, so one stall of 100+ ms
 *               adds at most clip_us - 16.7 ms to the sum) above dn_us: the 30 fps grid (2 ticks = 33.3 ms) is missed on average by more than dn_us*2 - 33.3 ms.
 *   20 -> 30    the screen is no longer 3D (at once), or a probe: 20 fps held (mean interval <= probe_us), at least probe_wait ticks at 20. A probe that fails (back to 20 within
 *               probe_hold ticks) doubles probe_wait (up to probe_max); one that survives probe_hold ticks resets it to probe0. A room where even 20 does not hold
 *               (mean interval > probe_us) is never probed.
 * Task 7.13 (event scenes, input g->lag = how many ticks the picture is behind the voice stream, port/render/evlag.h; GOV_LAG_NONE = no stream / no measurement: every rule above stays exactly as it was):
 *   15 -> 10  lag >= lag_on and the ticks/s below lag_tps (no spare time: the catch-up cannot close the gap), instead of tps_dn alone; 10 fps then counts as paying at lag_gain_pm (not gain_pm) while a lag exists.
 *   10 -> 15  after lag_hold ticks at 10, when the lag is <= lag_off or the stream is gone (no no5: 10 may be taken again when the lag grows to lag_on); the ticks/s > tps_up test is not used for such a 10.
 * Integer arithmetic only. */
#ifndef PACE_GOV_H
#define PACE_GOV_H
#include <stdint.h>

#define GOV_LAG_NONE INT32_MIN      /* = EVLAG_NONE */
#define GOV_NSCHED 32u
#define GOV_RING 128u
#define GOV_TICK_US 16667u

typedef struct { uint32_t from, period, base, mask, pace; } GovEnt;     /* drawn: bit ((T - base) % period) of mask; pace: vblanks between two presents */
typedef struct { GovEnt e[GOV_NSCHED]; uint32_t n; } GovSched;          /* n = entries published (>= 1); readers use e[(n-1) % GOV_NSCHED] and older */

typedef struct {
    uint32_t win;          /* ticks of interval history for the decision (<= GOV_RING) */
    uint32_t dn_us;        /* mean tick interval above which 30 is given up */
    uint32_t probe_us;     /* mean tick interval at 20 up to which a probe of 30 is allowed */
    uint32_t clip_us;      /* one interval counts at most this much */
    uint32_t m3d_win, m3d_min;
    uint32_t probe0, probe_max, probe_hold;
    uint32_t lead;         /* ticks after the newest asked tick at which a new entry starts */
    uint32_t variant;      /* rate 20 schedule: 1 = ticks 0 and 2 of every 6 drawn, every even landing built in full (exact draw lists, no game-thread relief); 2 = every 3rd tick drawn,
                            * builds skipped (game-thread relief, but the stale packet buffer rule is broken: some drawn frames differ). Key c3d_gov=1 / 2 */
    uint32_t gain_pm;      /* per mille: 20 fps is kept only when its mean tick interval is at least this much below the one that made us leave 30 */
    uint32_t dn_wait0, dn_wait_max;   /* ticks to stay at 30 after a 20 that did not pay (doubles, up to the max; reset when the screen is no longer 3D) */
    uint32_t tps_win, tps_dn, tps_up;   /* task 6.90: ticks per second (x10) measured over tps_win ticks in an event scene: below tps_dn at 15 fps -> 10 fps; above tps_up at 10 fps -> back to 15 (for the scene) */
    int32_t lag_on, lag_off;       /* task 7.13: ticks of lag: 10 fps may be taken at lag_on, given up at lag_off */
    uint32_t lag_gain_pm, lag_tps, lag_hold;   /* per mille gain that keeps 10 fps while a lag exists; ticks/s (x10) below which a lag cannot be caught up; ticks at 10 before it may be left */
    uint32_t evonly;       /* task 6.88: 1 = the rate is lowered only while Gov.ev is set (an in-engine event scene runs), to class 4 (one tick in four drawn); never in other screens */
} GovCfg;

typedef struct {
    GovCfg c;
    GovSched s;
    uint32_t u[GOV_RING], m[GOV_RING], t[GOV_RING], iu, im, it, nu, nm, nt, sum_u, sum_m, sum_t;
    uint32_t period, eff, probe_wait, probing, dn_wait, dn_hold, mean30, checked;
    uint32_t switches, down, up, fails, ticks_at[6], last_mean, last_tps10;
    uint32_t no5;          /* task 6.88: class 5 did not pay in this event scene: stay at 4 until the scene ends */
    int32_t lag;           /* task 7.13: input, set by the caller before gov_tick: ticks the picture is behind the stream, GOV_LAG_NONE when unknown */
    uint32_t lagmode;      /* task 7.13: this 10 fps was taken because of a lag: it is left by the lag rule, not by tps_up */
    uint32_t ev;           /* task 6.88: input, set by the caller before gov_tick: an event scene runs (the game's logic must keep pace with the sound) */
} Gov;

static inline void gov_cfg_default(GovCfg *c)
{
    c->win = 90; c->dn_us = 19500; c->probe_us = 17500; c->clip_us = 33333;
    c->m3d_win = 60; c->m3d_min = 200;
    c->probe0 = 480; c->probe_max = 3840; c->probe_hold = 360;
    c->lead = 8;
    c->tps_win = 60; c->tps_dn = 570; c->tps_up = 630;
    c->lag_on = 12; c->lag_off = 2; c->lag_gain_pm = 20; c->lag_tps = 590; c->lag_hold = 600;
    c->evonly = 0; c->variant = 1; c->gain_pm = 70; c->dn_wait0 = 480; c->dn_wait_max = 3840;
}

/* ---- the schedule ---- */
static inline void gov_sched_init(GovSched *s, uint32_t base_field)
{
    s->e[0].from = 0; s->e[0].period = 2; s->e[0].base = base_field & 1u; s->e[0].mask = 1; s->e[0].pace = 2; __atomic_store_n(&s->n, 1u, __ATOMIC_RELEASE);
}
static inline const GovEnt *gov_sched_ent(const GovSched *s, uint32_t tick)
{
    uint32_t n = __atomic_load_n(&s->n, __ATOMIC_ACQUIRE), k = n, lim = n > GOV_NSCHED ? n - GOV_NSCHED : 0;
    while (k > lim + 1u && s->e[(k - 1u) % GOV_NSCHED].from > tick) k--;
    return &s->e[(k - 1u) % GOV_NSCHED];
}
static inline int gov_drawn(const GovSched *s, uint32_t tick)
{
    const GovEnt *e = gov_sched_ent(s, tick);
    return (e->mask >> ((uint32_t)(tick - e->base) % e->period)) & 1u;
}
/* class 2 = 30 fps, 3 = 20 fps, 4 = 15 fps, 5 = 10 fps (4 and 5: event scenes, task 6.88). The new entry starts at the first tick >= from that the current schedule draws (that tick is drawn by the new one too). Returns that tick. */
static inline uint32_t gov_sched_publish(GovSched *s, uint32_t from, uint32_t cls, uint32_t variant)
{
    uint32_t n = s->n;
    while (!gov_drawn(s, from) || (cls == 2 && ((from ^ s->e[0].base) & 1u))) from++;     /* back to 30: also the parity of the draw field (the stale packet buffer rule) */
    s->e[n % GOV_NSCHED].from = from; s->e[n % GOV_NSCHED].base = from;
    s->e[n % GOV_NSCHED].period = cls == 5 ? 6u : cls == 4 ? 4u : cls == 3 ? (variant == 2 ? 3u : 6u) : 2u; s->e[n % GOV_NSCHED].mask = cls == 3 && variant != 2 ? 5u : 1u; s->e[n % GOV_NSCHED].pace = cls == 5 ? 6u : cls;   /* classes 4 and 5 (task 6.88): tick 0 of every 4 / every 6 drawn, 4 / 6 vblanks apart */
    __atomic_store_n(&s->n, n + 1u, __ATOMIC_RELEASE);
    return from;
}
static inline uint32_t gov_pace_at(const GovSched *s, uint32_t tick) { return gov_sched_ent(s, tick)->pace; }

/* ---- the decision ---- */
static inline void gov_init(Gov *g, uint32_t base_field)
{
    uint32_t i;
    gov_cfg_default(&g->c);
    gov_sched_init(&g->s, base_field);
    g->iu = g->im = g->it = g->nu = g->nm = g->nt = g->sum_u = g->sum_m = g->sum_t = 0;
    g->period = 2; g->eff = 0; g->probe_wait = g->c.probe0; g->probing = 0; g->dn_wait = g->c.dn_wait0; g->dn_hold = 0; g->mean30 = 0; g->checked = 0;
    g->switches = g->down = g->up = g->fails = g->last_mean = g->last_tps10 = 0;
    for (i = 0; i < 6; i++) g->ticks_at[i] = 0;
    g->ev = g->no5 = g->lagmode = 0; g->lag = GOV_LAG_NONE;
}
static inline void gov_push(uint32_t *a, uint32_t *i, uint32_t *n, uint32_t *sum, uint32_t cap, uint32_t v)
{
    if (*n == cap) *sum -= a[*i]; else (*n)++;
    a[*i] = v; *sum += v; *i = (*i + 1u) % cap;
}
static inline void gov_reset_rings(Gov *g) { g->iu = g->nu = g->sum_u = 0; g->it = g->nt = g->sum_t = 0; }

/* One tick marker. u_us = wall time since the previous marker, mscal = MSCALs seen in that interval, asked = the newest tick any reader of the schedule has asked about.
 * Returns the new period (2 or 3) when the schedule changed, else 0. */
static inline uint32_t gov_tick(Gov *g, uint32_t tick, uint32_t u_us, uint32_t mscal, uint32_t asked)
{
    uint32_t since, want, mean, lm = 0, win = g->c.win > GOV_RING ? GOV_RING : g->c.win;
    int d3;
    gov_push(g->u, &g->iu, &g->nu, &g->sum_u, win, u_us > g->c.clip_us ? g->c.clip_us : u_us);
    if (g->c.evonly && g->ev && g->period >= 4 && u_us > 100000u) g->it = g->nt = g->sum_t = 0;      /* a movie / load stall inside a scene is no game speed: the ticks/s window starts again */
    else gov_push(g->t, &g->it, &g->nt, &g->sum_t, g->c.tps_win > GOV_RING ? GOV_RING : g->c.tps_win, u_us > g->c.clip_us ? g->c.clip_us : u_us);
    gov_push(g->m, &g->im, &g->nm, &g->sum_m, g->c.m3d_win, mscal > 100000u ? 100000u : mscal);
    g->ticks_at[g->period]++;
    if ((int32_t)(tick - g->eff) < 0) return 0;
    since = tick - g->eff;
    d3 = g->nm >= g->c.m3d_win && g->sum_m >= g->c.m3d_min;
    mean = g->nu >= win ? g->sum_u / win : 0;
    want = g->period;
    if (g->dn_hold) g->dn_hold--;
    if (g->period == 2) {
        if (g->c.evonly && g->ev && d3) {       /* task 6.90: an event scene starts at 15 fps at once (no baseline: the 15 fps "did it pay" test is skipped, 10 fps has its own) */
            want = 4; g->mean30 = 0;
        } else if (!g->c.evonly && d3 && since >= win && g->nu >= win && !g->dn_hold && mean > g->c.dn_us) {
            want = 3; g->mean30 = mean;
            if (g->probing) { g->fails++; g->probe_wait = g->probe_wait * 2u > g->c.probe_max ? g->c.probe_max : g->probe_wait * 2u; g->probing = 0; }
        } else if (g->probing && since >= g->c.probe_hold) { g->probing = 0; g->probe_wait = g->c.probe0; }
    } else {
        if (!d3 || (g->period >= 4 && !g->ev)) { want = 2; g->no5 = 0; g->probing = 0; g->probe_wait = g->c.probe0; g->dn_wait = g->c.dn_wait0; g->dn_hold = 0; }
        else if (!g->checked && since >= win && g->nu >= win) {
            g->checked = 1;      /* the first full window at 20: did it pay? (a 20 that leaves the game thread as the limit only costs frames) */
            uint32_t gp = g->period == 5 && g->lag != GOV_LAG_NONE ? g->c.lag_gain_pm : g->c.gain_pm;      /* task 7.13: while a lag exists even a small gain of 10 fps is worth its picture cost */
            if (!(g->no5 && g->period == 4) && g->mean30 && (uint64_t)mean * 1000u > (uint64_t)g->mean30 * (1000u - gp) && !g->probing) {
                want = 2; g->fails++;
                g->dn_hold = g->dn_wait; g->dn_wait = g->dn_wait * 2u > g->c.dn_wait_max ? g->c.dn_wait_max : g->dn_wait * 2u;
                if (g->period == 5) { want = 4; g->no5 = 1; g->dn_hold = 0; }      /* 10 fps gained under 7 % over 15: back to 15 for the rest of the scene */
            }
        }
        if (want == g->period && g->ev && g->nt >= g->c.tps_win && since >= g->c.tps_win) {      /* task 6.90: ticks per wall second (x10) over the last tps_win ticks */
            uint32_t tps10 = (uint32_t)((uint64_t)g->nt * 10000000u / (g->sum_t ? g->sum_t : 1u));
            if (g->period == 4 && !g->no5 && (g->lag == GOV_LAG_NONE ? tps10 < g->c.tps_dn : g->lag >= g->c.lag_on && tps10 < g->c.lag_tps)) { want = 5; g->mean30 = g->sum_t / g->nt; lm = g->lag != GOV_LAG_NONE; }     /* still below real time at 15 fps (or behind the stream with no time to spare): one tick in six */
            else if (g->period == 5 && !g->lagmode && tps10 > g->c.tps_up) { want = 4; g->no5 = 1; }                           /* hysteresis: well above 60 ticks/s at 10 fps: back to 15 for the scene */
        }
        if (want == g->period && g->period == 5 && g->lagmode && g->ev && since >= g->c.lag_hold && (g->lag == GOV_LAG_NONE || g->lag <= g->c.lag_off)) want = 4;      /* task 7.13: the lag is gone: back to 15 */
        if (want == g->period && want != 2 && !g->ev && since >= g->probe_wait && g->nu >= win && mean <= g->c.probe_us) { want = 2; g->probing = 1; }
    }
    if (want == g->period) return 0;
    g->last_mean = mean; g->last_tps10 = g->nt ? (uint32_t)((uint64_t)g->nt * 10000000u / (g->sum_t ? g->sum_t : 1u)) : 0;
    {
        uint32_t from = (tick > asked ? tick : asked) + g->c.lead;
        g->eff = gov_sched_publish(&g->s, from, want, g->c.variant); g->checked = 0;
    }
    if (want != 2) g->down++; else g->up++;
    g->period = want; g->switches++; g->lagmode = want == 5 && lm;
    gov_reset_rings(g);
    return want;
}
#endif
