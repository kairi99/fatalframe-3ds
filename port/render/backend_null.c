/* Null render backend (task 2.4a): accepts every call of backend.h, draws nothing, counts. Used to measure the CPU cost of the render
 * core's front end on the 3DS. Textures keep no storage (sizes only). Frame buffers have the capacities of backend_drawlist.c except
 * vtx3 (4 MiB instead of 8). bk_read_depth returns 0 (the core falls back to the GS memory model). */
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "../platform/platform.h"
#include "backend_null.h"

#define VTX_CAP 65536u
#define IDX_CAP 393216u
#define VTX3_CAP (4u << 20)

BkNullStats bk_null_stats;
static BkFrameBuf fb;
static uint32_t next_tex = 1, next_tgt = 1;
#define MESH_SLOTS 2048u
static uint32_t mesh_nv[MESH_SLOTS];     /* vertex count per live mesh handle (statistics only) */

int bk_init(uint32_t out_w, uint32_t out_h)
{
    (void)out_w; (void)out_h;
    fb.vtx = (BkVertex *)(ALLOC_INJ("backend_null.frame_buffers") ? 0 : malloc(VTX_CAP * sizeof(BkVertex)));
    fb.idx = (uint16_t *)malloc(IDX_CAP * sizeof(uint16_t));
    fb.vtx3 = (uint8_t *)malloc(VTX3_CAP);
    if (!(fb.vtx && fb.idx && fb.vtx3)) ALLOC_DIE("backend_null.frame_buffers", VTX_CAP * sizeof(BkVertex) + IDX_CAP * sizeof(uint16_t) + VTX3_CAP);
    fb.vtx_cap = VTX_CAP; fb.idx_cap = IDX_CAP; fb.vtx3_cap = VTX3_CAP;
    return !(fb.vtx && fb.idx && fb.vtx3);
}
void bk_shutdown(void) { free(fb.vtx); free(fb.idx); free(fb.vtx3); memset(&fb, 0, sizeof fb); }

BkTexture bk_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels)
{
    (void)pixels;
    bk_null_stats.tex_creates++;
    bk_null_stats.tex_bytes += (uint64_t)w * h * (fmt == BK_FMT_RGBA8 ? 4u : 2u);
    return next_tex++;
}
void bk_texture_update(BkTexture t, const void *pixels) { (void)t; (void)pixels; bk_null_stats.tex_updates++; }
void bk_texture_destroy(BkTexture t) { (void)t; }
void bk_texture_tag(BkTexture t, const uint32_t *words, uint32_t n) { (void)t; (void)words; (void)n; }
BkTarget bk_target_create(uint32_t w, uint32_t h, uint32_t fmt) { (void)w; (void)h; (void)fmt; return next_tgt++; }
BkTexture bk_target_texture(BkTarget t) { return 0x80000000u | t; }
void bk_target_destroy(BkTarget t) { (void)t; }

void bk_frame_begin(BkFrameBuf *out, uint32_t frame)
{
    (void)frame;
    *out = fb;
    bk_null_stats.frame_draws = bk_null_stats.frame_verts = 0;
}
void bk_set_state(const BkState *s) { (void)s; }
void bk_set_uniforms(const void *block, uint32_t nbytes) { (void)block; (void)nbytes; }
static void count(uint32_t nidx, uint32_t nvtx)
{
    bk_null_stats.draws++; bk_null_stats.frame_draws++;
    bk_null_stats.tris += nidx / 3; bk_null_stats.verts += nvtx; bk_null_stats.frame_verts += nvtx;
}
void bk_draw(uint32_t first, uint32_t nidx) { (void)first; count(nidx, nidx); }
void bk_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx) { (void)first; (void)vtx3_off; count(nidx, nvtx); }
BkMesh bk_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx)
{
    uint32_t i;
    (void)family; (void)vtx; (void)idx; (void)nidx;
    for (i = 1; i < MESH_SLOTS; i++)
        if (!mesh_nv[i]) { mesh_nv[i] = nvtx ? nvtx : 1; return i; }
    return 0;
}
void bk_mesh_destroy(BkMesh m) { if (m < MESH_SLOTS) mesh_nv[m] = 0; }
void bk_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx) { (void)first_idx; count(nidx, m < MESH_SLOTS ? mesh_nv[m] : 0); }
int bk_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out) { (void)t; (void)x; (void)y; (void)w; (void)h; (void)out; return 0; }
BkTexture bk_target_snapshot(BkTarget t) { (void)t; return 0; }
int bk_snap_caps(BkSnapCaps *c) { (void)c; return 0; }
int bk_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out) { (void)t; (void)x; (void)y; (void)w; (void)h; (void)out; return 0; }
void bk_present(void)
{
    bk_null_stats.frames++;
    if (bk_null_stats.frame_draws > bk_null_stats.max_frame_draws) bk_null_stats.max_frame_draws = bk_null_stats.frame_draws;
    if (bk_null_stats.frame_verts > bk_null_stats.max_frame_verts) bk_null_stats.max_frame_verts = bk_null_stats.frame_verts;
}
