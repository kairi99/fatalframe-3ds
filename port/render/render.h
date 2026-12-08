/* Render core public interface (task 2.2): GS state tracking, primitive assembly, batching, state mapping.
 * Portable C, game ABI flags, no libctru. Input: the render sink (gfx_sink.h). Output: backend.h calls.
 * Everything declared here besides render_sink() is for tests, tools and the platform glue. */
#ifndef PORT_RENDER_H
#define PORT_RENDER_H

#include <stdint.h>
#include "backend.h"
#include "../hal/gfx_sink.h"

/* Which ticks are drawn (design decision 1): the primitives that follow the vsync of a tick whose field equals
 * `draw_field` are drawn, the others are dropped (registers and uploads are still processed). RENDER_DRAW_ALL draws every tick.
 * Default 0 (env ZERO_DRAW_FIELD=0|1|all overrides it at the first render_sink() call). */
#define RENDER_DRAW_ALL 2
void render_set_draw_field(uint32_t field);
/* The ONE place that decides which ticks are dropped (task 6.7). The renderer asks it at every tick marker; the game asks it (port/hal/devskip.c, through a weak
 * reference) to skip building the 3D packets of a tick that will be dropped. Pure function of `field` (tick & 1) after the first call; safe on any thread. */
int render_tick_drawn(uint32_t field);
/* Task 6.28: the same decision by tick number (field = tick & 1). With the governor (ZERO_C3D_GOV=1) the answer follows the schedule of port/render/pace_gov.h; both threads get the same one. */
int render_tick_drawn_t(uint32_t tick, uint32_t field);
/* 1 = the build landing in this tick must run in full (drawn ticks; with the governor also the dropped ticks of the draw field's parity, see render.c). dskip=1 skips the others. */
int render_tick_built_t(uint32_t tick, uint32_t field);

typedef struct RenderStats {
    uint32_t frames_drawn;      /* frames that were presented */
    uint32_t frames_dropped;    /* frames whose primitives were dropped by the draw-every-second-tick rule */
    uint32_t draws;             /* bk_draw calls, total */
    uint32_t tris;              /* triangles handed to bk_draw, total */
    uint32_t prims;             /* GS primitives assembled, total (drawn frames only) */
    uint32_t mscal;             /* VIF1 MSCAL/MSCALF/MSCNT seen (counted, not drawn) */
    uint32_t unsupported;       /* distinct "render: unsupported" log lines written */
    uint32_t last_draws;        /* draws of the most recent presented frame */
    uint32_t last_tris;
    uint32_t last_mscal;        /* MSCALs of the most recent frame */
    uint32_t dropped_prims;     /* primitives lost to a full frame buffer */
    uint32_t wcopies;           /* task 8.8: sprites of a same-frame copy of the picture into a work buffer (retained picture, no draw) */
    uint32_t woffscreen;        /* task 8.8: draws into a work buffer that is not such a copy (real off-screen target) */
} RenderStats;
const RenderStats *render_stats(void);

/* Forget all GS state and statistics (tests). Does not touch the backend. */
void render_reset(void);

/* The ALPHA register mapping (design decision 11). `alpha` is the 64-bit ALPHA_n value (A,B,C,D in bits 0..7, FIX in
 * bits 32..39). Sets blend, blend_op, blend_src, blend_dst, blend_const in *s. Returns 1 if the combination has an exact
 * fixed-function equivalent; returns 2 if a coefficient 1 + C (above 1) was replaced by 1 (ALPHA 0x41 and 0x49, task 8.3: a documented approximation, the state is filled);
 * returns 0 after setting normal source-alpha blending (the fallback) otherwise. Pure function, no logging (the core logs once per unsupported value). */
int render_map_alpha(uint64_t alpha, BkState *s);

/* TEST.AFAIL (task 8.3): `atst` = BK_ATEST_*, `afail` = TEST.AFAIL (0 KEEP, 1 FB_ONLY, 2 ZB_ONLY, 3 RGB_ONLY). Adjusts atest_func / depth_write / color_mask of *s, which
 * already hold the state of the normal pass. Returns 1 if exact (ATST NEVER or ALWAYS, or KEEP), 0 if the case needs a second pass (any other ATST; *s unchanged = KEEP). Pure. */
int render_map_afail(uint32_t atst, uint32_t afail, BkState *s);

/* ---- texture cache (task 2.3, texcache.c / texconv.c; docs/phase2/2.3-texture-cache.md) ---- */
typedef struct TexKey {
    uint32_t tbp0, tbw, psm;    /* TEX0 TBP0 (block address), TBW (width in 64-texel units), PSM */
    uint32_t tw, th;            /* log2 of width / height (TEX0 TW, TH); the cache clamps them to 10 (1024) */
    uint32_t cbp, cpsm, csa;    /* CLUT block pointer, CLUT pixel format, CLUT offset: 0 for non-indexed PSM */
    uint32_t texa;              /* TEXA: TA0 | AEM<<8 | TA1<<16, only for PSM / CPSM formats where it matters, else 0 */
    uint32_t flags;             /* bit0: TCC (texture alpha used), bit1: CSM2 (CLUT addressed through TEXCLUT) */
    uint32_t texclut;           /* CSM2 only: TEXCLUT CBW | COU<<6 | COV<<12, else 0 */
    uint32_t wm;                /* CLAMP.WMS | WMT<<2, only the region modes (2, 3) are kept, a plain mode is stored as 0 */
    uint32_t region[4];         /* CLAMP MINU, MAXU, MINV, MAXV when wm != 0, else 0 */
} TexKey;

/* What the core needs besides the handle: the texture coordinates it emitted are normalised to the GS texture size, the
 * texture it binds may be a baked window (region clamp / repeat) or a render target of another size:  u' = u * su + ou,
 * v' = v * sv + ov. wrap_s/wrap_t are BK_WRAP_* values for the bound texture (a baked window turns REGION_* into CLAMP/REPEAT). */
typedef struct TexInfo {
    BkTexture tex;
    float su, ou, sv, ov;
    uint8_t wrap_s, wrap_t;
    uint8_t from_target;        /* 1: the texture is a render target's (display or off-screen) */
    uint8_t pad;
} TexInfo;

/* Look a key up (convert from the GS memory model on a miss or when a page generation changed). Returns the backend texture,
 * 0 = none (the draw is then untextured). */
BkTexture texcache_lookup(const TexKey *k);
int texcache_lookup_ex(const TexKey *k, TexInfo *out);          /* returns 0 and tex = 0 on failure */
/* A host->local upload finished (gfx_sink.h image()). Always returns 0: the cache validates by page generations, the HAL does the skipping. */
int texcache_image(const GfxXfer *x, const uint8_t *data, uint32_t nbytes);
/* Frame number of the frame being drawn (render core, at bk_frame_begin). Textures used in the current or the previous frame are
 * never updated in place or evicted; retired textures are destroyed two frames after their last use. */
void texcache_frame(uint32_t frame);
void texcache_reset(void);                                      /* destroys every texture */
/* Byte budget of converted texture data (default 8 MiB, env ZERO_TEX_BUDGET_MB; derivation in docs/phase6/6.11-content-fixes.md); eviction is least recently used. */
void texcache_set_budget(uint32_t bytes);
uint32_t texcache_purge(void);   /* task 6.82: drop all cached textures (render thread drained); returns the entries dropped */
uint32_t texcache_budget(void);
/* Output format policy: 0 = RGBA5551 when alpha is two-level, else RGBA8 (default, design decision 9); 1 = always RGBA8. */
void texcache_set_policy(uint32_t policy);

typedef struct TexStats {
    uint32_t lookups, hits, epoch_hits;     /* epoch_hits: hit without looking at a page generation */
    uint32_t stamp_hits, same_content;      /* hit vouched for by a deferred-upload position stamp; rebuild that produced identical pixels (no backend call) */
    uint32_t raw_hits;                      /* generations moved but the words of the pages are the same: validated by hashing the pages, no conversion */
    uint32_t converts, updates, creates;    /* conversions (= updates + creates), in-place bk_texture_update, bk_texture_create calls */
    uint32_t evictions, retired_destroyed;
    uint32_t entries, bytes, bytes_peak;    /* live entries, texture bytes held, peak */
    uint32_t fmt5551, fmt8888;              /* live entries by format */
    uint32_t over_budget;                   /* times an allocation had to exceed the budget (everything evictable was in use) */
    uint32_t refused, bytes_peak_all;       /* task 6.11: textures refused (draw untextured) because even the hard cap (budget + 1/8) was exceeded; peak of live + retired-not-yet-destroyed bytes */
    uint32_t reconverts;                    /* conversions of a key that had been evicted before */
    uint64_t reconvert_pixels;              /* pixels of those conversions (the cost of the churn: instructions per converted pixel from tools/port/arm_icount_gfx.py) */
    uint32_t target_hits, target_unsupported;
    uint32_t unsupported_psm, region_fallback;
    uint64_t convert_pixels;
} TexStats;
/* Render targets as textures (decision 10). The core's target tables: the display buffer bases (FBP values seen in DISPFB1/2, each a 640x224
 * CT32 field buffer of FBW 10) and the off-screen targets. A texture whose pages are covered by one of them is not converted from the
 * GS memory (the model holds no rendered pixels): the target's own texture is returned instead. Rule, stated in full in the doc:
 *   - exact match: TBP0 == FBP*32, TBW == FBW, same storage class (CT32/CT24 or CT16/CT16S): the texture is the top-left (1<<TW) x (1<<TH)
 *     window of the target; u' = u * W / target_w, v' = v * H / target_h (display: target_w = 640, target_h = 224, the field the core maps to
 *     320x240); a window larger than the target reads beyond its edge (wrap then acts on the target size).
 *   - any other overlap (other base, width, class, or partial): not supported, counted and logged by the caller, the cache converts the stale model.
 *   - no overlap, or the target is not `valid` (the game uploaded textures into the pages after it last drew there; VRAM is time-shared): returns 0 and
 *     the normal cache lookup applies.
 * Returns 1 and fills *ti if the texture is a target's; returns 0 otherwise (*unsupported = 1 if the pages overlap a target but cannot be mapped). */
typedef struct TexTarget {
    uint32_t fbp, fbw, psm, w, h;           /* FRAME FBP (pages), FBW (64-pixel units), PSM, size in target pixels */
    BkTarget id;
    uint32_t valid;                         /* 1 while the target holds rendered pixels newer than any upload into its pages */
} TexTarget;
int texcache_target_lookup(const TexKey *k, const uint32_t *disp_fbp, uint32_t ndisp, const TexTarget *tg, uint32_t ntg, TexInfo *ti);
const TexStats *texcache_stats(void);
void texcache_note_target(int hit);                              /* render core: a lookup was served by a render target (1) / could not be (0) */

/* The converter alone, for tests and tools (texconv.c): no cache, no backend. The pixels live in an internal scratch buffer
 * valid until the next call. Returns 0 on failure (unsupported PSM / CPSM). `*fmt` is BK_FMT_RGBA8 or BK_FMT_RGBA5551; w, h are
 * the texture size (power of two). Layout: row-major, top row first, no padding; RGBA8 = bytes R,G,B,A (A = GS alpha as is,
 * 0x80 = 1.0); RGBA5551 = little-endian u16 R<<11|G<<6|B<<1|A. */
int texconv_convert(const TexKey *k, uint32_t *w, uint32_t *h, uint32_t *fmt, const void **pixels, uint32_t *bytes);
#endif
