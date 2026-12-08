/* Task 6.15: the backend on its own thread (pipeline split). See docs/phase6/6.15-render-pipeline-split.md.
 *
 * bkq.c defines the backend.h entry points (bk_*) that the render core calls. With the split off (ZERO_BKSPLIT unset or 0) each one calls the real backend
 * (bkr_*, the backend sources are compiled with bkq_rename.h) directly. With it on, the core thread appends the calls to a byte ring and a second thread
 * (the only one that calls bkr_*, hence the only one that touches libctru / citro3d) executes them in order. The ring is allocated once, in bk_init.
 *   ZERO_BKSPLIT  0 off (default), 1 backend thread, 2 one-thread lag simulation (the queue is executed only when the core has to wait for it: full ring,
 *                 no free buffer set, a synchronous call, shutdown) for tests
 *   ZERO_BKRING   ring size in KiB (default 2048, rounded up to a power of two, at least 64)
 *   ZERO_BKCORE   core of the backend thread (default 3; the platform decides what that means)
 *   ZERO_BKSETS   frame buffer sets: 2 (default) or 3 (the backend allocates them, see bk_frame_sets)
 *   ZERO_BKSTRESS random delays in the backend thread (tests, with a seed)
 *   ZERO_BKSTALL_MS stall report after this many ms without progress (default 3000); ZERO_BKWATCH=1 starts a watcher thread (Linux tests); ZERO_BKFAULT=n:ms the backend sleeps ms in its n-th command (tests) */
#ifndef PORT_BKQ_H
#define PORT_BKQ_H
#include <stdint.h>
#include "backend.h"

/* the real backend (what bk_* are called in the backend sources) */
int      bkr_init(uint32_t out_w, uint32_t out_h);
void     bkr_shutdown(void);
void     bkr_gpu_idle(void);
int      bkr_suspend_flush(uint32_t ms, int asleep);
BkTexture bkr_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels);
void     bkr_texture_update(BkTexture t, const void *pixels);
void     bkr_texture_destroy(BkTexture t);
void     bkr_texture_tag(BkTexture t, const uint32_t *words, uint32_t n);
BkTarget bkr_target_create(uint32_t w, uint32_t h, uint32_t fmt);
BkTexture bkr_target_texture(BkTarget t);
void     bkr_target_destroy(BkTarget t);
void     bkr_frame_begin(BkFrameBuf *out, uint32_t frame);
void     bkr_frame_begin_set(uint32_t set, uint32_t frame);
uint32_t bkr_frame_sets(BkFrameBuf *out, uint32_t max);
uint32_t bkr_frames_done(void);
void     bkr_set_state(const BkState *s);
void     bkr_draw(uint32_t first, uint32_t nidx);
void     bkr_set_uniforms(const void *block, uint32_t nbytes);
void     bkr_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx);
BkMesh   bkr_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx);
void     bkr_mesh_destroy(BkMesh m);
void     bkr_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx);
int      bkr_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out);
BkTexture bkr_target_snapshot(BkTarget t);
int      bkr_snap_caps(BkSnapCaps *c);
int      bkr_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out);
void     bkr_present(void);

/* 1 when the backend thread (or the lag simulation) is active */
int  bkq_active(void);
/* Wait until the backend has executed everything queued (and is idle). Any thread that is not the backend thread. The movie player calls it before it takes the
 * top screen. No-op with the split off. */
void bkq_drain(void);
/* Task 8.6: bkq_drain with a limit: 0 = done, -1 = the backend thread did not answer within ms (it is dead for good: bkq_is_dead). */
int  bkq_drain_ms(uint32_t ms);
int  bkq_is_dead(void);
/* Run fn() on the backend thread (the thread that owns the GPU / screens), in queue order; directly when the split is off. For screen flushes. */
void bkq_call(void (*fn)(void));
/* Task 6.17: the stall detector. Call it every 100 ms or so from a thread that is neither the render thread nor the backend thread (the 3DS watchdog thread does). When a thread has sat in a
 * wait for ZERO_BKSTALL_MS (3000) ms without any command being published or executed, one block goes to the log (what each thread waits on, queue positions, the last 16 commands). No-op with the split off. */
void bkq_watch(void);
/* The statistics (static buffer, several lines separated by newline), "" when the split was never on. */
const char *bkq_report(void);
uint64_t bkq_stat_us(int which);      /* task 6.38, cumulative us for the bench csv: 0 render thread waiting for the backend, 1 backend thread busy, 2 backend thread inside present; 0 with the split off */
/* Task 7.17 (ZERO_BKSNAP=1, console key bksnap=1; needs the backend thread): bk_target_snapshot answers at once when the result is certain (backend.h, BkSnapCaps); see
 * docs/phase7/7.17-async-snapshot.md. out[0] snapshots queued without a wait, out[1] snapshots answered by a wait, out[2..9] those waits by reason (no prediction possible, bad target,
 * no presented frame yet, no free slot, slot never used before, texture table, no virtual id or accounting lost, backend dead or shutting down), out[10] predicted success but the backend
 * refused (a bug: logged loudly), out[11] 1 when the mode is on. */
void bkq_snap_stats(uint32_t out[12]);
#endif
