/* Render backend interface (task 2.2). FROZEN: tasks 2.3 (texture cache), 2.4 (citro3d) and 3.x are written against this header
 * and gfx_sink.h.
 *
 * ABI rule (same as platform.h): fixed-width integer types, float and pointers only; no enums (the game's -fno-short-enums
 * and the 3DS toolchain's default differ), no game or libctru headers. A backend implementation is compiled with the
 * toolchain's defaults and linked statically; the render core calls plain functions, no function-pointer table.
 * Implementations: port/render/backend_drawlist.c (Linux, records the draw list for tests), port/platform/3ds (2.4, citro3d).
 *
 * Coordinates and conventions
 *  - Output space is 320x240, origin top-left, +y down, units = output pixels. The backend centres it on the 400x240 top
 *    screen (offset 40, 0). The core has already done the 640x224 -> 320x240 mapping (decision 2).
 *    Render targets other than the display are addressed 1:1 in their own pixels (no 320x240 mapping).
 *  - Depth z: 0..1, LARGER = NEARER (GS convention). Depth functions below use that sense; do not flip the range.
 *  - Colours: vertex colour is RGBA8 with R,G,B as written by the game (0x80 = 1.0 in GS modulation) and A
 *    PRE-DOUBLED by the core: A_vertex = min(2*A_gs, 255), so GS alpha 0x80 (= 1.0) is 255. All alpha values in this interface
 *    (blend constant, alpha reference, vertex alpha) use that "doubled" scale. Texture alpha is stored as the GS value
 *    (texture cache, task 2.3) and the TEV modes below apply the x2.
 *  - Triangles: GS winding is preserved (strips are flipped per triangle so every triangle of a strip has the winding of
 *    the first); sprites are emitted with a fixed winding. In 2D the cull mode is always BK_CULL_NONE.
 */
#ifndef PORT_RENDER_BACKEND_H
#define PORT_RENDER_BACKEND_H

#include <stdint.h>

typedef uint32_t BkTexture;   /* 0 = none */
typedef uint32_t BkTarget;    /* 0 = the display target (the one presented) */

/* ---- pixel formats (BkTexture / BkTarget) ---- */
#define BK_FMT_RGBA8    0u   /* bytes R,G,B,A */
#define BK_FMT_RGBA5551 1u   /* little-endian u16: R bits 15..11, G 10..6, B 5..1, A bit 0 (PICA native) */
#define BK_FMT_RGB565   2u   /* u16: R 15..11, G 10..5, B 4..0 */
#define BK_FMT_RGBA4    3u   /* u16: R 15..12, G 11..8, B 7..4, A 3..0 */

/* ---- state enums (plain constants) ---- */
#define BK_BLEND_OFF       0u   /* no blending: result = source */
#define BK_BLEND_ON        1u   /* result = op(src * blend_src, dst * blend_dst) */
/* blend factors (GS alpha scale: 255 here = 1.0) */
#define BK_BF_ZERO         0u
#define BK_BF_ONE          1u
#define BK_BF_SRC_ALPHA    2u
#define BK_BF_ONE_MINUS_SRC_ALPHA 3u
#define BK_BF_DST_ALPHA    4u
#define BK_BF_ONE_MINUS_DST_ALPHA 5u
#define BK_BF_CONST_ALPHA  6u   /* blend_const */
#define BK_BF_ONE_MINUS_CONST_ALPHA 7u
/* blend equations */
#define BK_OP_ADD          0u   /* src*sf + dst*df */
#define BK_OP_SUB          1u   /* src*sf - dst*df */
#define BK_OP_REV_SUB      2u   /* dst*df - src*sf */

#define BK_DEPTH_NEVER     0u
#define BK_DEPTH_ALWAYS    1u
#define BK_DEPTH_GEQUAL    2u
#define BK_DEPTH_GREATER   3u

/* alpha test (compared against the post-TEV alpha, doubled scale); numbering = GS TEST.ATST */
#define BK_ATEST_NEVER     0u
#define BK_ATEST_ALWAYS    1u
#define BK_ATEST_LESS      2u
#define BK_ATEST_LEQUAL    3u
#define BK_ATEST_EQUAL     4u
#define BK_ATEST_GEQUAL    5u
#define BK_ATEST_GREATER   6u
#define BK_ATEST_NOTEQUAL  7u

#define BK_CULL_NONE       0u
#define BK_CULL_CW         1u   /* drop clockwise (in output pixels, y down) triangles */
#define BK_CULL_CCW        2u

/* texture environment. "tex" = sampled texel, "vtx" = interpolated vertex colour. All x2 factors saturate at 1.0.
 *   BK_TEV_VERTEX       rgb = vtx.rgb               a = vtx.a                    (untextured)
 *   BK_TEV_MODULATE     rgb = tex.rgb * vtx.rgb * 2 a = tex.a * vtx.a * 2        (GS TFX=0, TCC=1)
 *   BK_TEV_MODULATE_RGB rgb = tex.rgb * vtx.rgb * 2 a = vtx.a                    (GS TFX=0, TCC=0)
 *   BK_TEV_DECAL        rgb = tex.rgb               a = tex.a * 2                (GS TFX=1, TCC=1)
 *   BK_TEV_DECAL_RGB    rgb = tex.rgb               a = vtx.a                    (GS TFX=1, TCC=0)
 * (tex.a is the GS texture alpha scaled /255, so GS 0x80 gives 0.5 and the x2 brings it to 1.0.) */
#define BK_TEV_VERTEX       0u
#define BK_TEV_MODULATE     1u
#define BK_TEV_MODULATE_RGB 2u
#define BK_TEV_DECAL        3u
#define BK_TEV_DECAL_RGB    4u

#define BK_FILTER_NEAREST  0u
#define BK_FILTER_LINEAR   1u

/* texture addressing; numbering = GS CLAMP.WMS/WMT. The region modes carry their window in BkState.wrap_region
 * (texel units, GS MINU/MAXU/MINV/MAXV). A backend may approximate region modes (REGION_CLAMP by CLAMP, REGION_REPEAT by
 * REPEAT) and must say so in its doc; the core does not rewrite coordinates. */
#define BK_WRAP_REPEAT        0u
#define BK_WRAP_CLAMP         1u
#define BK_WRAP_REGION_CLAMP  2u
#define BK_WRAP_REGION_REPEAT 3u

/* Complete fixed-function pipeline state. The core zeroes the whole struct (padding included) before filling it, so
 * two states are equal iff memcmp() says so. 44 bytes. */
typedef struct BkState {
    uint32_t target;          /* BkTarget drawn into */
    uint32_t texture;         /* BkTexture, 0 if tev == BK_TEV_VERTEX */
    uint16_t scissor[4];      /* x0, y0, x1, y1 in the target's pixels, x1/y1 exclusive */
    uint16_t wrap_region[4];  /* MINU, MAXU, MINV, MAXV */
    uint8_t  blend;           /* BK_BLEND_* */
    uint8_t  blend_op;        /* BK_OP_* */
    uint8_t  blend_src;       /* BK_BF_* */
    uint8_t  blend_dst;       /* BK_BF_* */
    uint8_t  blend_const;     /* constant alpha for BK_BF_*CONST_ALPHA, doubled scale */
    uint8_t  depth_func;      /* BK_DEPTH_* (BK_DEPTH_ALWAYS = test off) */
    uint8_t  depth_write;     /* 0/1 */
    uint8_t  atest_func;      /* BK_ATEST_* (BK_ATEST_ALWAYS = off) */
    uint8_t  atest_ref;       /* doubled scale */
    uint8_t  color_mask;      /* bit0 R, bit1 G, bit2 B, bit3 A: 1 = channel is written */
    uint8_t  cull;            /* BK_CULL_* */
    uint8_t  tev;             /* BK_TEV_* */
    uint8_t  filter_min, filter_mag;   /* BK_FILTER_* */
    uint8_t  wrap_s, wrap_t;  /* BK_WRAP_* */
    uint8_t  family;          /* BK_FAM_*, 0 = the 2D path of 2.2 (task 3.2 took one of the two padding bytes; still 44 bytes) */
    uint8_t  pad[1];
} BkState;

/* Vertex: 24 bytes, the layout of the per-frame vertex buffer. */
typedef struct BkVertex {
    float    x, y;            /* output (or target) pixels */
    float    z;               /* 0..1, larger = nearer */
    float    u, v;            /* texel position / texture size, i.e. 0..1 across the texture (not flipped) */
    uint32_t rgba;            /* R | G<<8 | B<<16 | A<<24, alpha doubled (see above) */
} BkVertex;

/* Per-frame buffers, owned by the backend (linear memory on the 3DS) so the core writes them in place. Valid from
 * bk_frame_begin() until the next bk_frame_begin(). Indices are 16 bit, absolute into vtx[]. */
typedef struct BkFrameBuf {
    BkVertex *vtx;
    uint16_t *idx;
    uint32_t vtx_cap;         /* <= 65536 */
    uint32_t idx_cap;
    /* task 3.2: untransformed 3D vertices (formats below, one family per draw, 4-byte aligned), filled by the core's VU1 HLE.
     * Indices of a 3D draw live in idx[] too but are relative to the first vertex of that draw (bk_draw3d). */
    uint8_t *vtx3;
    uint32_t vtx3_cap;        /* bytes */
} BkFrameBuf;

/* ---- 3D (task 3.2, docs/phase3/3.2-vu1-hle.md) ----
 * The VU1 programs are replaced by vertex shaders (task 3.3), one per family; the core delivers untransformed attributes in the
 * vertex formats below plus one uniform block per draw (layouts: port/render/vu1hle.h). BkState.family selects format + shader. */
#define BK_FAM_2D        0u   /* BkVertex path of 2.2 */
#define BK_FAM_LIT       1u   /* rigid/skinned lit mesh: sgsuv DRAWTYPE2 / DRAWTYPE2W / DRAWTYPE0     -> BkVtxLit,    uniform BkUniMain */
#define BK_FAM_PRESET    2u   /* preset (room) mesh with baked colour: sgsuvp0/p2 DP0, DP2, DIVP0/2   -> BkVtxPreset, uniform BkUniMain */
#define BK_FAM_CASTER    3u   /* shadow caster (sgsuvs SHADOWDRAWTYPE2/0)                              -> BkVtxCaster, uniform BkUniShadow */
#define BK_FAM_RECEIVER  4u   /* shadow receiver (sgsuvs DPS, DIVPS)                                   -> BkVtxRecv,   uniform BkUniShadow */
typedef struct BkVtxLit    { float pos[3], nrm[3], st[2]; } BkVtxLit;                 /* 32 bytes */
typedef struct BkVtxPreset { float pos[3], nrm[3], st[2], baked[3]; } BkVtxPreset;    /* 44 bytes */
typedef struct BkVtxCaster { float pos[3], st[2]; } BkVtxCaster;                       /* 20 bytes */
typedef struct BkVtxRecv   { float pos[3]; } BkVtxRecv;                                /* 12 bytes */

static inline uint32_t bk_vtx3_stride(uint32_t family)
{
    return family == BK_FAM_LIT ? 32u : family == BK_FAM_PRESET ? 44u : family == BK_FAM_CASTER ? 20u : family == BK_FAM_RECEIVER ? 12u : 0u;
}

/* Uniform blocks: arrays of vec4 in the layout of the VU1 data memory (qword index = VU address), so every field has the
 * meaning documented in docs/phase0/0.6-vu1-inventory.md 3.1; the HLE adds the view qwords (see port/render/vu1hle.h for the index names).
 * BkUniMain: VU qwords 0..66 + view at 67, 68.  BkUniShadow: VU qwords 0..24 + view at 25, 26. */
#define BK_UNI_MAIN_QW   69u
#define BK_UNI_SHADOW_QW 27u
typedef struct BkUniMain   { float q[BK_UNI_MAIN_QW][4]; } BkUniMain;       /* 1104 bytes */
typedef struct BkUniShadow { float q[BK_UNI_SHADOW_QW][4]; } BkUniShadow;   /* 432 bytes */

/* Uniform block for the draws that follow (until the next call). Copied by the backend. `nbytes` is the size of the block of the
 * family in the current state (set with bk_set_state first). */
void bk_set_uniforms(const void *block, uint32_t nbytes);

/* Draw `nidx` indices (multiple of 3, triangle list) starting at idx[first]; index values are relative to the vertex at byte
 * offset `vtx3_off` of vtx3; `nvtx` = number of vertices of this draw (max index + 1) so the backend can upload just those. */
void bk_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx);

/* ---- persistent 3D meshes (task 6.4, docs/phase6/6.4-persistent-meshes.md) ----
 * A mesh keeps the vertices (format of `family`, `nvtx` of them) and the 16 bit triangle-list indices (relative to the first vertex of the mesh) in memory the
 * GPU reads, across frames. The core creates it from data it has already converted, then draws parts of it exactly like bk_draw3d draws parts of the frame buffer:
 * bk_set_state and bk_set_uniforms first, `nidx` indices from index `first_idx` of the mesh. The draw has the same content as bk_draw3d(first, nidx, off, nvtx)
 * with the same vertices and indices (the draw-list backend records exactly that). bk_mesh_create copies the data (the pointers are only valid during the
 * call) and returns 0 if it cannot (out of memory): the core then draws through the frame buffer. bk_mesh_destroy: the backend frees the storage after the
 * GPU is done with it (frames still in flight may use the mesh); a destroyed handle is never drawn again. Handles are not 2D/3D texture handles. */
typedef uint32_t BkMesh;   /* 0 = none */
BkMesh bk_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx);
void   bk_mesh_destroy(BkMesh m);
void   bk_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx);

/* ---- calls (all on the game thread; the core never calls them from a callback it does not own) ---- */

/* Start the backend once with the display size (320, 240). Returns 0 on success. */
int  bk_init(uint32_t out_w, uint32_t out_h);
void bk_shutdown(void);

/* Texture. w and h are powers of two between 1 and 1024 (GS TW/TH are log2 values, clamped to 10; a baked region window is padded to a
 * power of two by the cache, so the core never asks for anything else). The PICA minimum is 8: a backend that needs it pads
 * internally and scales u,v itself (the core passes u,v normalised to the w x h it asked for). Returns 0 on failure (out of memory),
 * never aborts. `pixels` may be NULL (contents undefined until bk_texture_update).
 *
 * PIXEL LAYOUT (task 2.3, pinned): `pixels` is PLAIN ROW-MAJOR, top row first, left to right, no padding, no swizzle: w*h texels of
 * 4 bytes (BK_FMT_RGBA8: bytes R,G,B,A) or 2 bytes (BK_FMT_RGBA5551: little-endian u16, see above) each. The core never produces the
 * PICA's 8x8 Morton tiling or its bottom-up row order; the backend converts when it copies the data into its own storage (the buffer
 * is only valid during the call). The core hands over RGBA8 and RGBA5551 only; RGB565/RGBA4 are not produced.
 *
 * ALPHA of cache textures (decision 11, task 2.3): RGBA8 stores the GS texel alpha unchanged (0x80 = 1.0 in GS terms, i.e. 0.502 as a
 * PICA value) and the TEV modes above apply their x2. RGBA5551 is used only for textures whose alpha is two-level {0, 0x80}: bit 0 means
 * GS 0x00 and bit 1 means GS 0x80. The backend therefore applies NO x2 to the alpha of a texture created as BK_FMT_RGBA5551 (texture alpha is
 * 0 or 1.0, and 1.0 stands for GS 0x80): MODULATE a = tex.a * vtx.a * 2, DECAL a = tex.a. The RGB x2 rules are unchanged. RGB of 5551
 * textures has 5 bits per channel (5551 expansion by the hardware, v<<3|v>>2).
 *
 * UPDATES: the core calls bk_texture_update only for a texture that no draw of the current or the previous frame used. A texture that
 * changes while it is still referenced gets a new handle and the old one is bk_texture_destroy()ed two drawn frames after its last use, so a
 * backend may destroy immediately. */
BkTexture bk_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels);
/* Task 6.83c: 1 when a handle returned by bk_texture_create could not be created by the backend after all (queued mode: the create runs later on the backend thread and the handle
 * is only a virtual id). The texture draws as nothing; the core drops the entry so a later lookup creates it again. Any thread; 0 for a valid handle, always 0 unqueued. */
int bk_texture_failed(BkTexture t);
/* Replace all pixels of an existing texture (same size and format). */
void bk_texture_update(BkTexture t, const void *pixels);
void bk_texture_destroy(BkTexture t);
/* Diagnostic only: associate `n` (<= 8) words that identify the contents (the texture cache key) so a draw-list dump can
 * show them. Real backends may ignore it. */
void bk_texture_tag(BkTexture t, const uint32_t *words, uint32_t n);

/* Offscreen render target (colour + depth) that can also be bound as a texture. Returns 0 on failure. The display target
 * (id 0) always exists after bk_init. */
BkTarget bk_target_create(uint32_t w, uint32_t h, uint32_t fmt);
/* The texture that views the colour of a target (valid until the target is destroyed). Task 2.3: bk_target_texture(0) is the DISPLAY
 * target's texture too (the game samples the display buffer: two draws per room frame with TBP0 0 and 0x8c0, CT32 1024x256). It views the
 * 320x240 output image as drawn so far in the frame (the backend may implement it as a copy made when the texture is first bound after a
 * draw into the target; the core binds it with u,v rescaled so that GS pixel (x, y) of the 640x224 field is at (x/640, y/224)). 0 if the
 * backend cannot sample the target (the core then falls back to converting the stale GS memory). Off-screen targets are viewed 1:1 with
 * u,v rescaled by (texture size / target size). Rows top to bottom as for textures. */
BkTexture bk_target_texture(BkTarget t);
/* Task 3.4: the other field buffer of the game's double buffer (effect_scr.c SubBlur samples TBP0 (count + 1) % 2 while drawing into count % 2): the display image as it
 * was at the end of the previous presented frame. The same conventions as bk_target_texture(0) (320x240 output image, u,v rescaled by the core to x/640, y/224); 0 if the backend
 * cannot. */
#define BK_TARGET_PREV 0xffffffffu
void bk_target_destroy(BkTarget t);

/* Begin a frame: returns the buffers to fill. `frame` = tick number, for diagnostics. */
void bk_frame_begin(BkFrameBuf *out, uint32_t frame);

/* ---- task 6.15: pipeline split (port/render/bkq.c, docs/phase6/6.15-render-pipeline-split.md) ----
 * The queue layer runs the backend on its own thread and fills the frame buffers on another, so it chooses the buffer set itself:
 *   bk_frame_sets      the buffer sets the backend owns (at most `max`; valid after bk_init, may be called from any thread, no GPU call); returns how many.
 *   bk_frame_begin_set bk_frame_begin for the set `set` (< the count above) instead of the next one in turn.
 *   bk_frames_done     number of frames (counted from 0) whose buffers neither the backend nor the GPU reads any more: the set of frame n may be
 *                      filled again once bk_frames_done() >= n + 1 (n = frames begun before it minus the set count... see bkq.c). Atomic read, any thread.
 * bk_frame_begin = bk_frame_begin_set on the next set in turn (2 sets alternate unless the backend is told otherwise). */
uint32_t bk_frame_sets(BkFrameBuf *out, uint32_t max);
void     bk_frame_begin_set(uint32_t set, uint32_t frame);
uint32_t bk_frames_done(void);
/* Task 6.83c: block until the GPU has finished every command list submitted so far and free the meshes waiting to be destroyed (for the movie decoder, which takes linear memory). Queued mode: bkq.c runs it on the backend thread and waits. */
void     bk_gpu_idle(void);
/* Task 7.11: the system takes the GPU away (HOME, sleep): start what the open frame has recorded or queued and wait for the GPU, at most ms; invalidate the backend's copies of GPU state.
 * 0 = done (or nothing open), -1 = the GPU did not finish. asleep: sleep / wake-up, which citro3d's own hook ignores. The caller parks the render thread first. */
int      bk_suspend_flush(uint32_t ms, int asleep);

/* Set the pipeline state for the draws that follow. The core calls this only when the state changed. */
void bk_set_state(const BkState *s);

/* Draw `nidx` indices (a multiple of 3) starting at idx[first] of the frame buffer: triangle list. Vertex and index data
 * in the frame buffer for this range are final before the call. */
void bk_draw(uint32_t first, uint32_t nidx);

/* Read back depth values of the pixel rectangle (x, y, w, h) of target `t` (in its pixels) as 32-bit words holding the GS
 * Z value (24 bit, z * 16777215 rounded) of each pixel, row by row. Returns 1 on success, 0 if the backend cannot (the
 * core then leaves the answer to the GS memory model). May stall the GPU; the game uses it once per frame (lens flare). */
int  bk_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out);

/* ---- task 8.3: retained pictures and colour read-back (docs/phase4/8.3-readbacks-and-gs-modes.md) ----
 * The game copies the picture it has just drawn (menu / pause backdrop, finder, photo): GS->EE read of the field buffer (sceGsExecStoreImage, later
 * uploaded again), or a GS local->local copy. The picture lives on the GPU; the core keeps it there instead of bringing the pixels to the CPU.
 *
 * bk_target_snapshot: a NEW texture holding a copy of the picture of `t` as of this point of the draw stream. `t` = 0: the display target as drawn so
 * far in the open frame (the last presented picture when no frame is open); BK_TARGET_PREV: the last presented picture. Same conventions as
 * bk_target_texture(0) (320x240 output image, rows top to bottom, the core rescales u,v to x/640, y/224). Later draws into the target do not change
 * it. Costs one GPU copy of 320x240 (a texture copy / display transfer inside VRAM on the 3DS). The core destroys it with bk_texture_destroy two
 * drawn frames after its last use (the rule of bk_texture_create). Returns 0 if the backend cannot (the core then keeps the old behaviour).
 * Task 6.16: a snapshot may be destroyed AT ONCE, whatever drew with it before: it is a GPU picture without CPU access, a backend with a fixed number of slots (the console: 4) rewrites the
 * slot only with GPU commands behind the draws that sampled it, in stream order. The core destroys a retired snapshot immediately (run setting snapfree=1); the two frame rule above is for the textures with CPU data.
 *
 * bk_target_read: copy the pixels of the rectangle (x, y, w, h) of the 320x240 output image of `t` (0 or BK_TARGET_PREV, as above) into `out`, w*h words
 * R | G<<8 | B<<16 | A<<24 (A = 255), row by row. Returns 1 on success, 0 if the backend cannot (the game then reads zeros). A real read-back: it
 * stalls until the GPU is idle for that picture; the core calls it only when the game reads a field buffer into memory (a few times per photo,
 * once per menu / finder open). */
BkTexture bk_target_snapshot(BkTarget t);

/* Task 7.17 (bksnap=1): what the render thread (stage A of bkq.c) may know about the result of bk_target_snapshot WITHOUT asking the backend. Constant after bk_init returned 0.
 * bk_snap_caps returns 0 when the backend cannot say (every snapshot is then asked for synchronously, as before); else it fills `c` and promises: a snapshot request SUCCEEDS when all hold
 *   - t is 0 or BK_TARGET_PREV;
 *   - at least `min_presents` frames were presented before it (a present counts only if a bk_frame_begin came before it since the last one);
 *   - fewer than `slots` snapshot textures are alive (taken and not yet bk_texture_destroy()ed; stream order: a destroy that precedes the request has taken effect);
 *   - `cold_ok` is 1, or the number of alive snapshots including this one is not larger than the largest number of snapshots that were alive together when one was answered with success
 *     (a slot used for the first time may fail to get its memory);
 *   - the texture table has a free entry: (textures alive that the core created) + (targets ever created) + `ntex_other` < `ntex`.
 * It does not promise anything about a request that fails these tests: it may fail or not (the core then asks, and waits). */
typedef struct { uint32_t slots, min_presents, cold_ok, ntex, ntex_other; } BkSnapCaps;
int bk_snap_caps(BkSnapCaps *c);
int  bk_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out);

/* End of frame: flush all draws and show the display target. */
void bk_present(void);

#endif
