/* VU1 high level emulation (task 3.2): the four VU1 microprograms (sgsuv, sgsuvp0, sgsuvp2, sgsuvs) are not run; at each VIF1 MSCAL the
 * program and entry point are recognised and the batch is decoded straight from the VIF1 UNPACK descriptors (gfx_sink.h GfxUnpack,
 * zero copy) into untransformed vertices in the backend frame buffer plus a uniform block. Design: docs/phase2/renderer-design.md
 * decisions 4-7, data contract and layouts: docs/phase3/3.2-vu1-hle.md.
 * Portable C, game ABI flags, no libctru. Everything here is called by render.c (the sink) or by tests. */
#ifndef PORT_VU1HLE_H
#define PORT_VU1HLE_H

#include <stdint.h>
#include "backend.h"
#include "../hal/gfx_sink.h"

/* ---- programs and entry points ---- */
#define VU1P_NONE 0u
#define VU1P_SG   1u   /* sgsuv   (852 instructions uploaded) */
#define VU1P_P0   2u   /* sgsuvp0 (1197) */
#define VU1P_P2   3u   /* sgsuvp2 (1626) */
#define VU1P_S    4u   /* sgsuvs  (1231) */

/* decoded entry kinds (program + MSCAL address) */
#define VU1E_UNKNOWN   0u
#define VU1E_DT2       1u    /* sgsuv 0x590   DRAWTYPE2   textured rigid */
#define VU1E_DT2W      2u    /* sgsuv 0xc78   DRAWTYPE2W  textured, CPU skinned (world space input) */
#define VU1E_DT0       3u    /* sgsuv 0x12e0  DRAWTYPE0   untextured */
#define VU1E_MULTI     4u    /* sgsuv 0x1940  MULTI_PROLOGUE (dead in the shipped data) */
#define VU1E_DIVP0     5u    /* sgsuvp0 0xf50 DIVP0_PROLOGUE (polygon slicing, untextured preset) */
#define VU1E_DP0       6u    /* sgsuvp0 0x1ba0 */
#define VU1E_DIVP2     7u    /* sgsuvp2 0xf50 */
#define VU1E_DP2       8u    /* sgsuvp2 0x2100 */
#define VU1E_MULTIP    9u    /* sgsuvp2 0x3178 (dead) */
#define VU1E_DIVPS     10u   /* sgsuvs 0xb20  shadow receiver with slicing */
#define VU1E_DPS       11u   /* sgsuvs 0x1a60 shadow receiver */
#define VU1E_SHADOW2   12u   /* sgsuvs 0x23b8 SHADOWDRAWTYPE2 caster, textured */
#define VU1E_SHADOW0   13u   /* sgsuvs 0x2540 SHADOWDRAWTYPE0 caster, untextured */
#define VU1E_COUNT     14u
const char *vu1hle_entry_name(uint32_t e);
uint64_t vu1hle_fullhash(const GfxMscal *m);   /* task 6.50: 64 bit hash of every payload word of the batch (the mesh cache content key); exported for the unit test */

/* ---- uniform block layout: VU1 data memory qword indices (docs/phase0/0.6-vu1-inventory.md 3.1) ----
 * The block is an array of vec4 floats, qword i = VU qword i. Fields, as the VU reads them:
 *   VQ_FLIP    {1,1,1,-1}          constant, w = -1 flips the strip parity sign per vertex (reference transform only)
 *   VQ_CULL    {cull,0,0,0}        +1 normal, -1 mirror, 0 double sided
 *   VQ_INFO    HLE: {no_lw, sense, ws_model, 0}  no_lw = 1: positions are already in world space (skinned DRAWTYPE2W): skip LW. ws_model = 1 (presets):
 *                                  WS and the clip matrix take the model space position (LW is folded into them), the point/spot terms still use LW*p.
 *                                  sense = +1 DRAWTYPE2 facing sense, -1 DRAWTYPE0 sense (docs 3.0 correction 3). Overwrites the VU "buffer bases" qword.
 *   VQ_EXTRA   {0x8000, spot_groups, point_groups, 0} as floats: y/z > 0 enable the spot / point light loops
 *   VQ_WS      4 columns: s = WS0*x + WS1*y + WS2*z + WS3 (GS window space: x,y 12.4 after the divide, z 24 bit)
 *   VQ_CM      4 columns, guard band clip matrix: cleared in the block (the PICA clips in hardware); the oracle gets it in Vu1BatchInfo.cm
 *   VQ_ROT     3 columns, normalised local to world rotation for the point/spot terms: Nw = ROT0*n.x + ROT1*n.y + ROT2*n.z
 *   VQ_LW      4 columns local to world (not used when no_lw)
 *   VQ_FOG     {min, max, A, B}    F = clamp(A + B*Q, min, max), Q = 1/s.w
 *   VQ_LDIR    3 qwords (rows x,y,z; lane i = light i): dif_i = max(n.L_i,0) with n.L = rows . n  (lights 0..2)
 *   VQ_LHALF   3 qwords, half vectors, same layout: spc_i = max(n.H_i,0)^8
 *   VQ_SPOS 3, VQ_SI (I = cos^2 cone, lane i), VQ_SJ (J = 1/(1-I)), VQ_SAXIS 3, VQ_PPOS 3 (point positions), VQ_AMB {r,g,b,255}
 *   VQ_PDIF 3 qwords parallel diffuse colours (xyz, [0].w = material alpha), VQ_PSPC 3, VQ_SB spot b, VQ_SDIF 3, VQ_SSPC 3, VQ_PB point b,
 *   VQ_PTDIF 3, VQ_PTSPC 3
 *   VQ_VIEW0   HLE {ox, oy, 0, 0}: window pixel offset removed (XYOFFSET); VQ_VIEW1 {kx, ky, kz, 0}: out = ((s.xy/s.w) - o) * k, out_z = (s.z/s.w) * kz
 * Shadow blocks (BkUniShadow, 27 qwords): same indices for 0..24, caster colour VQ_CASTCOL = 16 (ints stored as floats 0..255), LIP matrix columns
 * VQ_LIP = 19..22 (out = LIP*(p,1), .xy = uv, .w = facing), shadow colour VQ_SHCOL = 23 (ints as floats); view at 25, 26. */
#define VQ_FLIP    0
#define VQ_CULL    1
#define VQ_INFO    2
#define VQ_FOGCOL  3         /* HLE (task 3.3): {r, g, b, 0} of GS FOGCOL as 0..255 floats; replaces the cleared GIF template qword */
#define VQ_EXTRA   5
#define VQ_WS      8
#define VQ_CM      12
#define VQ_ROT     16
#define VQ_LW      20
#define VQ_FOG     24
#define VQ_LDIR    25
#define VQ_LHALF   28
#define VQ_SPOS    31
#define VQ_SI      34
#define VQ_SJ      35
#define VQ_SAXIS   36
#define VQ_PPOS    42
#define VQ_AMB     46
#define VQ_PDIF    47
#define VQ_PSPC    50
#define VQ_SB      53
#define VQ_SDIF    54
#define VQ_SSPC    57
#define VQ_PB      60
#define VQ_PTDIF   61
#define VQ_PTSPC   64
#define VQ_VIEW0   67
#define VQ_VIEW1   68
#define VQ_CASTCOL 16
#define VQ_LIP     19
#define VQ_SHCOL   23
#define VQ_SVIEW0  25
#define VQ_SVIEW1  26

/* ---- statistics (cumulative; per drawn frame the stats file ZERO_VU1_STATS) ---- */
#define VU1_BREAKS 7u   /* batch break reasons */
#define VU1B_FAMILY 0u
#define VU1B_TEXTURE 1u
#define VU1B_UNIFORM 2u
#define VU1B_STATE 3u
#define VU1B_2D 4u      /* a 2D primitive or readback closed the batch */
#define VU1B_SIZE 5u    /* 16 bit index range */
#define VU1B_FIRST 6u   /* first batch of the frame */
typedef struct Vu1Stats {
    uint32_t mscal[VU1E_COUNT];        /* MSCAL/MSCALF per entry kind (all ticks, drawn or dropped) */
    uint32_t drawn[VU1E_COUNT];        /* decoded (drawn ticks) */
    uint32_t unknown;                  /* MSCAL with unknown program or entry (logged once per distinct pair) */
    uint32_t bad_batch;                /* batches that failed validation (layout not understood) */
    uint32_t dead_entry;               /* MULTI / MULTIP */
    uint32_t verts, tris, strips;      /* decoded totals */
    uint32_t draws;                    /* bk_draw3d calls */
    uint32_t breaks[VU1_BREAKS];
    uint32_t overflow;                 /* meshes dropped for lack of buffer */
    uint32_t persist_gen;              /* number of persistent-block changes */
    uint32_t unp_lost;                 /* descriptors the HAL dropped */
    uint32_t unp_unsupported;          /* UNPACK shapes the decoder does not handle (loud log) */
    uint32_t mscnt;                    /* MSCNT continuations (ignored) */
    uint32_t nat_batches, nat_verts;   /* task 6.21: drawn batches / vertices that came from a native draw record (gfx_native_now) */
    uint32_t nat2_fam[5], nat2_hit;    /* task 6.23: batches per family drawn from a native=2 record (hit: from the cached entry without the VIF parser / VU1 interpretation); misses are parsed */
} Vu1Stats;
const Vu1Stats *vu1hle_stats(void);
void vu1hle_reset(void);
/* Task 6.4 (tests, replay harness): persistent mesh cache setting without the environment. mode 0 off, 1 on, 2 full compare every time, 3 on + shadow check
 * (counts hits whose full reconversion differs); young = hits before an entry is validated by the sparse sample instead of every word; rot = full compare period. */
void vu1hle_mesh_config(int mode, uint32_t young, uint32_t rot);
uint32_t vu1hle_mesh_purge(uint32_t *bytes);         /* task 6.86: destroy every persistent mesh (between frames, render thread drained); they are made again on demand */
void vu1hle_vol_config(uint32_t n, uint32_t m);       /* task 6.10: volatile batches: N consecutive changed frames (0 = off), re-probe every M frames */
/* counters of the mesh cache: 0 batches, 1 hits, 2 conversions, 3 units drawn from a mesh, 4 units drawn through the frame buffer, 5 stale (full compare found a difference the sample missed),
 * 6 meshes created, 7 entry bytes peak, 8 mesh bytes peak */
uint32_t vu1hle_mesh_stat(uint32_t i);               /* tests: forget persistent data, program identity and statistics */

/* ---- task 6.23: native batch records (called by render.c on behalf of the HAL) ---- */
void vu1hle_native_hdr(const uint32_t *rec);                             /* a header record (port/compat/port_native2.h N2_HDR): the qwords whose mask bits are set, and the two PRIM words, go into the image of VU memory */
void vu1hle_native_mat(const uint32_t *rec);                             /* a material record (N2_MAT): 7 qwords for 46.., +7 for 53.. (flags & 1), +7 for 60.. (flags & 2) */
int vu1hle_native_draw(uint64_t handle, int drawing, uint32_t ncodes);   /* 1 = done (drawn from the cache, or bookkeeping only when drawing is 0), 0 = parse the packets */
void vu1hle_native_arm(void);                                            /* before a parse for a miss: the next drawn batch's entry becomes the handle ... */
int vu1hle_native_valid(uint64_t handle);                                 /* the handle names a live cache entry */
uint64_t vu1hle_native_last(void);                                       /* ... returned here (0 = none, e.g. the tick is not drawn) */
int vu1hle_skin_draw(uint64_t key, uint32_t gen, int drawing, uint32_t ncodes);   /* task 6.25 (native=3): draw the skin entry of (mesh, generation) if it exists; 1 = done */
void vu1hle_skin_arm(uint64_t key, uint32_t gen, int mode);                      /* the next MSCAL converts into / reuses the entry of the key (2: also compares with it) */
uint32_t vu1hle_skin_stat(uint32_t i);                                           /* 0 hits, 1 conversions, 2 verified, 3 refuted, 4 swept, 5 no entry slot, 6 live entries, 7 converted bytes */

/* ---- sink side (called from render.c) ---- */
void vu1hle_unpack(const GfxUnpack *u);                 /* persistent UNPACK (FLG clear) */
void vu1hle_mpg(uint32_t addr, uint32_t ninstr);        /* microprogram upload */
void vu1hle_mscal(const GfxMscal *m, int drawing);      /* drawing = 0: dropped tick, only the bookkeeping is done */

/* ---- test hooks ---- */
/* One decoded batch, delivered to the oracle callback before it is batched. Vertices are in strip slot order, format by `family`. */
typedef struct Vu1BatchInfo {
    uint32_t entry, program, family;
    uint32_t nstrips, nslots;
    const uint16_t *strip_len;         /* nstrips */
    const uint8_t *marker;             /* nslots: 1 = restart marker (the slot is a no-kick vertex) */
    const void *verts;                 /* nslots x bk_vtx3_stride(family) */
    const void *uni;                   /* BkUniMain or BkUniShadow */
    uint32_t nuni;
    uint32_t flat;                     /* normals were per strip (type 0x32) */
    uint32_t textured;
    uint64_t prim, tex0;               /* GS PRIM / TEX0_1 values the batch would kick (tex0 valid if textured) */
    uint32_t tops;
    uint32_t ntri;                     /* triangles the strips yield (marker slots and receiver facing applied, before the hardware cull) */
    const uint16_t *tri;               /* ntri x 3 slot indices in original strip order (k, k+1, k+2) */
    uint32_t cm[16];                   /* oracle only: guard band clip matrix (VU qwords 12..15) as raw words; the shipping uniform block has it cleared */
    const uint8_t *trik;               /* ntri: bit 0 = parity k & 1 of the triangle inside its strip (odd ones are emitted with vertices 0 and 1 swapped),
                                        * bit 1 = degenerate (zero area, the last slot is a restart marker): not emitted */
} Vu1BatchInfo;
/* fn is called for every decoded batch; with `force` also on dropped ticks / without a render frame (the harness has no backend frame). */
void vu1hle_set_oracle(void (*fn)(const Vu1BatchInfo *), int force);

/* ---- reference transform (vu1sw.c): the "software vertex shader" ----
 * Computes from exactly the vertex data + uniform block that the shaders of task 3.3 receive what the VU1 program kicks. Host float arithmetic. */
typedef struct Vu1SwOut {
    float sx, sy, sz, sw;       /* WS * (p,1) before the divide */
    float q;                    /* 1/sw */
    float gx, gy, gz;           /* after the divide: window pixels (x,y: 12.4 value / 16) and 24 bit depth */
    int32_t xi, yi;             /* FTOI4 of gx, gy: what XYZF2 carries */
    int32_t zi;
    int32_t fog;                /* F, 0..255 */
    float rgb[3];               /* lit colour before packing, 0..255 clamp applied */
    int32_t col[4];             /* packed R, G, B, A integers as the RGBAQ packet carries them */
    float s, t;                 /* ST as the GS receives them: (s*q, t*q), and Q = q */
    float ox, oy, oz;           /* output space of backend.h: ((gx,gy) - view.o) * view.k, gz * view.kz */
    uint8_t outside;            /* oracle only: a guard band plane test (CM) failed */
} Vu1SwOut;
/* cm: 16 floats (4 columns) of the guard band clip matrix for the oracle's `outside` flag, or NULL */
void vu1sw_main(const BkUniMain *u, uint32_t family, const float *pos, const float *nrm, const float *st, const float *baked, const float *cm, Vu1SwOut *o);
void vu1sw_caster(const BkUniShadow *u, const float *pos, const float *st, Vu1SwOut *o);
void vu1sw_receiver(const BkUniShadow *u, const float *pos, Vu1SwOut *o);
/* Facing rule of the VU (docs 3.0 correction 3): returns 1 if triangle k (parity sign s_k) of a strip is kept. sense +1 / -1, cull from VQ_CULL. */
int  vu1sw_keep(int sense, float cull, int k, const Vu1SwOut *a, const Vu1SwOut *b, const Vu1SwOut *c);

#endif
