/* Linux draw-list backend (task 2.2). See backend_drawlist.h. Compiled with the toolchain defaults (not game flags). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend_drawlist.h"
#include "../platform/platform.h"

#define VTX_CAP 65536u
#define IDX_CAP 393216u
#define VTX3_CAP (8u << 20)
#define MAXH 4096
#define MAXMESH 8192

static struct {
    FILE *f, *stats;
    uint32_t from, to, frame, in_range;
    BkVertex *vtx;
    uint16_t *idx;
    uint8_t *vtx3;
    BkVertex *vtxs[3]; uint16_t *idxs[3]; uint8_t *vtx3s[3];   /* task 6.15: buffer sets (2 alternate; ZERO_BKSETS up to 3) */
    uint32_t nsets, setno, frames_begun, frames_done;
    float uni[BK_UNI_MAIN_QW * 4];
    uint32_t nuni;
    BkState st;
    int have_state;
    uint32_t next_tex, next_tgt;
    struct { uint32_t w, h, fmt, ntag, tag[8]; uint8_t live, written; uint64_t hash; uint8_t *px; uint32_t snap_src; } tex[MAXH];   /* hash: FNV-1a of the pixels (task 2.3); px: copy of the pixels when ZERO_DRAWLIST_PIXELS is set (task 8.3) */
    int keep_px;                         /* ZERO_DRAWLIST_PIXELS: chunk TEXPIX follows every TEXTURE chunk (tools/drawlist/render_png.py needs the texels) */
    uint32_t *pic, snapshots;            /* bkdl_set_picture fixture for bk_target_read; snapshot counter */
    uint32_t snap_live, snap_peak, snap_refused, snap_max;   /* task 6.16: snapshot textures alive, their peak, refusals at the test limit ZERO_DL_SNAPMAX (0 = none; the 3DS backend has 4 slots) */
    uint32_t free_ids[MAXH], nfree;      /* destroyed texture handles are reused */
    uint32_t prev_tex;                   /* BK_TARGET_PREV (task 3.4), created on the first request */
    uint32_t tgt_tex[MAXH];              /* target -> texture handle; target 0 (display) has one too */
    FILE *fhash;                         /* ZERO_DRAWLIST_HASH: one line per presented frame, hash of everything drawn (state, vertices, indices, texture content) */
    uint64_t frame_hash;
    uint32_t frame_draws, frame_tris, frame_verts, npresent;
    int keep;
    BkdlDraw *draws;
    uint32_t ndraws, capdraws;
    int depth_set;
    uint32_t depth, depth_reads;
    int inited;
    struct { uint8_t *vtx; uint16_t *idx; uint32_t family, nvtx, nidx; uint8_t live; } mesh[MAXMESH];   /* task 6.4 persistent meshes */
    uint32_t mesh_free[MAXMESH], nmesh_free, next_mesh, mesh_live, mesh_peak;
    /* task 6.11: texture lifetime check (backend.h contract: a texture a draw of the current or the previous frame used is not destroyed or updated) */
    uint32_t nframe, tex_use[MAXH], tex_destroyed, tex_updated, tex_viol, dead_draws;   /* dead_draws (task 6.93): textured draws whose texture handle was destroyed (or never created) when the draw reached the backend */
    int in_frame;
} B;

#define FNV0 0xcbf29ce484222325ull
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static uint32_t texel_bytes(uint32_t fmt) { return fmt == BK_FMT_RGBA8 ? 4 : 2; }

/* The frame being recorded is nframe (begun) or nframe + 1 (between a present and the next begin: the core destroys retired textures there). A texture drawn in that frame or the
 * one before must stay as it is. The check is independent of the core's own bookkeeping: it follows the draws the backend actually received. */
static void tex_check(BkTexture t, const char *what)
{
    uint32_t rec = B.in_frame ? B.nframe : B.nframe + 1;
    if (t && t < MAXH && !B.tex[t].snap_src && B.tex_use[t] && B.tex_use[t] + 1 >= rec) {
        if (!B.tex_viol++)
            fprintf(stderr, "drawlist: TEXTURE LIFETIME VIOLATION: %s texture %u last drawn in frame %u, recording frame %u\n", what, (unsigned)t, (unsigned)B.tex_use[t], (unsigned)rec);
    }
}
static void tex_used(void)
{
    if (B.st.texture && B.st.texture < MAXH)
        B.tex_use[B.st.texture] = B.nframe;
}

static void w32(uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    fwrite(b, 1, 4, B.f);
}

static void chunk(uint32_t type, uint32_t size)
{
    w32(type);
    w32(size);
}

/* task 8.3: the texels of a texture, right after its TEXTURE chunk (only with ZERO_DRAWLIST_PIXELS=1) */
static void emit_texpix(uint32_t tex)
{
    uint32_t nb;
    if (!B.keep_px || !B.tex[tex].px)
        return;
    nb = B.tex[tex].w * B.tex[tex].h * texel_bytes(B.tex[tex].fmt);
    chunk(BKDL_CHUNK_TEXPIX, 16 + ((nb + 3) & ~3u));
    w32(tex); w32(B.tex[tex].w); w32(B.tex[tex].h); w32(B.tex[tex].fmt);
    fwrite(B.tex[tex].px, 1, nb, B.f);
    for (; nb & 3; nb++) fputc(0, B.f);
}

static void free_draws(void)
{
    uint32_t i;
    for (i = 0; i < B.ndraws; i++) {
        free(B.draws[i].vtx);
        free(B.draws[i].idx);
        free(B.draws[i].vtx3);
    }
    free(B.draws);
    B.draws = 0;
    B.ndraws = B.capdraws = 0;
}

static void shutdown_hook(void)
{
    if (B.tex_destroyed || B.tex_updated)
        if (B.snap_max || B.snap_refused)
            fprintf(stderr, "drawlist: snapshots: %u taken, %u alive at the end, peak %u alive, %u refused (limit %u)\n", B.snapshots, B.snap_live, B.snap_peak, B.snap_refused, B.snap_max);
        fprintf(stderr, "drawlist: texture lifetime: %u destroyed, %u updated, %u violations (%s)\n", B.tex_destroyed, B.tex_updated, B.tex_viol, B.tex_viol ? "LIFETIME VIOLATION" : "0 violations");
    if (B.dead_draws)
        fprintf(stderr, "drawlist: DEAD TEXTURE: %u textured draws used a destroyed texture handle (the 3DS backend draws them untextured)\n", B.dead_draws);
    B.tex_destroyed = B.tex_updated = 0;
    if (B.f) { fclose(B.f); B.f = 0; }
    if (B.stats) { fclose(B.stats); B.stats = 0; }
    if (B.fhash) { fclose(B.fhash); B.fhash = 0; }
}

int bk_init(uint32_t out_w, uint32_t out_h)
{
    const char *e;
    uint32_t k;

    (void)out_w; (void)out_h;
    if (B.inited)
        return 0;
    B.inited = 1;
    B.nsets = 2;
    if ((e = getenv("ZERO_BKSETS")) != NULL && atoi(e) >= 2 && atoi(e) <= 3) B.nsets = (uint32_t)atoi(e);
    for (k = 0; k < B.nsets; k++) {
        B.vtxs[k] = (BkVertex *)(ALLOC_INJ("drawlist.frame_buffers") ? 0 : malloc(VTX_CAP * sizeof(BkVertex)));
        B.idxs[k] = (uint16_t *)malloc(IDX_CAP * sizeof(uint16_t));
        B.vtx3s[k] = (uint8_t *)malloc(VTX3_CAP);
        if (!B.vtxs[k] || !B.idxs[k] || !B.vtx3s[k])
            ALLOC_DIE("drawlist.frame_buffers", VTX_CAP * sizeof(BkVertex) + IDX_CAP * sizeof(uint16_t) + VTX3_CAP);
    }
    B.vtx = B.vtxs[0]; B.idx = B.idxs[0]; B.vtx3 = B.vtx3s[0];
    B.setno = B.nsets - 1u;
    B.to = 0xffffffffu;
    if ((e = getenv("ZERO_DRAWLIST_FROM")) != NULL) B.from = (uint32_t)strtoul(e, 0, 0);
    if ((e = getenv("ZERO_DRAWLIST_TO")) != NULL) B.to = (uint32_t)strtoul(e, 0, 0);
    if ((e = getenv("ZERO_DRAWLIST")) != NULL && *e) {
        uint8_t hdr[16];
        B.f = fopen(e, "wb");
        if (!B.f)
            return 1;
        memset(hdr, 0, sizeof hdr);
        memcpy(hdr, "ZDRAWL", 6);
        hdr[8] = 1;
        fwrite(hdr, 1, 16, B.f);
    }
    if ((e = getenv("ZERO_DRAWLIST_STATS")) != NULL && *e)
        B.stats = fopen(e, "w");
    if ((e = getenv("ZERO_DRAWLIST_HASH")) != NULL && *e)
        B.fhash = fopen(e, "w");
    if ((e = getenv("ZERO_DRAWLIST_PIXELS")) != NULL && *e == '1')
        B.keep_px = 1;
    B.next_tex = 1;
    B.next_tgt = 1;
    B.tgt_tex[0] = bk_texture_create(320, 240, BK_FMT_RGBA8, 0);   /* the display target's texture (backend.h) */
    if (B.f) {                                                      /* task 8.3: tells render_png.py which texture handle is the display picture */
        chunk(BKDL_CHUNK_TARGET, 20);
        w32(0); w32(320); w32(240); w32(BK_FMT_RGBA8); w32(B.tgt_tex[0]);
    }
    atexit(shutdown_hook);
    return 0;
}

void bk_shutdown(void)
{
    shutdown_hook();
    free_draws();
    { uint32_t k; for (k = 0; k < B.nsets; k++) { free(B.vtxs[k]); free(B.idxs[k]); free(B.vtx3s[k]); } }
    memset(&B, 0, sizeof B);
}

BkTexture bk_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels)
{
    uint32_t id;
    if (B.nfree)
        id = B.free_ids[--B.nfree];
    else if (B.next_tex >= MAXH)
        return 0;
    else
        id = B.next_tex++;
    B.tex[id].w = w; B.tex[id].h = h; B.tex[id].fmt = fmt; B.tex[id].live = 1; B.tex[id].ntag = 0; B.tex[id].written = 0; B.tex_use[id] = 0;
    B.tex[id].hash = pixels ? fnv(FNV0, pixels, (size_t)w * h * texel_bytes(fmt)) : 0;
    free(B.tex[id].px); B.tex[id].px = 0; B.tex[id].snap_src = 0;
    if (pixels && B.keep_px) {
        B.tex[id].px = (uint8_t *)malloc((size_t)w * h * texel_bytes(fmt));
        if (B.tex[id].px) memcpy(B.tex[id].px, pixels, (size_t)w * h * texel_bytes(fmt));
    }
    return id;
}

void bk_texture_update(BkTexture t, const void *pixels)
{
    if (t && t < MAXH && B.tex[t].live) {
        size_t nb = (size_t)B.tex[t].w * B.tex[t].h * texel_bytes(B.tex[t].fmt);
        tex_check(t, "updated"); B.tex_updated++;
        B.tex[t].hash = pixels ? fnv(FNV0, pixels, nb) : 0;
        B.tex[t].written = 0;
        free(B.tex[t].px); B.tex[t].px = 0;
        if (pixels && B.keep_px) {
            B.tex[t].px = (uint8_t *)malloc(nb);
            if (B.tex[t].px) memcpy(B.tex[t].px, pixels, nb);
        }
    }
}

void bk_texture_destroy(BkTexture t)
{
    if (t && t < MAXH && B.tex[t].live) {
        tex_check(t, "destroyed"); B.tex_destroyed++;
        if (B.tex[t].snap_src) B.snap_live--;
        B.tex[t].live = 0;
        free(B.tex[t].px); B.tex[t].px = 0;
        B.free_ids[B.nfree++] = t;
    }
}

void bk_texture_tag(BkTexture t, const uint32_t *words, uint32_t n)
{
    if (!t || t >= MAXH)
        return;
    if (n > 8) n = 8;
    memcpy(B.tex[t].tag, words, n * 4);
    B.tex[t].ntag = n;
}

BkTarget bk_target_create(uint32_t w, uint32_t h, uint32_t fmt)
{
    uint32_t id = B.next_tgt++, tex = bk_texture_create(w, h, fmt, 0);
    if (id < MAXH)
        B.tgt_tex[id] = tex;
    if (B.f) {
        chunk(BKDL_CHUNK_TARGET, 20);
        w32(id); w32(w); w32(h); w32(fmt); w32(tex);
    }
    return id;
}

BkTexture bk_target_texture(BkTarget t)
{
    if (t == BK_TARGET_PREV) {
        if (!B.prev_tex) {
            B.prev_tex = bk_texture_create(320, 240, BK_FMT_RGBA8, 0);
            if (B.f) {
                chunk(BKDL_CHUNK_TARGET, 20);
                w32(BK_TARGET_PREV); w32(320); w32(240); w32(BK_FMT_RGBA8); w32(B.prev_tex);
            }
        }
        return B.prev_tex;
    }
    return t < MAXH ? B.tgt_tex[t] : 0;
}
void bk_target_destroy(BkTarget t)
{
    if (t && t < MAXH && B.tgt_tex[t]) {
        bk_texture_destroy(B.tgt_tex[t]);
        B.tgt_tex[t] = 0;
    }
}

uint32_t bk_frame_sets(BkFrameBuf *out, uint32_t max)
{
    uint32_t k;
    for (k = 0; k < B.nsets && k < max; k++) {
        out[k].vtx = B.vtxs[k]; out[k].idx = B.idxs[k]; out[k].vtx_cap = VTX_CAP; out[k].idx_cap = IDX_CAP;
        out[k].vtx3 = B.vtx3s[k]; out[k].vtx3_cap = VTX3_CAP;
    }
    return k;
}

/* no GPU: a frame's buffers are free once it is presented */
void bk_gpu_idle(void) {}
int bk_suspend_flush(uint32_t ms, int asleep) { (void)ms; (void)asleep; return 0; }
uint32_t bk_frames_done(void) { return __atomic_load_n(&B.frames_done, __ATOMIC_ACQUIRE); }

void bk_frame_begin(BkFrameBuf *out, uint32_t frame)
{
    B.setno = (B.setno + 1u) % B.nsets;
    bk_frame_begin_set(B.setno, frame);
    out->vtx = B.vtx; out->idx = B.idx; out->vtx_cap = VTX_CAP; out->idx_cap = IDX_CAP;
    out->vtx3 = B.vtx3; out->vtx3_cap = VTX3_CAP;
}

void bk_frame_begin_set(uint32_t set, uint32_t frame)
{
    B.vtx = B.vtxs[set]; B.idx = B.idxs[set]; B.vtx3 = B.vtx3s[set];
    B.frame = frame;
    B.nframe++; B.in_frame = 1;
    B.in_range = frame >= B.from && frame <= B.to;
    B.have_state = 0;
    B.frame_draws = B.frame_tris = B.frame_verts = 0;
    B.frame_hash = FNV0;
    B.frames_begun++;
    if (B.f && B.in_range) {
        chunk(BKDL_CHUNK_FRAME, 4);
        w32(frame);
    }
}

void bk_set_state(const BkState *s)
{
    B.st = *s;
    B.have_state = 1;
}

void bk_draw(uint32_t first, uint32_t nidx)
{
    uint32_t i, lo = 0xffffffffu, hi = 0, nv;
    const uint16_t *ix = B.idx + first;
    BkState hs;

    tex_used();
    if (B.st.texture && B.st.tev != BK_TEV_VERTEX && (B.st.texture >= MAXH || !B.tex[B.st.texture].live))
        B.dead_draws++;
    for (i = 0; i < nidx; i++) {
        if (ix[i] < lo) lo = ix[i];
        if (ix[i] > hi) hi = ix[i];
    }
    nv = nidx ? hi - lo + 1 : 0;
    B.frame_draws++; B.frame_tris += nidx / 3; B.frame_verts += nv;
    if (B.fhash) {                                   /* everything the backend is told to draw, texture content included */
        uint64_t th = B.st.texture && B.st.texture < MAXH ? B.tex[B.st.texture].hash : 0;
        hs = B.st; hs.texture = 0;                   /* task 6.11: the handle is not content (eviction and re-creation renumber it); the texture content hash follows */
        B.frame_hash = fnv(B.frame_hash, &hs, sizeof hs);
        B.frame_hash = fnv(B.frame_hash, &th, 8);
        B.frame_hash = fnv(B.frame_hash, &nv, 4);
        B.frame_hash = fnv(B.frame_hash, B.vtx + lo, nv * sizeof(BkVertex));
        for (i = 0; i < nidx; i++) {
            uint16_t r = (uint16_t)(ix[i] - lo);
            B.frame_hash = fnv(B.frame_hash, &r, 2);
        }
    }
    if (B.f && B.in_range) {
        uint32_t tex = B.st.texture;
        if (tex && tex < MAXH && !B.tex[tex].written) {
            chunk(BKDL_CHUNK_TEXTURE, 20 + 32 + 8);
            w32(tex); w32(B.tex[tex].w); w32(B.tex[tex].h); w32(B.tex[tex].fmt); w32(B.tex[tex].ntag);
            for (i = 0; i < 8; i++) w32(B.tex[tex].tag[i]);
            w32((uint32_t)B.tex[tex].hash); w32((uint32_t)(B.tex[tex].hash >> 32));
            B.tex[tex].written = 1;
            emit_texpix(tex);
        }
        chunk(BKDL_CHUNK_DRAW, (uint32_t)sizeof(BkState) + 8 + nv * 24 + ((nidx * 2 + 3) & ~3u));
        fwrite(&B.st, sizeof B.st, 1, B.f);
        w32(nv); w32(nidx);
        for (i = 0; i < nv; i++) {
            const BkVertex *v = &B.vtx[lo + i];
            fwrite(v, sizeof *v, 1, B.f);
        }
        for (i = 0; i < nidx; i++) {
            uint16_t r = (uint16_t)(ix[i] - lo);
            fputc(r & 255, B.f); fputc(r >> 8, B.f);
        }
        if (nidx & 1) { fputc(0, B.f); fputc(0, B.f); }
    }
    if (B.keep) {
        BkdlDraw *d;
        if (B.ndraws == B.capdraws) {
            B.capdraws = B.capdraws ? B.capdraws * 2 : 64;
            B.draws = (BkdlDraw *)realloc(B.draws, B.capdraws * sizeof(BkdlDraw));
            if (!B.draws) ALLOC_DIE("drawlist.draws", B.capdraws * sizeof(BkdlDraw));
        }
        d = &B.draws[B.ndraws++];
        memset(d, 0, sizeof *d);
        d->st = B.st; d->frame = B.frame; d->nvtx = nv; d->nidx = nidx;
        d->vtx = (BkVertex *)malloc(nv * sizeof(BkVertex) + 1);
        d->idx = (uint16_t *)malloc(nidx * 2 + 2);
        if (!d->vtx || !d->idx) ALLOC_DIE("drawlist.draw_copy", nv * sizeof(BkVertex) + nidx * 2 + 3);
        memcpy(d->vtx, B.vtx + lo, nv * sizeof(BkVertex));
        for (i = 0; i < nidx; i++) d->idx[i] = (uint16_t)(ix[i] - lo);
        if (B.st.texture && B.st.texture < MAXH) {
            d->tex_hash = B.tex[B.st.texture].hash;
            d->ntag = B.tex[B.st.texture].ntag;
            memcpy(d->tag, B.tex[B.st.texture].tag, sizeof d->tag);
        }
    }
}

void bk_set_uniforms(const void *block, uint32_t nbytes)
{
    if (nbytes > sizeof B.uni)
        nbytes = sizeof B.uni;
    memcpy(B.uni, block, nbytes);
    B.nuni = nbytes;
}

/* One 3D draw: vertices at `vp` (nvtx of the family of the current state), indices `ix` relative to vp[0]. Shared by bk_draw3d (frame buffer) and bk_draw3d_mesh,
 * so both produce the same chunk, hash and capture content. */
static void draw3d_emit(const uint8_t *vp, uint32_t nvtx, const uint16_t *ix, uint32_t nidx)
{
    uint32_t i, vb = nvtx * bk_vtx3_stride(B.st.family);
    BkState hs;

    tex_used();
    B.frame_draws++; B.frame_tris += nidx / 3; B.frame_verts += nvtx;
    if (B.fhash) {                                   /* task 6.4: 3D draws are part of the frame hash (state, texture content, uniforms, vertices, indices) */
        uint64_t th = B.st.texture && B.st.texture < MAXH ? B.tex[B.st.texture].hash : 0;
        hs = B.st; hs.texture = 0;                   /* task 6.11: the handle is not content (eviction and re-creation renumber it); the texture content hash follows */
        B.frame_hash = fnv(B.frame_hash, &hs, sizeof hs);
        B.frame_hash = fnv(B.frame_hash, &th, 8);
        B.frame_hash = fnv(B.frame_hash, &B.nuni, 4);
        B.frame_hash = fnv(B.frame_hash, B.uni, B.nuni);
        B.frame_hash = fnv(B.frame_hash, &nvtx, 4);
        B.frame_hash = fnv(B.frame_hash, vp, vb);
        B.frame_hash = fnv(B.frame_hash, &nidx, 4);
        B.frame_hash = fnv(B.frame_hash, ix, nidx * 2);
        if (getenv("ZERO_DRAWLIST_DETAIL") && (uint32_t)atoi(getenv("ZERO_DRAWLIST_DETAIL")) == B.frame) {   /* per draw hashes of one frame (debugging) */
            uint64_t a1 = fnv(FNV0, vp, vb), a2 = fnv(FNV0, ix, nidx * 2), a3 = fnv(FNV0, B.uni, B.nuni), a4 = fnv(FNV0, &B.st, sizeof B.st);
            fprintf(stderr, "DRAW %u fam %u nvtx %u nidx %u v %016llx i %016llx u %016llx s %016llx\n", (unsigned)B.frame_draws, (unsigned)B.st.family, (unsigned)nvtx, (unsigned)nidx,
                    (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)a4);
        }
    }
    if (B.f && B.in_range) {
        uint32_t tex = B.st.texture;
        if (tex && tex < MAXH && !B.tex[tex].written) {
            chunk(BKDL_CHUNK_TEXTURE, 20 + 32 + 8);
            w32(tex); w32(B.tex[tex].w); w32(B.tex[tex].h); w32(B.tex[tex].fmt); w32(B.tex[tex].ntag);
            for (i = 0; i < 8; i++) w32(B.tex[tex].tag[i]);
            w32((uint32_t)B.tex[tex].hash); w32((uint32_t)(B.tex[tex].hash >> 32));
            B.tex[tex].written = 1;
            emit_texpix(tex);
        }
        chunk(BKDL_CHUNK_DRAW3D, (uint32_t)sizeof(BkState) + 16 + B.nuni + ((vb + 3) & ~3u) + ((nidx * 2 + 3) & ~3u));
        fwrite(&B.st, sizeof B.st, 1, B.f);
        w32(B.nuni); w32(nvtx); w32(nidx); w32(vb);
        fwrite(B.uni, 1, B.nuni, B.f);
        fwrite(vp, 1, vb, B.f);
        for (i = vb; i & 3; i++) fputc(0, B.f);
        for (i = 0; i < nidx; i++) { fputc(ix[i] & 255, B.f); fputc(ix[i] >> 8, B.f); }
        if (nidx & 1) { fputc(0, B.f); fputc(0, B.f); }
    }
    if (B.keep) {
        BkdlDraw *d;
        if (B.ndraws == B.capdraws) {
            B.capdraws = B.capdraws ? B.capdraws * 2 : 64;
            B.draws = (BkdlDraw *)realloc(B.draws, B.capdraws * sizeof(BkdlDraw));
            if (!B.draws) ALLOC_DIE("drawlist.draws", B.capdraws * sizeof(BkdlDraw));
        }
        d = &B.draws[B.ndraws++];
        memset(d, 0, sizeof *d);
        d->st = B.st; d->frame = B.frame; d->nvtx3 = nvtx; d->nidx = nidx; d->nuni = B.nuni;
        d->vtx3 = (uint8_t *)malloc(vb + 1);
        d->idx = (uint16_t *)malloc(nidx * 2 + 2);
        if (!d->vtx3 || !d->idx) ALLOC_DIE("drawlist.draw3d_copy", vb + nidx * 2 + 3);
        memcpy(d->vtx3, vp, vb);
        memcpy(d->idx, ix, nidx * 2);
        memcpy(d->uni, B.uni, B.nuni);
    }
}

void bk_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx)
{
    draw3d_emit(B.vtx3 + vtx3_off, nvtx, B.idx + first, nidx);
}

BkMesh bk_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx)
{
    uint32_t id, vb = nvtx * bk_vtx3_stride(family);
    if (B.nmesh_free)
        id = B.mesh_free[--B.nmesh_free];
    else if (B.next_mesh + 1 >= MAXMESH)
        return 0;
    else
        id = ++B.next_mesh;
    B.mesh[id].vtx = (uint8_t *)malloc(vb + 1);
    B.mesh[id].idx = (uint16_t *)malloc(nidx * 2 + 2);
    if (!B.mesh[id].vtx || !B.mesh[id].idx) ALLOC_DIE("drawlist.mesh", vb + nidx * 2 + 3);
    memcpy(B.mesh[id].vtx, vtx, vb);
    memcpy(B.mesh[id].idx, idx, nidx * 2);
    B.mesh[id].family = family; B.mesh[id].nvtx = nvtx; B.mesh[id].nidx = nidx; B.mesh[id].live = 1;
    B.mesh_live++;
    if (B.mesh_live > B.mesh_peak) B.mesh_peak = B.mesh_live;
    return id;
}

void bk_mesh_destroy(BkMesh m)
{
    if (!m || m >= MAXMESH || !B.mesh[m].live) {
        fprintf(stderr, "drawlist: bk_mesh_destroy of a dead mesh %u\n", (unsigned)m);
        abort();
    }
    free(B.mesh[m].vtx); free(B.mesh[m].idx);
    memset(&B.mesh[m], 0, sizeof B.mesh[m]);
    B.mesh_free[B.nmesh_free++] = m;
    B.mesh_live--;
}

void bk_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx)
{
    if (!m || m >= MAXMESH || !B.mesh[m].live || first_idx + nidx > B.mesh[m].nidx || B.mesh[m].family != B.st.family) {
        fprintf(stderr, "drawlist: bk_draw3d_mesh of a dead or mismatching mesh %u (first %u n %u)\n", (unsigned)m, (unsigned)first_idx, (unsigned)nidx);
        abort();
    }
    draw3d_emit(B.mesh[m].vtx, B.mesh[m].nvtx, B.mesh[m].idx + first_idx, nidx);
}

/* task 7.17: the rules of bk_target_snapshot below as a promise (backend.h). The limit ZERO_DL_SNAPMAX is read here the same way; the texture table has MAXH entries (the display picture, the previous picture and one per target are taken by the backend). */
int bk_snap_caps(BkSnapCaps *c)
{
    const char *e = getenv("ZERO_DL_SNAPMAX");
    c->slots = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 0xffffffffu;
    c->min_presents = 0; c->cold_ok = 1; c->ntex = MAXH - 1; c->ntex_other = 2;
    return 1;
}

/* task 8.3: a retained picture. The dump says "texture `tex` = the picture of target `src` right now"; render_png.py replays it. */
BkTexture bk_target_snapshot(BkTarget t)
{
    uint32_t tex;
    if (t != 0 && t != BK_TARGET_PREV)
        return 0;
    if (!B.snap_max && getenv("ZERO_DL_SNAPMAX")) B.snap_max = (uint32_t)atoi(getenv("ZERO_DL_SNAPMAX"));
    if (B.snap_max && B.snap_live >= B.snap_max) {    /* the limit of a backend with a fixed number of snapshot slots (the console: 4): refused, the core keeps the old picture for this frame */
        B.snap_refused++;
        return 0;
    }
    tex = bk_texture_create(320, 240, BK_FMT_RGBA8, 0);
    if (!tex)
        return 0;
    B.tex[tex].snap_src = t == 0 ? 1u : 2u;
    if (++B.snap_live > B.snap_peak) B.snap_peak = B.snap_live;
    B.snapshots++;
    if (B.f && B.in_range) {
        chunk(BKDL_CHUNK_SNAPSHOT, 16);
        w32(tex); w32(t); w32(320); w32(240);
    }
    {                                                /* the "content" of a retained picture, for the frame hash of draws that sample it: where it was taken from and the ordinal in the stream (handles are not content) */
        uint32_t key[2];
        key[0] = t; key[1] = B.snapshots;
        B.tex[tex].hash = fnv(FNV0, key, sizeof key);
    }
    if (B.fhash)
        B.frame_hash = fnv(B.frame_hash, &t, 4);     /* and the frame in which the picture was taken */
    return tex;
}

int bk_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out)
{
    uint32_t r;
    (void)t;
    if (!B.pic || x + w > 320 || y + h > 240)
        return 0;
    for (r = 0; r < h; r++)
        memcpy(out + (size_t)r * w, B.pic + (size_t)(y + r) * 320 + x, (size_t)w * 4);
    return 1;
}

int bk_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out)
{
    uint32_t i;
    (void)t; (void)x; (void)y;
    B.depth_reads++;
    if (!B.depth_set)
        return 0;
    for (i = 0; i < w * h; i++)
        out[i] = B.depth;
    return 1;
}

void bk_present(void)
{
    B.npresent++;
    __atomic_store_n(&B.frames_done, B.frames_begun, __ATOMIC_RELEASE);
    B.in_frame = 0;
    if (B.f && B.in_range) {
        chunk(BKDL_CHUNK_PRESENT, 4);
        w32(B.frame);
    }
    if (B.stats)
        fprintf(B.stats, "%u %u %u %u\n", B.frame, B.frame_draws, B.frame_tris, B.frame_verts);
    if (B.fhash)
        fprintf(B.fhash, "%u %016llx\n", B.frame, (unsigned long long)B.frame_hash);
}

/* task 2.3 test hooks: live texture count, and the size / format / pixel hash of a live texture (0 if t is not live) */
uint32_t bkdl_live_textures(void)
{
    uint32_t i, n = 0;
    for (i = 1; i < B.next_tex && i < MAXH; i++)
        n += B.tex[i].live;
    return n;
}

int bkdl_texture_info(BkTexture t, uint32_t *w, uint32_t *h, uint32_t *fmt, uint64_t *hash)
{
    if (!t || t >= MAXH || !B.tex[t].live)
        return 0;
    *w = B.tex[t].w; *h = B.tex[t].h; *fmt = B.tex[t].fmt; *hash = B.tex[t].hash;
    return 1;
}

void bkdl_keep(int on) { free_draws(); B.keep = on; B.npresent = 0; B.depth_reads = 0; }
uint32_t bkdl_ndraws(void) { return B.ndraws; }
const BkdlDraw *bkdl_draw(uint32_t i) { return i < B.ndraws ? &B.draws[i] : 0; }
uint32_t bkdl_npresent(void) { return B.npresent; }
uint32_t bkdl_depth_reads(void) { return B.depth_reads; }
void bkdl_set_depth(uint32_t z) { B.depth = z; B.depth_set = 1; }
void bkdl_set_picture(const uint32_t *rgba320x240)
{
    free(B.pic);
    B.pic = 0;
    if (rgba320x240) {
        B.pic = (uint32_t *)malloc(320u * 240u * 4u);
        if (B.pic) memcpy(B.pic, rgba320x240, 320u * 240u * 4u);
    }
}
uint32_t bkdl_snapshot_src(BkTexture t) { return t && t < MAXH && B.tex[t].live ? B.tex[t].snap_src : 0; }
uint32_t bkdl_snapshots(void) { return B.snapshots; }
uint32_t bkdl_dead_draws(void) { return B.dead_draws; }
