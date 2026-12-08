/* Task 6.73: console clock of the build tick (key tickclock=1, env ZERO_TICKCLOCK; default off, one test of tc_on at each hook when off).
 * Stores raw plat_clock() stamps for a window of ticks (ZERO_TICKCLOCK_WIN=a-b, default 6654-7190): per game-thread tick the start, first / last
 * SORT and SHADOW, FlushModel; render thread: each record execution; backend thread: each busy interval of 0.2 ms or more. tc_report prints the summary. */
#ifndef TICKCLOCK_H
#define TICKCLOCK_H
#include <stdint.h>
/* weak, as in gt_prof.h: programs that link a HAL file without tickclock.c keep tc_on 0 and never call the hooks */
int tc_on __attribute__((weak));
uint64_t plat_clock(void) __attribute__((weak));
void tc_reg(int from, int to, uint64_t now) __attribute__((weak));          /* game thread: gt_enter / gt_leave, region change */
void tc_phase(int ph, uint64_t t0, uint64_t now) __attribute__((weak));     /* game thread: gt_phase */
void tc_tick(uint32_t i, uint64_t now) __attribute__((weak));               /* game thread: gt_tick, end of interval i */
void tc_rec(uint64_t t0, uint64_t t1) __attribute__((weak));                /* render side: one record executed */
void tc_bk(uint64_t t0, uint64_t t1) __attribute__((weak));                 /* backend thread: one busy interval */
void tc_init(void);                                                         /* after gt_init(); no-op unless ZERO_TICKCLOCK is set */
void tc_report(void);
#endif
