/* Linux draw-list backend (task 2.2): implements backend.h by recording. For tests and tools, not for display.
 *
 * Environment (read by bk_init):
 *   ZERO_DRAWLIST=<file>          write the dump (format below)
 *   ZERO_DRAWLIST_FROM / _TO=<n>  only frames with number in [FROM, TO] go to the file (default all). Frame number = the
 *                                 tick the frame is shown after (tick of the vsync that ends it)
 *   ZERO_DRAWLIST_STATS=<file>    one text line per presented frame: "frame draws tris verts"
 *   ZERO_DRAWLIST_HASH=<file>     one line per presented frame: "frame hash", FNV-1a 64 over every draw (state, texture content hash, vertices,
 *                                 indices) of the frame. Equal files = identical draws and identical texture contents at each use (task 2.3)
 *
 * Dump format, little endian. Documented for tools/drawlist/drawlist.py.
 *   header  "ZDRAWL\0\0", u32 version = 1, u32 0
 *   chunk   u32 type, u32 size (payload bytes, multiple of 4), payload
 *   1 FRAME    u32 frame
 *   2 TEXTURE  u32 handle, u32 w, u32 h, u32 fmt, u32 ntag, u32 tag[8], u32 hash_lo, u32 hash_hi   (written before the first DRAW that uses it
 *              after it was created or updated; hash = FNV-1a 64 of the pixels; payload 60 bytes since 2.3, was 52)
 *   3 TARGET   u32 handle, u32 w, u32 h, u32 fmt, u32 texture
 *   4 DRAW     BkState (44 bytes), u32 nvtx, u32 nidx, BkVertex[nvtx] (24 bytes each), u16 idx[nidx] (rebased to the first
 *              vertex of the draw, padded with zeros to a multiple of 4 bytes)
 *   5 PRESENT  u32 frame
 *   (task 8.3) 3 TARGET is also written for the display (id 0) and BK_TARGET_PREV, so the handle of the picture the game samples is known;
 *   7 TEXPIX (ZERO_DRAWLIST_PIXELS=1), 8 SNAPSHOT: see the defines below. Readers skip chunk types they do not know.
 */
#ifndef PORT_RENDER_BACKEND_DRAWLIST_H
#define PORT_RENDER_BACKEND_DRAWLIST_H

#include "backend.h"

#define BKDL_CHUNK_FRAME   1u
#define BKDL_CHUNK_TEXTURE 2u
#define BKDL_CHUNK_TARGET  3u
#define BKDL_CHUNK_DRAW    4u
#define BKDL_CHUNK_PRESENT 5u
#define BKDL_CHUNK_TEXPIX  7u   /* task 8.3, only with ZERO_DRAWLIST_PIXELS=1: u32 handle, w, h, fmt, then w*h texels (4 or 2 bytes, as bk_texture_create) padded to 4 bytes; follows the TEXTURE chunk */
#define BKDL_CHUNK_SNAPSHOT 8u  /* task 8.3: u32 new texture handle, u32 source target (0 display, 0xffffffff BK_TARGET_PREV), u32 w, u32 h: the texture is a copy of that picture at this point of the stream */
#define BKDL_CHUNK_DRAW3D  6u   /* task 3.2: BkState (44 bytes, .family set), u32 nuni (bytes), u32 nvtx, u32 nidx, u32 vtx_bytes, uniform block (nuni bytes),
                                 * vertices (vtx_bytes, format by family), u16 idx[nidx] relative to the first vertex, padded to 4 bytes */

/* In-memory capture for unit tests (off by default: a long run must not keep every draw). */
typedef struct BkdlDraw {
    BkState st;
    uint32_t frame;
    uint32_t nvtx, nidx;
    BkVertex *vtx;           /* malloc'ed copy of the vertices the draw references (min..max index) */
    uint16_t *idx;           /* rebased to vtx[0] */
    uint32_t tag[8], ntag;   /* of st.texture, 0 words if none */
    uint64_t tex_hash;       /* FNV-1a 64 of the texture pixels at the time of the draw (0 if none / a render target) */
    /* 3D draws (st.family != 0): vtx/nvtx unused, these are used instead */
    uint8_t *vtx3;           /* malloc'ed copy, nvtx3 vertices of bk_vtx3_stride(st.family) bytes */
    uint32_t nvtx3;
    uint32_t nuni;           /* uniform block bytes */
    float uni[BK_UNI_MAIN_QW * 4];
} BkdlDraw;

void bkdl_keep(int on);                  /* start/stop in-memory capture; starting clears it */
uint32_t bkdl_ndraws(void);
const BkdlDraw *bkdl_draw(uint32_t i);
uint32_t bkdl_npresent(void);
uint32_t bkdl_depth_reads(void);
void bkdl_set_depth(uint32_t z);
void bkdl_set_picture(const uint32_t *rgba320x240);   /* task 8.3: the picture bk_target_read returns (NULL: bk_target_read fails); copied */
uint32_t bkdl_snapshot_src(BkTexture t);              /* 0 not a snapshot, 1 of the display, 2 of BK_TARGET_PREV */
uint32_t bkdl_snapshots(void);
uint32_t bkdl_dead_draws(void);                 /* task 6.93: textured draws whose texture handle was already destroyed when the draw reached the backend */
uint32_t bkdl_live_textures(void);                                                         /* task 2.3 */
int bkdl_texture_info(BkTexture t, uint32_t *w, uint32_t *h, uint32_t *fmt, uint64_t *hash);   /* 0 if t is not live */         /* value returned by bk_read_depth (default: unavailable) */

#endif
