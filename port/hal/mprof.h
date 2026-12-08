/* Task 6.22: model-path profile (measurement only, run setting mprof=0|1|2, env ZERO_MPROF, default 0).
 *   game thread: the SORT region of gt_prof.h is split into sub-regions (this header), per caller context (room, furniture, girl, enemy, shadow, other, each also inside the mirror pass),
 *                counters (units, culls, meshes, vertices) and bytes per packet kind written into the packet buffer / referenced by tags;
 *   hand-off:    bytes per packet kind copied or read in place, and time per kind (sampled), in gfx_stream.c / gfx_rthread.inc;
 *   render:      parse + GS model per batch family, VU1 HLE per family and per step, backend enqueue time per command kind (rtime.h, vu1hle.c, render.c).
 * mprof=0: every hook is one test of mp_on (a wrapped function is a test and a tail call). mprof=1: sub-regions that are called too often to bracket every call are bracketed once in MP_SAMPN
 * calls and scaled by the call counts (the report says which); mprof=2: every call is bracketed (slow, for checking the sampling).
 * The sub-regions are regions of the gt_prof.h stack (one clock read per enter and per leave), so they are exclusive of each other and of every other region by construction. Game thread only,
 * except the mp_r* arrays, which belong to the render thread (or the game thread when there is no render thread). */
#ifndef MPROF_H
#define MPROF_H
#include <stdint.h>
#include "gt_prof.h"

/* sub-regions: X(id, sampled, default packet kind written inside it (-1 = none), text) */
#define MP_SUB_LIST(X) \
    X(WALK,     0, -1,        "own part: unit/prim loops, glue, and the unsampled calls of the sampled sub-regions (derived, see report)") \
    X(VIS,      1, -1,        "CheckBoundingBox (matrix prep, 8-corner clip, scissor)") \
    X(MTX,      1, -1,        "BoundingBoxCalcP: unit matrix copy + two matrix products") \
    X(LSEL,     1, -1,        "SelectLight (light choice per preset unit)") \
    X(CCC,      1, -1,        "CheckCoordCache (light/matrix cache compare)") \
    X(LSET,     0, -1,        "SetLightData (light set-up of a coordinate unit, into the header packet)") \
    X(HDR,      0, MPK_HDR,   "SetVU1Header (26 quadwords scratchpad to packet, header tag)") \
    X(SETUP,    0, MPK_SETUP, "SetUpSortUnit + ClearMaterialCache (per sorted unit)") \
    X(MAT,      1, MPK_MAT,   "SetMaterialDataVU (material + light group packet, cache tests)") \
    X(MESHP,    1, MPK_MESHP, "SetVUMeshDataP (preset mesh tags + prologue)") \
    X(MESH,     1, MPK_MESH,  "SetVUMeshData, own part (non-preset mesh tags + prologue)") \
    X(MESHPOST, 1, MPK_MESH,  "SetVUMeshDataPost, own part (skinned/post mesh tags + prologue)") \
    X(VN,       0, MPK_VERT,  "SetVUVNData (vertex/normal copy into the packet, copy_skinned_data)") \
    X(VNPOST,   0, MPK_VERT,  "SetVUVNDataPost (copy or calc_skinned_data per vertex)") \
    X(SKIN,     0, -1,        "CalcVertexBuffer (weighted-vertex skinning into the vertex buffer)") \
    X(COORD,    0, -1,        "SetCoordData (workm of every joint, then SetLightData)") \
    X(PROG,     0, MPK_PROG,  "LoadSgProg: program loads that are not early returns") \
    X(IMG,      1, MPK_TEX,   "LoadTRI2Files (texture upload tags)") \
    X(MIME,     0, -1,        "mimCalcVertex (morph; runs OUTSIDE the SORT region, time comes out of the caller's region)") \
    X(SKSET,    0, -1,        "native=3: skin set lookup (joint matrices compared with the stored copies, a new set stored)") \
    X(SKREC,    0, -1,        "native=3: skin record (arena allocation, record, set bookkeeping; the vertex work is in VNPOST / VN and SKIN)")
enum {
#define X(id, s, k, t) MPS_##id,
    MP_SUB_LIST(X)
#undef X
    MPS_N
};
typedef char mp_sub_fit[MPS_N <= MP_NSUB ? 1 : -1];

/* Task 6.26: the rest of the game thread. Sub-regions of the five regions R4 could not explain (hooks in the game source behind TARGET_NATIVE: MPQ_CALL / MPQ_BEGIN). Each is a region of the gt_prof.h
 * stack (index GT_N + MP_NREG + id), so it is exclusive of its parent's own part (GT_EFFECT ... GT_SHADOW) and of everything else, and the parent's own part keeps what no sub-region covers.
 * parent: 0 EffectControl, 1 CalcGirlCoord, 2 DrawFurniture, 3 DrawEnemy/DrawFlyMove, 4 DrawShadow/DrawRoomShadow. Active under mprof only (one test of mp_on per hook otherwise). */
#define MPQ_LIST(X) \
    X(EF_ENV,    0, "case 5: pblur, SetSky, SetPond, SetHaze_Pond, SetFirefly, SetCanal, SetSaveCameraLamp") \
    X(EF_ITEM,   0, "case 5: CheckItemEffect") \
    X(EF_LEAF,   0, "case 5: RunLeaf") \
    X(EF_RARE,   0, "case 5: second SetHaze_Pond/SetFirefly, DrawRareEne, tes_p10, SetRenzFlare") \
    X(EF_ZSORT,  0, "case 5: EffectZSort") \
    X(EF_POST,   0, "case 5: spirit, magatoki, depth, blur, deform, contrast, nega, focus, dither, filters, tes_p11, SetRoomDirecPazzEne") \
    X(EF_C7,     0, "case 7: damage effects, camera runs, tes_p20/21, EffectZSort2/3") \
    X(EF_C8,     0, "case 8: tes_p3, fade frame, overlap, ScreenCtrl, CamSave") \
    X(CG_MOT,    1, "movGetMoveval, motSetCoord / motSetCoordCamera") \
    X(CG_MEPATI, 1, "mimPlyrMepatiCtrl + mimSetVertex (blink / morph set-up)") \
    X(CG_COORD,  1, "CalcCoordinate (two calls)") \
    X(CG_ACT,    1, "motPlayerActCtrl") \
    X(CG_POS,    1, "GetMdlWaistPos + GetPlyrAcsLightPos") \
    X(FU_MTX,    2, "root matrix: FurnMtxRoot or the five matrix operations") \
    X(FU_LIGHT,  2, "SetSpeFurnLight / SetMyLightRoom") \
    X(FU_COORD,  2, "FurnMtxCalc / CalcCoordinate / acsCalcCoordinate") \
    X(FU_ANIM,   2, "rope / chodo / mime animation: acsMoveRope, acsChodoMove, mimDispChodo") \
    X(FU_SEARCH, 2, "AppendSearchModel (GetModelKind stays in the own part)") \
    X(EN_POSE,   3, "DrawEnemy: texture animation, motSetCoord, mimSetVertex") \
    X(EN_MTX,    3, "DrawEnemy: root matrix (child or free) and the bounding box scaling loop") \
    X(EN_COORD,  3, "DrawEnemy: CalcCoordinate, GetMdl*Pos, katana") \
    X(EN_BBOX,   3, "DrawEnemy: CheckModelBoundingBox") \
    X(EN_LIGHT,  3, "DrawEnemy: SetMyLightObj, ManmdlSetAlpha, ManTexflush") \
    X(EN_CLOTH,  3, "DrawEnemy: acsClothCtrl") \
    X(EN_SUB,    3, "DrawEnemy: DrawEneSubObj") \
    X(FM_COORD,  3, "DrawFlyMove: matrix + CalcCoordinate") \
    X(FM_LIGHT,  3, "DrawFlyMove: ManmdlSetAlpha, SetMyLightObj") \
    X(SH_CAM,    4, "DrawShadow: SetShadowCamera") \
    X(SH_ENV,    4, "DrawShadow: SetShadowEnvironment") \
    X(SH_MODEL,  4, "DrawShadow: DrawShadowModel") \
    X(SH_ENVF,   4, "DrawShadow: SgSet*Mtx + the environment callback") \
    X(SH_MAT,    4, "DrawShadow: CalcShadowMatrix") \
    X(RS_COORD,  4, "DrawRoomShadow: CalcCoordinate of the shadow model") \
    X(RS_SEARCH, 4, "DrawRoomShadow: SearchBoundingBoxPacket (per block)") \
    X(RS_DIR,    4, "DrawRoomShadow: CalcShadowDirecion (per block)")
enum {
#define X(id, par, t) MPQ_##id,
    MPQ_LIST(X)
#undef X
    MPQ_N
};
typedef char mpq_fit[MPQ_N <= MP_NRST ? 1 : -1];
#define MPQ_NPAR 5

/* packet kinds (what one DMA tag of the model chain carries) */
enum { MPK_OTHER, MPK_SETUP, MPK_HDR, MPK_MAT, MPK_MESHP, MPK_MESH, MPK_VERT, MPK_TEX, MPK_PROG, MPK_G2D, MPK_REC, MPK_N };   /* MPK_REC (task 6.24): a run of native records (one tag) */
/* task 6.24: transfer kinds of the hand-off meter: 0..MPK_N-1 an ordinary transfer by the kind that has most bytes in it, then the native record items */
enum { MPH_NHDR = MPK_N, MPH_NMAT, MPH_NREF, MPH_NDRAW, MPH_NEXP, MPH_NRUN, MPH_N };
/* families of a packet / batch (3 bits in the tag byte) and the 7 report rows (the mirror pass is a row of its own) */
enum { MPF_OTHER, MPF_PRESET, MPF_STATIC, MPF_SKIN, MPF_SHADOW, MPF_G2D };
enum { MPR_PRESET, MPR_STATIC, MPR_SKIN, MPR_SHADOW, MPR_MIRROR, MPR_2D, MPR_OTHER, MPR_FAM };
/* caller contexts (base; +8 inside MirrorDraw) */
enum { MPC_OTHER_, MPC_ROOM_, MPC_FURN_, MPC_GIRL_, MPC_ENEMY_, MPC_SHADOW_, MPC_MIRROR_ = 7 };
/* counters */
#define MP_CNT_LIST(X) \
    X(UNITS,    "units walked (SgSortUnit / P / GroupP / SortUnitRefCoord / P calls)") \
    X(PLISTS,   "primitive lists walked (SgSortUnitPrim / P / Post calls)") \
    X(BBOX,     "bounding box tests (CheckBoundingBox calls)") \
    X(CULL,     "bounding box tests that culled (returned 0)") \
    X(MESHP,    "preset meshes emitted (SetVUMeshDataP calls that emit)") \
    X(MESH,     "non-preset meshes emitted (SetVUMeshData)") \
    X(MESHPOST, "post meshes emitted (SetVUMeshDataPost)") \
    X(NATIVE,   "of the preset meshes: as a native record") \
    X(VTXP,     "vertices of preset meshes (vertex list)") \
    X(VTXN,     "vertices of non-preset meshes (SetVUVNData)") \
    X(VTXPOST,  "vertices of post meshes (SetVUVNDataPost)") \
    X(MQWP,     "mesh data quadwords, preset") \
    X(MQWN,     "mesh data quadwords, non-preset + post") \
    X(SKINV,    "vertices skinned by the CPU (calc_skinned_data path + CalcVertexBuffer)") \
    X(JOINTS,   "joints visited by SetCoordData") \
    X(MATHIT,   "SetMaterialDataVU: answered from the material cache") \
    X(MATNEW,   "SetMaterialDataVU: material packet written") \
    X(DTAG,     "AppendDmaTag calls") \
    X(DBUF,     "AppendDmaBuffer calls") \
    X(FLUSH,    "FlushModel(0) calls") \
    X(HDRN,     "header packets written (SetVU1Header)") \
    X(SKREC,    "native=3: skin records emitted (post and morph meshes)") \
    X(SKPROD,   "native=3: meshes whose vertices were produced into the skin arena") \
    X(SKVTX,    "native=3: vertices written into the skin arena") \
    X(SKREUSE,  "native=3: meshes reused from an earlier walk of the same tick (same joint matrices): no vertex work, no packet") \
    X(SKFALL,   "native=3: meshes that used the old packets (arena or record buffer full, set not stored)") \
    X(SKQW,     "native=3: quadwords written into the skin arena")
enum {
#define X(id, t) MPC_##id,
    MP_CNT_LIST(X)
#undef X
    MPC_N
};

/* the game-thread vector (cumulative, uint64): everything the tick snapshot differences */
enum {
    MPV_RT = 0,                       /* [MP_NREG] region time (clock ticks), copied from gt_acc */
    MPV_N = MPV_RT + MP_NREG,         /* [MP_NREG] calls per (context, sub) */
    MPV_S = MPV_N + MP_NREG,          /* [MP_NREG] bracketed calls */
    MPV_SINC = MPV_S + MP_NREG,       /* inclusive clock ticks of the outermost sort wrappers */
    MPV_SENT,                         /* outermost sort wrapper entries */
    MPV_CNT,                          /* [MPC_N] */
    MPV_WB = MPV_CNT + MPC_N,         /* [MPK_N] bytes written into the packet buffer (AppendDmaBuffer) per kind */
    MPV_RB = MPV_WB + MPK_N,          /* [MPK_N] bytes referenced by AppendDmaTag per kind */
    MPV_TG = MPV_RB + MPK_N,          /* [MPK_N] tags (both) per kind */
    MPV_WBF = MPV_TG + MPK_N,         /* [MPR_FAM] bytes written per family row */
    MPV_HW_TAG = MPV_WBF + MPR_FAM,   /* [MPK_N] hand-off: tags walked per kind */
    MPV_HW_BYT = MPV_HW_TAG + MPK_N,  /* [MPK_N] bytes of the walked tags per kind */
    MPV_HC_COP = MPV_HW_BYT + MPK_N,  /* [MPK_N] bytes copied into the ring */
    MPV_HC_INP = MPV_HC_COP + MPK_N,  /* [MPK_N] bytes read in place (image runs) */
    MPV_HC_STA = MPV_HC_INP + MPK_N,  /* [MPK_N] bytes read in place (static model data) */
    MPV_HS_T = MPV_HC_STA + MPK_N,    /* [4][MPK_N] sampled hand-off time (WALK, CLS1, CLS2, COPY), clock ticks */
    MPV_HS_M = MPV_HS_T + 4 * MPK_N,  /* [4][MPK_N] sampled measure (tags, bytes, parts, bytes) */
    MPV_HM_M = MPV_HS_M + 4 * MPK_N,  /* [4][MPK_N] total measure */
    MPV_HS_N = MPV_HM_M + 4 * MPK_N,  /* [4][MPK_N] number of timed items */
    MPV_HREG = MPV_HS_N + 4 * MPK_N,  /* [3] exact region time HO_WALK, HO_CLASS, HO_COPY (clock ticks) */
    MPV_HPAIR = MPV_HREG + 3,         /* clock-read pairs added by the hand-off sampling */
    MPV_CPAIR,                        /* clock-read pairs added by the context/sort wrappers (SORT inclusive) */
    MPV_MIMEPAIR,
    MPV_HX_T,                         /* task 6.24: [MPH_N] exact hand-off time per transfer item kind (clock ticks, waits taken out) */
    MPV_HX_N = MPV_HX_T + MPH_N,      /* [MPH_N] items */
    MPV_HX_B = MPV_HX_N + MPH_N,      /* [MPH_N] bytes of the items (part bytes / record bytes) */
    MPV_HX_REC = MPV_HX_B + MPH_N,    /* [4] records by type (header, material, material reference, draw), whether they came as items or inside a run */
    MPV_HX_WALK = MPV_HX_REC + 4,     /* clock ticks of the chain walk loops (gfx_dma_start up to the hand-off call) */
    MPV_HX_TAIL,                      /* clock ticks of gfx_dma_start after the hand-off call, and of the hand-off call outside its items */
    MPV_HX_KICK,                      /* chains handed over (gfx_dma_start calls that reach the hand-off) */
    MPV_HX_PAIR,                      /* clock-read pairs this meter added */
    MPV_HX_TAGS,                      /* tags walked */
    MPV_QT,                           /* task 6.26: [MPQ_N] time of the rest sub-regions (clock ticks), copied from gt_acc */
    MPV_QN = MPV_QT + MP_NRST,        /* [MPQ_N] calls */
    MPV_QP = MPV_QN + MP_NRST,        /* [MPQ_NPAR] own part of the parents (exclusive of the sub-regions), clock ticks */
    MPV_QR = MPV_QP + MPQ_NPAR,       /* [8] input repeat: 0 CalcGirlCoord ticks with a previous tick, 1 of them bit-equal, 2 enemy poses with a previous tick, 3 of them bit-equal, 4 enemy ticks with a previous tick of another enemy slot (unused) */
    MPV_QR_END = MPV_QR + 8,
    MPV_N_TOTAL = MPV_QR_END
};
#define MPV_NV MPV_N_TOTAL

/* the render vector (cumulative; render thread) */
#define MP_NVS 8     /* VU1 HLE time outside the batches: slots */
#define MP_NBK 8     /* backend command kinds */
#define MP_NSTEP 4   /* mscal steps: HASH, CONV, UNI, JOIN */
enum { MPVS_UNPACK, MPVS_FLUSH, MPVS_FRAME, MPVS_MPG, MPVS_MSOTHER, MPVS_B2D, MPVS_V2D, MPVS_OTHER };
enum { MPBK_STATE, MPBK_UNIFORM, MPBK_DRAW, MPBK_DRAW3D, MPBK_MESHDRAW, MPBK_TEXTURE, MPBK_MESH, MPBK_FRAME };
enum { MPST_HASH, MPST_CONV, MPST_UNI, MPST_JOIN };
enum {
    MPRV_PB = 0,                      /* [MPR_FAM] bytes of all parts parsed */
    MPRV_PN = MPRV_PB + MPR_FAM,      /* [MPR_FAM] parts */
    MPRV_PT = MPRV_PN + MPR_FAM,      /* [MPR_FAM] sampled exclusive parse ticks */
    MPRV_PSB = MPRV_PT + MPR_FAM,     /* [MPR_FAM] sampled bytes */
    MPRV_MT = MPRV_PSB + MPR_FAM,     /* [MPR_FAM] batch (MSCAL) time, VU category incl. steps */
    MPRV_MN = MPRV_MT + MPR_FAM,      /* [MPR_FAM] batches */
    MPRV_HT = MPRV_MN + MPR_FAM,      /* [MPR_FAM] batch time of the batches answered from the mesh cache (hit) */
    MPRV_HN = MPRV_HT + MPR_FAM,      /* [MPR_FAM] those batches */
    MPRV_SMT = MPRV_HN + MPR_FAM,     /* [MPR_FAM] total time of the sampled batches */
    MPRV_SMN = MPRV_SMT + MPR_FAM,    /* [MPR_FAM] sampled batches */
    MPRV_ST = MPRV_SMN + MPR_FAM,     /* [MP_NSTEP][MPR_FAM] step time in sampled batches */
    MPRV_VT = MPRV_ST + MP_NSTEP * MPR_FAM,   /* [MP_NVS] VU time of the slots */
    MPRV_VN = MPRV_VT + MP_NVS,       /* [MP_NVS] calls */
    MPRV_BT = MPRV_VN + MP_NVS,       /* [MP_NBK] backend time */
    MPRV_BN = MPRV_BT + MP_NBK,       /* [MP_NBK] backend calls */
    MPRV_ACC = MPRV_BN + MP_NBK,      /* [3] rt_acc TEX, VU, BK (clock ticks) */
    MPRV_PSN = MPRV_ACC + 3,          /* [MPR_FAM] timed parts */
    MPRV_PAIR = MPRV_PSN + MPR_FAM,   /* clock-read pairs added by the render sampling */
    MPRV_N2,                          /* task 6.23: [24] 0 batches run through the parser path (decode / hash / convert), 1 native hits, 2 bytes hashed, 3 VIF codes parsed, 4 UNPACKs parsed, 5 parts (chain data segments),
                                       * 6 header records, 7 material records, 8 draw records, 9 record bytes, 10 draw records expanded, 12..16 drawn batches per family (0..4), 17..21 of them from native=2 records */
    MPRV_N2_END = MPRV_N2 + 24,
    MPRV_N3 = MPRV_N2_END,            /* task 6.25: [16] skin records (native=3): 0..3 batches drawn from the entry of their generation without a conversion (skinned main pass, skinned mirror pass, morph main, morph mirror), 4..7 conversions, 8..11 converted bytes */
    MPRV_N3_END = MPRV_N3 + 16,
    MPRV_RX_T = MPRV_N3_END,          /* task 6.24: [MPX_N] native record execution, exclusive of the texture cache / VU1 HLE / backend clocks (clock ticks) */
    MPRV_RX_N = MPRV_RX_T + 12,       /* [MPX_N] records */
    MPRV_UP = MPRV_RX_N + 12,         /* [MPU_N] the upload path, see MPU_* */
    MPRV_UP_END = MPRV_UP + 16,
    MPRV_EXEC = MPRV_UP_END,                        /* exec time of the interval (us, set by the platform) */
    MPRV_N_TOTAL
};
#define MPRV_NV MPRV_N_TOTAL
/* task 6.24 render side: kinds of native record execution and the slots of the upload path */
enum { MPX_HDR, MPX_MAT, MPX_REF, MPX_DHIT, MPX_DMISS, MPX_DOTHER, MPX_RUN, MPX_SHIT, MPX_SCONV, MPX_SMISS, MPX_N };   /* task 6.25: skin record: entry of the generation drawn / converted from the remembered template (no parser) / parsed */
enum { MPU_N, MPU_BYTES, MPU_REG, MPU_FEED, MPU_APPLY, MPU_SINK, MPU_CMP, MPU_CMPB, MPU_WR, MPU_WRB, MPU_TEXC, MPU_SKIPPED, MPU_ID, MPU_IDB, MPU_N_ };   /* N uploads, BYTES their size, REG trxdir (regs, page marks, xfer), FEED upload_feed without apply,
                                                                                                                                        * APPLY upload_apply in all, SINK image/xfer sinks inside it, CMP compare in gsmem, CMPB bytes compared, WR gsmem_write_host, WRB bytes written,
                                                                                                                                        * TEXC texture cache category clock inside apply, SKIPPED uploads deferred (not written), ID identity skips, IDB their bytes */
#define MPT_BEGIN(t0) uint64_t t0 = mp_on ? plat_clock() : 0
#define MPT_END(slot, t0) do { if (t0) mp_r[(slot)] += plat_clock() - (t0); } while (0)

/* weak definitions as in gt_prof.h (a test program that links a file with this header but not mprof.c keeps mp_on 0) */
int mp_on __attribute__((weak));
int mp_cb __attribute__((weak)), mp_mir __attribute__((weak)), mp_fam __attribute__((weak)), mp_kind __attribute__((weak));
uint32_t mp_gmask __attribute__((weak)), mp_hmask __attribute__((weak)), mp_wmask __attribute__((weak)), mp_rmask __attribute__((weak)), mp_sdepth __attribute__((weak));
extern uint64_t mp_v[MPV_NV] __attribute__((weak));   /* defined once in mprof.c (see gt_acc in gt_prof.h); touched only when mp_on is set */
extern uint64_t mp_r[MPRV_NV] __attribute__((weak));
uint32_t mp_rcur __attribute__((weak));     /* render side: tag byte (+0x100 valid) of the part being parsed */
uint32_t mp_rsamp __attribute__((weak));    /* render side: the batch being converted is a sampled one */
uint32_t mp_rhit __attribute__((weak));     /* render side: the last batch was answered from the mesh cache */
uint32_t mp_rbat __attribute__((weak));     /* render side: vu1hle_mscal built a batch (1) */
uint64_t mp_vinner __attribute__((weak)), mp_rt0 __attribute__((weak)), mp_ra0 __attribute__((weak));
uint32_t mp_rcnt __attribute__((weak));
#ifdef PORT_RENDER_TIMING
extern uint64_t rt_acc[8];                  /* render.c: category clocks of the render thread (rtime.h) */
#endif
static const unsigned char mp_sub_samp[MP_NSUB] = {
#define X(id, s, k, t) s,
    MP_SUB_LIST(X)
#undef X
};
static const signed char mp_sub_kind[MP_NSUB] = {
#define X(id, s, k, t) k,
    MP_SUB_LIST(X)
#undef X
};

/* task 6.26: a call bracketed in a rest sub-region; the statement form wraps a call, the block form a run of statements. Off: one test. */
static inline int mp_xin(int k)
{
    if (!mp_on) return -1;
    mp_v[MPV_QN + k]++;
    return gt_enter(GT_N + MP_NREG + k);
}
static inline void mp_xout(int o) { if (o >= 0) gt_leave(o); }
#define MPQ_CALL(id, call) do { int _mq = mp_xin(MPQ_##id); call; mp_xout(_mq); } while (0)
#define MPQ_EXPR(id, expr) ({ int _mq = mp_xin(MPQ_##id); __typeof__(expr) _mr = (expr); mp_xout(_mq); _mr; })
#define MPQ_BEGIN(id) int _mq_##id = mp_xin(MPQ_##id)
#define MPQ_END(id) mp_xout(_mq_##id)
/* input repeat counters: mp_inp_begin(slot) .. mp_inp_add(ptr, n) ... mp_inp_end(): is the concatenation of the added bytes bit-equal to what the same slot saw on the previous tick? slot 0 CalcGirlCoord, 1..4 enemy */
void mp_inp_begin(unsigned slot);
void mp_inp_add(const void *p, unsigned n);
void mp_inp_end(void);

static inline int mp_ctx(void) { return mp_cb + ((mp_mir > 0) << 3); }
/* bracket one call of a sub-region: returns the region to restore, or -1 (not bracketed: counted only) */
static inline int mp_enter(int sub)
{
    int c = mp_ctx(), cell = c * MP_NSUB + sub;
    uint64_t n = mp_v[MPV_N + cell]++;
    if (mp_sub_samp[sub] && (n & mp_gmask)) return -1;
    mp_v[MPV_S + cell]++;
    return gt_enter(GT_N + cell);
}
static inline void mp_leave(int o) { if (o >= 0) gt_leave(o); }
/* a counter */
#define MP_C(id, n) do { if (mp_on) mp_v[MPV_CNT + MPC_##id] += (uint64_t)(n); } while (0)
/* a function body wrapped in a sub-region: the definition becomes name_body (TARGET_NATIVE only) */
#define MP_WRAP_V(sub, name, decl, args) \
    void name##_body decl; \
    void name decl { int _o, _k = mp_kind; if (!mp_on) { name##_body args; return; } if (mp_sub_kind[MPS_##sub] >= 0) mp_kind = mp_sub_kind[MPS_##sub]; _o = mp_enter(MPS_##sub); name##_body args; mp_leave(_o); mp_kind = _k; }
#define MP_WRAP_I(sub, name, decl, args) \
    int name##_body decl; \
    int name decl { int _o, _k = mp_kind, _r; if (!mp_on) return name##_body args; if (mp_sub_kind[MPS_##sub] >= 0) mp_kind = mp_sub_kind[MPS_##sub]; _o = mp_enter(MPS_##sub); _r = name##_body args; mp_leave(_o); mp_kind = _k; return _r; }
#define MP_WRAP_P(sub, rt, name, decl, args) \
    rt name##_body decl; \
    rt name decl { int _o, _k = mp_kind; rt _r; if (!mp_on) return name##_body args; if (mp_sub_kind[MPS_##sub] >= 0) mp_kind = mp_sub_kind[MPS_##sub]; _o = mp_enter(MPS_##sub); _r = name##_body args; mp_leave(_o); mp_kind = _k; return _r; }
/* a statement bracketed in place */
#define MP_BEGIN(sub, o, k) do { (k) = mp_kind; if (mp_on) { if (mp_sub_kind[MPS_##sub] >= 0) mp_kind = mp_sub_kind[MPS_##sub]; (o) = mp_enter(MPS_##sub); } else (o) = -1; } while (0)
#define MP_END(o, k) do { if (mp_on) { mp_leave(o); mp_kind = (k); } } while (0)
#define MP_KSET(k) do { if (mp_on) mp_kind = (k); } while (0)
/* a function that only sets the packet kind of what it writes (no bracket) */
#define MP_KWRAP_V(kind, name, decl, args) \
    void name##_body decl; \
    void name decl { int _k = mp_kind; if (!mp_on) { name##_body args; return; } mp_kind = (kind); name##_body args; mp_kind = _k; }
/* a primitive-list loop: sets the family of what it writes and counts the list */
#define MP_FAMWRAP_V(fam, name, decl, args) \
    void name##_body decl; \
    void name decl { int _f = mp_fam; if (!mp_on) { name##_body args; return; } mp_v[MPV_CNT + MPC_PLISTS]++; mp_fam = (fam); name##_body args; mp_fam = _f; }
/* caller contexts: the wrappers of DrawRoom ... set the base context, MirrorDraw counts the mirror depth */
static inline int mp_cin(int c)
{
    int o;
    if (!mp_on || c < 0) return -1;
    if (c == MPC_MIRROR_) { mp_mir++; return -2; }
    o = mp_cb; mp_cb = c; return o;
}
static inline void mp_cout(int o)
{
    if (o == -1) return;
    if (o == -2) { mp_mir--; return; }
    mp_cb = o;
}
/* the sort wrappers: SORT region = the WALK sub-region while mprof is on; inclusive clock for the check */
static inline int mp_sort_in(uint64_t *t0)
{
#ifdef PORT_HC
    { extern void hc_begin_r(int); hc_begin_r(GT_SORT); }
#endif
    if (!mp_on) return gt_enter(GT_SORT);
    mp_v[MPV_CNT + MPC_UNITS]++;
    if (mp_sdepth++ == 0) { *t0 = plat_clock(); mp_v[MPV_SENT]++; }
    return mp_enter(MPS_WALK);
}
static inline void mp_sort_out(int g, uint64_t t0)
{
#ifdef PORT_HC
    { extern void hc_end_r(int); hc_end_r(GT_SORT); }
#endif
    if (!mp_on) { gt_leave(g); return; }
    mp_leave(g);
    if (--mp_sdepth == 0) mp_v[MPV_SINC] += plat_clock() - t0;
}
/* tag byte of what is being written now: bit 7 mirror pass, bits 6..4 family, bits 3..0 kind; 0x100 = valid */
static inline unsigned mp_tagbyte(void)
{
    unsigned f = mp_cb == MPC_SHADOW_ ? MPF_SHADOW : (unsigned)mp_fam;
    return 0x100u | ((mp_mir > 0 ? 0x80u : 0u) | (f << 4) | (unsigned)mp_kind);
}
static inline unsigned mp_fam_row(unsigned tb)      /* tag byte (with 0x100) -> report row */
{
    unsigned f = (tb >> 4) & 7u;
    if (tb & 0x80u) return MPR_MIRROR;
    return f == MPF_PRESET ? MPR_PRESET : f == MPF_STATIC ? MPR_STATIC : f == MPF_SKIN ? MPR_SKIN : f == MPF_SHADOW ? MPR_SHADOW : f == MPF_G2D ? MPR_2D : MPR_OTHER;
}

/* render side: a timed step inside a batch (vu1hle.c): wall time minus the texture cache / backend time that ran inside it, booked per step and family */
#ifdef PORT_RENDER_TIMING
static inline void mp_rin(void) { mp_rt0 = plat_clock(); mp_ra0 = rt_acc[1] + rt_acc[3]; }
static inline void mp_rout(unsigned st)
{
    uint64_t d = plat_clock() - mp_rt0, a = rt_acc[1] + rt_acc[3] - mp_ra0;
    unsigned f = mp_rcur ? mp_fam_row(mp_rcur) : MPR_OTHER;
    mp_r[MPRV_ST + st * MPR_FAM + f] += d > a ? d - a : 0;
    mp_r[MPRV_PAIR]++;
}
#endif

/* ---- tag kind side array (sgdma.c fills it, the hand-off walk reads it) ---- */
void mp_tag_register(unsigned buf, unsigned base, unsigned ntags) __attribute__((weak));       /* the two tag buffers (physical addresses) */
void mp_tag_note(unsigned buf, unsigned idx, unsigned tb) __attribute__((weak));
unsigned mp_tag_lookup(unsigned tadr) __attribute__((weak));                                   /* tag byte | 0x100 of the tag at this address, 0 if it is not a model-chain tag */

/* ---- control and reports (mprof.c) ---- */
void mp_init(int level, uint32_t ingame_from);
void mp_tick_game(uint32_t i);                                           /* end of the game-thread interval i (called by gt_tick) */
void mp_tick_render(uint32_t i, int drawn, uint32_t exec_us);            /* the render thread's interval i (rt_acc must be current) */
void mp_set_exec_us(uint32_t us);
typedef void (*mp_emit_fn)(const char *line);
void mp_report(mp_emit_fn emit);                                         /* the whole report, every range */
int mp_csv_header(char *buf, unsigned cap);
int mp_csv_row(char *buf, unsigned cap, uint32_t i);
void mp_write_matrix(const char *path);                                  /* range x parity x context x sub csv (the bulk of the game-thread split) */
extern double mp_cal_tk[3];                                              /* AppendDmaTag, AppendDmaBuffer, FlushModel(0): clock ticks per call, measured in a hot loop */
int mp_calib_dma(double *tk) __attribute__((weak));                      /* sgdma.c: 1 when measured */
#endif
