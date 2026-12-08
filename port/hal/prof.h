/* Task 6.0: scoped timers + software-VU0 counters. Everything here is compiled out unless the build defines PORT_PROF
 * (cmake -DPORT_PROF=ON); a default build sees only empty macros, so the game code, the HAL and the PS2 build are unchanged.
 *
 * Scopes come from three sources, all feeding the same ProfScope table:
 *   - PORT_PROF_CALL(name, call): explicit scope around one call (main loop phases, HAL entry points);
 *   - -finstrument-functions on a few translation units (cmake PORT_PROF_FILES) + the hook lookup table in prof.c
 *     (prof.c lists the functions that count as scopes; every other instrumented function returns after one hash probe);
 *   - PORT_SITE(...) (port_asm.h): one ProfSite per inline-asm site, counted always, timed one call in PROF_SITE_PERIOD.
 * See docs/phase6/6.0-cpu-profile.md for the method per scope. Clock: plat_clock() (svcGetSystemTick on the 3DS). */
#ifndef PORT_PROF_H
#define PORT_PROF_H
#include <stdint.h>

#ifdef PORT_PROF
typedef struct ProfScope {
    const char *name;
    uint32_t period;            /* 1 = every call timed; N (power of two) = counted always, timed one call in N */
    uint32_t reg;               /* registered in the report list */
    uint64_t calls, timed;      /* calls counted in the window; calls actually timed */
    uint64_t incl, self;        /* clock ticks, already scaled by `period` */
    struct ProfScope *next;
} ProfScope;

typedef struct ProfSite {
    const char *name;
    uint32_t reg;
    uint64_t calls, timed, ticks;   /* ticks = sum of the timed calls (not scaled) */
    struct ProfSite *next;
} ProfSite;

enum { PROF_VU_ADD, PROF_VU_SUB, PROF_VU_MUL, PROF_VU_MADD, PROF_VU_MSUB, PROF_VU_MINMAX, PROF_VU_OPM, PROF_VU_MOVE,
       PROF_VU_CVT, PROF_VU_CLIP, PROF_VU_DIV, PROF_VU_SQRT, PROF_VU_RSQRT, PROF_VU_RNG, PROF_VU_INT, PROF_VU_LDST,
       PROF_VU_LANE_ADD, PROF_VU_LANE_SUB, PROF_VU_LANE_MUL, PROF_VU_N };
extern uint32_t prof_vu0_ops[PROF_VU_N];
extern int prof_active;
#define PROF_VU(k) (prof_vu0_ops[k]++)

void prof_enter(ProfScope *s);
void prof_exit(ProfScope *s);
void prof_site_begin(ProfSite *s);
void prof_site_end(ProfSite *s);
#define PORT_PROF_CALL(sym, call) do { static ProfScope _ps_##sym = { #sym, 1 }; prof_enter(&_ps_##sym); call; prof_exit(&_ps_##sym); } while (0)
/* explicit scope with a sampling period, for HAL code */
#define PORT_PROF_CALLN(sym, per, call) do { static ProfScope _ps_##sym = { #sym, per }; prof_enter(&_ps_##sym); call; prof_exit(&_ps_##sym); } while (0)
#else
#define PROF_VU(k) ((void)0)
#define PORT_PROF_CALL(sym, call) call
#define PORT_PROF_CALLN(sym, per, call) call
#endif

/* Platform side (always declared; no-ops without PORT_PROF). prof_tick(n) is called once per tick from plat_vsync with the new tick number. */
#ifdef PORT_PROF
void prof_config(uint32_t from, uint32_t to);        /* window [from, to): default 1300..3300 */
void prof_tick(uint32_t tick);
int  prof_report(const char *dir);                    /* writes dir/profile.txt and dir/profile.csv; returns 0 on success */
#else
#define prof_config(a, b) ((void)0)
#define prof_tick(n) ((void)0)
#define prof_report(d) (0)
#endif
/* provided by the platform layer */
uint64_t plat_clock(void);
uint64_t plat_clock_hz(void);
#endif
