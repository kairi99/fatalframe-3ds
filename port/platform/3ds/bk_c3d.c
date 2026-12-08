/* citro3d implementation of port/render/backend.h (task 2.4b: 2D path, task 3.3: 3D families with PICA vertex shaders). Mapping of every GS
 * feature: docs/phase2/2.4b-c3d-backend.md, shaders / uniform packing / clip space / fog: docs/phase3/3.3-pica-shaders.md. Emulator-verified only.
 * Compiled with the toolchain defaults (platform rules): backend.h has fixed-width types only. */
#include <3ds.h>
#include <citro3d.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "../../render/backend.h"
#include "bk_c3d_swz.h"
#include "bk_c3d_uni.h"
#include "bk_pace.h"      /* task 6.26: the present grid as a pure function */
#include "vu1hle.h"
#include "wcopy.h"
#include "../../hal/stall.h"      /* task 6.26 */
#include "../../hal/upool.h"       /* task 6.84: the mesh arena */
static uint8_t *mesh_arena;   /* task 6.84 */
static UpPool mesh_pool;
static inline bool bk_gxwait(gxCmdQueue_s *q, s64 to) { int s = st_in(-1, ST_B_W_GPU); bool r = gxCmdQueueWait(q, to); st_out(s); return r; }
#define gxCmdQueueWait bk_gxwait   /* every GX queue wait of this file is a GPU wait of the stall clocks */

extern int plat3ds_top_owned;        /* plat_3ds.c */
extern const unsigned char bk_c3d_2d_shbin[];
extern const unsigned int bk_c3d_2d_shbin_size;
extern const unsigned char bk_c3d_2d_old_shbin[];
extern const unsigned int bk_c3d_2d_old_shbin_size;
extern const unsigned char bk_c3d_main_shbin[];
extern const unsigned int bk_c3d_main_shbin_size;
extern const unsigned char bk_c3d_shadow_shbin[];
extern const unsigned int bk_c3d_shadow_shbin_size;

#define OUT_W      320u
#define OUT_H      240u
#define SCR_W      400u
#define OFS_X      40u              /* 320x240 centred on the 400x240 top screen */
#define MAXTEX     2048
#define MAXTG      16
#define VTX_CAP    65536u
#define IDX_CAP    131072u
#define VTX3_CAP   (2u * 1024u * 1024u)
#define MAXCAP     16

/* ---------------------------------------------------------------- timing / logging */
static uint64_t frame_backend_us, frame_wait_us, frame_swz_us;
static uint64_t last_present_us;
extern void plat3ds_bmap_poll(void);          /* bmap_3ds.c */
#define BK_ENTER() uint64_t bk_t0 = plat_time_us()
#define BK_LEAVE() (frame_backend_us += plat_time_us() - bk_t0)

static uint32_t logged_keys[64];
static unsigned nlogged;
/* "no silent skip": every unsupported or approximated state is logged once per key */
static void log_once(uint32_t key, const char *what, uint32_t val)
{
    unsigned i;
    for (i = 0; i < nlogged; i++)
        if (logged_keys[i] == key)
            return;
    if (nlogged < 64)
        logged_keys[nlogged++] = key;
    plat_log("c3d: %s (%u)\n", what, (unsigned)val);
}

/* ---------------------------------------------------------------- state */
typedef struct Tex {
    C3D_Tex tex;
    uint16_t w, h;          /* size asked for */
    uint8_t used, fmt, is_target, has_data, snap;     /* snap: slot + 1 of the task 8.4 snapshot this entry stands for */
    uint32_t bytes;
    uint32_t tag[5];        /* texture cache key words from bk_texture_tag: tbp0, tbw, psm, tw, th (GS texture this was converted from) */
} Tex;
typedef struct Tgt {
    C3D_Tex tex;
    C3D_RenderTarget *rt;
    uint16_t w, h;
    uint8_t used, needs_clear;
    BkTexture th;
} Tgt;

static Tex *T;                       /* MAXTEX, from the heap */
static Tgt G[MAXTG];
static C3D_RenderTarget *disp;
enum { PROG_NONE = -1, PROG_2D = 0, PROG_MAIN, PROG_SHADOW };
static shaderProgram_s prog, prog_main, prog_shadow;
static DVLB_s *dvlb, *dvlb_main, *dvlb_shadow;
static int u_proj, u_tca, u_tcb, u_q_main, u_q_shadow, ub_main[5], ub_shadow;     /* uniform / bool locations */
static C3D_AttrInfo ai_2d, ai_3d[5];                               /* ai_3d[family] */
static C3D_Tex ramp;                                               /* 256x8 fog ramp, texel i = i/255 (texture unit 1, 3D families with fog) */
static int bound_prog = PROG_NONE;
static C3D_Mtx proj_disp, cur_proj;                                /* cur_proj: projection of the bound target */
/* Double buffered per-frame data (task 3.3): the core fills set (frame & 1) while the GPU may still read the other one. */
static BkVertex *vtx_bufs[3], *vtx_buf;                 /* task 6.15: 2 sets (3 with ZERO_BKSETS=3, for the pipeline split: +3.75 MiB linear) */
static uint16_t *idx_bufs[3], *idx_buf;
static uint8_t *vtx3_bufs[3], *vtx3_buf;
static unsigned nsets = 2, fb_begun;                       /* sets allocated; frames begun */
static volatile uint32_t fb_done;                          /* bk_frames_done: frames whose GPU work has finished (task 6.15) */
static unsigned bufset;
static uint32_t max_vtx3_end;
/* 3D uniforms: the block of the last bk_set_uniforms, packed lazily at the draw (the projection of the target is needed) */
static union { BkUniMain m; BkUniShadow s; } uni_blk;
static uint32_t uni_bytes, uni_gen = 1, uni_sent_gen, uni_sent_proj_gen, proj_gen = 1, proj2d_gen_sent;
static int uni_prog_sent = PROG_NONE, uni_fam_sent, bound_fam = -1, buf_kind;
static uint32_t fr_uni_vec;
static int env_unifast = 1;                  /* task 6.16 c3d_unifast: bk_set_uniforms finds the changed qwords while it copies the block, upload_uniforms touches only those */
static uint32_t uni_acc[3];                  /* qwords of uni_blk changed since the last upload (bit i = qword i) */
static int uni_acc_ok;                       /* uni_acc is valid: the uploaded uniforms are those of the block as it was before the first change recorded in it */
static uint64_t tot_uni_vec;
static uint64_t t_begin_call, tot_lead_us;       /* tot_lead_us: time between bk_frame_begin and the first GPU command, summed over frames (the overlap with the GPU) */
static uint32_t fog_applied = 0xffffffffu;
static int env_cullflip, env_screentex, env_grain, env_eager, env_nofog;
/* Task 6.31 (docs/phase6/6.31-console-reflection.md): diagnostics for the mirror reflection, every one off by default (zero effect then). They change ONE state of the reflection draws only:
 * a reflection draw = 3D family LIT/PRESET into the display with a scissor that is not the whole picture (the window of MirrorDraw); the window depth clear = 2D draw into the display with colour
 * mask 0, depth write on and the same kind of scissor. mr_paint: flat colour; mr_scis: whole-picture scissor; mr_cull 1: no culling, 2: opposite culling; mr_clear: the clear draw is dropped; mr_z: depth test ALWAYS. */
static int mr_paint, mr_scis, mr_cull, mr_clear, mr_z, mr_any;
/* Task 6.32 (docs/phase6/6.32-reflection-root-cause.md): mr_dbg = 1 draws every reflection draw four times, flat colour, no blend, no alpha test, depth write off:
 * pass 0 yellow (no cull, depth ALWAYS), 1 cyan (the opposite cull sense, ALWAYS), 2 red (the game's cull sense, ALWAYS), 3 green (the game's cull and depth test). mr_pass = -1 outside the passes.
 * mrfix (bk_c3d_mrfix in bk_c3d_uni.c) rescales the clip rows of draws with a tiny w. */
static int mr_dbg, mr_pass = -1;
static uint32_t mr_paint_col = 0xFFFF00FFu;
static uint64_t mr_n[7];
/* Task 6.35 (docs/phase6/6.35-flash-fault.md): diagnostics for the camera flash (2D draws whose z differ by a few units of 2^-24 near 1.0), every one off by default (zero effect then).
 * f35_z = 1: every 2D draw tests depth ALWAYS (depth write as the game); f35_flash: the flash quad (full-picture white vertex-colour quad, alpha blended, depth write on) is drawn
 * with depth ALWAYS (1) or as an opaque red paint with the game's depth test (2); f35_q = 1: the z of every 2D vertex is remapped monotonically (1 - z) -> 256 (1 - z) near 1.0 before the PICA
 * rounds it to float24 (16 bit mantissa: steps of 7.6e-6 near 1.0, the game's layers are 6e-8 apart). f35_cur: mode of the draw being issued (0 = not the flash). */
static int f35_z, f35_q, f35_flash, f35_cur, f35_any;
static uint32_t f35_done[VTX_CAP / 32];      /* f35_q: vertices of this frame already remapped */
static uint32_t env_fams = 0x1e;             /* ZERO_C3D_FAMS: bit mask of the 3D families that are drawn: bit 1 LIT, 2 PRESET, 3 CASTER, 4 RECEIVER (task 3.4: all on) */
static BkTexture disp_th, prev_th;           /* handles of the display image as drawn so far (bk_target_texture(0)) and as presented by the previous frame (BK_TARGET_PREV), task 3.4 */
static int skip_draw;                         /* the bound state samples the display buffer through a stale GS memory texture and ZERO_C3D_SCREENTEX is off */
/* Task 3.4 display sampling (docs/phase3/3.4-backend-defects.md D-B): the picture is rendered into a 512x256 RGBA8 VRAM target (scene_rt, upright, the 320x240 picture at the top
 * left, power of two so it can be a texture) and presented by one textured quad into the tilted 240x400 screen target `scr`. A PICA target cannot be sampled while it is bound: a draw
 * that samples the picture drawn so far (bloom) first gets a copy of it (snap_rt, one more textured quad). That copy is also what the next frame's soft focus draw samples as "the
 * previous picture" (BK_TARGET_PREV): the picture as it was before that frame's bloom, grain, HUD and vignette (inferred from the reference brightness, see the doc). */
#define SCENE_W 512u
#define SCENE_H 256u
static C3D_Tex scene_tex, snap_tex, dummy_tex;
static int ramp_bound;
static C3D_RenderTarget *scene_rt, *snap_rt, *scr;         /* `disp` is scene_rt */
static int scr_cleared, snapped_now;                         /* snapped_now: the copy of this frame was taken */
static uint32_t snap_frame = 0xffffffffu;                    /* tot_frames when the copy was taken */
static C3D_Mtx proj_scr;
static BkVertex *quad_vtx;                                   /* the full picture quad of the present and copy passes (linear memory, written once) */
static uint16_t *quad_idx;
static int snap_dirty = 1, tcmode_sent = -1, tcmode;
static uint32_t fr_copies; static uint64_t tot_copies;
static int inited, in_frame;
static uint32_t frame_no;
static uint32_t n_tex, tex_bytes, tex_bytes_peak;

/* Task 8.4 (docs/phase4/8.4-readbacks-on-3ds.md): retained pictures, colour read-back, depth probes. Run settings (each 0 = the old behaviour): c3d_snap (bk_target_snapshot and a copy of the last
 * presented picture at every frame start), c3d_read (bk_target_read: one GPU->linear transfer per picture), c3d_depth (the depth buffer of a frame is transferred when a probe asked, answers are one frame late). */
#define NSNAP 4
typedef struct SnapSlot { C3D_Tex tex; C3D_RenderTarget *rt; uint8_t used, pending; } SnapSlot;      /* pending: 1 copy of the last presented picture at the next frame start, 2 copy of the one before it */
static SnapSlot SS[NSNAP];
static C3D_Tex prev_tex;                         /* 512x256 RGBA8: the last presented picture, copied (one textured quad) at the start of every frame before the scene target is cleared */
static C3D_RenderTarget *prev_rt;
static uint32_t prev_frame = 0xffffffffu;        /* tot_frames of the frame in which prev_tex was filled */
static int env_snap, env_read, env_depth, env_deptest;
static uint32_t *rd_buf;                         /* linear 512x256 words: the last colour transfer */
static uint32_t rd_key[4], rd_valid;
static uint32_t *dep_buf[2];                     /* linear 512x256 words: the depth buffer (D24S8 words) of a presented frame */
static int dep_inflight = -1, dep_pub = -1;      /* buffer a queued transfer writes / buffer the game thread may read (-1 none) */
static uint32_t dep_pub_frame, dep_want;         /* tot_frames when published; a probe asked since the last transfer */
static uint64_t n_dep_nz;
static uint32_t c_snap_nofree_win, c_snap_peak_win, n_snap_nofree_tot, snap_peak_tot;      /* task 6.16: refusals for want of a slot or texture entry (window of 200 frames, total), most snapshot slots in use */
static uint64_t n_snap, n_snap_pend, n_snap_fail, n_rd, n_rd_hit, n_rd_fail, n_dep_xfer, n_dep_probe, n_dep_nodata, rd_us_sum, rd_us_max;
static struct { uint32_t idx; const char *name; } xtag[8];     /* names of the transfers this backend queued in the frame (the GX queue dump prints them) */
static unsigned nxtag;
#define XFER_DIM GX_BUFFER_DIM(512, 256)         /* SCENE_W x SCENE_H, multiples of 8 */
#define XFER_BYTES (512u * 256u * 4u)
static void pass_quad(C3D_RenderTarget *rt, const C3D_Mtx *proj, C3D_Tex *src, u32 w, u32 h);
static void copy_fence(int already_split);
static void copyclr_run(void);
static void dmp_pre_buffers(const char *why);
static void snap_frame_start(void);
static void flush_new(void);
static void dep_publish(void);

static BkState cur;
static int cur_valid, state_dirty;
static int bound_target = -1;        /* -1 none, 0 display, 1.. = G index + 1 */
static uint32_t max_vtx_used, max_idx_used;

/* per-frame and total counters */
static uint32_t fr_draws, fr_tris, fr_draws3d, fr_tris3d, fr_unif3d;
static uint64_t tot_frames, tot_draws, tot_tris, tot_draws3d, tot_tris3d, tot_unif3d;
static uint64_t tot_backend_us, tot_wait_us, tot_period_us, max_period_us, max_backend_us;
static float max_cmdbuf;
static uint64_t swz_us_total, swz_px_total, tex_create_us_total, tex_creates, tex_updates;
static FILE *csv;
static int draw_log;

/* capture requests: ZERO_C3D_CAPTURE="600,1500" = first presented frame whose frame number >= N, written to sdmc:/zero/frame_NNNN.ppm */
static uint32_t cap_frames[MAXCAP];
static unsigned cap_n, cap_next;
static int cap_pending;
static uint32_t cap_pending_frame;
static const u8 *cap_fb;

/* ---------------------------------------------------------------- task 8.7: smear diagnosis
 * Run settings, every one off by default (0 = the command lists and pictures of b5d2df6): c3d_noprev, c3d_nobloom, c3d_copyonce, c3d_copyfence, c3d_copyclr, c3d_unit1off.
 * Dump: bk_c3d_dump_request() (L+R+SELECT held 0.5 s in play mode, or dump_at=TICK) writes sdmc:/zero/dump_NN.txt (draw log, also sent to the link log) and, for each of the next 3 drawn
 * frames K, dump_NN_fK.ppm (the presented picture) and dump_NN_fK_{snap,prev,snap2,scene}.ppm (the previous-picture copy, the last-picture copy, the second copy of c3d_copyonce and the scene
 * target, all read just before the first draw of the frame that samples the display or the previous picture). The counters are printed every 200 frames. */
extern volatile uint32_t render_diag_on;              /* render.c: the core reports its view through bk_diag_note while this is set */
static int env_noprev, env_nobloom, env_copyonce, env_copyfence, env_copyclr, env_unit1off;
static C3D_Tex snap2_tex;                             /* c3d_copyonce: the copy of a second and later display-sampling draw of a frame */
static C3D_RenderTarget *snap2_rt;
static C3D_Tex *snap_cur = &snap_tex;                 /* the copy the display-sampling draws of this frame read */
static unsigned clr_mask;                             /* c3d_copyclr: 1 snap, 2 prev, 4 snap2, 8 << i snapshot slot i: targets that still wait for their one clear */
enum { SK_NONE, SK_STALE, SK_NOPREV, SK_NOBLOOM, SK_SNAPPED, SK_NOCOPY, SK_N };
static const char *const sk_name[SK_N] = { "", "stale GS memory texture of the display", "c3d_noprev=1", "c3d_nobloom=1", "PREV draw after this frame's picture copy", "PREV draw but the previous frame took no picture copy" };
static int skip_kind;                                 /* why skip_draw is set (valid while skip_draw) */
static const char *pq_why = "?";                      /* the caller of the next pass_quad, for the dump log */
static uint32_t c_copy_fr, c_copy_last, c_copy_win, c_copy2_win, c_prev_drawn, c_prev_sk[SK_N], c_disp_drawn, c_disp_sk, c_fence, c_prev_last_frame;
static uint8_t lp_seen, lp_blend, lp_op, lp_src, lp_dst, lp_const;      /* the last PREV draw that was drawn */
static volatile int dmp_req;
static int dmp_left, dmp_k, dmp_no, dmp_fr, dmp_pre, dmp_final, dmp_nd, dmp_cap_pending;
static FILE *dmp_f;
static const u8 *dmp_cap_fb;
static char dmp_cap_path[64];
static uint32_t *dmp_buf;
static char dmp_files[128][36];
static unsigned dmp_nfiles;
static void dmp_frame_start_cb(void);

static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char *fmt, ...)
{
    char b[480];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (dmp_f) fputs(b, dmp_f);
    plat_log("%s", b);
}

void bk_diag_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void bk_diag_note(const char *fmt, ...)       /* render.c, while render_diag_on */
{
    char b[480];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    dlog("%s", b);
}

void bk_c3d_dump_request(void)
{
    if (!inited) return;
    if (dmp_left || dmp_req || dmp_final) { plat_log("dump: not started: the previous dump is still running or being finished\n"); return; }
    dmp_req = 1;
    plat_log("dump: requested; it starts with the next drawn frame\n");
}

const char *bk_c3d_dump_file(unsigned i) { return i < dmp_nfiles ? dmp_files[i] : 0; }

static void dmp_addfile(const char *path)
{
    const char *n = strrchr(path, '/');
    n = n ? n + 1 : path;
    if (dmp_nfiles < 128) snprintf(dmp_files[dmp_nfiles++], sizeof dmp_files[0], "%s", n);
}

static const char *nm_tex(const C3D_Tex *t)
{
    static const char *const sl[NSNAP] = { "slot0", "slot1", "slot2", "slot3" };
    unsigned i;
    if (t == &scene_tex) return "scene";
    if (t == &snap_tex) return "snap";
    if (t == &snap2_tex) return "snap2";
    if (t == &prev_tex) return "prev";
    if (t == &ramp) return "ramp";
    if (t == &dummy_tex) return "dummy";
    for (i = 0; i < NSNAP; i++) if (t == &SS[i].tex) return sl[i];
    return "?";
}

static const char *nm_rt(const C3D_RenderTarget *r)
{
    static const char *const sl[NSNAP] = { "slot0", "slot1", "slot2", "slot3" };
    unsigned i;
    if (r == scene_rt) return "scene";
    if (r == snap_rt) return "snap";
    if (r == snap2_rt) return "snap2";
    if (r == prev_rt) return "prev";
    if (r == scr) return "screen";
    for (i = 0; i < NSNAP; i++) if (r == SS[i].rt) return sl[i];
    for (i = 0; i < MAXTG; i++) if (G[i].used && r == G[i].rt) return "target";
    return "?";
}

/* ---------------------------------------------------------------- data hash (diagnostic, task 3.4 D-C)
 * ZERO_C3D_HASH=1 (run.txt c3d_hash=1): one line per frame with FNV-1a hashes of everything the core hands the backend: hv = vertex / index / 3D vertex data of the frame and of the
 * persistent meshes, hs = states, uniform blocks and draw parameters, ht = texture pixels of creates and updates. Two runs (rthread=0 / 1) that print the same lines were fed
 * the same data. */
static int env_min, env_cmdkib = 512, env_scrdepth, env_unit1, env_oldshader;   /* c3d_scrdepth=1: screen target with D24S8 as in 2.4b; c3d_unit1=1: ramp on texture unit 1 from init (the 3.3 behaviour); c3d_oldshader=1: the 2.4b 2D shader (D-F bisect) */
static int env_skiptgt, env_nomesh, env_maxd3;   /* c3d_skiptgt=1: no draw into an off-screen target; c3d_nomesh=1: no persistent meshes (the core draws through the frame buffer); c3d_maxd3=N: at most N 3D draws per frame (console bisect, D-F B) */
static int env_min_dummy;   /* ZERO_C3D_MIN (run.txt c3d_min=N): console bisect, 1 clear the screen target + transfer only, 2 + present quad from a plain linear texture, 3 + scene target clear and present from it, 0 / 4 full;
                                          * ZERO_C3D_CMDKIB (c3d_cmdbuf=N): GPU command buffer in KiB (the 2.4b build that ran on the console used 256, 3.3 doubled it) */
extern char __C3D_Context[];             /* citro3d's context: its first member is the gxCmdQueue_s (C3D_FrameBegin passes &__C3D_Context to gxCmdQueueWait) */
/* Task 6.8 mechanisms, every one off by default (the old behaviour); docs/phase6/6.8-backend-overlap.md. Run settings: c3d_wsplit, c3d_pace, c3d_split, c3d_cmdflush, c3d_stcache.
 * wsplit=1: the wait at the start of a frame polls the GX queue (P3D = command lists done, PPF = display transfer done) and the vblank counters instead of sleeping in the kernel, to split the
 * wait; same semantics as C3D_FrameBegin(SYNCDRAW), only measured. pace=N (N >= 1): no C3D_FrameSync at the start of the frame; at the end, before C3D_FrameEnd, wait until at least N vblanks
 * have passed since the previous submit (N = 2: 30 Hz) and at least one since the previous frame's swap. split=N: C3D_FrameSplit + gxCmdQueueRun after every N draws (at most MAXSPLIT per
 * frame), the GPU draws the first part of the frame while the CPU records the rest. cmdflush=1: C3D_FrameEnd(GX_CMDLIST_FLUSH) (the GSP flushes the command list) instead of the flush of
 * the whole linear heap by the CPU; split implies it. stcache=1: per-draw state groups (blend, depth, texture, ...) are only handed to citro3d when they differ from the last draw. */
#define MAXSPLIT 6
static int env_wsplit, env_pace, env_split, env_cmdflush, env_stcache, env_gxto = 4000;      /* env_gxto: ZERO_C3D_GXTO ms (task 6.17), 0 = no limit */
static uint64_t w_vb_us, w_q_us, w_p3d_us, w_ppf_us, w_vbx_us, w_pace_us, w_fend_us, w_gpu_us_sum, w_rec_us_sum;     /* totals over the run, microseconds (the last two from C3D_GetDrawingTime / C3D_GetProcessingTime, ms * 1000) */
static uint64_t w_gpu_us_max, w_rec_us_max, w_n_wait, w_vb_hist[8], w_pace_n;
static uint32_t pace_swap_vb, pace_last_submit_vb, pace_have_last, fe_last_cl, fe_valid, sp_since, sp_count, fl_vtx, fl_idx, fl_vtx3;
static uint64_t tot_splits, tot_state_calls, tot_state_same, tot_sg_skip, tot_sg_all, tot_blk_same, tot_blk_all;
static uint32_t fr_blk_same;
static int sp_queue_live;                     /* the GX queue was started in this frame (a split ran): the GPU may be reading */
static uint32_t pace_last_present_vb;
static int env_anchor;        /* task 6.26: c3d_anchor=1 (ZERO_C3D_ANCHOR), see bk_pace.h */
static int env_gov;           /* task 6.28: c3d_gov (ZERO_C3D_GOV): the present spacing of a frame comes from the governor's schedule (render core, pace_gov.h), c3d_pace stays the fallback; anchor on */
static uint32_t gov_frame;    /* frame number (tick + 1) of the frame being recorded */
int render_gov_pace(uint32_t frame) __attribute__((weak));
static BkPace bkpace;
static int sg_valid;                          /* the cached state groups below are valid: nothing changed GPU state behind our back since they were applied */
static struct { uint32_t scis[4]; const void *tx; uint32_t tex_key, blend_key, atest_key, depth_key, cull_key, fog_key; } sg;
static int env_trace;       /* ZERO_C3D_TRACE=1 (run.txt c3d_trace=1): progress lines of bk_init and the first frames, to find the call that never returns (task 3.4 D-F) */
#define TR(what) do { if (env_trace) plat_log("c3d trace: %s (thread %p, linear free %u KiB, VRAM free %u KiB)\n", (what), (void *)threadGetCurrent(), (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); } while (0)
static void dump_cmdlist(u32 phys, u32 bytes)   /* phys: really the virtual address of the GX entry */;
static void dump_gx_queue(const char *why)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    unsigned i;
    plat_log("c3d gx: %s: queue max %u num %u cur %u last(completed) %u\n", why, (unsigned)q->maxEntries, (unsigned)q->numEntries, (unsigned)q->curEntry, (unsigned)q->lastEntry);
    for (i = 0; i < q->numEntries && i < 16; i++) {
        const u32 *w = q->entries[i].data;
        { unsigned k; for (k = 0; k < nxtag; k++) if (xtag[k].idx == i) plat_log("c3d gx:   [%u] is the %s of task 8.4 (input %08x output %08x)\n", i, xtag[k].name, (unsigned)q->entries[i].data[1], (unsigned)q->entries[i].data[2]); }
        plat_log("c3d gx:   [%u]%s type %u (0 dma,1 cmdlist,2 fill,3 display transfer,4 texture copy,5 flush) %08x %08x %08x %08x %08x %08x %08x %08x\n", i, i == q->lastEntry ? " <- first not completed" : "",
                 (unsigned)(w[0] & 0xff), (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4], (unsigned)w[5], (unsigned)w[6], (unsigned)w[7]);
        if ((w[0] & 0xff) == 1 && w[2] < 0x20000 && why[0] != 'T') dump_cmdlist(w[1], w[2]);
    }
}
/* The PICA command list the GX entry points at (physical address in word 1, size in bytes in word 2): "reg 0xNNNN mask M [consecutive] n: values", decoded to names on the PC
 * (tools/3ds/pica_regs.py names the registers of libctru's registers.h). Header word: bits 0..15 register, 16..19 byte mask, 20..30 extra parameters, 31 consecutive writes. */
static void dump_cmdlist(u32 phys, u32 bytes)
{
    const u32 *w = (const u32 *)phys;                    /* GX entries carry virtual addresses (the GSP translates them) */
    u32 i = 0, n = bytes / 4;
    plat_log("c3d gx:   command list at %p, %u bytes \n", (const void *)w, (unsigned)bytes);
    while (i + 1 < n) {
        u32 hdr = w[i + 1], extra = (hdr >> 20) & 0x7ff, k, words = 2 + extra;
        char line[1200];
        int len = snprintf(line, sizeof line, "c3d cl: %04x m%x %c n%u:", (unsigned)(hdr & 0xffff), (unsigned)((hdr >> 16) & 0xf), (hdr >> 31) ? 'c' : '-', (unsigned)(extra + 1));
        for (k = 0; k <= extra && len < 1100; k++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %08x", (unsigned)(k ? w[i + 1 + k] : w[i]));
        plat_log("%s\n", line);
        if (words & 1) words++;
        i += words;
    }
}
/* The stuck command list (the first not completed GX entry of type 1): written whole to sdmc:/zero/cl_stuck.bin, and logged as "c3d cl:" lines: every command of the last 3 draws, and from
 * the rest the registers of the shader (0x2b0..0x2d7 code, descriptors, entry, outmap), framebuffer (0x41, 0x65, 0x68, 0x6e, 0x112..0x11c), texture units (0x80..0x9e) and attribute setup
 * (0x200..0x20f, 0x242, 0x24a, 0x251, 0x25e, 0x4f, 0x64, 0x6f); uniform data cut to 8 words. */
static int stuck_keep(u32 r)
{
    return (r >= 0x2b0 && r <= 0x2d7 && r != 0x2c1) || r == 0x41 || r == 0x65 || r == 0x68 || r == 0x6e || (r >= 0x112 && r <= 0x11c) || (r >= 0x80 && r <= 0x9e) || (r >= 0x200 && r <= 0x20f) ||
           r == 0x242 || r == 0x24a || r == 0x251 || r == 0x25e || r == 0x4f || r == 0x64 || r == 0x6f || r == 0x2c0 || r == 0x2c1 || r == 0x227 || r == 0x228 || r == 0x22f || r == 0x22e;
}
static void report_stuck(void)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    unsigned e;
    for (e = q->lastEntry; e < q->numEntries; e++) {
        const u32 *w = (const u32 *)q->entries[e].data[1];
        u32 bytes = q->entries[e].data[2], n = bytes / 4, i, nd = 0, from = 0, dr[4] = { 0, 0, 0, 0 };
        FILE *f;
        if ((q->entries[e].data[0] & 0xff) != 1 || bytes > 0x400000) continue;
        if ((f = fopen("sdmc:/zero/cl_stuck.bin", "wb"))) { fwrite(w, 1, bytes, f); fclose(f); }
        plat_log("c3d gx: stuck entry %u: command list %p, %u bytes (whole list in sdmc:/zero/cl_stuck.bin)\n", e, (const void *)w, (unsigned)bytes);
        for (i = 0; i + 1 < n;) {
            u32 hdr = w[i + 1], r = hdr & 0xffff, words = 2 + ((hdr >> 20) & 0x7ff);
            if (r == 0x22f || r == 0x22e) { dr[0] = dr[1]; dr[1] = dr[2]; dr[2] = dr[3]; dr[3] = i; nd++; }
            if (words & 1) words++;
            i += words;
        }
        from = nd >= 4 ? dr[0] + 2 : 0;
        plat_log("c3d gx: %u draws in the list, logging everything from word %u (the last 3 draws) plus the state registers\n", (unsigned)nd, (unsigned)from);
        for (i = 0; i + 1 < n;) {
            u32 hdr = w[i + 1], r = hdr & 0xffff, extra = (hdr >> 20) & 0x7ff, words = 2 + extra, k;
            if (i >= from || stuck_keep(r)) {
                char line[1200];
                int len = snprintf(line, sizeof line, "c3d cl: %04x m%x %c n%u:", (unsigned)r, (unsigned)((hdr >> 16) & 0xf), (hdr >> 31) ? 'c' : '-', (unsigned)(extra + 1));
                for (k = 0; k <= extra && len < 1100 && (r != 0x2c1 || k < 8); k++)
                    len += snprintf(line + len, sizeof line - (size_t)len, " %08x", (unsigned)(k ? w[i + 1 + k] : w[i]));
                plat_log("%s\n", line);
            }
            if (words & 1) words++;
            i += words;
        }
        break;
    }
}
static int env_hash;
static uint64_t h_v, h_s, h_t;
static void hmix(uint64_t *h, const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t x = *h ? *h : 1469598103934665603ull;
    size_t i;
    for (i = 0; i < n; i++) { x ^= b[i]; x *= 1099511628211ull; }
    *h = x;
}
#define HS(v) do { if (env_hash) { uint32_t hv_ = (uint32_t)(v); hmix(&h_s, &hv_, 4); } } while (0)

/* ---------------------------------------------------------------- helpers */
static void tex_free(Tex *t)
{
    if (t->used && !t->is_target) {
        C3D_TexDelete(&t->tex);
        n_tex--;
        tex_bytes -= t->bytes;
    }
    memset(t, 0, sizeof *t);
}

static void build_projection(C3D_Mtx *m, int offscreen, float w, float h)
{
    if (!offscreen) {
        /* display: x_out + 40 is the screen column, y down; tilted for the 240x400 framebuffer */
        Mtx_OrthoTilt(m, -(float)OFS_X, (float)(SCR_W - OFS_X), (float)OUT_H, 0.0f, 0.0f, 1.0f, true);
    } else {
        /* off-screen target, y down: the PICA writes NDC y = +1 to framebuffer memory row 0 (measured in the emulator, docs/phase3/3.4-backend-defects.md), so with bottom = 0 and top = h the
         * image row 0 (y = 0, NDC y = -1) lands on the LAST memory row, which a texture reads at v = 0: the target is sampled with the unflipped v like every other texture */
        Mtx_Ortho(m, 0.0f, w, 0.0f, h, 0.0f, 1.0f, true);
    }
    /* depth: clip z = -(z*k + c) in [-1, 0] -> PICA depth (scale -1, offset 0) = z*k + c: larger = nearer, kept off the clip planes */
    m->r[2].x = 0.0f; m->r[2].y = 0.0f; m->r[2].z = -0.9998f; m->r[2].w = -0.0001f;
}

static GPU_COLORBUF rb_fmt(uint32_t fmt)
{
    switch (fmt) {
    case BK_FMT_RGBA5551: return GPU_RB_RGBA5551;
    case BK_FMT_RGB565:   return GPU_RB_RGB565;
    case BK_FMT_RGBA4:    return GPU_RB_RGBA4;
    default:              return GPU_RB_RGBA8;
    }
}

/* ---------------------------------------------------------------- capture (self-contained: no dependence on the screen swap) */
static int capture_fb_write(const char *path, const u8 *fb);
static void capture_write(uint32_t frame)
{
    char path[64];
    snprintf(path, sizeof path, "sdmc:/zero/frame_%04u.ppm", (unsigned)frame);
    if (capture_fb_write(path, cap_fb)) plat_log("c3d: captured frame %u -> %s\n", (unsigned)frame, path);
}

static int capture_fb_write(const char *path, const u8 *fb)
{
    /* The screen framebuffer the frame's display transfer wrote to (recorded in bk_present before C3D_FrameEnd; the swap has happened
     * when C3D_FrameBegin(SYNCDRAW) returned): 240 rows x 400 columns, column-major, BGR8, bottom row first (spikes/3ds-hello). */
    FILE *f;
    int r, c;
    if (!fb) return 0;
    gspWaitForVBlank();
    GSPGPU_InvalidateDataCache((void *)fb, 240 * 400 * 3);
    f = fopen(path, "wb");
    if (!f) { plat_log("c3d: capture: cannot open %s\n", path); return 0; }
    fprintf(f, "P6\n400 240\n255\n");
    for (r = 0; r < 240; r++)
        for (c = 0; c < 400; c++) {
            const u8 *p = fb + ((size_t)c * 240 + (239 - r)) * 3;
            fputc(p[2], f); fputc(p[1], f); fputc(p[0], f);
        }
    fclose(f);
    return 1;
}

/* Diagnostic (ZERO_C3D_DUMPTGT=1 / run.txt c3d_dumptgt=1): the colour of every off-screen target as it is after the captured frame, left half RGB, right half alpha, written to
 * sdmc:/zero/frame_tgtN_FFFF.ppm. The CPU reads the VRAM texture directly (8x8 tiles, memory row 0 = image bottom, see bk_c3d_swz.c). */
static void dump_rgba8(const char *name, const void *data, uint32_t w, uint32_t h, uint32_t frame)
{
    static const uint8_t XT[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, YT[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    char path[80];
    FILE *f;
    uint32_t x, y;
    snprintf(path, sizeof path, "sdmc:/zero/frame_%s_%04u.ppm", name, (unsigned)frame);
    f = fopen(path, "wb");
    if (!f) return;
    GSPGPU_InvalidateDataCache((void *)data, w * h * 4);
    fprintf(f, "P6\n%u %u\n255\n", (unsigned)w, (unsigned)h);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint32_t mr = h - 1 - y, v = ((const uint32_t *)data)[((mr >> 3) * (w >> 3) + (x >> 3)) * 64u + YT[mr & 7] + XT[x & 7]];
            fputc((int)(v >> 24), f); fputc((int)((v >> 16) & 255), f); fputc((int)((v >> 8) & 255), f);
        }
    fclose(f);
}

static void dump_targets(uint32_t frame)
{
    dump_rgba8("snap", snap_tex.data, SCENE_W, SCENE_H, frame);
    dump_rgba8("scene", scene_tex.data, SCENE_W, SCENE_H, frame);
    if (prev_rt) dump_rgba8("prev", prev_tex.data, SCENE_W, SCENE_H, frame);        /* task 8.4: the last-picture copy and the snapshots */
    { unsigned k; char nm[16]; for (k = 0; k < NSNAP; k++) if (SS[k].rt && SS[k].used) { snprintf(nm, sizeof nm, "sl%u", k); dump_rgba8(nm, SS[k].tex.data, SCENE_W, SCENE_H, frame); } }
    static const uint8_t XT[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, YT[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    unsigned i;
    for (i = 0; i < MAXTG; i++) {
        Tgt *g = &G[i];
        char path[80];
        FILE *f;
        uint32_t x, y, w, h;
        if (!g->used) continue;
        w = g->w; h = g->h;
        snprintf(path, sizeof path, "sdmc:/zero/frame_tgt%u_%04u.ppm", i + 1, (unsigned)frame);
        f = fopen(path, "wb");
        if (!f) continue;
        GSPGPU_InvalidateDataCache(g->tex.data, w * h * (g->tex.fmt == GPU_RGBA8 ? 4 : 2));
        fprintf(f, "P6\n%u %u\n255\n", (unsigned)(2 * w), (unsigned)h);
        for (y = 0; y < h; y++) {
            for (x = 0; x < 2 * w; x++) {
                uint32_t xx = x % w, mr = h - 1 - y, off = ((mr >> 3) * (w >> 3) + (xx >> 3)) * 64u + YT[mr & 7] + XT[xx & 7];
                unsigned r, gg, b, a;
                if (g->tex.fmt == GPU_RGBA8) {
                    uint32_t v = ((const uint32_t *)g->tex.data)[off];
                    r = v >> 24; gg = (v >> 16) & 255; b = (v >> 8) & 255; a = v & 255;
                } else {
                    uint16_t v = ((const uint16_t *)g->tex.data)[off];
                    r = (v >> 11) << 3; gg = ((v >> 6) & 31) << 3; b = ((v >> 1) & 31) << 3; a = (v & 1) ? 255 : 0;
                }
                if (x < w) { fputc((int)r, f); fputc((int)gg, f); fputc((int)b, f); }
                else { fputc((int)a, f); fputc((int)a, f); fputc((int)a, f); }
            }
        }
        fclose(f);
    }
}

/* ---------------------------------------------------------------- init / shutdown */
static void swz_bench(void)
{
    uint8_t *src = malloc(256 * 256 * 4);
    uint32_t *dst = malloc(256 * 256 * 4);
    int i;
    uint64_t t0;
    if (!src || !dst) { free(src); free(dst); return; }
    for (i = 0; i < 256 * 256 * 4; i++) src[i] = (uint8_t)(i * 7);
    c3d_swz_rgba8(dst, src, 256, 256, 256, 256);
    t0 = plat_time_us();
    for (i = 0; i < 20; i++) c3d_swz_rgba8(dst, src, 256, 256, 256, 256);
    plat_log("c3d: swizzle RGBA8 256x256: %.3f ms each (emulator clock, not hardware)\n", (double)(plat_time_us() - t0) / 20000.0);
    t0 = plat_time_us();
    for (i = 0; i < 20; i++) c3d_swz_5551((uint16_t *)dst, (const uint16_t *)src, 256, 256, 256, 256);
    plat_log("c3d: swizzle RGBA5551 256x256: %.3f ms each (emulator clock, not hardware)\n", (double)(plat_time_us() - t0) / 20000.0);
    free(src); free(dst);
}

/* Task 6.5 thread ownership: citro3d has no locking (one global context, one command buffer) and libctru's gsp / gfx state is shared, so every call below must come from the
 * thread that ran bk_init. With rthread=1 that is the render thread (the sink, hence the backend, is created there); in single-thread mode it is the game thread. This
 * checks it once per entry point that runs every frame and logs, it does not change behaviour. */
static Thread bk_owner;
static void bk_own_check(const char *where)
{
    if (bk_owner && threadGetCurrent() != bk_owner) log_once(0xB00, "backend called from a thread other than the one that created it", (uint32_t)(uintptr_t)where);
}

int bk_init(uint32_t out_w, uint32_t out_h)
{
    const char *e;
    unsigned i;
    if (inited)
        return 0;
    env_trace = getenv("ZERO_C3D_TRACE") != 0;
    env_snap = getenv("ZERO_C3D_SNAP") ? atoi(getenv("ZERO_C3D_SNAP")) != 0 : 0;      /* task 8.4: plat_3ds.c sets the defaults (on in play and bench mode, off in test mode) */
    env_read = getenv("ZERO_C3D_READ") ? atoi(getenv("ZERO_C3D_READ")) != 0 : 0;
    env_depth = getenv("ZERO_C3D_DEPTH") ? atoi(getenv("ZERO_C3D_DEPTH")) != 0 : 0;
    env_deptest = getenv("ZERO_C3D_DEPTHTEST") != 0;
    if (getenv("ZERO_C3D_MIN")) env_min = atoi(getenv("ZERO_C3D_MIN"));
    if (getenv("ZERO_C3D_CMDKIB")) env_cmdkib = atoi(getenv("ZERO_C3D_CMDKIB"));
    env_skiptgt = getenv("ZERO_C3D_SKIPTGT") != 0; env_nomesh = getenv("ZERO_C3D_NOMESH") != 0; env_maxd3 = getenv("ZERO_C3D_MAXD3") ? atoi(getenv("ZERO_C3D_MAXD3")) : 0;
    env_scrdepth = getenv("ZERO_C3D_SCRDEPTH") != 0; env_unit1 = getenv("ZERO_C3D_UNIT1") != 0; env_oldshader = getenv("ZERO_C3D_OLDSHADER") != 0;
    plat_log("c3d: min level %d, command buffer %d KiB, scr depth %d, unit1 at init %d, old 2D shader %d, skip target draws %d, no meshes %d, max 3D draws %d\n", env_min, env_cmdkib, env_scrdepth, env_unit1, env_oldshader, env_skiptgt, env_nomesh, env_maxd3);
    TR("bk_init enter");
    bk_owner = threadGetCurrent();
    if (out_w != OUT_W || out_h != OUT_H) { plat_log("c3d: unsupported output size %ux%u\n", (unsigned)out_w, (unsigned)out_h); return 1; }
    TR("C3D_Init");
    if (!C3D_Init((size_t)env_cmdkib * 1024u)) { plat_fatal("c3d: C3D_Init failed (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    TR("C3D_Init done, consoleInit(bottom)");
    consoleInit(GFX_BOTTOM, NULL);           /* the log console moves to the bottom screen: citro3d owns the top one */
    plat3ds_top_owned = 1;
    /* consoleInit(GFX_TOP) in plat_init switched the top screen to RGB565 (192000 B per buffer); the render target is transferred as RGB8 (288000 B) */
    TR("gfxSetScreenFormat");
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    TR("linearAlloc buffers (2 x vtx/idx/vtx3 = 7.5 MiB)");
    T = calloc(MAXTEX, sizeof *T);
    if (getenv("ZERO_BKSETS") && atoi(getenv("ZERO_BKSETS")) == 3) nsets = 3;
    for (i = 0; i < nsets; i++) {
        vtx_bufs[i] = linearAlloc(VTX_CAP * sizeof(BkVertex));
        idx_bufs[i] = linearAlloc(IDX_CAP * sizeof(uint16_t));
        vtx3_bufs[i] = linearAlloc(VTX3_CAP);
        if (!vtx_bufs[i] || !idx_bufs[i] || !vtx3_bufs[i]) { plat_fatal("c3d: out of memory for frame buffers (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    }
    TR("buffers allocated");
    if (!T) { plat_fatal("c3d: out of memory for the texture table (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    T[0].used = 1; T[0].is_target = 1; T[0].has_data = 1; disp_th = 1;           /* reserved: the display target as a texture */
    T[1].used = 1; T[1].is_target = 1; T[1].has_data = 1; prev_th = 2;           /* reserved: the previous picture */
    quad_vtx = linearAlloc(4 * sizeof(BkVertex)); quad_idx = linearAlloc(6 * sizeof(uint16_t));
    if (!quad_vtx || !quad_idx) { plat_fatal("c3d: out of memory for the present quad (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    {   /* picture (0,0)-(320,240) with texture coordinates into the 512x256 scene texture */
        static const float xy[4][2] = { { 0, 0 }, { OUT_W, 0 }, { OUT_W, OUT_H }, { 0, OUT_H } };
        static const uint16_t ix[6] = { 0, 1, 2, 0, 2, 3 };
        unsigned q;
        for (q = 0; q < 4; q++) {
            quad_vtx[q].x = xy[q][0]; quad_vtx[q].y = xy[q][1]; quad_vtx[q].z = 0.5f;
            quad_vtx[q].u = xy[q][0] / SCENE_W; quad_vtx[q].v = xy[q][1] / SCENE_H; quad_vtx[q].rgba = 0xffffffffu;
        }
        memcpy(quad_idx, ix, sizeof ix);
        GSPGPU_FlushDataCache(quad_vtx, 4 * sizeof(BkVertex)); GSPGPU_FlushDataCache(quad_idx, 6 * sizeof(uint16_t));
    }
    vtx_buf = vtx_bufs[0]; idx_buf = idx_bufs[0]; vtx3_buf = vtx3_bufs[0];
    TR("render targets");
    scr = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, env_scrdepth ? GPU_RB_DEPTH24_STENCIL8 : -1);           /* the screen image, no depth: only the present quad is drawn into it */
    if (env_min == 6) plat_log("c3d: min 6: no texture-backed VRAM target is created (scene, snap, shadow targets)\n");
    else if (!C3D_TexInitVRAM(&scene_tex, SCENE_W, SCENE_H, GPU_RGBA8) || !(scene_rt = C3D_RenderTargetCreateFromTex(&scene_tex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8))) {
        plat_fatal("c3d: cannot create the scene target (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1;
    }
    if (env_min != 6 && (!C3D_TexInitVRAM(&snap_tex, SCENE_W, SCENE_H, GPU_RGBA8) || !(snap_rt = C3D_RenderTargetCreateFromTex(&snap_tex, GPU_TEXFACE_2D, 0, -1)))) { plat_fatal("c3d: cannot create the picture copy target (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    disp = scene_rt;
    if (env_min != 6 && (env_snap || env_read || env_depth)) {   /* task 8.4 buffers: a failure switches the mechanism off with a log line, never stops the port */
        if (env_snap && (!C3D_TexInitVRAM(&prev_tex, SCENE_W, SCENE_H, GPU_RGBA8) || !(prev_rt = C3D_RenderTargetCreateFromTex(&prev_tex, GPU_TEXFACE_2D, 0, -1)))) {
            plat_log("c3d: 8.4: the last-picture copy target cannot be created (VRAM free %u KiB): c3d_snap off\n", (unsigned)(vramSpaceFree() / 1024)); env_snap = 0; prev_rt = 0;
        }
        if (env_read && !(rd_buf = linearMemAlign(XFER_BYTES, 0x80))) { plat_log("c3d: 8.4: no linear memory for the read-back buffer: c3d_read off\n"); env_read = 0; }
        if (env_depth && (!(dep_buf[0] = linearMemAlign(XFER_BYTES, 0x80)) || !(dep_buf[1] = linearMemAlign(XFER_BYTES, 0x80)))) { plat_log("c3d: 8.4: no linear memory for the depth buffers: c3d_depth off\n"); env_depth = 0; }
        plat_log("c3d: 8.4 mechanisms: snap %d read %d depth %d (0 = the old behaviour), VRAM free %u KiB, linear free %u KiB\n", env_snap, env_read, env_depth, (unsigned)(vramSpaceFree() / 1024), (unsigned)(linearSpaceFree() / 1024));
    }
    env_noprev = getenv("ZERO_C3D_NOPREV") ? atoi(getenv("ZERO_C3D_NOPREV")) : 0;
    env_nobloom = getenv("ZERO_C3D_NOBLOOM") ? atoi(getenv("ZERO_C3D_NOBLOOM")) : 0;
    env_copyonce = getenv("ZERO_C3D_COPYONCE") ? atoi(getenv("ZERO_C3D_COPYONCE")) : 0;
    env_copyfence = getenv("ZERO_C3D_COPYFENCE") ? atoi(getenv("ZERO_C3D_COPYFENCE")) : 0;
    env_copyclr = getenv("ZERO_C3D_COPYCLR") ? atoi(getenv("ZERO_C3D_COPYCLR")) : 0;
    env_unit1off = getenv("ZERO_C3D_UNIT1OFF") ? atoi(getenv("ZERO_C3D_UNIT1OFF")) : 0;
    if (env_copyonce && (!C3D_TexInitVRAM(&snap2_tex, SCENE_W, SCENE_H, GPU_RGBA8) || !(snap2_rt = C3D_RenderTargetCreateFromTex(&snap2_tex, GPU_TEXFACE_2D, 0, -1)))) {
        plat_log("c3d: 8.7: the second copy target cannot be created (VRAM free %u KiB): c3d_copyonce off\n", (unsigned)(vramSpaceFree() / 1024)); env_copyonce = 0; snap2_rt = 0;
    }
    if (env_copyclr) clr_mask = 1u | (prev_rt ? 2u : 0u) | (snap2_rt ? 4u : 0u);
    plat_log("c3d: 8.7 switches: noprev %d nobloom %d copyonce %d copyfence %d copyclr %d unit1off %d (0 = the old behaviour); VRAM free %u KiB\n", env_noprev, env_nobloom, env_copyonce, env_copyfence, env_copyclr, env_unit1off, (unsigned)(vramSpaceFree() / 1024));
    if (!scr) { plat_fatal("c3d: cannot create the screen target (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    C3D_RenderTargetSetOutput(scr, GFX_TOP, GFX_LEFT,
        GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    TR("shaders");
    dvlb = env_oldshader ? DVLB_ParseFile((u32 *)bk_c3d_2d_old_shbin, bk_c3d_2d_old_shbin_size) : DVLB_ParseFile((u32 *)bk_c3d_2d_shbin, bk_c3d_2d_shbin_size);
    if (!dvlb) { plat_fatal("c3d: shader parse failed (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    shaderProgramInit(&prog);
    shaderProgramSetVsh(&prog, &dvlb->DVLE[0]);
    C3D_BindProgram(&prog);
    u_proj = shaderInstanceGetUniformLocation(prog.vertexShader, "projection");
    u_tca = shaderInstanceGetUniformLocation(prog.vertexShader, "tca");
    u_tcb = shaderInstanceGetUniformLocation(prog.vertexShader, "tcb");
    AttrInfo_Init(&ai_2d);
    AttrInfo_AddLoader(&ai_2d, 0, GPU_FLOAT, 3);          /* x y z */
    AttrInfo_AddLoader(&ai_2d, 1, GPU_FLOAT, 2);          /* u v */
    AttrInfo_AddLoader(&ai_2d, 2, GPU_UNSIGNED_BYTE, 4);  /* rgba (0..255, scaled in the shader) */
    /* 3D families: v0 pos, v1 nrm (LIT, PRESET) or st (CASTER), v2 st, v3 baked; every attribute is a float vector, interleaved in one buffer */
    AttrInfo_Init(&ai_3d[BK_FAM_LIT]);
    AttrInfo_AddLoader(&ai_3d[BK_FAM_LIT], 0, GPU_FLOAT, 3); AttrInfo_AddLoader(&ai_3d[BK_FAM_LIT], 1, GPU_FLOAT, 3); AttrInfo_AddLoader(&ai_3d[BK_FAM_LIT], 2, GPU_FLOAT, 2);
    AttrInfo_Init(&ai_3d[BK_FAM_PRESET]);
    AttrInfo_AddLoader(&ai_3d[BK_FAM_PRESET], 0, GPU_FLOAT, 3); AttrInfo_AddLoader(&ai_3d[BK_FAM_PRESET], 1, GPU_FLOAT, 3);
    AttrInfo_AddLoader(&ai_3d[BK_FAM_PRESET], 2, GPU_FLOAT, 2); AttrInfo_AddLoader(&ai_3d[BK_FAM_PRESET], 3, GPU_FLOAT, 3);
    AttrInfo_Init(&ai_3d[BK_FAM_CASTER]);
    AttrInfo_AddLoader(&ai_3d[BK_FAM_CASTER], 0, GPU_FLOAT, 3); AttrInfo_AddLoader(&ai_3d[BK_FAM_CASTER], 1, GPU_FLOAT, 2);
    AttrInfo_Init(&ai_3d[BK_FAM_RECEIVER]);
    AttrInfo_AddLoader(&ai_3d[BK_FAM_RECEIVER], 0, GPU_FLOAT, 3);
    dvlb_main = DVLB_ParseFile((u32 *)bk_c3d_main_shbin, bk_c3d_main_shbin_size);
    dvlb_shadow = DVLB_ParseFile((u32 *)bk_c3d_shadow_shbin, bk_c3d_shadow_shbin_size);
    if (!dvlb_main || !dvlb_shadow) { plat_fatal("c3d: 3D shader parse failed (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    shaderProgramInit(&prog_main); shaderProgramSetVsh(&prog_main, &dvlb_main->DVLE[0]);
    shaderProgramInit(&prog_shadow); shaderProgramSetVsh(&prog_shadow, &dvlb_shadow->DVLE[0]);
    u_q_main = shaderInstanceGetUniformLocation(prog_main.vertexShader, "q");
    u_q_shadow = shaderInstanceGetUniformLocation(prog_shadow.vertexShader, "q");
    ub_main[0] = shaderInstanceGetUniformLocation(prog_main.vertexShader, "b_baked");
    ub_main[1] = shaderInstanceGetUniformLocation(prog_main.vertexShader, "b_extra");
    ub_main[2] = shaderInstanceGetUniformLocation(prog_main.vertexShader, "b_spot");
    ub_main[3] = shaderInstanceGetUniformLocation(prog_main.vertexShader, "b_point");
    ub_main[4] = shaderInstanceGetUniformLocation(prog_main.vertexShader, "b_nolw");
    ub_shadow = shaderInstanceGetUniformLocation(prog_shadow.vertexShader, "b_recv");
    if (u_q_main < 0 || u_q_shadow < 0 || ub_main[0] < 0 || ub_main[4] < 0 || ub_shadow < 0) { plat_fatal("c3d: 3D shader uniforms not found (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
    /* fog ramp: texel i = (i, i, i, 255), sampled with NEAREST at ((F + 0.5)/256, 0.5) */
    {
        uint32_t px[256 * 8], x, y;
        for (y = 0; y < 8; y++) for (x = 0; x < 256; x++) px[y * 256 + x] = 0xff000000u | x | (x << 8) | (x << 16);
        if (!C3D_TexInit(&ramp, 256, 8, GPU_RGBA8)) { plat_fatal("c3d: fog ramp texture failed (linear free %u KiB, VRAM free %u KiB)", (unsigned)(linearSpaceFree() / 1024), (unsigned)(vramSpaceFree() / 1024)); return 1; }
        c3d_swz_rgba8((uint32_t *)ramp.data, (const uint8_t *)px, 256, 8, 256, 8);
        C3D_TexFlush(&ramp);
        C3D_TexSetFilter(&ramp, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&ramp, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        /* Task 3.4 D-F: texture unit 1 is NOT bound here any more. A bound unit 1 enables it in every draw's TEXUNIT_CONFIG; the first draw of the first frame then differed from the
         * 2.4b build that runs on the console in exactly this register (0x00011002 instead of 0x00011000: unit 1 alone, with the ramp, no unit 0) and in nothing else but buffer addresses.
         * The ramp is bound at the first draw that uses the fog stage (apply_state), and from then on unit 0 is never left empty (dummy texture). */
        if (!C3D_TexInit(&dummy_tex, 8, 8, GPU_RGBA8)) { plat_fatal("c3d: dummy texture failed (linear free %u KiB)", (unsigned)(linearSpaceFree() / 1024)); return 1; }
        memset(dummy_tex.data, 0xff, 8 * 8 * 4); C3D_TexFlush(&dummy_tex);
        C3D_TexSetFilter(&dummy_tex, GPU_NEAREST, GPU_NEAREST);
        if (env_unit1) { C3D_TexBind(1, &ramp); ramp_bound = 1; }
    }
    env_hash = getenv("ZERO_C3D_HASH") != 0;
    env_cullflip = getenv("ZERO_C3D_CULLFLIP") != 0;
    env_nofog = getenv("ZERO_C3D_NOFOG") != 0;
    mr_paint = getenv("ZERO_C3D_MRPAINT") ? atoi(getenv("ZERO_C3D_MRPAINT")) : 0;
    mr_scis = getenv("ZERO_C3D_MRSCIS") ? atoi(getenv("ZERO_C3D_MRSCIS")) : 0;
    mr_cull = getenv("ZERO_C3D_MRCULL") ? atoi(getenv("ZERO_C3D_MRCULL")) : 0;
    mr_clear = getenv("ZERO_C3D_MRCLEAR") ? atoi(getenv("ZERO_C3D_MRCLEAR")) : 0;
    mr_z = getenv("ZERO_C3D_MRZ") ? atoi(getenv("ZERO_C3D_MRZ")) : 0;
    mr_dbg = getenv("ZERO_C3D_MRDBG") ? atoi(getenv("ZERO_C3D_MRDBG")) : 0;
    bk_c3d_mrfix = getenv("ZERO_C3D_MRFIX") ? atoi(getenv("ZERO_C3D_MRFIX")) : 0;
    if (bk_c3d_mrfix) plat_log("c3d: 6.32 mrfix %d (clip rows of tiny-w draws rescaled; unifast bypassed)\n", bk_c3d_mrfix);
    mr_any = mr_paint || mr_scis || mr_cull || mr_clear || mr_z || mr_dbg;
    if (mr_any) plat_log("c3d: 6.31 mirror diagnostics: paint %d scis %d cull %d clear %d z %d\n", mr_paint, mr_scis, mr_cull, mr_clear, mr_z);
    f35_z = getenv("ZERO_C3D_F35Z") ? atoi(getenv("ZERO_C3D_F35Z")) : 0;
    f35_q = getenv("ZERO_C3D_F35Q") ? atoi(getenv("ZERO_C3D_F35Q")) : 0;
    f35_flash = getenv("ZERO_C3D_F35FLASH") ? atoi(getenv("ZERO_C3D_F35FLASH")) : 0;
    f35_any = f35_z || f35_q || f35_flash;
    if (f35_any) plat_log("c3d: 6.35 flash diagnostics: f35z %d f35q %d f35flash %d\n", f35_z, f35_q, f35_flash);
    env_eager = getenv("ZERO_C3D_EAGER") ? atoi(getenv("ZERO_C3D_EAGER")) : 0;
    env_grain = getenv("ZERO_C3D_GRAIN") ? atoi(getenv("ZERO_C3D_GRAIN")) : 1;
    if (getenv("ZERO_C3D_FAMS")) { env_fams = (uint32_t)strtoul(getenv("ZERO_C3D_FAMS"), 0, 0); plat_log("c3d: 3D family mask %#x (diagnostic)\n", (unsigned)env_fams); }
    env_screentex = getenv("ZERO_C3D_SCREENTEX") ? atoi(getenv("ZERO_C3D_SCREENTEX")) : 0;
    env_wsplit = getenv("ZERO_C3D_WSPLIT") ? atoi(getenv("ZERO_C3D_WSPLIT")) : 0;
    env_pace = getenv("ZERO_C3D_PACE") ? atoi(getenv("ZERO_C3D_PACE")) : 0;
    env_split = getenv("ZERO_C3D_SPLIT") ? atoi(getenv("ZERO_C3D_SPLIT")) : 0;
    env_cmdflush = getenv("ZERO_C3D_CMDFLUSH") ? atoi(getenv("ZERO_C3D_CMDFLUSH")) : 0;
    env_stcache = getenv("ZERO_C3D_STCACHE") ? atoi(getenv("ZERO_C3D_STCACHE")) : 0;
    env_unifast = getenv("ZERO_C3D_UNIFAST") ? atoi(getenv("ZERO_C3D_UNIFAST")) : 1;
    if (env_pace < 0) env_pace = 0;
    env_anchor = getenv("ZERO_C3D_ANCHOR") ? atoi(getenv("ZERO_C3D_ANCHOR")) != 0 : 0;
    env_gov = getenv("ZERO_C3D_GOV") ? atoi(getenv("ZERO_C3D_GOV")) != 0 : 0;
    if (env_gov && env_pace && render_gov_pace) env_anchor = 1; else env_gov = 0;
    plat_log("c3d: 6.28 pace governor: c3d_gov %d (0 = off; needs c3d_pace >= 1; on: present spacing from the schedule, anchor %d)\n", env_gov, env_anchor);
    plat_log("c3d: 6.26 pace grid: c3d_anchor %d (0 = the grid follows the last submit), c3d_pace %d%s\n", env_anchor, env_pace, env_anchor && !env_pace ? " (anchor needs c3d_pace >= 1: no effect)" : "");
    if (getenv("ZERO_C3D_GXTO")) env_gxto = atoi(getenv("ZERO_C3D_GXTO"));
    {   /* task 6.84: the persistent meshes live and die all game long between the textures; their own block from the start keeps the linear heap free of them when the cache is purged for the video decoder (movie_3ds.c) */
        const char *ek = getenv("ZERO_MESH_ARENA_KIB");
        uint32_t kib = ek ? (uint32_t)atoi(ek) : 2048u;
        mesh_arena = kib ? linearMemAlign(kib * 1024u, 0x80) : 0;
        if (mesh_arena) up_pool_attach(&mesh_pool, mesh_arena, kib * 1024u, 0x80);
        plat_log("c3d: 6.84 mesh arena %u KiB %s, linear free %u KiB\n", (unsigned)kib, mesh_arena ? "taken" : "OFF (meshes in the linear heap)", (unsigned)(linearSpaceFree() / 1024));
    }
    if (env_split < 0) env_split = 0;
    if (env_split) env_cmdflush = 1;
    plat_log("c3d: 6.8 mechanisms: wsplit %d, pace %d, split %d, cmdflush %d, stcache %d (0 = the old behaviour); 6.16: unifast %d\n", env_wsplit, env_pace, env_split, env_cmdflush, env_stcache, env_unifast);
    C3D_DepthMap(true, -1.0f, 0.0f);
    build_projection(&proj_scr, 0, 0, 0);
    build_projection(&proj_disp, 1, SCENE_W, SCENE_H);
    /* the texture budget is the render core's default (texcache.c: 8 MiB, derived in docs/phase6/6.11-content-fixes.md); texmb= / ZERO_TEX_BUDGET_MB override it */
    if ((e = getenv("ZERO_C3D_CAPTURE")) && *e) {
        char b[128], *p, *sv = 0;
        snprintf(b, sizeof b, "%s", e);
        for (p = strtok_r(b, ",", &sv); p && cap_n < MAXCAP; p = strtok_r(0, ",", &sv)) cap_frames[cap_n++] = (uint32_t)strtoul(p, 0, 10);
    }
    TR("fog ramp done, csv");
    csv = fopen("sdmc:/zero/c3d_frames.csv", "w");
    if (csv) fprintf(csv, "frame,period_ms,backend_ms,wait_ms,swz_ms,draws,tris,draws3d,cmdbuf_pct,tex_live,tex_kib\n");
    plat_log("c3d: init ok (target 240x400 RGBA8+D24S8, vtx %u idx %u vtx3 %u B, linear free %u KiB)\n", (unsigned)VTX_CAP, (unsigned)IDX_CAP,
             (unsigned)VTX3_CAP, (unsigned)(linearSpaceFree() / 1024));
    TR("swz_bench");
    swz_bench();
    inited = 1;
    TR("bk_init done");
    return 0;
}

/* Task 6.17: microseconds this backend spent waiting so far (frame start: GPU of the previous frame / vblank, present pacing, GPU->linear transfers); read by bkq.c on the backend thread for its window lines (weak there) */
uint64_t bk_c3d_wait_us(void) { return tot_wait_us + frame_wait_us + w_pace_us + rd_us_sum; }

/* The wait split, the frame period and the 6.8 counters as text (also printed by plat_3ds.c in the BENCH summary). */
const char *bk_c3d_wait_report(void)
{
    static char buf[2000];
    size_t n = 0;
    double nf = (double)tot_frames * 1000.0;
    buf[0] = 0;
    if (!tot_frames) return buf;
#define RP(...) do { if (n < sizeof buf) n += (size_t)snprintf(buf + n, sizeof buf - n, __VA_ARGS__); } while (0)
        RP("c3d: wait split (ms per frame): frame start %.3f = vblank %.3f (C3D_FrameSync) + queue %.3f (GPU not done); with c3d_wsplit: P3D %.3f + PPF %.3f + vblank beyond the GPU %.3f; pace wait %.3f; C3D_FrameEnd %.3f\n",
                 (double)tot_wait_us / nf, (double)w_vb_us / nf, (double)w_q_us / nf, (double)w_p3d_us / nf, (double)w_ppf_us / nf, (double)w_vbx_us / nf, (double)w_pace_us / nf, (double)w_fend_us / nf);
        if (env_anchor && env_pace) RP("c3d: 6.26 pace grid anchored (c3d_pace %d, re-anchor when more than %d vblanks behind): %llu frames: on grid %llu, late by 1 vblank %llu, by 2 %llu, by 3 or more %llu; re-anchors %llu\n", env_pace, (int)BKP_REANCHOR,
                 (unsigned long long)bkpace.frames, (unsigned long long)bkpace.grid, (unsigned long long)bkpace.late1, (unsigned long long)bkpace.late2, (unsigned long long)bkpace.late3p, (unsigned long long)bkpace.reanchors);
        RP("c3d: GPU time after submit (C3D_GetDrawingTime): avg %.3f max %.3f ms; CPU record span (C3D_GetProcessingTime): avg %.3f max %.3f ms; frame period avg %.2f ms\n",
                 (double)w_gpu_us_sum / nf, (double)w_gpu_us_max / 1000.0, (double)w_rec_us_sum / nf, (double)w_rec_us_max / 1000.0, (double)tot_period_us / nf);
        RP("c3d: vblanks between presents: 1 %llu, 2 %llu, 3 %llu, 4 %llu, 5 %llu, 6 %llu, 7+ %llu (0: %llu)\n", (unsigned long long)w_vb_hist[1], (unsigned long long)w_vb_hist[2], (unsigned long long)w_vb_hist[3],
                 (unsigned long long)w_vb_hist[4], (unsigned long long)w_vb_hist[5], (unsigned long long)w_vb_hist[6], (unsigned long long)w_vb_hist[7], (unsigned long long)w_vb_hist[0]);
        RP("c3d: 6.8 counters per frame: splits %.2f, state calls %.1f (identical to the previous %.1f), state groups %.1f (skipped %.1f), uniform blocks %.1f (identical to the previous %.1f), vec4 uploaded %.1f\n",
                 (double)tot_splits / tot_frames, (double)tot_state_calls / tot_frames, (double)tot_state_same / tot_frames, (double)tot_sg_all / tot_frames, (double)tot_sg_skip / tot_frames,
                 (double)tot_blk_all / tot_frames, (double)tot_blk_same / tot_frames, (double)tot_uni_vec / tot_frames);
#undef RP
    return buf;
}

static void mesh_shutdown(void);
static void mesh_reap(int all);
static uint32_t n_pend;   /* tentative: defined with the mesh state below */
/* Task 6.83c: every command list submitted so far has finished (the GX queue is empty), so the linear memory they read may be freed. */
static void gpu_wait(void) { gxCmdQueueWait((gxCmdQueue_s *)__C3D_Context, -1); }
static int flush_open_frame(uint32_t ms);
/* Task 7.16: a frame may be open when this runs (the movie started on a drawn tick). Its commands recorded so far are not submitted yet, so nothing they read may be freed: queue them, start the GPU
 * and wait (bounded) first. The frame stays open and goes on after the movie. Before, the call returned here and the pending meshes stayed allocated (play708, SCN1331: 13869 KiB free, largest block 7880). */
void bk_gpu_idle(void)
{
    uint32_t np = n_pend;
    if (!inited) return;
    if (in_frame) {
        if (flush_open_frame(2000)) { plat_log("c3d: gpu idle skipped: a frame is open and its commands did not finish in 2000 ms (%u meshes pending free stay allocated) (task 7.16)\n", (unsigned)np); return; }
        plat_log("c3d: gpu idle in an open frame: its commands are submitted and finished, %u meshes pending free (task 7.16)\n", (unsigned)np);
    }
    gpu_wait();
    mesh_reap(1);
}

void bk_shutdown(void)
{
    unsigned i;
    if (!inited)
        return;
    if (in_frame) {                          /* exit landed between frame start and present: C3D_RenderTargetDelete below panics (svcBreak) inside a frame (console p6) */
        plat_log("c3d: shutdown inside an open frame: ending it first\n");
        C3D_FrameEnd(0);
        in_frame = 0;
    }
    if (cap_pending) {                       /* the last presented frame was requested: its draw may still be running */
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        capture_write(cap_pending_frame);
        cap_pending = 0;
        C3D_FrameEnd(0);
    }
    if (dmp_cap_pending || dmp_final) {      /* task 8.7: the picture of the last dumped frame */
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        dmp_frame_start_cb();
        C3D_FrameEnd(0);
    }
    if (tot_frames)
        plat_log("c3d: summary: %u frames, period avg %.2f ms max %.2f ms; backend avg %.3f ms max %.3f ms (of it GPU wait %.3f ms avg); draws/frame %.1f, tris/frame %.1f; frame start lead %.3f ms avg; "
                 "3D: %u draws, %u tris, %u uniform blocks, %u vec4 uploaded; max command buffer use %.1f %%; textures: %u created, %u updated, swizzle %.3f ms total, create %.3f ms total; "
                 "tex peak %u KiB; linear free %u KiB; display passes %u (%.2f per frame)\n",
                 (unsigned)tot_frames, (double)tot_period_us / tot_frames / 1000.0, (double)max_period_us / 1000.0, (double)tot_backend_us / tot_frames / 1000.0,
                 (double)max_backend_us / 1000.0, (double)tot_wait_us / tot_frames / 1000.0, (double)tot_draws / tot_frames, (double)tot_tris / tot_frames, (double)tot_lead_us / tot_frames / 1000.0,
                 (unsigned)tot_draws3d, (unsigned)tot_tris3d, (unsigned)tot_unif3d, (unsigned)tot_uni_vec, max_cmdbuf * 100.0, (unsigned)tex_creates, (unsigned)tex_updates,
                 (double)swz_us_total / 1000.0, (double)tex_create_us_total / 1000.0, (unsigned)(tex_bytes_peak / 1024), (unsigned)(linearSpaceFree() / 1024), (unsigned)tot_copies, (double)tot_copies / tot_frames);
    if (tot_frames) {                          /* one plat_log per line: its buffer is shorter than the whole report */
        const char *w = bk_c3d_wait_report(), *e;
        char one[600];
        while (*w) { size_t l; e = strchr(w, '\n'); l = e ? (size_t)(e - w) : strlen(w); if (l > sizeof one - 2) l = sizeof one - 2; memcpy(one, w, l); one[l] = 0; plat_log("%s\n", one); w += e ? l + 1 : l; }
    }
    plat_log("c3d: 8.4 totals: snapshots %llu (deferred to the next frame %llu, refused %llu), colour reads %llu transfers + %llu served from the last transfer (failed %llu), %.2f ms per transfer avg, %.2f max; depth transfers %llu, probes %llu (%llu without data, %llu with a non-zero Z)\n",
             (unsigned long long)n_snap, (unsigned long long)n_snap_pend, (unsigned long long)n_snap_fail, (unsigned long long)n_rd, (unsigned long long)n_rd_hit, (unsigned long long)n_rd_fail,
             n_rd ? (double)rd_us_sum / (double)n_rd / 1000.0 : 0.0, (double)rd_us_max / 1000.0, (unsigned long long)n_dep_xfer, (unsigned long long)n_dep_probe, (unsigned long long)n_dep_nodata, (unsigned long long)n_dep_nz);
    if (csv) { fclose(csv); csv = 0; }
    gpu_wait();                              /* task 6.83c: the last frame may still read the buffers freed below */
    for (i = 0; i < MAXTEX; i++) if (T[i].used) tex_free(&T[i]);
    for (i = 0; i < MAXTG; i++) if (G[i].used) { C3D_RenderTargetDelete(G[i].rt); C3D_TexDelete(&G[i].tex); G[i].used = 0; }
    mesh_shutdown();
    for (i = 0; i < nsets; i++) { linearFree(vtx_bufs[i]); linearFree(idx_bufs[i]); linearFree(vtx3_bufs[i]); }
    C3D_TexDelete(&ramp); C3D_TexDelete(&dummy_tex);
    if (scene_rt) { C3D_RenderTargetDelete(scene_rt); C3D_TexDelete(&scene_tex); }
    if (snap_rt) { C3D_RenderTargetDelete(snap_rt); C3D_TexDelete(&snap_tex); }
    if (prev_rt) { C3D_RenderTargetDelete(prev_rt); C3D_TexDelete(&prev_tex); prev_rt = 0; }
    for (i = 0; i < NSNAP; i++) if (SS[i].rt) { C3D_RenderTargetDelete(SS[i].rt); C3D_TexDelete(&SS[i].tex); SS[i].rt = 0; }
    if (rd_buf) { linearFree(rd_buf); rd_buf = 0; }
    if (dep_buf[0]) { linearFree(dep_buf[0]); dep_buf[0] = 0; }
    if (dep_buf[1]) { linearFree(dep_buf[1]); dep_buf[1] = 0; }
    linearFree(quad_vtx); linearFree(quad_idx);
    shaderProgramFree(&prog); shaderProgramFree(&prog_main); shaderProgramFree(&prog_shadow);
    DVLB_Free(dvlb); DVLB_Free(dvlb_main); DVLB_Free(dvlb_shadow);
    C3D_RenderTargetDelete(scr);
    C3D_Fini();
    free(T);
    inited = 0;
}

/* ---------------------------------------------------------------- textures */
BkTexture bk_texture_create(uint32_t w, uint32_t h, uint32_t fmt, const void *pixels)
{
    uint32_t pw, ph, i;
    GPU_TEXCOLOR gf;
    Tex *t = 0;
    uint64_t t0;
    BK_ENTER();
    if (!inited || (fmt != BK_FMT_RGBA8 && fmt != BK_FMT_RGBA5551) || w < 1 || h < 1 || w > 1024 || h > 1024) {
        log_once(0x100 | fmt, "texture_create: unsupported format or size (fmt)", fmt);
        BK_LEAVE();
        return 0;
    }
    for (i = 0; i < MAXTEX; i++) if (!T[i].used) { t = &T[i]; break; }
    if (!t) { log_once(0x200, "texture_create: table full", MAXTEX); BK_LEAVE(); return 0; }
    pw = w < 8 ? 8 : w;
    ph = h < 8 ? 8 : h;
    gf = fmt == BK_FMT_RGBA8 ? GPU_RGBA8 : GPU_RGBA5551;
    memset(t, 0, sizeof *t);
    sg_valid = 0;
    t0 = plat_time_us();
    if (!C3D_TexInit(&t->tex, (u16)pw, (u16)ph, gf)) { log_once(0x201, "texture_create: out of linear memory", w * h); BK_LEAVE(); return 0; }
    t->w = (uint16_t)w; t->h = (uint16_t)h; t->fmt = (uint8_t)fmt; t->used = 1;
    t->bytes = pw * ph * (fmt == BK_FMT_RGBA8 ? 4u : 2u);
    n_tex++; tex_bytes += t->bytes;
    if (tex_bytes > tex_bytes_peak) tex_bytes_peak = tex_bytes;
    tex_creates++;
    if (pixels && env_hash) hmix(&h_t, pixels, (size_t)w * h * (fmt == BK_FMT_RGBA8 ? 4u : 2u));
    if (pixels) {
        uint64_t s0 = plat_time_us();
        if (fmt == BK_FMT_RGBA8) c3d_swz_rgba8((uint32_t *)t->tex.data, pixels, w, h, pw, ph);
        else c3d_swz_5551((uint16_t *)t->tex.data, pixels, w, h, pw, ph);
        swz_us_total += plat_time_us() - s0; frame_swz_us += plat_time_us() - s0;
        swz_px_total += w * h;
        C3D_TexFlush(&t->tex);
        t->has_data = 1;
    }
    tex_create_us_total += plat_time_us() - t0;
    BK_LEAVE();
    return (BkTexture)(t - T) + 1;
}

void bk_texture_update(BkTexture h, const void *pixels)
{
    Tex *t;
    uint32_t pw, ph;
    uint64_t s0;
    BK_ENTER();
    if (!h || h > MAXTEX || !T[h - 1].used || T[h - 1].is_target || !pixels) { BK_LEAVE(); return; }
    t = &T[h - 1];
    sg_valid = 0;
    if (env_hash) hmix(&h_t, pixels, (size_t)t->w * t->h * (t->fmt == BK_FMT_RGBA8 ? 4u : 2u));
    pw = t->w < 8 ? 8 : t->w; ph = t->h < 8 ? 8 : t->h;
    s0 = plat_time_us();
    if (t->fmt == BK_FMT_RGBA8) c3d_swz_rgba8((uint32_t *)t->tex.data, pixels, t->w, t->h, pw, ph);
    else c3d_swz_5551((uint16_t *)t->tex.data, pixels, t->w, t->h, pw, ph);
    swz_us_total += plat_time_us() - s0; frame_swz_us += plat_time_us() - s0;
    swz_px_total += (uint64_t)t->w * t->h;
    C3D_TexFlush(&t->tex);
    t->has_data = 1;
    tex_updates++;
    BK_LEAVE();
}

void bk_texture_destroy(BkTexture h)
{
    BK_ENTER();
    sg_valid = 0;
    if (h && h <= MAXTEX && T[h - 1].used && T[h - 1].snap) {       /* task 8.4: a snapshot: the slot (and its VRAM) is kept for the next one */
        SS[T[h - 1].snap - 1].used = 0; SS[T[h - 1].snap - 1].pending = 0;
        memset(&T[h - 1], 0, sizeof(Tex));
    } else if (h && h <= MAXTEX && T[h - 1].used && !T[h - 1].is_target)
        tex_free(&T[h - 1]);                  /* the contract: no draw of the last two frames uses it */
    BK_LEAVE();
}

void bk_texture_tag(BkTexture t, const uint32_t *words, uint32_t n)
{
    if (t && t <= MAXTEX && T[t - 1].used && n >= 5) memcpy(T[t - 1].tag, words, sizeof T[t - 1].tag);
}

/* ---------------------------------------------------------------- render targets */
BkTarget bk_target_create(uint32_t w, uint32_t h, uint32_t fmt)
{
    unsigned i, k;
    Tgt *g = 0;
    Tex *t = 0;
    BK_ENTER();
    if (env_min == 6) { log_once(0x304, "target_create: refused (c3d_min=6: no texture-backed VRAM target)", w); return 0; }
    if (!inited || w < 8 || h < 8 || w > 1024 || h > 1024 || (w & (w - 1)) || (h & (h - 1))) {
        log_once(0x300, "target_create: size must be a power of two, 8..1024 (unsupported)", w * 10000 + h);
        BK_LEAVE();
        return 0;
    }
    for (i = 0; i < MAXTG; i++) if (!G[i].used) { g = &G[i]; break; }
    for (k = 0; k < MAXTEX; k++) if (!T[k].used) { t = &T[k]; break; }
    if (!g || !t) { log_once(0x301, "target_create: table full", 0); BK_LEAVE(); return 0; }
    memset(g, 0, sizeof *g);
    sg_valid = 0;
    if (!C3D_TexInitVRAM(&g->tex, (u16)w, (u16)h, (GPU_TEXCOLOR)rb_fmt(fmt))) { log_once(0x302, "target_create: out of VRAM", w * h); BK_LEAVE(); return 0; }
    g->rt = C3D_RenderTargetCreateFromTex(&g->tex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
    if (!g->rt) { C3D_TexDelete(&g->tex); log_once(0x303, "target_create: render target failed", w * h); BK_LEAVE(); return 0; }
    g->w = (uint16_t)w; g->h = (uint16_t)h; g->used = 1; g->needs_clear = 1;
    memset(t, 0, sizeof *t);
    t->tex = g->tex; t->w = (uint16_t)w; t->h = (uint16_t)h; t->fmt = (uint8_t)fmt; t->used = 1; t->is_target = 1; t->has_data = 1;
    g->th = (BkTexture)(t - T) + 1;
    plat_log("c3d: target %u created: %ux%u fmt %u (texture handle %u)\n", (unsigned)(g - G) + 1, (unsigned)w, (unsigned)h, (unsigned)fmt, (unsigned)g->th);
    BK_LEAVE();
    return (BkTarget)(g - G) + 1;
}

BkTexture bk_target_texture(BkTarget id)
{
    if (id == 0)
        return disp_th;                         /* draws sampling it are handled in apply_state (task 3.4) */
    if (id == BK_TARGET_PREV)
        return prev_th;
    if (id > MAXTG || !G[id - 1].used)
        return 0;
    T[G[id - 1].th - 1].tex = G[id - 1].tex;
    return G[id - 1].th;
}

void bk_target_destroy(BkTarget id)
{
    BK_ENTER();
    if (id && id <= MAXTG && G[id - 1].used) {
        Tgt *g = &G[id - 1];
        sg_valid = 0;
        if (sp_queue_live) gxCmdQueueWait((gxCmdQueue_s *)__C3D_Context, -1LL);     /* a split started the GPU in this frame: it may be drawing into or sampling this target */
        if (bound_target == (int)id) bound_target = -1;
        C3D_RenderTargetDelete(g->rt);
        C3D_TexDelete(&g->tex);
        memset(&T[g->th - 1], 0, sizeof(Tex));
        memset(g, 0, sizeof *g);
    }
    BK_LEAVE();
}

/* ---------------------------------------------------------------- frame */
/* The wait for the previous frame's GPU work (C3D_FrameBegin: citro3d has one command buffer) is taken lazily, by the first call that records a GPU command (first
 * draw, clear, present), not at bk_frame_begin: the core's work between the two (the decode into the double buffered vertex data) overlaps the GPU (task 3.3). */
static int frame_live;

/* Task 6.8: what C3D_FrameBegin(C3D_FRAME_SYNCDRAW) does (read from the installed libcitro3d, docs/phase6/6.8): C3D_FrameSync (gspWaitForAnyEvent until BOTH vblank counters changed: a wait for the
 * next vblank, whatever the GPU is doing), then gxCmdQueueWait(queue, forever) (every GX entry of the previous frame done: command lists = P3D, display transfer = PPF), gxCmdQueueStop / Clear, open
 * the frame. Done here in two calls so the two waits are timed apart: C3D_FrameSync() + C3D_FrameBegin(0) (flags 0 = the same call without the sync). wsplit=1 polls (50 us sleeps) the queue
 * (lastEntry = entries completed, the same field the 3.4 tracing reads) and the counters to timestamp P3D done, PPF done and vblank passed; the three parts add up to the wait. pace>0: no sync. */
static void frame_wait(void)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    uint64_t t0 = plat_time_us(), t1;
    if (env_wsplit && fe_valid) {
        uint32_t v0 = C3D_FrameCounter(0), v1 = C3D_FrameCounter(1);
        uint64_t tp = 0, tf = 0, tv = 0, now, tm;
        int vb_done = env_pace != 0;
        for (;;) {
            uint32_t done = *(volatile u16 *)&q->lastEntry, num = *(volatile u16 *)&q->numEntries;
            now = plat_time_us();
            if (!tp && done >= fe_last_cl) tp = now;
            if (!tf && done >= num) tf = now;
            if (!vb_done && C3D_FrameCounter(0) != v0 && C3D_FrameCounter(1) != v1) { vb_done = 1; tv = now; }
            if (tp && tf && vb_done) break;
            if (now - t0 > 500000) break;
            { int _s = st_in(-1, ST_B_W_GPU); svcSleepThread(50000); st_out(_s); }
        }
        if (!tp) tp = now;
        if (!tf) tf = now;
        tm = tf > tp ? tf : tp;
        w_p3d_us += tp - t0; w_ppf_us += tf > tp ? tf - tp : 0;
        w_vbx_us += tv > tm ? tv - tm : 0;
    } else if (!env_pace) {
        { int _s = st_in(-1, ST_B_W_VBLANK); C3D_FrameSync(); st_out(_s); }
        w_vb_us += plat_time_us() - t0;
    }
    t1 = plat_time_us();
    { int _s = st_in(-1, ST_B_W_GPU); int _ok = C3D_FrameBegin(0); st_out(_s); if (!_ok) log_once(0xC10, "C3D_FrameBegin(0) refused", 0); }
    w_q_us += plat_time_us() - t1;
    w_n_wait++;
    pace_swap_vb = C3D_FrameCounter(0);
    if (fe_valid) {                              /* the previous frame's GPU time after its C3D_FrameEnd (command lists + transfer) and the CPU span of its recording (citro3d's own tick counters, ms) */
        uint64_t g = (uint64_t)(C3D_GetDrawingTime() * 1000.0f), r = (uint64_t)(C3D_GetProcessingTime() * 1000.0f);
        w_gpu_us_sum += g; w_rec_us_sum += r;
        if (g > w_gpu_us_max) w_gpu_us_max = g;
        if (r > w_rec_us_max) w_rec_us_max = r;
    }
}

static void frame_start(void)
{
    uint64_t t0;
    unsigned i;
    if (frame_live)
        return;
    t0 = plat_time_us();
    tot_lead_us += t0 - t_begin_call;
    if (env_trace) {                       /* every frame: wait for the previous frame's GX work with a timeout (this serialises CPU and GPU, diagnostics only) */
        gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
        if (tot_frames < 3) TR("frame_start: waiting for the GX queue (500 ms)");
        if (!gxCmdQueueWait(q, 500000000LL)) {
            dump_gx_queue("TIMEOUT: a GX command of the previous frame never completed (frame list not repeated below)");
            report_stuck();
            inited = 0;
            plat_fatal("c3d: GX queue stuck (see the c3d gx lines above)");
        }
        if (tot_frames < 3) TR("frame_start: GX queue idle, now C3D_FrameBegin (a hang after this line is the vblank / frame event wait)");
    }
    else if (env_pace && env_gxto > 0) {      /* task 6.17: the wait inside C3D_FrameBegin has no limit: a GX command that never completes hung the console silently. The same wait, with a limit and a report (only without C3D_FrameSync in front: c3d_pace > 0) */
        gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
        if (!gxCmdQueueWait(q, (s64)env_gxto * 1000000LL)) {
            dump_gx_queue("TIMEOUT: a GX command of the previous frame never completed (c3d_gxto)");
            report_stuck();
            inited = 0;
            plat_fatal("c3d: GX queue stuck for %d ms at the frame start (see the c3d gx lines above)", env_gxto);
        }
    }
    if (tot_frames < 3) TR("frame_start: C3D_FrameBegin(SYNCDRAW)");
    frame_wait();
    __atomic_store_n(&fb_done, fb_begun - (in_frame ? 1u : 0u), __ATOMIC_RELEASE);      /* C3D_FrameBegin returned: the GPU has finished every frame before this one (task 6.15) */
    sp_since = sp_count = 0; sp_queue_live = 0; sg_valid = 0;
    if (tot_frames < 3) TR("frame_start: C3D_FrameBegin returned");
    frame_wait_us += plat_time_us() - t0;
    if (cap_pending) { capture_write(cap_pending_frame); if (getenv("ZERO_C3D_DUMPTGT")) dump_targets(cap_pending_frame); cap_pending = 0; }
    dmp_frame_start_cb();
    snapped_now = 0;
    nxtag = 0;
    dep_publish();
    copyclr_run();
    snap_frame_start();
    if (env_trace && tot_frames < 3 && disp)
        plat_log("c3d: clear scene color %p depth %p %ux%u fmt %d/%d; screen color %p depth %p %ux%u fmt %d/%d\n", disp->frameBuf.colorBuf, disp->frameBuf.depthBuf, (unsigned)disp->frameBuf.width, (unsigned)disp->frameBuf.height,
                 (int)disp->frameBuf.colorFmt, (int)disp->frameBuf.depthFmt, scr->frameBuf.colorBuf, scr->frameBuf.depthBuf, (unsigned)scr->frameBuf.width, (unsigned)scr->frameBuf.height, (int)scr->frameBuf.colorFmt, (int)scr->frameBuf.depthFmt);
    if (tot_frames < 3) TR("frame_start: clears queued");
    if (dmp_fr) dlog("dump:   frame_start: clear scene (colour 000000ff, depth 0), screen %s, snap_dirty := 1; snap_frame %u prev_frame %u tot_frames %llu\n", scr_cleared ? "not cleared again" : "cleared once", (unsigned)snap_frame, (unsigned)prev_frame, (unsigned long long)tot_frames);
    if ((!env_min || env_min >= 3) && env_min != 6) C3D_RenderTargetClear(disp, C3D_CLEAR_ALL, 0x000000FF, 0);
    if (!scr_cleared || (env_min && env_min != 4)) { C3D_RenderTargetClear(scr, env_scrdepth ? C3D_CLEAR_ALL : C3D_CLEAR_COLOR, 0x000000FF, 0); scr_cleared = 1; }       /* the side bars stay black: the present quad never touches them */
    snap_dirty = 1;
    for (i = 0; i < MAXTG; i++)
        if (G[i].used && G[i].needs_clear) { if (dmp_fr) dlog("dump:   clear off-screen target %u (first use)\n", i + 1u); C3D_RenderTargetClear(G[i].rt, C3D_CLEAR_ALL, 0, 0); G[i].needs_clear = 0; }
    frame_live = 1;
}

uint32_t bk_frame_sets(BkFrameBuf *out, uint32_t max)
{
    uint32_t k;
    for (k = 0; k < nsets && k < max; k++) {
        out[k].vtx = vtx_bufs[k]; out[k].idx = idx_bufs[k]; out[k].vtx_cap = VTX_CAP; out[k].idx_cap = IDX_CAP;
        out[k].vtx3 = vtx3_bufs[k]; out[k].vtx3_cap = VTX3_CAP;
    }
    return k;
}

uint32_t bk_frames_done(void) { return __atomic_load_n(&fb_done, __ATOMIC_ACQUIRE); }

void bk_frame_begin_set(uint32_t set, uint32_t frame)
{
    bk_own_check("bk_frame_begin");
    gov_frame = frame;
    if (tot_frames < 3) TR("bk_frame_begin");
    BK_ENTER();
    t_begin_call = plat_time_us();
    frame_no = frame;
    bufset = set;                                  /* the GPU may still read the other sets */
    fb_begun++;
    vtx_buf = vtx_bufs[bufset]; idx_buf = idx_bufs[bufset]; vtx3_buf = vtx3_bufs[bufset];
    max_vtx3_end = 0;
    if (f35_q) memset(f35_done, 0, sizeof f35_done);
    draw_log = getenv("ZERO_C3D_DRAWLOG") && cap_next < cap_n && frame >= cap_frames[cap_next];
    if (dmp_req && !dmp_left && !dmp_final) {            /* task 8.7: a dump was requested: this and the next two drawn frames */
        char path[48];
        dmp_req = 0; dmp_no++; dmp_left = 3; dmp_k = 0;
        snprintf(path, sizeof path, "sdmc:/zero/dump_%02d.txt", dmp_no);
        dmp_f = fopen(path, "w");
        dmp_addfile(path);
        if (!dmp_f) plat_log("dump: cannot open %s, the log goes to the link only\n", path);
        render_diag_on = 1;
        dlog("dump: %02d start: switches noprev %d nobloom %d copyonce %d copyfence %d copyclr %d unit1off %d; split %d stcache %d pace %d\n", dmp_no, env_noprev, env_nobloom, env_copyonce, env_copyfence, env_copyclr, env_unit1off, env_split, env_stcache, env_pace);
    }
    if (dmp_left) {
        dmp_fr = 1; dmp_pre = 0; dmp_nd = 0;
        dlog("dump: frame f%d: backend frame %u (tick %u) tot_frames %llu; (values left by the previous frame:) snap_dirty %d snapped_now %d snap_frame %u prev_frame %u; last frame took %u copies; env_snap %d\n", dmp_k, (unsigned)frame, (unsigned)frame - 1u, (unsigned long long)tot_frames,
             snap_dirty, snapped_now, (unsigned)snap_frame, (unsigned)prev_frame, (unsigned)c_copy_last, env_snap);
    }
    in_frame = 1;
    cur_valid = 0; state_dirty = 1; bound_target = -1; bound_prog = PROG_NONE; uni_gen++;
    max_vtx_used = max_idx_used = 0; fl_vtx = fl_idx = fl_vtx3 = 0; fr_blk_same = 0;
    fr_draws = fr_tris = fr_draws3d = fr_tris3d = fr_unif3d = fr_uni_vec = 0;
    if (env_eager) frame_start();                  /* ZERO_C3D_EAGER=1: the 2.4b behaviour (wait at the start of the frame), for the before / after numbers */
    BK_LEAVE();
}

void bk_frame_begin(BkFrameBuf *out, uint32_t frame)
{
    bk_frame_begin_set((bufset + 1u) % nsets, frame);
    out->vtx = vtx_buf; out->idx = idx_buf; out->vtx_cap = VTX_CAP; out->idx_cap = IDX_CAP;
    out->vtx3 = vtx3_buf; out->vtx3_cap = VTX3_CAP;
}

/* Task 7.11 / 7.16: the open frame's commands recorded so far (its clears, copies and the draws not yet split off) are queued as a command list, the GX queue is started and waited for, at most ms.
 * Returns 0 (nothing recorded in this frame, or everything finished) or -1 (the GPU did not finish). Runs on the thread that owns citro3d. The frame stays open. */
static int flush_open_frame(uint32_t ms)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    if (!frame_live) return 0;
    if ((uint32_t)q->numEntries + 4u > q->maxEntries) {      /* no room for the list: run and drop what is queued first (as sync_transfer does) */
        gxCmdQueueRun(q);
        if (!gxCmdQueueWait(q, (s64)ms * 1000000LL)) return -1;
        gxCmdQueueStop(q); gxCmdQueueClear(q); fe_valid = 0;
    }
    flush_new();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    gxCmdQueueRun(q);
    sp_queue_live = 1; sg_valid = 0;
    return gxCmdQueueWait(q, (s64)ms * 1000000LL) ? 0 : -1;
}

/* Task 7.11: the system is about to take the GPU (HOME, sleep). citro3d's suspend hook waits for the GX queue and then stops and clears it, but the open frame's entries (its clears, copies and the
 * commands not yet split off) were never started: they would be dropped, or run after the restore on a GPU the HOME menu has used. Start them and wait, with a limit, so nothing recorded before
 * the suspend runs after it. Runs on the thread that owns citro3d while the render thread is parked. Returns 0, or -1 when the GPU did not finish in ms (the caller ends the run). */
extern void C3Di_DirtyUniforms(GPU_SHADER_TYPE type);
int bk_suspend_flush(uint32_t ms, int asleep)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    if (!inited) return 0;
    plat_log("c3d: suspend: %s, GX queue: %u entries, %u finished\n", frame_live ? "a frame is open" : "no open frame", (unsigned)q->numEntries, (unsigned)q->lastEntry);
    if (flush_open_frame(ms)) goto stuck;
    /* what a new frame resets (bk_frame_begin_set, pass_quad): the next draw binds the target and the program and sends the uniforms again. fe_valid: citro3d's hook clears the queue. */
    sg_valid = 0; bound_target = -1; bound_prog = PROG_NONE; uni_gen++; proj_gen++; tcmode_sent = -1; buf_kind = 0; state_dirty = 1; fe_valid = 0;
    if (asleep) {                                                 /* citro3d's hook ignores sleep and wake-up: mark its state dirty as its restore hook does (flags at +32, mask read from the installed hook) */
        *(u32 *)(__C3D_Context + 32) |= 0xff841ffcu;
        C3Di_DirtyUniforms(GPU_VERTEX_SHADER); C3Di_DirtyUniforms(GPU_GEOMETRY_SHADER);
    }
    return 0;
stuck:
    dump_gx_queue("TIMEOUT: the GPU did not finish the open frame's commands before the suspend");
    return -1;
}

void bk_set_state(const BkState *s)
{
    BK_ENTER();
    tot_state_calls++;
    if (cur_valid && !memcmp(&cur, s, sizeof cur)) tot_state_same++;
    cur = *s;
    if (env_hash) hmix(&h_s, s, sizeof *s);
    cur_valid = 1;
    state_dirty = 1;
    if (s->family > BK_FAM_RECEIVER)
        log_once(0x500 + s->family, "unknown family in the state, its draws are skipped", s->family);
    BK_LEAVE();
}

static const GPU_TESTFUNC atest_map[8] = { GPU_NEVER, GPU_ALWAYS, GPU_LESS, GPU_LEQUAL, GPU_EQUAL, GPU_GEQUAL, GPU_GREATER, GPU_NOTEQUAL };
static const GPU_TESTFUNC dtest_map[4] = { GPU_NEVER, GPU_ALWAYS, GPU_GEQUAL, GPU_GREATER };
static const GPU_BLENDFACTOR bf_map[8] = { GPU_ZERO, GPU_ONE, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_DST_ALPHA, GPU_ONE_MINUS_DST_ALPHA,
                                           GPU_CONSTANT_ALPHA, GPU_ONE_MINUS_CONSTANT_ALPHA };
static const GPU_BLENDEQUATION bo_map[3] = { GPU_BLEND_ADD, GPU_BLEND_SUBTRACT, GPU_BLEND_REVERSE_SUBTRACT };

static void set_env(GPU_TEVSRC rgb_a, GPU_TEVSRC rgb_b, GPU_COMBINEFUNC rgb_f, GPU_TEVSCALE rgb_s,
                    GPU_TEVSRC al_a, GPU_TEVSRC al_b, GPU_COMBINEFUNC al_f, GPU_TEVSCALE al_s)
{
    C3D_TexEnv *e = C3D_GetTexEnv(0);
    C3D_TexEnvInit(e);
    C3D_TexEnvSrc(e, C3D_RGB, rgb_a, rgb_b, 0);
    C3D_TexEnvSrc(e, C3D_Alpha, al_a, al_b, 0);
    C3D_TexEnvFunc(e, C3D_RGB, rgb_f);
    C3D_TexEnvFunc(e, C3D_Alpha, al_f);
    C3D_TexEnvScale(e, C3D_RGB, rgb_s);
    C3D_TexEnvScale(e, C3D_Alpha, al_s);
}

static void frame_start(void);
static void bind_prog(int which);
static void set_vbuf(const void *base, uint32_t byte_off, uint32_t stride, int nattr, u64 perm);

/* One textured quad over the whole picture with the 2D program: the present pass (scene -> tilted screen target) and the copy pass (scene -> snap target). Replace, no blend,
 * no depth, NEAREST: 1:1 texel to pixel. Everything the draws after it cache is invalidated (the next apply_state reapplies the whole state). */
static void pass_quad(C3D_RenderTarget *rt, const C3D_Mtx *proj, C3D_Tex *src, u32 w, u32 h)
{
    if (dmp_fr) dlog("dump:   pass_quad (%s): copy %s -> %s, %ux%u of 512x256; snap_dirty %d snapped_now %d\n", pq_why, nm_tex(src), nm_rt(rt), (unsigned)w, (unsigned)h, snap_dirty, snapped_now);
    pq_why = "?";
    C3D_FrameDrawOn(rt);
    if (bound_prog != PROG_2D) bind_prog(PROG_2D);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, u_proj, proj);
    if (u_tca >= 0) { C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tca, 1.0f, 0.0f, 0.0f, 0.0f); C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tcb, 0.0f, 1.0f, 0.0f, 0.0f); }
    set_vbuf(quad_vtx, 0, sizeof(BkVertex), 3, 0x210);
    C3D_TexSetFilter(src, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(src, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    C3D_TexBind(0, src);
    if (env_unit1off && ramp_bound) C3D_TexBind(1, NULL);          /* c3d_unit1off: no stage reads unit 1 coordinates the 2D shader does not write */
    set_env(GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1);
    C3D_TexEnvInit(C3D_GetTexEnv(1));
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 0, w, h);
    C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, quad_idx);
    fr_copies++;
    bound_target = -1; proj_gen++; tcmode_sent = -1; buf_kind = 0; state_dirty = 1; sg_valid = 0;
}

/* ---------------------------------------------------------------- task 8.4: retained pictures, colour read-back, depth probes
 * Every GPU transfer this backend issues is a GX_DisplayTransfer of the whole 512x256 target (VRAM, tiled) into a linear buffer, flags FLIP_VERT 0, OUT_TILED 0, RAW_COPY 0, in and out format
 * RGBA8, SCALING none, the same flags as the screen transfer of C3D_RenderTargetSetOutput except the out format (RGB8 there). Sizes 512 and 256 are multiples of 8; the linear buffers are
 * linearMemAlign(512 KiB, 0x80). Details and the list of every transfer: docs/phase4/8.4-readbacks-on-3ds.md. */
#define XFER_FLAGS (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

static void tag_xfer(const char *name)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    if (nxtag < 8 && q->numEntries) { xtag[nxtag].idx = (uint32_t)q->numEntries - 1u; xtag[nxtag].name = name; nxtag++; }
}

/* Start of a frame (frame_start, after the wait for the previous frame): the scene target still holds the last presented picture. Copy it into prev_tex (what BK_TARGET_PREV means in this frame),
 * and into every snapshot that was requested while no frame was open, then the scene is cleared by the caller. */
static void snap_frame_start(void)
{
    unsigned i;
    if (!env_snap || !prev_rt) return;
    if (tot_frames == 0) { for (i = 0; i < NSNAP; i++) SS[i].pending = 0; return; }
    for (i = 0; i < NSNAP; i++)         /* before prev_tex is overwritten: pending 2 wants the picture before the last presented one */
        if (SS[i].used && SS[i].pending) { pq_why = "snapshot slot filled at the frame start"; pass_quad(SS[i].rt, &proj_disp, SS[i].pending == 2 && prev_frame != 0xffffffffu ? &prev_tex : &scene_tex, SCENE_W, SCENE_H); SS[i].pending = 0; }
    pq_why = "last presented picture -> prev at the frame start";
    pass_quad(prev_rt, &proj_disp, &scene_tex, SCENE_W, SCENE_H);
    prev_frame = (uint32_t)tot_frames;
    /* The clears that follow are GX fill entries (C3D_FrameBufClear adds them to the queue at once), the passes above are still in the command buffer: queue them as a command list first, or the
     * fills would run before the copies and the copies would read a cleared picture. */
    flush_new();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    sg_valid = 0;
    copy_fence(1);
}

BkTexture bk_target_snapshot(BkTarget t)
{
    unsigned i, k;
    SnapSlot *s = 0;
    Tex *x = 0;
    BK_ENTER();
    if (!env_snap || !inited || !prev_rt || (t != 0 && t != BK_TARGET_PREV) || (!frame_live && tot_frames == 0) || (frame_live && t == BK_TARGET_PREV && prev_frame != (uint32_t)tot_frames)) {
        log_once(0xA01, "bk_target_snapshot: not available (c3d_snap=0, no picture yet, or no copy of the previous picture): the core keeps the GS model path", 0);
        n_snap_fail++; BK_LEAVE(); return 0;
    }
    for (i = 0; i < NSNAP; i++) if (!SS[i].used) { s = &SS[i]; break; }
    for (k = 0; k < MAXTEX; k++) if (!T[k].used) { x = &T[k]; break; }
    if (!s || !x) {
        log_once(0xA03, "bk_target_snapshot: no free snapshot slot or texture entry (counted in the 8.7 line)", s ? 1 : 0);
        n_snap_fail++; c_snap_nofree_win++; n_snap_nofree_tot++;
        BK_LEAVE(); return 0;
    }
    { unsigned used = 1; for (k = 0; k < NSNAP; k++) used += SS[k].used; if (used > c_snap_peak_win) c_snap_peak_win = used; if (used > snap_peak_tot) snap_peak_tot = used; }
    if (!s->rt) {
        if (!C3D_TexInitVRAM(&s->tex, SCENE_W, SCENE_H, GPU_RGBA8) || !(s->rt = C3D_RenderTargetCreateFromTex(&s->tex, GPU_TEXFACE_2D, 0, -1))) {
            plat_log("c3d: 8.4: snapshot target %u cannot be created (VRAM free %u KiB)\n", i, (unsigned)(vramSpaceFree() / 1024));
            memset(s, 0, sizeof *s); n_snap_fail++; BK_LEAVE(); return 0;
        }
        plat_log("c3d: 8.4: snapshot target %u created (512x256 RGBA8, VRAM free %u KiB)\n", i, (unsigned)(vramSpaceFree() / 1024));
        sg_valid = 0;
        if (env_copyclr) {                    /* c3d_copyclr: real VRAM is not zeroed; the clear is a GX fill, queued behind the commands recorded so far */
            clr_mask |= 8u << i;
            if (frame_live) { flush_new(); C3D_FrameSplit(GX_CMDLIST_FLUSH); sg_valid = 0; copyclr_run(); }
        }
    }
    if (frame_live) {             /* now, at this point of the draw stream: the picture as drawn so far, or the copy of the previous one */
        pq_why = "snapshot slot filled now";
        pass_quad(s->rt, &proj_disp, t == 0 ? &scene_tex : &prev_tex, SCENE_W, SCENE_H);
        s->pending = 0;
    } else {                      /* no draw yet in this frame (or no frame): the last presented picture is still in the scene target, copied at the next frame start */
        /* The game asks between two drawn frames (the port draws every other tick). Its field buffer of this tick's parity holds, on the PS2, the picture of two ticks ago: of the two drawn pictures
         * around that tick the OLDER one (prev_tex), so an effect that starts in the last drawn tick (the shutter flash) is not in it. Inside a drawn tick (no draw yet) that buffer holds the last presented one. */
        s->pending = (t == 0 && !in_frame && prev_frame != 0xffffffffu) ? 2 : 1; n_snap_pend++;
    }
    s->used = 1; n_snap++;
    memset(x, 0, sizeof *x);
    x->tex = s->tex; x->w = (uint16_t)OUT_W; x->h = (uint16_t)OUT_H; x->fmt = BK_FMT_RGBA8; x->used = 1; x->is_target = 1; x->has_data = 1; x->snap = (uint8_t)(i + 1);
    if (n_snap <= 40) plat_log("c3d: 8.4: frame %u: snapshot %llu of %s as %s -> slot %u texture %u\n", (unsigned)frame_no, (unsigned long long)n_snap, t == 0 ? "the display" : "the previous picture", frame_live ? "a quad pass now" : "a quad pass at the next frame start", i, (unsigned)(x - T) + 1u);
    BK_LEAVE();
    return (BkTexture)(x - T) + 1;
}

/* Task 7.17 (docs/phase7/7.17-async-snapshot.md): the promise of backend.h (BkSnapCaps) for bk_target_snapshot above, read by the render thread after bk_init and never again (env_snap and prev_rt do not change after bk_init).
 * With at least one presented frame (a bk_present that found a frame begun: that is what tot_frames counts) neither "no picture yet" (!frame_live && tot_frames == 0) nor "no copy of the previous picture"
 * (frame_live && prev_frame != tot_frames: frame_live is set by the frame_start of this very frame, which sets prev_frame = tot_frames) can fail, whatever frame_live and in_frame are. A free slot exists below NSNAP
 * snapshots alive (the slot is freed by the destroy of its texture, nothing else frees it); the slots are created in index order and kept (the first free one is taken), so the first N slots exist once N snapshots were
 * alive together; a free texture entry exists while the textures of the core, the targets and the two reserved entries (disp_th, prev_th) are fewer than MAXTEX. Not covered: the fatal GX timeout (inited = 0 before plat_fatal). */
int bk_snap_caps(BkSnapCaps *c)
{
    if (!env_snap || !prev_rt || !inited) return 0;
    c->slots = NSNAP; c->min_presents = 1; c->cold_ok = 0; c->ntex = MAXTEX; c->ntex_other = 2;
    return 1;
}

/* Wait for every GPU command recorded so far, then one display transfer of the target at `src` (VRAM) into `dst` (linear), wait for it, invalidate the CPU cache over dst. In a frame the
 * commands recorded so far are first queued as a command list (the split of 6.8). The GX queue is stopped and cleared before the transfer (what C3D_FrameBegin does at a frame start and
 * C3D_SyncDisplayTransfer does outside a frame), so the entries of the frame are gone from the queue afterwards: fe_valid = 0 tells the 6.8 wait statistics not to use them. Returns 1 on success. */
static int sync_transfer(const void *src, uint32_t *dst, const char *name)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    uint64_t t0 = plat_time_us();
    if (frame_live) {
        if ((uint32_t)q->numEntries + 4u > q->maxEntries) { log_once(0xA10, "8.4: GX queue too full for a transfer in this frame", (uint32_t)q->numEntries); return 0; }
        flush_new();
        C3D_FrameSplit(GX_CMDLIST_FLUSH);
        gxCmdQueueRun(q);
        sg_valid = 0; sp_queue_live = 1;
    }
    if (!gxCmdQueueWait(q, 2000000000LL)) { dump_gx_queue("TIMEOUT: a GX command queued before the 8.4 transfer never completed"); return 0; }
    gxCmdQueueStop(q); gxCmdQueueClear(q);
    nxtag = 0; fe_valid = 0;
    GX_DisplayTransfer((u32 *)src, XFER_DIM, (u32 *)dst, XFER_DIM, XFER_FLAGS);
    tag_xfer(name);
    gxCmdQueueRun(q);
    if (!gxCmdQueueWait(q, 2000000000LL)) { dump_gx_queue("TIMEOUT: the 8.4 transfer never completed"); return 0; }
    GSPGPU_InvalidateDataCache(dst, XFER_BYTES);
    {
        uint64_t d = plat_time_us() - t0;
        n_rd++; rd_us_sum += d; if (d > rd_us_max) rd_us_max = d;
        if (n_rd <= 24 || env_trace) plat_log("c3d: 8.4 frame %u: transfer %llu (%s): display transfer in %p dim %08x -> out %p dim %08x flags %08x, total %.2f ms%s\n", (unsigned)frame_no, (unsigned long long)n_rd, name, src, (unsigned)XFER_DIM, (void *)dst, (unsigned)XFER_DIM,
                                         (unsigned)XFER_FLAGS, (double)d / 1000.0, frame_live ? " (in a frame, after a split)" : " (no frame open)");
    }
    return 1;
}

/* Colour read-back: out = R | G<<8 | B<<16 | 0xff<<24 for the w*h pixels at (x, y) of the 320x240 picture. The source is the picture as drawn so far (t = 0 in a frame with a draw), the copy of the
 * previous picture (t = BK_TARGET_PREV in a frame), or the last presented picture (no draw in the frame yet / no frame). One transfer per state of the picture: the key is (source, frame,
 * number of draws), so the core's row by row calls, the 640x24 half after the 640x200 half, and a second read without a draw between all hit the same transfer.
 * Layout of the linear buffer: 512 words per row, memory row r holds picture row 255 - r (the PICA writes NDC y = +1 to memory row 0, see build_projection), word = R<<24 | G<<16 | B<<8 | A. */
int bk_target_read(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out)
{
    uint32_t key[4], i, j;
    const void *src;
    BK_ENTER();
    if (!env_read || !inited || !rd_buf || (t != 0 && t != BK_TARGET_PREV) || !w || !h || x + w > OUT_W || y + h > OUT_H || (!frame_live && tot_frames == 0)) {
        log_once(0xA02, "bk_target_read: not available (c3d_read=0, no picture yet, or bad rectangle): the game reads zeros", 0);
        n_rd_fail++; BK_LEAVE(); return 0;
    }
    if (frame_live && t == BK_TARGET_PREV) {
        if (prev_frame != (uint32_t)tot_frames) { log_once(0xA04, "bk_target_read: no copy of the previous picture", 0); n_rd_fail++; BK_LEAVE(); return 0; }
        src = prev_rt->frameBuf.colorBuf; key[0] = 2; key[3] = 0;
    } else if (!frame_live && !in_frame && t == 0 && prev_frame != 0xffffffffu && prev_rt) {      /* between two drawn frames: the older picture, as for the snapshots */
        src = prev_rt->frameBuf.colorBuf; key[0] = 4; key[3] = 0;
    } else {
        src = disp->frameBuf.colorBuf; key[0] = frame_live ? 1u : 3u; key[3] = frame_live ? fr_draws + fr_draws3d : 0u;
    }
    key[1] = (uint32_t)tot_frames; key[2] = frame_live ? frame_no : 0u;
    if (!rd_valid || memcmp(key, rd_key, sizeof key)) {
        rd_valid = 0;
        if (!sync_transfer(src, rd_buf, key[0] == 2 ? "c3d84 colour read (previous picture)" : key[0] == 4 ? "c3d84 colour read (picture before the last presented one)" : key[0] == 1 ? "c3d84 colour read (picture as drawn so far)" : "c3d84 colour read (last presented picture)")) { n_rd_fail++; env_read = 0; plat_log("c3d: 8.4: c3d_read switched off after a failed transfer\n"); BK_LEAVE(); return 0; }
        memcpy(rd_key, key, sizeof key); rd_valid = 1;
        if (getenv("ZERO_C3D_DUMPTGT") && n_rd <= 6) {          /* diagnostics: the picture of this transfer as read by the game side (320x240 PPM) */
            char path[64]; FILE *f; uint32_t yy, xx;
            snprintf(path, sizeof path, "sdmc:/zero/frame_rd%llu_%04u.ppm", (unsigned long long)n_rd, (unsigned)frame_no);
            if ((f = fopen(path, "wb"))) {
                fprintf(f, "P6\n%u %u\n255\n", (unsigned)OUT_W, (unsigned)OUT_H);
                for (yy = 0; yy < OUT_H; yy++) for (xx = 0; xx < OUT_W; xx++) { uint32_t v = rd_buf[(size_t)(SCENE_H - 1u - yy) * SCENE_W + xx]; fputc((int)(v >> 24), f); fputc((int)((v >> 16) & 255), f); fputc((int)((v >> 8) & 255), f); }
                fclose(f);
            }
        }
    } else n_rd_hit++;
    for (j = 0; j < h; j++) {
        const uint32_t *row = rd_buf + (size_t)(SCENE_H - 1u - (y + j)) * SCENE_W + x;
        for (i = 0; i < w; i++) { uint32_t v = row[i]; out[j * w + i] = ((v >> 24) & 0xffu) | (((v >> 16) & 0xffu) << 8) | (((v >> 8) & 0xffu) << 16) | 0xff000000u; }
    }
    BK_LEAVE();
    return 1;
}

/* ---- task 8.7 helpers ---- */

/* c3d_copyfence: finish the command list on the GPU after a previous-picture copy, before anything samples it (the same first half as sync_transfer: list, run, wait with a timeout) */
static void copy_fence(int already_split)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    if (!env_copyfence) return;
    if ((uint32_t)q->numEntries + 4u > q->maxEntries) { log_once(0xB70, "8.7: GX queue too full for a copy fence", (uint32_t)q->numEntries); return; }
    if (!already_split) { flush_new(); C3D_FrameSplit(GX_CMDLIST_FLUSH); }
    gxCmdQueueRun(q);
    sg_valid = 0; sp_queue_live = 1;
    if (!gxCmdQueueWait(q, 2000000000LL)) dump_gx_queue("TIMEOUT: c3d_copyfence: a GX command never completed after a picture copy");
    c_fence++;
}

/* c3d_copyclr: the one clear of the copy targets (opaque black, as the scene target), queued as GX fills; frame_start runs it before the first copy of the frame */
static void copyclr_run(void)
{
    unsigned i;
    if (!env_copyclr || !clr_mask) return;
    if ((clr_mask & 1u) && snap_rt) C3D_RenderTargetClear(snap_rt, C3D_CLEAR_COLOR, 0x000000FF, 0);
    if ((clr_mask & 2u) && prev_rt) C3D_RenderTargetClear(prev_rt, C3D_CLEAR_COLOR, 0x000000FF, 0);
    if ((clr_mask & 4u) && snap2_rt) C3D_RenderTargetClear(snap2_rt, C3D_CLEAR_COLOR, 0x000000FF, 0);
    for (i = 0; i < NSNAP; i++) if ((clr_mask & (8u << i)) && SS[i].rt) C3D_RenderTargetClear(SS[i].rt, C3D_CLEAR_COLOR, 0x000000FF, 0);
    if (dmp_fr) dlog("dump:   c3d_copyclr: cleared copy targets, mask %x\n", clr_mask);
    else plat_log("c3d: 8.7: c3d_copyclr: copy targets cleared once, mask %x\n", clr_mask);
    clr_mask = 0;
}

/* One transfer of a 512x256 target / texture (VRAM) with sync_transfer (the console-proven form of 8.4) and a 320x240 PPM of the picture in the top left; alpha is summarised in the log */
static int dmp_read(const void *src, const char *xname, const char *path)
{
    uint32_t *b = rd_buf ? rd_buf : dmp_buf, x, y, hash = 2166136261u, amin = 255, amax = 0;
    uint64_t asum = 0, rsum = 0;
    FILE *f;
    uint8_t row[OUT_W * 3];
    if (!b) { dmp_buf = b = linearMemAlign(XFER_BYTES, 0x80); if (!b) { dlog("dump: %s: no linear memory for the read buffer\n", path); return 0; } }
    if (!sync_transfer(src, b, xname)) { dlog("dump: %s: the transfer failed\n", path); return 0; }
    if (b == rd_buf) rd_valid = 0;
    f = fopen(path, "wb");
    if (!f) { dlog("dump: cannot open %s\n", path); return 0; }
    fprintf(f, "P6\n%u %u\n255\n", (unsigned)OUT_W, (unsigned)OUT_H);
    for (y = 0; y < OUT_H; y++) {
        const uint32_t *r = b + (size_t)(SCENE_H - 1u - y) * SCENE_W;
        for (x = 0; x < OUT_W; x++) {
            uint32_t v = r[x], a = v & 0xffu;
            row[3 * x] = (uint8_t)(v >> 24); row[3 * x + 1] = (uint8_t)(v >> 16); row[3 * x + 2] = (uint8_t)(v >> 8);
            hash = (hash ^ (v >> 8)) * 16777619u;
            if (a < amin) amin = a;
            if (a > amax) amax = a;
            asum += a; rsum += (v >> 24) + ((v >> 16) & 255u) + ((v >> 8) & 255u);
        }
        fwrite(row, 1, sizeof row, f);
    }
    fclose(f);
    dmp_addfile(path);
    dlog("dump: file %s: 320x240 RGB, alpha min %u max %u mean %.1f, mean rgb %.1f, rgb hash %08x\n", path, (unsigned)amin, (unsigned)amax, (double)asum / (OUT_W * OUT_H), (double)rsum / (3.0 * OUT_W * OUT_H), (unsigned)hash);
    return 1;
}

/* before the first draw of a dumped frame that samples the display or the previous picture (or at the end of the frame when there is none): the three pictures the feedback loop is made of */
static void dmp_pre_buffers(const char *why)
{
    char p[64];
    dmp_pre = 1;
    dlog("dump:   f%d reading snap / prev / scene (%s): snap_dirty %d snapped_now %d snap_frame %u prev_frame %u tot_frames %llu\n", dmp_k, why, snap_dirty, snapped_now, (unsigned)snap_frame, (unsigned)prev_frame, (unsigned long long)tot_frames);
    snprintf(p, sizeof p, "sdmc:/zero/dump_%02d_f%d_snap.ppm", dmp_no, dmp_k);
    dmp_read(snap_tex.data, "c3d87 dump snap", p);
    if (env_copyonce && snap2_rt) { snprintf(p, sizeof p, "sdmc:/zero/dump_%02d_f%d_snap2.ppm", dmp_no, dmp_k); dmp_read(snap2_tex.data, "c3d87 dump snap2", p); }
    if (prev_rt) { snprintf(p, sizeof p, "sdmc:/zero/dump_%02d_f%d_prev.ppm", dmp_no, dmp_k); dmp_read(prev_tex.data, "c3d87 dump prev", p); }
    snprintf(p, sizeof p, "sdmc:/zero/dump_%02d_f%d_scene.ppm", dmp_no, dmp_k);
    dmp_read(disp->frameBuf.colorBuf, "c3d87 dump scene", p);
}

/* frame_start: the presented picture of the previous dumped frame is in the screen buffer now */
static void dmp_frame_start_cb(void)
{
    if (dmp_cap_pending) {
        if (capture_fb_write(dmp_cap_path, dmp_cap_fb)) { dmp_addfile(dmp_cap_path); plat_log("dump: presented picture -> %s\n", dmp_cap_path); }
        dmp_cap_pending = 0;
    }
    if (dmp_final) {
        unsigned i;
        dmp_final = 0;
        plat_log("dump %02d written\n", dmp_no);
        for (i = 0; i < dmp_nfiles; i++) plat_log("dump: file %s\n", dmp_files[i]);
    }
}

/* Depth probes (docs/phase4/8.4-readbacks-on-3ds.md section 4). A probe is answered from the depth buffer of an EARLIER presented frame: when a probe was requested since the last transfer, bk_present
 * queues one transfer of the scene's depth buffer (D24S8 words, read as RGBA8 words) into dep_buf[w] between the scene's command list and the present pass; frame_start of the next frame, after the
 * GX queue is idle, publishes that buffer. The game thread reads the published buffer without any synchronisation. Mapping back to the GS: the 2D and 3D paths store D = 0.9998 * Z + 0.0001 with
 * Z = gsZ / 2^24 (build_projection), the buffer holds round(D * 16777215) in the low 24 bits; the inverse is below. Error: 24 bit quantisation (+-1 GS Z unit) and the PICA's float24
 * interpolation (a few hundred units near the far end, measured against the draw list only in the emulator). */
static void dep_publish(void)
{
    if (dep_inflight < 0) return;
    GSPGPU_InvalidateDataCache(dep_buf[dep_inflight], XFER_BYTES);
    dep_pub_frame = (uint32_t)tot_frames;
    __atomic_store_n(&dep_pub, dep_inflight, __ATOMIC_RELEASE);
    dep_inflight = -1;
}

static void dep_queue(void)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    int wr = dep_pub == 0 ? 1 : 0;
    if (!env_depth || !dep_buf[0] || dep_inflight >= 0 || !__atomic_load_n(&dep_want, __ATOMIC_RELAXED)) return;
    if ((uint32_t)q->numEntries + 6u > q->maxEntries) { log_once(0xA11, "8.4: GX queue too full for the depth transfer of this frame", (uint32_t)q->numEntries); return; }
    __atomic_store_n(&dep_want, 0, __ATOMIC_RELAXED);
    flush_new();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    sg_valid = 0;
    GX_DisplayTransfer((u32 *)disp->frameBuf.depthBuf, XFER_DIM, (u32 *)dep_buf[wr], XFER_DIM, XFER_FLAGS);
    tag_xfer("c3d84 depth transfer");
    dep_inflight = wr; n_dep_xfer++;
    if (n_dep_xfer <= 12) plat_log("c3d: 8.4 depth transfer %llu: display transfer in %p dim %08x -> out %p dim %08x flags %08x (queued in frame %u, published at the next frame start)\n", (unsigned long long)n_dep_xfer,
                                         disp->frameBuf.depthBuf, (unsigned)XFER_DIM, (void *)dep_buf[wr], (unsigned)XFER_DIM, (unsigned)XFER_FLAGS, (unsigned)frame_no);
}

/* Game thread (any thread): the GS Z (24 bit) at GS field pixel (gx, gy) of 640x224, nearest source pixel (gx / 2, gy * 240 / 224) of the 320x240 picture. 0 = no data (not enabled, nothing
 * published yet, or the published frame is older than 8 frames): the caller answers zero as before. Every call asks for a transfer. */
int bk_c3d_depth_sample(uint32_t gx, uint32_t gy, uint32_t *z24)
{
    int p;
    uint32_t ox, oy, d;
    double zz;
    if (!env_depth) return 0;
    __atomic_store_n(&dep_want, 1, __ATOMIC_RELAXED);
    n_dep_probe++;
    p = __atomic_load_n(&dep_pub, __ATOMIC_ACQUIRE);
    if (p < 0 || (uint32_t)tot_frames - dep_pub_frame > 8u) { n_dep_nodata++; return 0; }
    ox = gx / 2u; if (ox > OUT_W - 1u) ox = OUT_W - 1u;
    oy = gy * OUT_H / 224u; if (oy > OUT_H - 1u) oy = OUT_H - 1u;
    d = dep_buf[p][(size_t)(SCENE_H - 1u - oy) * SCENE_W + ox] & 0xffffffu;
    zz = ((double)d / 16777215.0 - 0.0001) / 0.9998 * 16777216.0 + 0.5;
    *z24 = zz <= 0.0 ? 0u : zz >= 16777215.0 ? 0xffffffu : (uint32_t)zz;
    if (*z24) n_dep_nz++;
    if (n_dep_probe <= 40 || (*z24 && n_dep_nz <= 40)) plat_log("c3d: 8.4 depth probe %llu: GS pixel (%u, %u) -> picture pixel (%u, %u): buffer word %06x -> GS Z %06x (published in frame %u, now %u)\n", (unsigned long long)n_dep_probe, (unsigned)gx, (unsigned)gy, (unsigned)ox, (unsigned)oy, (unsigned)d, (unsigned)*z24, (unsigned)dep_pub_frame, (unsigned)tot_frames);
    return 1;
}

/* c3d_depthtest=1 (diagnostics): in frame 20 three quads of known GS Z are drawn over everything with the 2D path (depth test off, depth write on, the last one wins), the depth transfer is
 * forced, and from frame 22 on the four probe points below are read back and compared with the Z the quads were given (orientation of the transfer, the inverse mapping, its error). */
static void depth_selftest_draw(void)
{
    static const float rc[3][5] = { { 0, 0, 320, 240, 0.25f }, { 0, 0, 160, 120, 0.5f }, { 160, 120, 320, 240, 0.75f } };
    BkState st;
    unsigned q, k;
    BkVertex *v = vtx_buf + (VTX_CAP - 16);
    uint16_t *ix = idx_buf + (IDX_CAP - 24);
    memset(&st, 0, sizeof st);
    st.scissor[2] = OUT_W; st.scissor[3] = OUT_H; st.depth_func = BK_DEPTH_ALWAYS; st.depth_write = 1; st.atest_func = BK_ATEST_ALWAYS; st.color_mask = 15; st.cull = BK_CULL_NONE; st.tev = BK_TEV_VERTEX;
    bk_set_state(&st);
    for (q = 0; q < 3; q++) {
        for (k = 0; k < 4; k++) { v[q * 4 + k].x = (k & 1) ? rc[q][2] : rc[q][0]; v[q * 4 + k].y = (k & 2) ? rc[q][3] : rc[q][1]; v[q * 4 + k].z = rc[q][4]; v[q * 4 + k].u = v[q * 4 + k].v = 0; v[q * 4 + k].rgba = 0x80808080u; }
        ix[q * 6 + 0] = (uint16_t)(VTX_CAP - 16 + q * 4); ix[q * 6 + 1] = (uint16_t)(VTX_CAP - 16 + q * 4 + 1); ix[q * 6 + 2] = (uint16_t)(VTX_CAP - 16 + q * 4 + 2);
        ix[q * 6 + 3] = (uint16_t)(VTX_CAP - 16 + q * 4 + 2); ix[q * 6 + 4] = (uint16_t)(VTX_CAP - 16 + q * 4 + 1); ix[q * 6 + 5] = (uint16_t)(VTX_CAP - 16 + q * 4 + 3);
        bk_draw(IDX_CAP - 24 + q * 6, 6);
    }
    __atomic_store_n(&dep_want, 1, __ATOMIC_RELAXED);
}
static void depth_selftest_check(void)
{
    static const uint32_t pt[4][2] = { { 80, 60 }, { 240, 60 }, { 80, 180 }, { 240, 180 } };
    static const float want[4] = { 0.5f, 0.25f, 0.25f, 0.75f };
    unsigned k;
    for (k = 0; k < 4; k++) {
        uint32_t z = 0, gx = pt[k][0] * 2u, gy = pt[k][1] * 224u / OUT_H;
        int ok = bk_c3d_depth_sample(gx, gy, &z);
        plat_log("c3d: 8.4 depth selftest: picture (%u,%u) = GS (%u,%u): got %s GS Z %06x, expected %06x (error %d)\n", (unsigned)pt[k][0], (unsigned)pt[k][1], (unsigned)gx, (unsigned)gy, ok ? "data" : "NO DATA", (unsigned)z, (unsigned)(want[k] * 16777216.0f), ok ? (int)z - (int)(want[k] * 16777216.0f) : 0);
    }
}

int bk_read_depth(BkTarget t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *out)
{
    uint32_t i;
    if (t != 0 || !env_depth) { log_once(0xA00, "bk_read_depth: not available (c3d_depth=0 or an off-screen target): the GS model answers", 0); return 0; }
    for (i = 0; i < w * h; i++)           /* the core's pixel coordinates are output pixels of the 320x240 picture: back to GS field pixels */
        if (!bk_c3d_depth_sample((x + i % w) * 2u, (y + i / w) * 224u / OUT_H, &out[i])) return 0;
    return 1;
}

/* stcache (task 6.8): a state group is handed to citro3d only if its key differs from the one applied last, or if something may have changed GPU state in between (sg_valid = 0: new frame, split,
 * pass_quad, any texture / target create / update / destroy). citro3d re-emits a group's registers whenever its setter is called, even with the same value. */
#define SG_SKIP(field, key) (tot_sg_all++, (env_stcache && sg_valid && sg.field == (uint32_t)(key)) ? (tot_sg_skip++, 1) : (sg.field = (uint32_t)(key), 0))

static int mr_partial(const BkState *c) { return c->target == 0 && (c->scissor[0] != 0 || c->scissor[1] != 0 || c->scissor[2] < OUT_W || c->scissor[3] < OUT_H); }
static int mr_is_refl(const BkState *c) { return (c->family == BK_FAM_LIT || c->family == BK_FAM_PRESET) && mr_partial(c); }
static int mr_is_clear(const BkState *c) { return c->family == BK_FAM_2D && (c->color_mask & 0xF) == 0 && c->depth_write && c->depth_func == BK_DEPTH_ALWAYS && mr_partial(c); }
static void mr_count(int k, const char *what) { if (!(mr_n[k]++ % 50000)) plat_log("c3d: 6.31 mirror key %s: %llu draws changed so far\n", what, (unsigned long long)mr_n[k]); }

/* task 6.35: the flash quad = 2D, display, untextured, alpha blended (sa, 1-sa, add), depth write on, white, covering the picture */
static int f35_is_flash(uint32_t first, uint32_t nidx)
{
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    uint32_t i;
    if (cur.target != 0 || cur.tev != BK_TEV_VERTEX || cur.blend != BK_BLEND_ON || cur.blend_op != BK_OP_ADD || cur.blend_src != BK_BF_SRC_ALPHA || cur.blend_dst != BK_BF_ONE_MINUS_SRC_ALPHA || !cur.depth_write)
        return 0;
    if ((vtx_buf[idx_buf[first]].rgba & 0x00ffffffu) != 0x00ffffffu) return 0;
    for (i = first; i < first + nidx; i++) {
        const BkVertex *v = &vtx_buf[idx_buf[i]];
        if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
    }
    return x1 - x0 >= 300.0f && y1 - y0 >= 220.0f;
}

/* task 6.35 f35q: t = 1 - z (exact: z is k / 2^24), t' = 256 t up to t = 2^-17 (k <= 128: the game's layers k = 1, 2, 3, 11, 61..69 in the flash frames), then linear to (1, 1): monotone,
 * equal z stay equal, z = 0 stays 0, z moves down by at most 2^-9. Layers 256 apart (every other 2D layer of the bench session) keep their distance. */
static float f35_zmap(float z)
{
    float t = 1.0f - z, tp;
    if (t <= 0.0f) return z;
    tp = t <= 1.0f / 131072.0f ? 256.0f * t : 1.0f / 512.0f + (t - 1.0f / 131072.0f) * ((1.0f - 1.0f / 512.0f) / (1.0f - 1.0f / 131072.0f));
    return 1.0f - tp;
}

static void apply_state(void)
{
    BkState ov;
    const BkState *s = &cur;
    int want_tgt, paint = 0, f35p = 0;
    Tex *tx = 0;
    uint32_t tev;
    GPU_TEVSCALE as;
    GPU_CULLMODE cm;
    int tex_skip;
    int ox0, oy0, ox1, oy1;
    uint32_t tw, th;

    if (mr_any && mr_is_refl(&cur)) {                        /* task 6.31: one change to the reflection draws, the rest of the state is the game's */
        ov = cur; s = &ov;
        if (mr_scis) { ov.scissor[0] = 0; ov.scissor[1] = 0; ov.scissor[2] = OUT_W; ov.scissor[3] = OUT_H; mr_count(0, "mrscis"); }
        if (mr_cull == 1) { ov.cull = BK_CULL_NONE; mr_count(1, "mrcull=1"); }
        else if (mr_cull == 2 && (ov.cull == BK_CULL_CW || ov.cull == BK_CULL_CCW)) { ov.cull = ov.cull == BK_CULL_CW ? BK_CULL_CCW : BK_CULL_CW; mr_count(2, "mrcull=2"); }
        if (mr_z) { ov.depth_func = BK_DEPTH_ALWAYS; mr_count(3, "mrz"); }
        if (mr_dbg && mr_pass >= 0) {
            static const uint32_t col[4] = { 0xFF00FFFFu, 0xFFFFFF00u, 0xFF0000FFu, 0xFF00FF00u };
            if (mr_pass == 0) ov.cull = BK_CULL_NONE;
            else if (mr_pass == 1 && (ov.cull == BK_CULL_CW || ov.cull == BK_CULL_CCW)) ov.cull = ov.cull == BK_CULL_CW ? BK_CULL_CCW : BK_CULL_CW;
            if (mr_pass < 3) ov.depth_func = BK_DEPTH_ALWAYS;
            ov.depth_write = 0; ov.tev = BK_TEV_VERTEX; ov.texture = 0; ov.blend = BK_BLEND_OFF; ov.atest_func = BK_ATEST_ALWAYS; paint = 1; mr_paint_col = col[mr_pass];
        }
        if (mr_paint) { ov.tev = BK_TEV_VERTEX; ov.texture = 0; ov.blend = BK_BLEND_OFF; ov.atest_func = BK_ATEST_ALWAYS; paint = 1; mr_count(4, "mrpaint"); }
    }
    if (f35_any && s->family == BK_FAM_2D && (f35_z || f35_cur)) {       /* task 6.35 */
        if (s != &ov) { ov = *s; s = &ov; }
        if (f35_z || f35_cur == 1) ov.depth_func = BK_DEPTH_ALWAYS;
        if (f35_cur == 2) { ov.blend = BK_BLEND_OFF; ov.atest_func = BK_ATEST_ALWAYS; ov.tev = BK_TEV_VERTEX; ov.texture = 0; paint = 1; f35p = 1; }
    }
    want_tgt = s->target ? (int)s->target : 0;
    tev = s->tev;
    frame_start();
    if (dmp_fr && !dmp_pre && tev != BK_TEV_VERTEX && (s->texture == disp_th || s->texture == prev_th)) dmp_pre_buffers("before the first display / previous sampling draw of the frame");
    if (tev != BK_TEV_VERTEX && s->texture == disp_th && snap_dirty && !env_nobloom) {     /* a draw samples the picture drawn so far: copy it first (D-B) */
        if (env_copyonce && snapped_now) { pq_why = "display-sampling draw, a later copy of the frame -> snap2 (c3d_copyonce)"; pass_quad(snap2_rt, &proj_disp, &scene_tex, SCENE_W, SCENE_H); snap_cur = &snap2_tex; c_copy2_win++; }
        else { pq_why = snapped_now ? "display-sampling draw, a LATER copy of the frame overwrites snap" : "display-sampling draw, first copy of the frame -> snap"; pass_quad(snap_rt, &proj_disp, &scene_tex, SCENE_W, SCENE_H); snap_cur = &snap_tex; }
        snap_dirty = 0; snapped_now = 1; snap_frame = (uint32_t)tot_frames;
        c_copy_fr++; c_copy_win++;
        copy_fence(0);
    }
    if (want_tgt != bound_target) {
        C3D_RenderTarget *rt;
        if (want_tgt > MAXTG || (want_tgt && !G[want_tgt - 1].used)) { log_once(0x600, "draw into an unknown target, using the display", s->target); want_tgt = 0; }
        if (want_tgt == 0) { rt = disp; cur_proj = proj_disp; }
        else { rt = G[want_tgt - 1].rt; build_projection(&cur_proj, 1, G[want_tgt - 1].w, G[want_tgt - 1].h); }
        if (dmp_fr) dlog("dump:   bind target %d (%s), was %d\n", want_tgt, nm_rt(rt), bound_target);
        C3D_FrameDrawOn(rt);
        sg_valid = 0;                              /* C3D_FrameDrawOn sets the frame buffer and the viewport: reapply everything after a target change */
        proj_gen++;                                /* the projection is uploaded by the draw that owns the bound shader (2D uniform / 3D composite) */
        bound_target = want_tgt;
    }
    tw = want_tgt == 0 ? OUT_W : G[want_tgt - 1].w;
    th = want_tgt == 0 ? OUT_H : G[want_tgt - 1].h;

    /* scissor: target pixels */
    {
        uint32_t x0 = s->scissor[0], y0 = s->scissor[1], x1 = s->scissor[2], y1 = s->scissor[3];
        if (x1 > tw) x1 = tw;
        if (y1 > th) y1 = th;
        if (x0 > x1) x0 = x1;
        if (y0 > y1) y0 = y1;
        /* every target is upright (the scene is a 512x256 target, the picture at its top left); the PICA scissor y counts from the top of the image (NDC y = -1 side), measured in the emulator */
        ox0 = (int)x0; ox1 = (int)x1; oy0 = (int)y0; oy1 = (int)y1;
        tot_sg_all++;
        if (env_stcache && sg_valid && sg.scis[0] == x0 && sg.scis[1] == y0 && sg.scis[2] == x1 && sg.scis[3] == y1) tot_sg_skip++;
        else { sg.scis[0] = x0; sg.scis[1] = y0; sg.scis[2] = x1; sg.scis[3] = y1; C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)ox0, (u32)oy0, (u32)ox1, (u32)oy1); }
    }

    /* texture */
    skip_draw = 0; skip_kind = SK_NONE;
    /* Draws that sample the screen: the game reads the display buffer back as a CT32 1024x256 TBW 10 texture (docs/phase2/2.3-texture-cache.md). The core binds
     * bk_target_texture(0) (disp_th) when the pages match a DISPFB; otherwise the texture is converted from the stale GS memory model (the second case is
     * recognised by its key, bk_texture_tag: psm 0, tbw 10, 1024x256). Sampling the display target is not implemented (docs/phase3/3.3-pica-shaders.md 6):
     * these draws are skipped, ZERO_C3D_SCREENTEX=1 draws the stale ones (noise) for comparison. */
    tcmode = 0;
    if (tev != BK_TEV_VERTEX && s->texture && s->texture <= MAXTEX && s->texture != disp_th && s->texture != prev_th) {
        const uint32_t *tg = T[s->texture - 1].tag;
        if (tg[1] == 10 && tg[2] == 0 && tg[3] == 10 && tg[4] == 8 && !env_screentex) {
            skip_draw = 1; skip_kind = SK_STALE;
            log_once(0x781, "draw samples the display buffer through a stale GS memory texture: skipped (ZERO_C3D_SCREENTEX=0)", s->texture);
        }
    }
    if (tev != BK_TEV_VERTEX && (s->texture == disp_th || s->texture == prev_th)) {
        Tex *st = &T[s->texture - 1];
        if (s->texture == disp_th) {
            if (env_nobloom) { skip_draw = 1; skip_kind = SK_NOBLOOM; }       /* c3d_nobloom: no copy was taken either */
            else st->tex = *snap_cur;                                          /* snap_cur is snap_tex unless c3d_copyonce sent a later copy of the frame to snap2 */
        } else if (env_noprev) {
            skip_draw = 1; skip_kind = SK_NOPREV;                              /* c3d_noprev: the feedback draw is dropped */
        } else if (snapped_now) {
            skip_draw = 1; skip_kind = SK_SNAPPED;
            log_once(0x782, "draw samples the previous picture after this frame's picture copy was taken: skipped (BK_TARGET_PREV is the copy of the previous frame)", s->texture);
        } else if (snap_frame != (uint32_t)tot_frames - 1u) {
            skip_draw = 1; skip_kind = SK_NOCOPY;
            log_once(0x783, "draw samples the previous picture but the previous frame took no picture copy: skipped (BK_TARGET_PREV)", s->texture);
        } else
            st->tex = snap_tex;
        tcmode = 1;
    }
    if (tev != BK_TEV_VERTEX && s->texture && s->texture <= MAXTEX && T[s->texture - 1].used && T[s->texture - 1].snap) tcmode = 1;     /* task 8.4: a snapshot holds the picture in the top left of a 512x256 texture */
    if (tev != BK_TEV_VERTEX && !skip_draw) {
        if (s->texture && s->texture <= MAXTEX && T[s->texture - 1].used && T[s->texture - 1].has_data) tx = &T[s->texture - 1];
        else { log_once(0x700, "textured draw without a usable texture, drawn untextured", s->texture); tev = BK_TEV_VERTEX; }
    }
    as = (tx && (tx->fmt == BK_FMT_RGBA5551 || tcmode)) ? GPU_TEVSCALE_1 : GPU_TEVSCALE_2;       /* the display image holds the doubled scale alpha already */
    tex_skip = env_stcache && sg_valid && !tcmode && !(tx && tx->is_target) && sg.tx == (const void *)tx &&
               sg.tex_key == (((s->wrap_s == BK_WRAP_REPEAT || s->wrap_s == BK_WRAP_REGION_REPEAT) ? 1u : 0u) | ((s->wrap_t == BK_WRAP_REPEAT || s->wrap_t == BK_WRAP_REGION_REPEAT) ? 2u : 0u) |
                              (s->filter_mag ? 4u : 0u) | (s->filter_min ? 8u : 0u) | (tev << 4) | ((uint32_t)as << 8) | ((ramp_bound && !tx) ? 0x8000u : 0u));
    tot_sg_all++;
    if (tex_skip) tot_sg_skip++;
    else {
        sg.tx = tx;
        sg.tex_key = ((s->wrap_s == BK_WRAP_REPEAT || s->wrap_s == BK_WRAP_REGION_REPEAT) ? 1u : 0u) | ((s->wrap_t == BK_WRAP_REPEAT || s->wrap_t == BK_WRAP_REGION_REPEAT) ? 2u : 0u) |
                     (s->filter_mag ? 4u : 0u) | (s->filter_min ? 8u : 0u) | (tev << 4) | ((uint32_t)as << 8) | ((ramp_bound && !tx) ? 0x8000u : 0u);
    if (tx) {
        GPU_TEXTURE_WRAP_PARAM ws = s->wrap_s == BK_WRAP_REPEAT || s->wrap_s == BK_WRAP_REGION_REPEAT ? GPU_REPEAT : GPU_CLAMP_TO_EDGE;
        GPU_TEXTURE_WRAP_PARAM wt = s->wrap_t == BK_WRAP_REPEAT || s->wrap_t == BK_WRAP_REGION_REPEAT ? GPU_REPEAT : GPU_CLAMP_TO_EDGE;
        if (s->wrap_s >= BK_WRAP_REGION_CLAMP || s->wrap_t >= BK_WRAP_REGION_CLAMP)
            log_once(0x710 + s->wrap_s * 4 + s->wrap_t, "region wrap mode approximated by CLAMP/REPEAT (s*4+t)", s->wrap_s * 4 + s->wrap_t);
        C3D_TexSetFilter(&tx->tex, s->filter_mag ? GPU_LINEAR : GPU_NEAREST, s->filter_min ? GPU_LINEAR : GPU_NEAREST);
        C3D_TexSetWrap(&tx->tex, ws, wt);
        C3D_TexBind(0, &tx->tex);
    }
    if (ramp_bound && !tx) C3D_TexBind(0, &dummy_tex);       /* unit 1 is on: keep unit 0 enabled too (task 3.4 D-F) */
    /* TEV: modulate x2 on rgb; alpha x2 for RGBA8 textures (GS alpha 0x80 = 0.5), none for RGBA5551 (bit = 1.0), section 5.4 of 2.3 */
    switch (tev) {
    case BK_TEV_MODULATE:     set_env(GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_MODULATE, GPU_TEVSCALE_2, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_MODULATE, as); break;
    case BK_TEV_MODULATE_RGB: set_env(GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_MODULATE, GPU_TEVSCALE_2, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1); break;
    case BK_TEV_DECAL:        set_env(GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_REPLACE, as); break;
    case BK_TEV_DECAL_RGB:    set_env(GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1); break;
    default:
        if (tev != BK_TEV_VERTEX) log_once(0x720 + tev, "unknown TEV mode, drawn as VERTEX", tev);
        set_env(GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_REPLACE, GPU_TEVSCALE_1);
        break;
    }
    }

    /* blend: colour per the table; alpha channel always = source alpha (the display target keeps the doubled-scale alpha) */
    if (SG_SKIP(blend_key, (s->blend == BK_BLEND_ON && s->blend_op < 3 && s->blend_src < 8 && s->blend_dst < 8) ? (1u | (uint32_t)s->blend_op << 1 | (uint32_t)s->blend_src << 3 | (uint32_t)s->blend_dst << 6 | (uint32_t)s->blend_const << 9) : 0u)) {
    } else if (s->blend == BK_BLEND_ON && s->blend_op < 3 && s->blend_src < 8 && s->blend_dst < 8) {
        C3D_AlphaBlend(bo_map[s->blend_op], GPU_BLEND_ADD, bf_map[s->blend_src], bf_map[s->blend_dst], GPU_ONE, GPU_ZERO);
        C3D_BlendingColor((u32)s->blend_const << 24);
    } else {
        if (s->blend == BK_BLEND_ON) log_once(0x730, "invalid blend op/factor, blending off", s->blend_op * 100 + s->blend_src * 10 + s->blend_dst);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    }
    /* alpha test (post-TEV alpha, doubled scale) */
    if (SG_SKIP(atest_key, s->atest_func < 8 ? (0x100u | (uint32_t)s->atest_func << 16 | (uint32_t)s->atest_ref) : 0u)) {
    } else if (s->atest_func < 8) C3D_AlphaTest(s->atest_func != BK_ATEST_ALWAYS, atest_map[s->atest_func], s->atest_ref);
    else { log_once(0x740, "invalid alpha test function, off", s->atest_func); C3D_AlphaTest(false, GPU_ALWAYS, 0); }
    /* depth test is always enabled (GPU_ALWAYS = GS "test off" still writes depth) */
    {
        uint32_t wm = s->color_mask & 0xF;
        if (s->depth_write) wm |= GPU_WRITE_DEPTH;
        if (s->depth_func > 3) log_once(0x750, "invalid depth function, ALWAYS", s->depth_func);
        if (!SG_SKIP(depth_key, (wm << 8) | (s->depth_func < 4 ? s->depth_func : 9u)))
            C3D_DepthTest(true, s->depth_func < 4 ? dtest_map[s->depth_func] : GPU_ALWAYS, (GPU_WRITEMASK)wm);
    }
    /* cull (task 3.4, D-E; docs/phase3/3.4-backend-defects.md): BK_CULL_CW drops the triangles that are clockwise in output pixels (y down), i.e. whose cross product
     * (x1-x0)(y2-y0) - (x2-x0)(y1-y0) is > 0 there. The PICA culls in NDC with GPU_CULL_*_CCW meaning "the counter clockwise triangles (positive cross product in NDC) are front faces".
     * NDC (x, y) = P * (x_out, y_out) before the divide by w > 0, so the sign of the cross product changes with the sign of the determinant of the 2x2 block of P:
     * det > 0 (every target here: Mtx_Ortho, x -> x, y -> y): CW in output = CCW in NDC = front -> GPU_CULL_FRONT_CCW; det < 0 (the tilted screen projection of 2.4b / 3.3, which rotates
     * and mirrors): the sense is the other one, which is what the experiment of 3.3 found. ZERO_C3D_CULLFLIP=1 inverts for experiments. */
    if (s->family == BK_FAM_2D) {
        if (s->cull != BK_CULL_NONE) log_once(0x760 + s->cull, "cull mode requested in the 2D path, ignored", s->cull);
        cm = GPU_CULL_NONE;
    } else if (s->cull == BK_CULL_CW || s->cull == BK_CULL_CCW) {
        float det = cur_proj.r[0].x * cur_proj.r[1].y - cur_proj.r[0].y * cur_proj.r[1].x;
        int drop_ndc_ccw = ((s->cull == BK_CULL_CW) == (det > 0.0f)) != (env_cullflip != 0);
        cm = drop_ndc_ccw ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW;
    } else {
        if (s->cull != BK_CULL_NONE) log_once(0x770 + s->cull, "invalid cull mode, drawn double sided", s->cull);
        cm = GPU_CULL_NONE;
    }
    if (!SG_SKIP(cull_key, cm + 1u)) C3D_CullFace(cm);
    /* fog: TEV stage 1 interpolates between the stage 0 colour and the FOGCOL constant with the ramp texel of the vertex fog (unit 1); the shader of the
     * CASTER writes no fog, 2D neither. The constant is set by the 3D draw (it travels in the uniform block). */
    if (!SG_SKIP(fog_key, ((s->family == BK_FAM_LIT || s->family == BK_FAM_PRESET || s->family == BK_FAM_RECEIVER) && !env_nofog) ? 2u : 1u)) {
        C3D_TexEnv *e1 = C3D_GetTexEnv(1);
        C3D_TexEnvInit(e1);
        if ((s->family == BK_FAM_LIT || s->family == BK_FAM_PRESET || s->family == BK_FAM_RECEIVER) && !env_nofog) {
            C3D_TexEnvSrc(e1, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_TEXTURE1);
            C3D_TexEnvFunc(e1, C3D_RGB, GPU_INTERPOLATE);
            fog_applied = 0xffffffffu;
            if (!ramp_bound) { C3D_TexBind(1, &ramp); ramp_bound = 1; log_once(0xC00, "fog ramp bound to texture unit 1 (first fog draw)", 0); }
        }
    }
    if (env_unit1off && ramp_bound) C3D_TexBind(1, (s->family == BK_FAM_LIT || s->family == BK_FAM_PRESET || s->family == BK_FAM_RECEIVER) && !env_nofog ? &ramp : NULL);   /* c3d_unit1off: unit 1 only for the draws whose fog stage reads it */
    if (paint) {                                   /* task 6.31 mrpaint: constant colour, the next draw reapplies its own TEV */
        C3D_TexEnv *e0 = C3D_GetTexEnv(0);
        set_env(GPU_CONSTANT, GPU_CONSTANT, GPU_REPLACE, GPU_TEVSCALE_1, GPU_CONSTANT, GPU_CONSTANT, GPU_REPLACE, GPU_TEVSCALE_1);
        C3D_TexEnvColor(e0, f35p ? 0xFF0000FFu : mr_paint && !(mr_dbg && mr_pass >= 0) ? 0xFFFF00FFu : mr_paint_col);
        sg.tex_key = 0xffffffffu;
    }
    state_dirty = 0;
    sg_valid = 1;
}

/* ---------------------------------------------------------------- program binding, 3D uniforms, vertex buffers */
static void set_vbuf(const void *base, uint32_t byte_off, uint32_t stride, int nattr, u64 perm)
{
    uintptr_t p = (uintptr_t)base + byte_off, p8 = p & ~(uintptr_t)7;    /* the attribute buffer base is 8 byte aligned (GPUREG_ATTRIBBUFFERS_LOC >> 3) */
    C3D_BufInfo *bi = C3D_GetBufInfo();
    BufInfo_Init(bi);
    BufInfo_Add(bi, (const void *)p8, (ptrdiff_t)stride, nattr, perm);
    bi->buffers[0].offset += (u32)(p - p8);                              /* BufInfo_Add stored (p8 - linear heap base) */
}

static void bind_prog(int which)
{
    C3D_BindProgram(which == PROG_2D ? &prog : which == PROG_MAIN ? &prog_main : &prog_shadow);
    bound_prog = which;
    bound_fam = -1;
    buf_kind = 0;
    uni_prog_sent = PROG_NONE;
    proj2d_gen_sent = 0;
    tcmode_sent = -1;
    if (which == PROG_2D)
        C3D_SetAttrInfo(&ai_2d);
}

/* Task 6.16 (c3d_unifast): the block differs from the uploaded one only in the qwords of uni_acc. The clip rows (qwords 8..11 of the packed block) are recomputed only when one of their
 * inputs changed, the bool uniforms only when INFO or EXTRA changed; every other changed qword is compared with the citro3d copy and written exactly as the full path does. Qwords that did
 * not change are equal to the citro3d copy already (it holds the previous packed block), so the commands citro3d records are the ones of the full path. */
#define UB(i) (uni_acc[(i) >> 5] >> ((i) & 31) & 1u)
static void upload_uniforms_fast(uint32_t fam, int main_, int base, const int *ids)
{
    float P[4][4], rows[4][4];
    unsigned i, nq = main_ ? BK_UNI_MAIN_QW : BK_UNI_SHADOW_QW;
    const float (*q)[4] = main_ ? uni_blk.m.q : uni_blk.s.q;
    int clip = UB(VQ_WS) | UB(VQ_WS + 1) | UB(VQ_WS + 2) | UB(VQ_WS + 3) | (main_ ? (UB(VQ_LW) | UB(VQ_LW + 1) | UB(VQ_LW + 2) | UB(VQ_LW + 3) | UB(VQ_VIEW0) | UB(VQ_VIEW1) | UB(VQ_INFO))
                                                                             : (UB(VQ_SVIEW0) | UB(VQ_SVIEW1)));
    for (i = 0; i < nq; i++) {
        const C3D_FVec *m;
        if (!UB(i) || (i >= VQ_WS && i < VQ_WS + 4))
            continue;
        m = &C3D_FVUnif[GPU_VERTEX_SHADER][base + i];
        if (m->x != q[i][0] || m->y != q[i][1] || m->z != q[i][2] || m->w != q[i][3]) {
            C3D_FVec *w = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, base + (int)i, 1);
            w->x = q[i][0]; w->y = q[i][1]; w->z = q[i][2]; w->w = q[i][3];
            fr_uni_vec++;
        }
    }
    if (clip) {
        for (i = 0; i < 4; i++) { P[i][0] = cur_proj.r[i].x; P[i][1] = cur_proj.r[i].y; P[i][2] = cur_proj.r[i].z; P[i][3] = cur_proj.r[i].w; }
        if (main_) bk_c3d_clip_main(rows, &uni_blk.m, P); else bk_c3d_clip_shadow(rows, &uni_blk.s, P);
        for (i = 0; i < 4; i++) {
            const C3D_FVec *m = &C3D_FVUnif[GPU_VERTEX_SHADER][base + VQ_WS + (int)i];
            if (m->x != rows[i][0] || m->y != rows[i][1] || m->z != rows[i][2] || m->w != rows[i][3]) {
                C3D_FVec *w = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, base + VQ_WS + (int)i, 1);
                w->x = rows[i][0]; w->y = rows[i][1]; w->z = rows[i][2]; w->w = rows[i][3];
                fr_uni_vec++;
            }
        }
    }
    if (main_ && (UB(VQ_INFO) | UB(VQ_EXTRA))) {
        unsigned bl = bk_c3d_bools_main(&uni_blk.m, fam == BK_FAM_PRESET), b0;
        for (b0 = 0; b0 < 5; b0++) {
            bool v = (bl >> b0) & 1u;
            if (((C3D_BoolUnifs[GPU_VERTEX_SHADER] >> (ids[b0] - 0x68)) & 1u) != (unsigned)v)
                C3D_BoolUnifSet(GPU_VERTEX_SHADER, ids[b0], v);
        }
    }
}

static void upload_uniforms(uint32_t fam)
{
    float out[BK_UNI_MAIN_QW][4], P[4][4];
    unsigned bl, i, nq, bn, b0;
    int main_ = fam <= BK_FAM_PRESET, force = uni_prog_sent != bound_prog, base = main_ ? u_q_main : u_q_shadow;
    const int *ids = main_ ? ub_main : &ub_shadow;
    if (!force && uni_sent_gen == uni_gen && uni_sent_proj_gen == proj_gen && uni_fam_sent == (int)fam)
        return;
    if (env_unifast && !bk_c3d_mrfix && !force && uni_acc_ok && uni_sent_proj_gen == proj_gen && uni_fam_sent == (int)fam) {
        upload_uniforms_fast(fam, main_, base, ids);
        uni_acc[0] = uni_acc[1] = uni_acc[2] = 0;
        uni_sent_gen = uni_gen;
        return;
    }
    for (i = 0; i < 4; i++) { P[i][0] = cur_proj.r[i].x; P[i][1] = cur_proj.r[i].y; P[i][2] = cur_proj.r[i].z; P[i][3] = cur_proj.r[i].w; }
    if (main_) { bk_c3d_pack_main(out, &bl, &uni_blk.m, P, fam == BK_FAM_PRESET); nq = BK_UNI_MAIN_QW; bn = 5; }
    else { bk_c3d_pack_shadow(out, &bl, &uni_blk.s, P, fam == BK_FAM_RECEIVER); nq = BK_UNI_SHADOW_QW; bn = 1; }
    for (i = 0; i < nq; i++) {
        const C3D_FVec *m = &C3D_FVUnif[GPU_VERTEX_SHADER][base + i];
        if (force || m->x != out[i][0] || m->y != out[i][1] || m->z != out[i][2] || m->w != out[i][3]) {
            C3D_FVec *w = C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, base + (int)i, 1);
            w->x = out[i][0]; w->y = out[i][1]; w->z = out[i][2]; w->w = out[i][3];
            fr_uni_vec++;
        }
    }
    for (b0 = 0; b0 < bn; b0++) {
        bool v = (bl >> b0) & 1u;
        if (((C3D_BoolUnifs[GPU_VERTEX_SHADER] >> (ids[b0] - 0x68)) & 1u) != (unsigned)v || force)
            C3D_BoolUnifSet(GPU_VERTEX_SHADER, ids[b0], v);
    }
    uni_sent_gen = uni_gen; uni_sent_proj_gen = proj_gen; uni_prog_sent = bound_prog; uni_fam_sent = (int)fam;
    uni_acc[0] = uni_acc[1] = uni_acc[2] = 0; uni_acc_ok = 1;
}

/* Task 6.8 split: make the vertex / index data recorded so far visible to the GPU (the CPU flush of the whole linear heap at C3D_FrameEnd comes too late for a list that already runs), then queue
 * the commands recorded so far as one command list (C3D_FrameSplit; GX_CMDLIST_FLUSH: the GSP flushes the command list) and start the GX queue (citro3d keeps it stopped until C3D_FrameEnd). */
static void flush_new(void)
{
    if (max_vtx_used > fl_vtx) { GSPGPU_FlushDataCache(vtx_buf + fl_vtx, (max_vtx_used - fl_vtx) * sizeof(BkVertex)); fl_vtx = max_vtx_used; }
    if (max_idx_used > fl_idx) { GSPGPU_FlushDataCache(idx_buf + fl_idx, (max_idx_used - fl_idx) * sizeof(uint16_t)); fl_idx = max_idx_used; }
    if (max_vtx3_end > fl_vtx3) { GSPGPU_FlushDataCache(vtx3_buf + fl_vtx3, max_vtx3_end - fl_vtx3); fl_vtx3 = max_vtx3_end; }
}

static void maybe_split(void)
{
    gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
    if (!env_split || !frame_live || ++sp_since < (uint32_t)env_split || sp_count >= MAXSPLIT)
        return;
    if ((uint32_t)q->numEntries + 4u > q->maxEntries)       /* the queue holds maxEntries commands and gxCmdQueueAdd breaks when it is full: keep room for the last list and the transfers */
        return;
    flush_new();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    gxCmdQueueRun((gxCmdQueue_s *)__C3D_Context);
    sp_since = 0; sp_count++; tot_splits++; sp_queue_live = 1; sg_valid = 0;
}

/* task 8.7: counters of the display-sampling (kind 1) and BK_TARGET_PREV (kind 2) draws, and in a dumped frame one line per draw (2D: first / nidx index range; 3D: nvtx vertices at vbase + off) */
static void diag_draw(int is3d, uint32_t first, uint32_t nidx, uint32_t nvtx, const uint8_t *vbase, uint32_t vtx3_off, int drawn)
{
    int kind = 0;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    char what[96];
    uint32_t i;
    if (cur.tev != BK_TEV_VERTEX && cur.texture == disp_th) kind = 1;
    else if (cur.tev != BK_TEV_VERTEX && cur.texture == prev_th) kind = 2;
    if (kind == 1) { if (drawn) c_disp_drawn++; else c_disp_sk++; }
    else if (kind == 2) {
        if (drawn) { c_prev_drawn++; lp_seen = 1; lp_blend = (uint8_t)cur.blend; lp_op = cur.blend_op; lp_src = cur.blend_src; lp_dst = cur.blend_dst; lp_const = cur.blend_const; c_prev_last_frame = frame_no; }
        else c_prev_sk[skip_kind]++;
    }
    if (!dmp_fr) return;
    dmp_nd++;
    if (!cur.texture) snprintf(what, sizeof what, "none");
    else if (cur.texture == disp_th) snprintf(what, sizeof what, "DISPLAY, reads %s", nm_tex(snap_cur));
    else if (cur.texture == prev_th) snprintf(what, sizeof what, "PREVIOUS, reads snap");
    else if (cur.texture <= MAXTEX && T[cur.texture - 1].snap) snprintf(what, sizeof what, "snapshot slot %u", (unsigned)T[cur.texture - 1].snap - 1u);
    else if (cur.texture <= MAXTEX) snprintf(what, sizeof what, "game tex %u tbp0 %u tbw %u psm %u %u/%u", (unsigned)cur.texture, (unsigned)T[cur.texture - 1].tag[0], (unsigned)T[cur.texture - 1].tag[1], (unsigned)T[cur.texture - 1].tag[2], (unsigned)T[cur.texture - 1].tag[3], (unsigned)T[cur.texture - 1].tag[4]);
    else snprintf(what, sizeof what, "bad handle %u", (unsigned)cur.texture);
    if (!is3d) {
        for (i = first; i < first + nidx; i++) {
            const BkVertex *v = &vtx_buf[idx_buf[i]];
            x0 = v->x < x0 ? v->x : x0; x1 = v->x > x1 ? v->x : x1; y0 = v->y < y0 ? v->y : y0; y1 = v->y > y1 ? v->y : y1;
        }
    } else if (vbase) {
        uint32_t stride = bk_vtx3_stride(cur.family);
        for (i = 0; i < nvtx && stride; i++) {
            const float *ps = (const float *)(vbase + vtx3_off + i * stride);
            x0 = ps[0] < x0 ? ps[0] : x0; x1 = ps[0] > x1 ? ps[0] : x1; y0 = ps[1] < y0 ? ps[1] : y0; y1 = ps[1] > y1 ? ps[1] : y1;
        }
    }
    dlog("dump:  d%u %s%s tgt %d tex %u [%s] tev %u mask %x blend %u op%u s%u d%u c%u at %u/%u z %u/%u sc %u,%u,%u,%u tc %d ntri %u nvtx %u %s %.1f,%.1f..%.1f,%.1f pgen %u/%u ugen %u sd %d sn %d sf %u tf %llu -> %s%s%s\n",
         (unsigned)dmp_nd, is3d ? "3D fam " : "2D", is3d ? (cur.family == BK_FAM_LIT ? "lit" : cur.family == BK_FAM_PRESET ? "preset" : cur.family == BK_FAM_CASTER ? "caster" : "recv") : "", bound_target, (unsigned)cur.texture, what, (unsigned)cur.tev, (unsigned)cur.color_mask,
         (unsigned)cur.blend, (unsigned)cur.blend_op, (unsigned)cur.blend_src, (unsigned)cur.blend_dst, (unsigned)cur.blend_const, (unsigned)cur.atest_func, (unsigned)cur.atest_ref, (unsigned)cur.depth_func, (unsigned)cur.depth_write,
         (unsigned)cur.scissor[0], (unsigned)cur.scissor[1], (unsigned)cur.scissor[2], (unsigned)cur.scissor[3], tcmode, (unsigned)(nidx / 3), (unsigned)(is3d ? nvtx : nidx), is3d ? "model-box" : "box", x0, y0, x1, y1,
         (unsigned)proj_gen, (unsigned)proj2d_gen_sent, (unsigned)uni_gen, snap_dirty, snapped_now, (unsigned)snap_frame, (unsigned long long)tot_frames, drawn ? "DRAWN" : "SKIPPED", drawn ? "" : ": ", drawn ? "" : sk_name[skip_kind]);
    if (is3d && cur.family != BK_FAM_CASTER) {
        const float (*q)[4] = cur.family <= BK_FAM_PRESET ? uni_blk.m.q : uni_blk.s.q;
        dlog("dump:     fog {%.0f %.0f %.1f %.1f} fogcol %.0f,%.0f,%.0f unit1 %s\n", q[VQ_FOG][0], q[VQ_FOG][1], q[VQ_FOG][2], q[VQ_FOG][3], q[VQ_FOGCOL][0], q[VQ_FOGCOL][1], q[VQ_FOGCOL][2], ramp_bound ? "bound" : "unbound");
    }
}

void bk_draw(uint32_t first, uint32_t nidx)
{
    uint32_t i;
    BK_ENTER();
    if (!in_frame || !cur_valid || nidx == 0 || (env_min && env_min != 4) || (env_skiptgt && cur.target)) { BK_LEAVE(); return; }
    if (cur.family != BK_FAM_2D) { log_once(0x800, "bk_draw with a 3D family state, skipped", cur.family); BK_LEAVE(); return; }
    if (first + nidx > IDX_CAP) { log_once(0x801, "bk_draw beyond the index buffer, skipped", first + nidx); BK_LEAVE(); return; }
    HS(first); HS(nidx);
    if (mr_clear && mr_is_clear(&cur)) { mr_count(5, "mrclear"); BK_LEAVE(); return; }      /* task 6.31: the window depth clear of MirrorDraw is dropped */
    if (f35_flash) {                                 /* task 6.35: the state of the flash quad differs from the same state of another draw */
        int m = f35_is_flash(first, nidx) ? f35_flash : 0;
        if (m != f35_cur) { f35_cur = m; state_dirty = 1; }
    }
    if (state_dirty) apply_state();
    if (skip_draw) {
        diag_draw(0, first, nidx, 0, 0, 0, 0);
        if (draw_log) {
            const BkVertex *v0 = &vtx_buf[idx_buf[first]], *v1 = &vtx_buf[idx_buf[first + nidx - 1]];
            const uint32_t *tg = T[cur.texture - 1].tag;
            plat_log("c3d: draw SKIPPED tex %u (tbp0 %u tbw %u psm %u tw %u th %u) tev %u blend %u/%u/%u/%u c%u z %u/%u flt %u%u tris %u v0 %.1f,%.1f uv %.4f,%.4f v%u %.1f,%.1f uv %.4f,%.4f col %08x\n", (unsigned)cur.texture, (unsigned)tg[0], (unsigned)tg[1], (unsigned)tg[2],
                     (unsigned)tg[3], (unsigned)tg[4], (unsigned)cur.tev, (unsigned)cur.blend, (unsigned)cur.blend_op, (unsigned)cur.blend_src, (unsigned)cur.blend_dst, (unsigned)cur.blend_const, (unsigned)cur.depth_func, (unsigned)cur.depth_write,
                     (unsigned)cur.filter_min, (unsigned)cur.filter_mag, (unsigned)(nidx / 3), v0->x, v0->y, v0->u, v0->v, (unsigned)(nidx - 1), v1->x, v1->y, v1->u, v1->v, (unsigned)v0->rgba);
        }
        BK_LEAVE(); return;
    }
    /* Film grain: the room's last pass (three full-screen sprites, texture 128x128 CT8) arrives with ALPHA_1 = 0x48 (additive) now that SetEffects reads its u_char
     * arguments right (docs/phase4/grain-alpha-bug.md), so it is drawn by default. ZERO_C3D_GRAIN=0 (run.txt c3d_grain=0) skips full-screen, depth-less, additive
     * textured draws after 3D content, for comparison pictures. */
    if (fr_draws3d && !env_grain && cur.target == 0 && cur.blend == BK_BLEND_ON && cur.blend_op == BK_OP_ADD && cur.blend_src == BK_BF_SRC_ALPHA && cur.blend_dst == BK_BF_ONE &&
        cur.depth_func == BK_DEPTH_ALWAYS && cur.tev == BK_TEV_MODULATE && nidx <= 24) {
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
        for (i = first; i < first + nidx; i++) {
            const BkVertex *v = &vtx_buf[idx_buf[i]];
            if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
        }
        if (x1 - x0 >= 300.0f && y1 - y0 >= 220.0f) { log_once(0x790, "full-screen additive draw after 3D skipped (film grain, ZERO_C3D_GRAIN=0)", cur.texture); if (dmp_fr) dlog("dump:  d%u 2D tex %u skipped by the film grain rule\n", (unsigned)++dmp_nd, (unsigned)cur.texture); BK_LEAVE(); return; }
    }
    if (bound_prog != PROG_2D) bind_prog(PROG_2D);
    if (proj2d_gen_sent != proj_gen) { C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, u_proj, &cur_proj); proj2d_gen_sent = proj_gen; }
    if (tcmode_sent != tcmode && u_tca >= 0) {
        /* picture u,v (x/640, y/224 of the field = x_out/320, y_out/240) to the 512x256 scene texture holding the picture at its top left */
        if (tcmode) {
            C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tca, (float)OUT_W / SCENE_W, 0.0f, 0.0f, 0.0f);
            C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tcb, 0.0f, (float)OUT_H / SCENE_H, 0.0f, 0.0f);
        } else {
            C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tca, 1.0f, 0.0f, 0.0f, 0.0f);
            C3D_FVUnifSet(GPU_VERTEX_SHADER, u_tcb, 0.0f, 1.0f, 0.0f, 0.0f);
        }
        tcmode_sent = tcmode;
    }
    if (buf_kind != 1) { set_vbuf(vtx_buf, 0, sizeof(BkVertex), 3, 0x210); buf_kind = 1; }
    for (i = first; i < first + nidx; i++)
        if ((uint32_t)idx_buf[i] >= max_vtx_used) max_vtx_used = (uint32_t)idx_buf[i] + 1;
    if (first + nidx > max_idx_used) max_idx_used = first + nidx;
    if (draw_log) {                          /* ZERO_C3D_DRAWLOG=1: every draw of the captured frames */
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
        for (i = first; i < first + nidx; i++) {
            const BkVertex *v = &vtx_buf[idx_buf[i]];
            if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
            if (v->z < z0) z0 = v->z; if (v->z > z1) z1 = v->z;
        }
        plat_log("c3d: draw tgt %u tex %u (tbp0 %u tbw %u psm %u tw %u th %u) fmt %d tev %u mask %x blend %u/%u/%u/%u c%u z %u/%u at %u/%u sc %u,%u,%u,%u wrap %u%u flt %u%u  tris %u box %.1f,%.1f..%.1f,%.1f col %08x\n",
                 (unsigned)cur.target, (unsigned)cur.texture,
                 cur.texture && cur.texture <= MAXTEX ? T[cur.texture - 1].tag[0] : 0, cur.texture && cur.texture <= MAXTEX ? T[cur.texture - 1].tag[1] : 0,
                 cur.texture && cur.texture <= MAXTEX ? T[cur.texture - 1].tag[2] : 0, cur.texture && cur.texture <= MAXTEX ? T[cur.texture - 1].tag[3] : 0,
                 cur.texture && cur.texture <= MAXTEX ? T[cur.texture - 1].tag[4] : 0, cur.texture && cur.texture <= MAXTEX ? (int)T[cur.texture - 1].fmt : -1, (unsigned)cur.tev, (unsigned)cur.color_mask,
                 (unsigned)cur.blend, (unsigned)cur.blend_op, (unsigned)cur.blend_src, (unsigned)cur.blend_dst, (unsigned)cur.blend_const,
                 (unsigned)cur.depth_func, (unsigned)cur.depth_write, (unsigned)cur.atest_func, (unsigned)cur.atest_ref,
                 (unsigned)cur.scissor[0], (unsigned)cur.scissor[1], (unsigned)cur.scissor[2], (unsigned)cur.scissor[3], (unsigned)cur.wrap_s, (unsigned)cur.wrap_t,
                 (unsigned)cur.filter_min, (unsigned)cur.filter_mag, (unsigned)(nidx / 3), x0, y0, x1, y1, (unsigned)vtx_buf[idx_buf[first]].rgba);
        /* task 6.35: what the draw samples, its vertex z (as the core hands it, k / 2^24) and the depth the backend's matrix makes of it: 24 bit word (0.9998 z + 0.0001) * (2^24 - 1) */
        plat_log("c3d:   src %s z %.9f..%.9f depth24 %06x..%06x clip z %.7f..%.7f w 1\n", cur.tev == BK_TEV_VERTEX ? "colour" : cur.texture == disp_th ? "DISPLAY" : cur.texture == prev_th ? "PREVIOUS" : "texture",
                 z0, z1, (unsigned)((0.9998f * z0 + 0.0001f) * 16777215.0f + 0.5f), (unsigned)((0.9998f * z1 + 0.0001f) * 16777215.0f + 0.5f), -(0.9998f * z0 + 0.0001f), -(0.9998f * z1 + 0.0001f));
    }
    if (f35_q) {                             /* task 6.35: remap the z of the vertices of this draw once per frame */
        for (i = first; i < first + nidx; i++) {
            uint32_t k = idx_buf[i];
            if (!(f35_done[k >> 5] & (1u << (k & 31)))) { f35_done[k >> 5] |= 1u << (k & 31); vtx_buf[k].z = f35_zmap(vtx_buf[k].z); }
        }
    }
    diag_draw(0, first, nidx, 0, 0, 0, 1);
    C3D_DrawElements(GPU_TRIANGLES, (int)nidx, C3D_UNSIGNED_SHORT, idx_buf + first);
    if (bound_target == 0) snap_dirty = 1;
    fr_draws++; fr_tris += nidx / 3;
    maybe_split();
    BK_LEAVE();
}

/* Block compare of bk_set_uniforms (task 6.8): newlib's memcmp falls back to bytes (about 6 instructions each) when a pointer is not 4 byte aligned; this reads words, 8 per step. */
static int blk_differs(const void *x, const void *y, uint32_t n)
{
    const uint32_t *a = x, *b = y;
    uint32_t i = 0, nw = n / 4;
    if (((uintptr_t)x | (uintptr_t)y | n) & 3u)
        return memcmp(x, y, n) != 0;
    for (; i + 8 <= nw; i += 8)
        if ((a[i] ^ b[i]) | (a[i + 1] ^ b[i + 1]) | (a[i + 2] ^ b[i + 2]) | (a[i + 3] ^ b[i + 3]) | (a[i + 4] ^ b[i + 4]) | (a[i + 5] ^ b[i + 5]) | (a[i + 6] ^ b[i + 6]) | (a[i + 7] ^ b[i + 7]))
            return 1;
    for (; i < nw; i++)
        if (a[i] != b[i])
            return 1;
    return 0;
}

/* c3d_unifast: compare and copy the block one qword at a time, recording which qwords changed (word aligned blocks; a block of another size than the last one changes all) */
#if defined(__arm__) && !defined(__thumb__)
/* 32 qwords: per qword one LDM per side, four xors, a conditional STM of the new qword and a conditional bit in the mask: 14 instructions without a branch */
static inline uint32_t blk_diff_copy32(uint32_t *dst, const uint32_t *src)
{
    uint32_t m = 0, bit = 1;
    __asm__ volatile(".rept 32\n\tldmia %2!, {r2-r5}\n\tldmia %1, {r6-r9}\n\teor r6, r6, r2\n\teor r7, r7, r3\n\teor r8, r8, r4\n\teor r9, r9, r5\n\torr r6, r6, r7\n\torr r8, r8, r9\n\torrs r6, r6, r8\n\tstmne %1, {r2-r5}\n\torrne %0, %0, %3\n\tadd %1, %1, #16\n\tmov %3, %3, lsl #1\n\t.endr"
                     : "+r"(m), "+r"(dst), "+r"(src), "+r"(bit) : : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "cc", "memory");
    return m;
}
#endif

static int blk_diff_copy(uint32_t *restrict dst, const uint32_t *restrict src, uint32_t nq)
{
    uint32_t i = 0, w, any = 0;
    for (w = 0; w < 3 && i < nq; w++) {
        uint32_t m = 0, b;
#if defined(__arm__) && !defined(__thumb__)
        if (i + 32 <= nq) {
            m = blk_diff_copy32(dst, src);
            dst += 128; src += 128; i += 32;
            uni_acc[w] |= m; any |= m;
            continue;
        }
#endif
        for (b = 0; b < 32 && i < nq; b++, i++) {
            uint32_t a0 = src[0], a1 = src[1], a2 = src[2], a3 = src[3];
            if (((a0 ^ dst[0]) | (a1 ^ dst[1]) | (a2 ^ dst[2]) | (a3 ^ dst[3])) != 0) {
                dst[0] = a0; dst[1] = a1; dst[2] = a2; dst[3] = a3;
                m |= 1u << b;
            }
            dst += 4; src += 4;
        }
        uni_acc[w] |= m; any |= m;
    }
    return (int)any;
}

void bk_set_uniforms(const void *block, uint32_t nbytes)
{
    BK_ENTER();
    fr_unif3d++;
    if (!block || nbytes > sizeof uni_blk || (nbytes != sizeof(BkUniMain) && nbytes != sizeof(BkUniShadow))) {
        log_once(0x900, "bk_set_uniforms: unexpected block size, ignored", nbytes);
        uni_bytes = 0; uni_acc_ok = 0;
    } else if (env_unifast && nbytes == uni_bytes && !((uintptr_t)block & 3u)) {
        tot_blk_all++;
        if (blk_diff_copy((uint32_t *)&uni_blk, (const uint32_t *)block, nbytes / 16u)) {
            if (env_hash) hmix(&h_s, block, nbytes);
            uni_gen++;
        } else
            tot_blk_same++;                  /* identical to the block of the previous call: nothing to pack or upload */
    } else if (nbytes != uni_bytes || blk_differs(&uni_blk, block, nbytes)) {
        wcopy(&uni_blk, block, nbytes);
        if (env_hash) hmix(&h_s, block, nbytes);
        if (nbytes != uni_bytes) uni_acc_ok = 0;
        uni_acc[0] = uni_acc[1] = uni_acc[2] = ~0u;
        uni_bytes = nbytes;
        uni_gen++;
        tot_blk_all++;
    } else {
        tot_blk_all++; tot_blk_same++;       /* identical to the block of the previous call: nothing to pack or upload */
    }
    BK_LEAVE();
}

/* One 3D draw. Frame buffer draws (pers = 0): vertices vtx3_buf + vtx3_off, indices idx_buf + first. Persistent mesh draws (pers = 1, task 6.4): vbase is the mesh,
 * ixp its index array + first; nothing is added to the per-frame flush ranges (the mesh was flushed once when it was created). */
static void draw3d_impl(const uint8_t *vbase, uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx, const uint16_t *ixp, int pers)
{
    uint32_t fam, stride, fc;
    BK_ENTER();
    fam = cur.family;
    stride = bk_vtx3_stride(fam);
    if (!in_frame || !cur_valid || nidx == 0 || (env_min && env_min != 4) || (env_skiptgt && cur.target) || (env_maxd3 && fr_draws3d >= (uint32_t)env_maxd3)) { BK_LEAVE(); return; }
    if (stride && !((env_fams >> fam) & 1u)) { BK_LEAVE(); return; }
    if (!stride) { log_once(0x901, "bk_draw3d with a 2D or unknown family state, skipped", fam); BK_LEAVE(); return; }
    if (uni_bytes != (fam <= BK_FAM_PRESET ? sizeof(BkUniMain) : sizeof(BkUniShadow))) { log_once(0x902, "bk_draw3d without a uniform block of the family, skipped", fam); BK_LEAVE(); return; }
    if (!pers && (first + nidx > IDX_CAP || vtx3_off + nvtx * stride > VTX3_CAP)) { log_once(0x903, "bk_draw3d beyond the index or vertex buffer, skipped", first + nidx); BK_LEAVE(); return; }
    HS(first); HS(nidx); HS(vtx3_off); HS(nvtx); HS(pers);
    if (state_dirty) apply_state();
    if (skip_draw) { diag_draw(1, first, nidx, nvtx, vbase, vtx3_off, 0); BK_LEAVE(); return; }
    {
        int pg = fam <= BK_FAM_PRESET ? PROG_MAIN : PROG_SHADOW;
        if (bound_prog != pg) bind_prog(pg);
    }
    if (bound_fam != (int)fam) { C3D_SetAttrInfo(&ai_3d[fam]); bound_fam = (int)fam; }
    upload_uniforms(fam);
    if (fam != BK_FAM_CASTER) {                            /* GS FOGCOL for the fog stage */
        const float *fcq = fam <= BK_FAM_PRESET ? uni_blk.m.q[VQ_FOGCOL] : uni_blk.s.q[VQ_FOGCOL];
        fc = 0xff000000u | (uint32_t)fcq[0] | ((uint32_t)fcq[1] << 8) | ((uint32_t)fcq[2] << 16);
        if (fc != fog_applied) { C3D_TexEnvColor(C3D_GetTexEnv(1), fc); fog_applied = fc; }
    }
    set_vbuf(vbase, vtx3_off, stride, fam == BK_FAM_PRESET ? 4 : fam == BK_FAM_LIT ? 3 : fam == BK_FAM_CASTER ? 2 : 1,
             fam == BK_FAM_PRESET ? 0x3210 : fam == BK_FAM_LIT ? 0x210 : fam == BK_FAM_CASTER ? 0x10 : 0x0);
    buf_kind = 2;
    if (!pers) {
        if (vtx3_off + nvtx * stride > max_vtx3_end) max_vtx3_end = vtx3_off + nvtx * stride;
        if (first + nidx > max_idx_used) max_idx_used = first + nidx;
    }
    if (draw_log) {                          /* ZERO_C3D_DRAWLOG=1: family, size and the main uniforms of every 3D draw of the captured frames */
        const float (*q)[4] = fam <= BK_FAM_PRESET ? uni_blk.m.q : uni_blk.s.q;
        plat_log("c3d: draw3d fam %u tex %u (tbp0 %u tbw %u psm %u tw %u th %u tgt %u) tev %u blend %u/%u/%u/%u z %u/%u cull %u tris %u nvtx %u fog {%.0f %.0f %.1f %.1f} fogcol %.0f,%.0f,%.0f amb %.0f,%.0f,%.0f alpha %.0f\n",
                 (unsigned)fam, (unsigned)cur.texture, cur.texture ? T[cur.texture - 1].tag[0] : 0, cur.texture ? T[cur.texture - 1].tag[1] : 0, cur.texture ? T[cur.texture - 1].tag[2] : 0,
                 cur.texture ? T[cur.texture - 1].tag[3] : 0, cur.texture ? T[cur.texture - 1].tag[4] : 0, cur.texture ? (unsigned)T[cur.texture - 1].is_target : 0,
                 (unsigned)cur.tev, (unsigned)cur.blend, (unsigned)cur.blend_op, (unsigned)cur.blend_src, (unsigned)cur.blend_dst,
                 (unsigned)cur.depth_func, (unsigned)cur.depth_write, (unsigned)cur.cull, (unsigned)(nidx / 3), (unsigned)nvtx, q[VQ_FOG][0], q[VQ_FOG][1], q[VQ_FOG][2], q[VQ_FOG][3],
                 q[VQ_FOGCOL][0], q[VQ_FOGCOL][1], q[VQ_FOGCOL][2], fam <= BK_FAM_PRESET ? q[VQ_AMB][0] : 0.0f, fam <= BK_FAM_PRESET ? q[VQ_AMB][1] : 0.0f,
                 fam <= BK_FAM_PRESET ? q[VQ_AMB][2] : 0.0f, fam <= BK_FAM_PRESET ? q[VQ_PDIF][3] : q[VQ_CASTCOL][3]);
    }
    if (draw_log && fam >= BK_FAM_CASTER && nvtx) {
        const float (*q)[4] = uni_blk.s.q;
        plat_log("c3d:   bt %u sc %u,%u,%u,%u shadow wrap %u/%u region %u,%u,%u,%u filt %u/%u atest %u/%u fam %u castcol %.0f,%.0f,%.0f,%.0f shcol %.0f,%.0f,%.0f,%.0f lip0 %.4f,%.4f,%.4f,%.4f lip3 %.4f,%.4f,%.4f,%.4f\n", (unsigned)cur.target, (unsigned)cur.scissor[0], (unsigned)cur.scissor[1], (unsigned)cur.scissor[2], (unsigned)cur.scissor[3], (unsigned)cur.wrap_s, (unsigned)cur.wrap_t, (unsigned)cur.wrap_region[0], (unsigned)cur.wrap_region[1], (unsigned)cur.wrap_region[2], (unsigned)cur.wrap_region[3], (unsigned)cur.filter_min, (unsigned)cur.filter_mag, (unsigned)cur.atest_func, (unsigned)cur.atest_ref, (unsigned)fam, q[VQ_CASTCOL][0], q[VQ_CASTCOL][1], q[VQ_CASTCOL][2], q[VQ_CASTCOL][3],
                 q[VQ_SHCOL][0], q[VQ_SHCOL][1], q[VQ_SHCOL][2], q[VQ_SHCOL][3], q[VQ_LIP][0], q[VQ_LIP][1], q[VQ_LIP][2], q[VQ_LIP][3], q[VQ_LIP + 3][0], q[VQ_LIP + 3][1], q[VQ_LIP + 3][2], q[VQ_LIP + 3][3]);
    }
    if (draw_log && fam >= BK_FAM_CASTER && nvtx) {         /* clip space of the first vertices (task 3.4 diagnostics) */
        float out[BK_UNI_SHADOW_QW][4], P[4][4];
        unsigned bl, k, r;
        for (r = 0; r < 4; r++) { P[r][0] = cur_proj.r[r].x; P[r][1] = cur_proj.r[r].y; P[r][2] = cur_proj.r[r].z; P[r][3] = cur_proj.r[r].w; }
        bk_c3d_pack_shadow(out, &bl, &uni_blk.s, P, 0);
        plat_log("c3d:   view0 %.1f,%.1f,%.1f,%.1f view1 %.6f,%.6f,%.3e,%.1f\n", uni_blk.s.q[VQ_SVIEW0][0], uni_blk.s.q[VQ_SVIEW0][1], uni_blk.s.q[VQ_SVIEW0][2], uni_blk.s.q[VQ_SVIEW0][3],
                 uni_blk.s.q[VQ_SVIEW1][0], uni_blk.s.q[VQ_SVIEW1][1], uni_blk.s.q[VQ_SVIEW1][2], uni_blk.s.q[VQ_SVIEW1][3]);
        for (k = 0; k < nvtx && k < 3; k++) {
            const float *ps = (const float *)(vbase + vtx3_off + k * stride), c[4];
            for (r = 0; r < 4; r++) ((float *)c)[r] = out[8 + r][0] * ps[0] + out[8 + r][1] * ps[1] + out[8 + r][2] * ps[2] + out[8 + r][3];
            plat_log("c3d:   v%u pos %.1f,%.1f,%.1f clip %.4f,%.4f,%.4f,%.4f ndc %.3f,%.3f z/w %.4f\n", k, ps[0], ps[1], ps[2], c[0], c[1], c[2], c[3], c[0] / c[3], c[1] / c[3], c[2] / c[3]);
        }
    }
    if (draw_log && fam == BK_FAM_LIT && nvtx) {
        const BkVtxLit *v = (const BkVtxLit *)(vbase + vtx3_off);
        const float (*q)[4] = uni_blk.m.q;
        plat_log("c3d:   lit v0 pos %.1f,%.1f,%.1f nrm %.2f,%.2f,%.2f st %.3f,%.3f L %.2f,%.2f,%.2f/%.2f,%.2f,%.2f/%.2f,%.2f,%.2f H0 %.2f,%.2f,%.2f pdif %.0f,%.0f,%.0f/%.0f,%.0f,%.0f/%.0f,%.0f,%.0f pspc0 %.0f,%.0f,%.0f amb %.0f,%.0f,%.0f lw %.2f,%.2f,%.2f info %.0f,%.0f,%.0f extra %.0f,%.0f\n",
                 v->pos[0], v->pos[1], v->pos[2], v->nrm[0], v->nrm[1], v->nrm[2], v->st[0], v->st[1],
                 q[VQ_LDIR][0], q[VQ_LDIR + 1][0], q[VQ_LDIR + 2][0], q[VQ_LDIR][1], q[VQ_LDIR + 1][1], q[VQ_LDIR + 2][1], q[VQ_LDIR][2], q[VQ_LDIR + 1][2], q[VQ_LDIR + 2][2],
                 q[VQ_LHALF][0], q[VQ_LHALF + 1][0], q[VQ_LHALF + 2][0], q[VQ_PDIF][0], q[VQ_PDIF][1], q[VQ_PDIF][2], q[VQ_PDIF + 1][0], q[VQ_PDIF + 1][1], q[VQ_PDIF + 1][2],
                 q[VQ_PDIF + 2][0], q[VQ_PDIF + 2][1], q[VQ_PDIF + 2][2], q[VQ_PSPC][0], q[VQ_PSPC][1], q[VQ_PSPC][2], q[VQ_AMB][0], q[VQ_AMB][1], q[VQ_AMB][2],
                 q[VQ_LW][0], q[VQ_LW][1], q[VQ_LW][2], q[VQ_INFO][0], q[VQ_INFO][1], q[VQ_INFO][2], q[VQ_EXTRA][1], q[VQ_EXTRA][2]);
    }
    if (draw_log && fam == BK_FAM_PRESET && nvtx) {
        const BkVtxPreset *v = (const BkVtxPreset *)(vbase + vtx3_off), *w = v + nvtx / 2;
        plat_log("c3d:   v0 pos %.1f,%.1f,%.1f nrm %.2f,%.2f,%.2f st %.3f,%.3f baked %.1f,%.1f,%.1f | v%u baked %.1f,%.1f,%.1f\n", v->pos[0], v->pos[1], v->pos[2], v->nrm[0], v->nrm[1], v->nrm[2],
                 v->st[0], v->st[1], v->baked[0], v->baked[1], v->baked[2], (unsigned)(nvtx / 2), w->baked[0], w->baked[1], w->baked[2]);
    }
    diag_draw(1, first, nidx, nvtx, vbase, vtx3_off, 1);
    if (mr_dbg && mr_is_refl(&cur)) {                       /* task 6.32 mrdbg: four flat-colour passes */
        int p;
        for (p = 0; p < 4; p++) {
            mr_pass = p; state_dirty = 1; apply_state();
            if (fam != BK_FAM_CASTER) {
                const float *fq = uni_blk.m.q[VQ_FOGCOL];
                uint32_t fcc = 0xff000000u | (uint32_t)fq[0] | ((uint32_t)fq[1] << 8) | ((uint32_t)fq[2] << 16);
                C3D_TexEnvColor(C3D_GetTexEnv(1), fcc); fog_applied = fcc;
            }
            C3D_DrawElements(GPU_TRIANGLES, (int)nidx, C3D_UNSIGNED_SHORT, ixp);
        }
        mr_pass = -1; state_dirty = 1; mr_count(6, "mrdbg");
    } else
    C3D_DrawElements(GPU_TRIANGLES, (int)nidx, C3D_UNSIGNED_SHORT, ixp);
    if (bound_target == 0) snap_dirty = 1;
    fr_draws3d++; fr_tris3d += nidx / 3;
    maybe_split();
    BK_LEAVE();
}

void bk_draw3d(uint32_t first, uint32_t nidx, uint32_t vtx3_off, uint32_t nvtx)
{
    draw3d_impl(vtx3_buf, first, nidx, vtx3_off, nvtx, idx_buf + first, 0);
}

/* ---- persistent meshes (task 6.4): vertices then indices in one linear allocation, flushed once at creation, freed two presented frames after bk_mesh_destroy ---- */
#define MAXMESH 2048u
static struct { uint8_t *mem; uint32_t nvtx, nidx, vbytes, bytes; uint8_t used; } meshes[MAXMESH];
static struct { void *mem; uint32_t due; } mesh_pend[MAXMESH];
static uint32_t n_pend, mesh_live_bytes, mesh_peak_bytes, mesh_nlive;
static void mesh_free(void *p) { if (!upp_free(&mesh_pool, p)) linearFree(p); }
static void mesh_reap(int all)
{
    uint32_t i, k = 0;
    for (i = 0; i < n_pend; i++) {
        if (all || mesh_pend[i].due <= (uint32_t)tot_frames) mesh_free(mesh_pend[i].mem);
        else mesh_pend[k++] = mesh_pend[i];
    }
    n_pend = k;
}

static void mesh_shutdown(void)
{
    uint32_t i;
    plat_log("c3d: persistent meshes: %u live, peak %u KiB linear memory\n", (unsigned)mesh_nlive, (unsigned)(mesh_peak_bytes / 1024));
    mesh_reap(1);
    for (i = 1; i < MAXMESH; i++)
        if (meshes[i].used) { mesh_free(meshes[i].mem); memset(&meshes[i], 0, sizeof meshes[i]); }
    if (mesh_arena) {
        unsigned v[5];
        upp_state(&mesh_pool, v);
        plat_log("c3d: mesh arena (task 6.84): %u KiB, peak live %u KiB, %u meshes fell back to the linear heap\n", v[0], v[2], v[4]);
        linearFree(mesh_arena); mesh_arena = 0;
    }
}

BkMesh bk_mesh_create(uint32_t family, const void *vtx, uint32_t nvtx, const uint16_t *idx, uint32_t nidx)
{
    uint32_t i, vb = nvtx * bk_vtx3_stride(family), bytes = vb + nidx * 2u;
    uint8_t *mem;
    BK_ENTER();
    mesh_reap(0);
    if (!vb || !nidx || env_nomesh) { BK_LEAVE(); return 0; }
    for (i = 1; i < MAXMESH && meshes[i].used; i++) ;
    mem = i < MAXMESH ? (uint8_t *)upp_alloc(&mesh_pool, bytes) : 0;
    if (!mem && i < MAXMESH) mem = (uint8_t *)linearAlloc(bytes);
    if (!mem) { ALLOC_FAIL("bk_c3d.mesh", bytes); log_once(0xB00, "bk_mesh_create: out of linear memory or handles, the core draws through the frame buffer", bytes); BK_LEAVE(); return 0; }
    memcpy(mem, vtx, vb); memcpy(mem + vb, idx, nidx * 2u);
    if (env_hash) { hmix(&h_v, mem, bytes); HS(i); }
    GSPGPU_FlushDataCache(mem, bytes);
    meshes[i].mem = mem; meshes[i].nvtx = nvtx; meshes[i].nidx = nidx; meshes[i].vbytes = vb; meshes[i].bytes = bytes; meshes[i].used = 1;
    mesh_live_bytes += bytes; mesh_nlive++;
    if (mesh_live_bytes > mesh_peak_bytes) mesh_peak_bytes = mesh_live_bytes;
    BK_LEAVE();
    return i;
}

void bk_mesh_destroy(BkMesh m)
{
    BK_ENTER();
    if (m && m < MAXMESH && meshes[m].used && n_pend < MAXMESH) {
        mesh_pend[n_pend].mem = meshes[m].mem; mesh_pend[n_pend++].due = (uint32_t)tot_frames + 2;
        mesh_live_bytes -= meshes[m].bytes; mesh_nlive--;
        memset(&meshes[m], 0, sizeof meshes[m]);
    }
    BK_LEAVE();
}

void bk_draw3d_mesh(BkMesh m, uint32_t first_idx, uint32_t nidx)
{
    if (!m || m >= MAXMESH || !meshes[m].used || first_idx + nidx > meshes[m].nidx) { log_once(0xB01, "bk_draw3d_mesh: bad mesh handle or range, skipped", m); return; }
    draw3d_impl(meshes[m].mem, 0, nidx, 0, meshes[m].nvtx, (const uint16_t *)(meshes[m].mem + meshes[m].vbytes) + first_idx, 1);
}

void bk_present(void)
{
    bk_own_check("bk_present");
    uint64_t now, period;
    float cb;
    BK_ENTER();
    if (!in_frame) { BK_LEAVE(); return; }
    frame_start();
    /* the CPU wrote vertices and indices: make them visible to the GPU */
    flush_new();                              /* from the watermarks: 0 unless a split flushed the first part already */
    if (env_hash) {
        if (max_vtx_used) hmix(&h_v, vtx_buf, max_vtx_used * sizeof(BkVertex));
        if (max_idx_used) hmix(&h_v, idx_buf, max_idx_used * sizeof(uint16_t));
        if (max_vtx3_end) hmix(&h_v, vtx3_buf, max_vtx3_end);
        plat_log("c3d: hash frame %u hv %016llx hs %016llx ht %016llx\n", (unsigned)frame_no, (unsigned long long)h_v, (unsigned long long)h_s, (unsigned long long)h_t);
    }
    cb = C3D_GetCmdBufUsage();
    if (cb > max_cmdbuf) max_cmdbuf = cb;
    while (cap_next < cap_n && frame_no >= cap_frames[cap_next]) {
        u16 fw, fh;
        cap_pending = 1; cap_pending_frame = frame_no; cap_next++;
        cap_fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);
    }
    if (dmp_fr) {                              /* task 8.7: the last frame of the dump window may have had no sampling draw; the presented picture is read at the next frame start */
        u16 fw, fh;
        if (!dmp_pre) dmp_pre_buffers("no display / previous sampling draw in this frame: read at the end of the frame");
        snprintf(dmp_cap_path, sizeof dmp_cap_path, "sdmc:/zero/dump_%02d_f%d.ppm", dmp_no, dmp_k);
        dmp_cap_fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh); dmp_cap_pending = 1;
        dlog("dump:   present: scene -> screen quad; draws %u 2D %u 3D, picture copies this frame %u\n", (unsigned)fr_draws, (unsigned)fr_draws3d, (unsigned)c_copy_fr);
    }
    if (env_deptest && env_depth && tot_frames == 20) depth_selftest_draw();
    if (env_deptest && env_depth && tot_frames == 22) depth_selftest_check();
    dep_queue();                              /* task 8.4: the depth buffer of this frame, only when a probe asked */
    if (tot_frames < 3) TR("bk_present: present pass");
    if (env_min == 1) { C3D_FrameDrawOn(scr); fr_copies++; }                  /* bisect: only the clear of the screen target and its transfer */
    else if (env_min == 2 || env_min == 5 || env_min == 6) pass_quad(scr, &proj_scr, env_min == 2 ? &ramp : &dummy_tex, 240, 400);        /* bisect: the present quad from a plain linear texture (the fog ramp) */
    else { pq_why = "present"; pass_quad(scr, &proj_scr, &scene_tex, 240, 400); }   /* present: the scene target into the tilted screen image */
    if (tot_frames < 3) TR("bk_present: C3D_FrameEnd");
    if (env_pace) {                           /* present policy (task 6.8): at least one vblank since the previous swap (no tearing), at least N since the previous submit (N = 2: 30 Hz) */
        uint64_t p0 = plat_time_us();
        uint32_t want = pace_swap_vb + 1u, vb;
        int guard;
        int pace = env_pace;
        if (env_gov) { int gp = render_gov_pace(gov_frame); if (gp > 0) pace = gp; }    /* task 6.28: 2 vblanks at 30 fps, 3 at 20 */
        want = bkp_want(&bkpace, pace, env_anchor, pace_swap_vb, pace_last_submit_vb, pace_have_last, C3D_FrameCounter(0));      /* anchor 0: the line that stood here (bk_pace.h) */
        for (guard = 0; (int32_t)(C3D_FrameCounter(0) - want) < 0 && guard < 12 && plat_time_us() - p0 < 150000; guard++) { int _s = st_in(-1, ST_B_W_PACE); gspWaitForAnyEvent(); st_out(_s); }
        vb = C3D_FrameCounter(0);
        bkp_done(&bkpace, env_anchor, vb);
        w_pace_us += plat_time_us() - p0; w_pace_n++;
    }
    {
        uint64_t f0 = plat_time_us();
        gxCmdQueue_s *q = (gxCmdQueue_s *)__C3D_Context;
        uint32_t i, vb;
        C3D_FrameEnd(env_cmdflush ? GX_CMDLIST_FLUSH : 0);
        w_fend_us += plat_time_us() - f0;
        fe_last_cl = 0;
        for (i = 0; i < q->numEntries; i++) if ((q->entries[i].data[0] & 0xff) == 1) fe_last_cl = i + 1;
        fe_valid = 1;
        vb = C3D_FrameCounter(0);
        if (pace_have_last) { uint32_t d = vb - pace_last_present_vb; w_vb_hist[d > 7 ? 7 : d]++; }
        pace_last_submit_vb = pace_last_present_vb = vb; pace_have_last = 1;
    }
    if (tot_frames < 3) { TR("bk_present: C3D_FrameEnd returned"); if (env_trace) dump_gx_queue("entries queued by this frame"); }
    in_frame = 0; frame_live = 0;
    BK_LEAVE();
    now = plat_time_us();
    period = last_present_us ? now - last_present_us : 0;
    last_present_us = now;
    tot_copies += fr_copies; fr_copies = 0;
    c_copy_last = c_copy_fr; c_copy_fr = 0;
    if (dmp_fr) {
        dlog("dump: frame f%d done (backend frame %u): %u draws, snap_frame %u\n", dmp_k, (unsigned)frame_no, (unsigned)dmp_nd, (unsigned)snap_frame);
        dmp_fr = 0; dmp_k++;
        if (--dmp_left == 0) {
            if (dmp_f) { fclose(dmp_f); dmp_f = 0; }
            render_diag_on = 0; dmp_final = 1;
        }
    }
    tot_frames++; tot_draws += fr_draws; tot_tris += fr_tris; tot_draws3d += fr_draws3d; tot_tris3d += fr_tris3d; tot_unif3d += fr_unif3d;
    tot_backend_us += frame_backend_us; tot_wait_us += frame_wait_us; tot_period_us += period;
    if (period > max_period_us) max_period_us = period;
    if (frame_backend_us > max_backend_us) max_backend_us = frame_backend_us;
    if (tot_frames <= 5 || (tot_frames % 100) == 0)
        plat_log("c3d: frame %u: period %.2f ms, backend %.3f ms (GPU wait %.3f, swizzle %.3f), %u draws %u tris, 3D %u draws %u tris (%u uniform blocks, %u vec4 uploaded), cmdbuf %.1f %%, tex %u (%u KiB)\n",
                 (unsigned)frame_no, (double)period / 1000.0, (double)frame_backend_us / 1000.0, (double)frame_wait_us / 1000.0, (double)frame_swz_us / 1000.0,
                 (unsigned)fr_draws, (unsigned)fr_tris, (unsigned)fr_draws3d, (unsigned)fr_tris3d, (unsigned)fr_unif3d, (unsigned)fr_uni_vec, cb * 100.0, (unsigned)n_tex, (unsigned)(tex_bytes / 1024));
    if ((tot_frames % 200) == 0) {             /* task 8.7: the regime of the previous-picture loop over the last 200 drawn frames */
        plat_log("c3d: 8.7 frame %u: last frame %u picture copies; last 200 frames: copies %u (%u to snap2), PREV draws %u drawn / skipped %u (c3d_noprev %u, after this frame's copy %u, no copy last frame %u), display-sampling draws %u drawn / %u skipped (c3d_nobloom), fences %u; "
                 "last PREV draw drawn: blend %u op %u src %u dst %u const %u in frame %u%s; snapshot refusals (no slot or texture entry): %u in this window, %u in total, most slots in use %u of %u (%u in the total)\n", (unsigned)frame_no, (unsigned)c_copy_last, (unsigned)c_copy_win, (unsigned)c_copy2_win, (unsigned)c_prev_drawn,
                 (unsigned)(c_prev_sk[SK_NOPREV] + c_prev_sk[SK_SNAPPED] + c_prev_sk[SK_NOCOPY] + c_prev_sk[SK_STALE]), (unsigned)c_prev_sk[SK_NOPREV], (unsigned)c_prev_sk[SK_SNAPPED], (unsigned)c_prev_sk[SK_NOCOPY],
                 (unsigned)c_disp_drawn, (unsigned)c_disp_sk, (unsigned)c_fence, (unsigned)lp_blend, (unsigned)lp_op, (unsigned)lp_src, (unsigned)lp_dst, (unsigned)lp_const, (unsigned)c_prev_last_frame, lp_seen ? "" : " (none yet)", (unsigned)c_snap_nofree_win, (unsigned)n_snap_nofree_tot, (unsigned)c_snap_peak_win, (unsigned)NSNAP, (unsigned)snap_peak_tot);
        c_snap_nofree_win = c_snap_peak_win = 0;
        c_copy_win = c_copy2_win = c_prev_drawn = c_disp_drawn = c_disp_sk = c_fence = 0;
        memset(c_prev_sk, 0, sizeof c_prev_sk);
    }
    tot_uni_vec += fr_uni_vec;
    if (csv) fprintf(csv, "%u,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%.1f,%u,%u\n", (unsigned)frame_no, (double)period / 1000.0, (double)frame_backend_us / 1000.0,
                     (double)frame_wait_us / 1000.0, (double)frame_swz_us / 1000.0, (unsigned)fr_draws, (unsigned)fr_tris, (unsigned)fr_draws3d, cb * 100.0, (unsigned)n_tex, (unsigned)(tex_bytes / 1024));
    frame_backend_us = frame_wait_us = frame_swz_us = 0;
    plat3ds_bmap_poll();                       /* task 7.28: the bottom screen map (a no-op unless key bmap is on), after the frame is counted */
}
