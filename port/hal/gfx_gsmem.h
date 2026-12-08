/* GS local memory model: page generations, bulk reads and upload skipping (task 2.3).
 * Included by gfx_internal.h (HAL) and by the render core (texcache). Fixed-width types only.
 *
 * Memory is 4 MiB = 512 pages of 8 KiB (2048 words, 32 blocks of 64 words). Block numbers are the GS block addresses (BP, TBP0, CBP:
 * 14 bits, wrapping at 16384). */
#ifndef GFX_GSMEM_H
#define GFX_GSMEM_H

#include <stdint.h>

#define GSM_PAGES 512u

/* Model access, repeated here from gfx_internal.h for tests and the render core. gsmem_put is a write that is not an upload (it ends the deferred
 * upload regime); gsmem_get applies deferred uploads first. */
void gsmem_reset(void);
void gsmem_put(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v, int known);
uint32_t gsmem_get(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, int *known);

/* Incremented whenever any word of the model changes value (a write of an equal value changes nothing). Cheap validity
 * test: a cache entry that was validated at epoch E is still valid at epoch E. */
extern uint32_t gsmem_epoch;

/* Generation counter of page `page` (0..511): incremented once per changed word written into it. Never decreases. */
uint32_t gsmem_page_gen(uint32_t page);
/* Sum of the generations of the pages that contain blocks b0..b1 inclusive (block numbers mod 16384). The sum is equal
 * between two instants iff no page of the range was written in between (generations only grow). */
uint64_t gsmem_blocks_gen_sum(uint32_t b0, uint32_t b1);
/* Same for the pages a w x h pixel rectangle at (x,y) of a buffer (psm, bp, bw) touches. */
uint64_t gsmem_rect_gen_sum(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Hash of the words in those pages (the model as it is: call gsmem_materialize() first if uploads may be deferred). Equal = same texels. */
uint64_t gsmem_rect_hash(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Block extent (first, last, as block numbers before wrapping) of the same rectangle. */
void gsmem_rect_blocks(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       uint32_t *b0, uint32_t *b1);

/* Bulk read of a pixel rectangle (no per-pixel call). Output element size by psm:
 *   32-bit u32: psm 0, 48 (the word), 1, 49 (low 24 bits);  16-bit u16: 2, 10, 50, 58;  u8: 19, 27 (T8, T8H), 20, 36, 44 (4-bit value 0..15).
 * Returns 0 for an unsupported psm. */
int gsmem_read_rect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *out);

/* ---- upload skipping (design decision 8) ---- */
/* mode 0 off, 1 sparse sample + deferred verification (default), 2 full compare before skipping. Env ZERO_UPLOAD_SKIP=0|1|2
 * is read at first use; gsmem_set_upskip() overrides it. */
void gsmem_set_upskip(uint32_t mode);
uint32_t gsmem_get_upskip(void);

typedef struct GsUpStats {
    uint64_t uploads, bytes;               /* host->local uploads offered to the filter, and their bytes */
    uint64_t deferred, deferred_bytes;     /* uploads whose model write was deferred (same as the reference sequence) */
    uint64_t late, late_bytes;             /* deferred uploads that had to be written after all (a read, a difference, a short tick) */
    uint64_t skipped, skipped_bytes;       /* = deferred - late: uploads never written (filled in by gsmem_upskip_stats) */
    uint64_t compared_bytes;               /* bytes compared by the sample / full compares */
    uint64_t flushes;                      /* times deferred uploads were written to the model */
    uint64_t breaks, regimes, disturbs, nosrc, overflow;   /* sequence differences, new reference sequences, non-upload writes, uploads without source, log overflows */
    uint64_t stale;                        /* borrowed deferred uploads whose source sample no longer matched the reference when they were written (6.3) */
    uint64_t rot_checked, rot_bad;         /* the per-tick rotating full compare, and how many found a change the sample missed */
    uint32_t slots, pending, retained_bytes;   /* reference length, deferred uploads now, bytes held */
    uint32_t oom_n, oom_first_tick, oom_last_tick; /* task 6.52: failed up_alloc calls over the run (upload skipping voided for that tick), first and last tick */
    uint64_t oom_bytes;                    /* ... and the bytes they asked for */
} GsUpStats;
void gsmem_upskip_stats(GsUpStats *s);
void gsmem_upskip_reset_stats(void);
void gsmem_texid_stats(uint64_t *skipped, uint64_t *skipped_bytes, uint64_t *claims, uint64_t *bad);   /* task 6.24: compares replaced by an identity / claims checked in texid=2 / claims the full compare refuted */

/* Verify every deferred (skipped) upload; apply the ones that differ. After this the model equals what it would be with
 * skipping off. For tests and at exit. Returns the number of uploads that had to be applied. */
uint32_t gsmem_sync_all(void);
/* Same, but only if a deferred upload overlaps the pixel rectangle (readback, local copy). Called by the HAL before it reads the rectangle
 * with gsmem_get_nosync (the plain gsmem_get always materializes, which is what tests want). */
uint32_t gsmem_get_nosync(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, int *known);
/* Task 6.13: local -> local copy of a w x h rectangle (the pixel loop of a GS local copy, in blocks where the formats and positions allow). Ends the deferred-upload regime like gsmem_put,
 * the caller has called gsmem_sync_rect for both rectangles. Returns nonzero iff every source word was ever written. */
int gsmem_copy_rect(uint32_t spsm, uint32_t sbp, uint32_t sbw, uint32_t sx, uint32_t sy, uint32_t dpsm, uint32_t dbp, uint32_t dbw, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
void gsmem_sync_rect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Task 6.48: the same for the destination of a local copy about to be made (call it instead of gsmem_sync_rect for the destination, before gsmem_copy_rect). With copylazy=1 it does nothing: gsmem_copy_rect orders the
 * pending entries itself (a deferred copy that overwrites pending writes does not have to make them real). */
void gsmem_copylazy_stats(uint64_t *deferred, uint64_t *written, uint64_t *dropped, uint64_t *verify_bad);   /* task 6.48 counters (tests) */
void gsmem_sync_rect_dst(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Texture-cache validity with deferred uploads (the model lags the logical state while uploads are deferred):
 * gsmem_epoch_now() is gsmem_epoch, or 0 while deferred uploads are pending (the epoch cannot be trusted then).
 * gsmem_stamp() is nonzero (regime, number of uploads so far this tick) while the tick equals the reference sequence: two instants with the
 * same stamp have the same logical memory contents. gsmem_materialize() writes the deferred uploads into the model. */
uint32_t gsmem_epoch_now(void);
uint64_t gsmem_stamp(void);
void gsmem_materialize(void);
/* Called once per tick (vsync): decides whether the tick repeated the reference sequence, the rotating full compare, the optional per-tick log (ZERO_UPSKIP_LOG). */
void gsmem_tick(uint32_t tick);
/* Task 6.56 (diagnostics, port/hal/gfx_gsmem.c): phase of the interval after tick marker `tick`; dead-write statistics (ZERO_DEADSTAT); test knob ZERO_DROPUP. */
void gsmem_set_phase(uint32_t tick, int drawn);
void gsmem_dead_write(int copy, uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t src);
int gsmem_drop_wanted(int copy);
void gsmem_dead_ctx(int copy);
int gsmem_phase_drawn(void);
/* FNV-1a 64 of the whole 4 MiB model (tests). Does not sync. */
uint64_t gsmem_hash(void);
/* Words of the model, read only (tests). */
const uint32_t *gsmem_words(void);

/* Host->local data (host layout, `have` bytes) written into the model rectangle; the pixel loop of an upload. */
void gsmem_write_host(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      const uint8_t *data, uint32_t have);
/* task 6.68: the write path as it was before the new 8-bit / 4-bit block kernels (unit test, upbench), and the prefetch switches (key uppld, bits 0..2; default 0) */
void gsmem_write_host_old(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          const uint8_t *data, uint32_t have);
void gsmem_set_uppld(int v);
void gsmem_upbench(void);        /* task 6.68: start-up micro-benchmark (key upbench), prints with plat_log */

typedef struct GsUpDesc {
    uint32_t psm, bp, bw, x, y, w, h;
    uint32_t src;            /* EE source address of the first byte of pixel data, 0 = unknown (never skipped) */
    uint32_t epoch;          /* task 6.24 (texid): identity epoch of the source data (the data of src is that of epoch N, by the rule of 6.14); 0 = unknown: the data is compared */
} GsUpDesc;
/* Offer an upload of `have` of `need` bytes in `buf` (malloc'ed). Returns 1: skipped, the module owns `buf` now (the caller
 * must not touch or free it). Returns 0: the caller writes the model (gsmem_write_host) and then calls
 * gsmem_upload_written(), which may keep `buf` (returns 1: owned by the module) or not (returns 0). */
int gsmem_upload_offer(const GsUpDesc *d, uint8_t *buf, uint32_t have, uint32_t need);
int gsmem_upload_written(const GsUpDesc *d, uint8_t *buf, uint32_t have, uint32_t need);
/* Task 6.3, zero-copy variants for data that stays in EE memory (valid until the end of the tick, see up_materialize in gfx_gsmem.c). offer_ref: 1 = deferred,
 * the module keeps only the pointer; 0 = write the model from `src`, then call written_ref(), which copies the data if it becomes part of the reference. */
int gsmem_upload_offer_ref(const GsUpDesc *d, const uint8_t *src, uint32_t need);
int gsmem_upload_offer_alias(const GsUpDesc *d, const uint8_t *src, uint32_t need);   /* task 6.16 */
void gsmem_upload_written_ref(const GsUpDesc *d, const uint8_t *src, uint32_t have, uint32_t need);

#endif
