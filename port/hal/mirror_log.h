/* Task 7.19: the per-block "mirror:" log line (play mode). Pure part: counters, one block, formatting. No game headers (tested by tests/mirror_log_test.c).
 * The game-side sampling is in mirror_log_game.c. Docs: docs/phase7/7.19-mirror-log.md */
#ifndef MIRROR_LOG_H
#define MIRROR_LOG_H
#include <stdint.h>
#include <stddef.h>

#define MLOG_ROOMS 64            /* room numbers 0..63 get their own counter; the game has 42 slots */
#define MLOG_BAD   MLOG_ROOMS    /* counter for 0xff (no room) */
#define MLOG_OTHER (MLOG_ROOMS + 1)   /* counter for 64..254 (not a room of this game) */
#define MLOG_NR    (MLOG_ROOMS + 2)

typedef struct {
    unsigned ticks;                         /* ticks sampled in the block */
    unsigned room[3][MLOG_NR];              /* 0 = room_wrk.room_no, 1 = room_wrk.disp_no[0], 2 = plyr_wrk.pr_info.room_no */
    unsigned msn_min, msn_max;              /* mission numbers seen (valid when ticks > 0) */
    unsigned live, fight, finder, event;    /* ticks with: a live enemy slot / a live ghost with hp in the player's room / finder mode / event mode */
    unsigned passes, passes_drawn, empty;   /* reflection passes, those on a tick that is shown, passes with an empty (inverted) window */
    uint64_t area_sum; unsigned area_n;     /* output pixels of the window, over the non-empty passes */
    uint64_t md_clk, md_wait; unsigned md_n;/* MirrorDraw: clock units inclusive, clock units of waits inside it, calls */
} MlogBlk;

void mlog_reset(MlogBlk *b);
unsigned mlog_room_idx(unsigned room);      /* 0..63 -> itself, 0xff -> MLOG_BAD, other -> MLOG_OTHER */
void mlog_sample(MlogBlk *b, unsigned r0, unsigned r1, unsigned r2, unsigned msn, int live, int fight, int finder, int event);
/* window of a pass in GS pixels of the 640 x 224 field, both ends inclusive (as port_mirror_gate); returns 1 and no area for an empty window */
int  mlog_area(int x0, int x1, int y0, int y1, unsigned *area);
void mlog_pass(MlogBlk *b, int drawn, int x0, int x1, int y0, int y1);
void mlog_md(MlogBlk *b, uint64_t incl, uint64_t waits);
/* formats the line for a block of frames f1..f2 (nframes = f2 - f1 + 1 > 0), ticks t1..t2; returns the length (< n) */
int  mlog_format(char *out, size_t n, const MlogBlk *b, unsigned f1, unsigned f2, unsigned t1, unsigned t2, uint64_t clock_hz);

/* game side (mirror_log_game.c) and the hooks the platform and the MirrorDraw wrapper use */
extern int port_mlog_on;                    /* 1 in play mode on the console only */
void hal_mlog_enable(uint64_t (*wait_clock)(void));   /* wait_clock: cumulative clock units the game thread spent blocked (read twice around MirrorDraw) */
void hal_mlog_tick(void);                   /* once per tick, game thread */
void hal_mlog_flush(unsigned f1, unsigned f2, unsigned t1, unsigned t2, uint64_t clock_hz);   /* prints the line and starts a new block */
void hal_mlog_pass(int drawn, int x0, int x1, int y0, int y1);   /* from port_mirror_gate */
uint64_t port_mlog_in(void);                /* MirrorDraw wrapper: returns the start stamp (low 64 bits: clock; the wait counter is kept inside) */
void port_mlog_out(uint64_t t0);
#endif
