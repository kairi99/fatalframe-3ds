/* Task 6.26: the present grid of the c3d backend as a pure function (no libctru, no state outside the arguments), so the rule can be unit-tested off the console
 * (port/tests/render/test_pace.c, run_pace.sh). bk_c3d.c calls bkp_want() where it used to compute `want` and bkp_done() when the wait has ended.
 *
 * Units are vblanks (C3D_FrameCounter(0), a free-running counter). Per frame the backend knows
 *   swap_vb   the counter when the frame started recording (never before the previous frame's submit),
 *   vb_now    the counter when the frame is ready (just before the pace wait),
 *   pace      the key c3d_pace (2 = one frame per two vblanks = 30 Hz).
 * It waits until the counter reaches the returned `want` and then submits (C3D_FrameEnd; the picture appears at the next vblank).
 *
 * anchor 0 (the rule of task 6.8, unchanged): want = max(swap_vb + 1, last_submit + pace). A late frame moves last_submit, so the grid moves for good.
 * anchor 1 (task 6.26): target(N) = target(N - 1) + pace, want = max(swap_vb + 1, target(N)). A frame that is ready after its target is submitted at once (the next frame's
 * target is earlier than "last submit + pace", so lost time is given back); if the frame is more than BKP_REANCHOR vblanks behind its target the grid is moved to now (target = vb_now) and
 * nothing is repaid.
 * Bounds: every submit is at least one vblank after the previous frame started (swap_vb + 1, and swap_vb >= the previous submit), so two frames never share a vblank; the
 * debt that can be repaid is at most BKP_REANCHOR vblanks, so at most BKP_REANCHOR consecutive frames are submitted one vblank (instead of `pace`) after their predecessor. */
#ifndef BK_PACE_H
#define BK_PACE_H
#include <stdint.h>

#define BKP_REANCHOR 2   /* more than this many vblanks behind the target: re-anchor. 2 = one whole frame slot at c3d_pace=2 (33 ms): a single late frame (a 50 ms present, 1 vblank late) and
                          * one that is 2 vblanks late are repaid in at most 2 short slots; a stall of 3 vblanks or more (100 ms: the game itself paused, it runs 60 ticks per second on an
                          * absolute schedule and has no work to give back) moves the grid instead of playing a burst of short slots */

typedef struct {
    int have;                 /* anchor 1: a previous target exists */
    uint32_t target;          /* anchor 1: the target of the previous frame */
    uint32_t cur;             /* anchor 1: the target of the frame being waited for (after a re-anchor: vb_now) */
    uint32_t nominal;         /* anchor 1: target(N-1) + pace before a re-anchor */
    uint64_t frames, grid, late1, late2, late3p, reanchors;
} BkPace;

static inline uint32_t bkp_want(BkPace *p, int pace, int anchor, uint32_t swap_vb, uint32_t last_submit, int have_last, uint32_t vb_now)
{
    uint32_t want = swap_vb + 1u;
    if (!anchor) {
        if (have_last && last_submit + (uint32_t)pace > want) want = last_submit + (uint32_t)pace;
        return want;
    }
    if (p->have) {
        uint32_t tgt = p->target + (uint32_t)pace;
        p->nominal = tgt;
        if ((int32_t)(vb_now - tgt) > BKP_REANCHOR) { tgt = vb_now; p->reanchors++; }
        p->cur = tgt;
    } else {
        p->nominal = p->cur = (int32_t)(vb_now - want) > 0 ? vb_now : want;      /* the first frame (and the first after anchor was switched on) has no debt */
    }
    if ((int32_t)(want - p->cur) < 0) want = p->cur;
    return want;
}

/* the wait has ended: vb_after is the counter then. anchor 1 only: books the frame against the nominal grid and moves the target. */
static inline void bkp_done(BkPace *p, int anchor, uint32_t vb_after)
{
    int32_t late;
    if (!anchor) return;
    late = (int32_t)(vb_after - p->nominal);
    p->frames++;
    if (late <= 0) p->grid++;
    else if (late == 1) p->late1++;
    else if (late == 2) p->late2++;
    else p->late3p++;
    p->target = p->cur; p->have = 1;
}
#endif
