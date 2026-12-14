/* Render core (task 2.2): GS state tracking, primitive assembly, state mapping, batching, draw-every-second-tick rule.
 * Input is the render sink (port/hal/gfx_sink.h); output is backend.h calls only. Portable C, game ABI flags, no libctru.
 * Design: docs/phase2/renderer-design.md (decisions 1, 2, 10, 11), details docs/phase2/2.2-render-core.md.
 *
 * Per vertex cost: one callback, a queue push, and for a completed primitive a few float operations per vertex and a
 * compare of the (cached) pipeline state. No heap allocation: the frame buffers come from the backend. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "render.h"
#include "../hal/gfx_gsmem.h"
#include "render_int.h"
#include "wcopy.h"
#include "vu1hle.h"
#include "../hal/gfx_trace.h"
#include "platform.h"
#include "pace_gov.h"       /* task 6.28 */
#define RT_RENDER_C
#include "rtime.h"

/* ---- GS register addresses used here ---- */
#define R_PRIM 0x00
#define R_TEX0_1 0x06
#define R_TEX0_2 0x07
#define R_CLAMP_1 0x08
#define R_CLAMP_2 0x09
#define R_TEX1_1 0x14
#define R_TEX1_2 0x15
#define R_TEX2_1 0x16
#define R_TEX2_2 0x17
#define R_XYOFFSET_1 0x18
#define R_XYOFFSET_2 0x19
#define R_PRMODECONT 0x1a
#define R_PRMODE 0x1b
#define R_TEXCLUT 0x1c
#define R_TEXA 0x3b
#define R_FOGCOL 0x3d
#define R_SCISSOR_1 0x40
#define R_SCISSOR_2 0x41
#define R_ALPHA_1 0x42
#define R_ALPHA_2 0x43
#define R_COLCLAMP 0x46
#define R_TEST_1 0x47
#define R_TEST_2 0x48
#define R_PABE 0x49
#define R_FBA_1 0x4a
#define R_FBA_2 0x4b
#define R_FRAME_1 0x4c
#define R_FRAME_2 0x4d
#define R_ZBUF_1 0x4e
#define R_ZBUF_2 0x4f

#define SCR_W 320.0f
#define SCR_H 240.0f
#define MAX_TARGETS 8
#define MAX_DISPFB 4

typedef struct Ctx {
    uint64_t tex0, tex1, clamp, alpha, test, frame, zbuf, scissor, xyoffset, fba;
} Ctx;

typedef TexTarget Target;               /* task 2.3: the table is also read by texcache_target_lookup */

/* Retained pictures (task 8.3, docs/phase4/8.3-readbacks-and-gs-modes.md). The game copies the picture it has drawn (GS->EE read of a field buffer, later uploaded again; or GS local->local
 * copy) and shows it again as a texture / restores it. The pixels stay on the GPU: a snapshot texture of the display, and a table of GS addresses that "hold" it. */
#define MAX_SNAP 3
#define MAX_RB 4
#define MAX_ALIAS 4
#define MAX_DEAD 8
#define FIELD_W 640
#define FIELD_H 224
typedef struct RetSnap { BkTexture tex; uint32_t src; uint32_t gen, tick, last_use; uint8_t wc; } RetSnap;   /* src: 1 display as drawn so far, 2 BK_TARGET_PREV */
typedef struct RetRb { int8_t snap; uint8_t live; uint32_t dst, x, y, w, h; uint64_t rowhash[FIELD_H]; } RetRb;   /* a read-back: the EE buffer it filled and the hash of each row handed out */
typedef struct RetAlias { int8_t snap; uint8_t live; uint32_t bp, cov; } RetAlias;               /* GS CT32 640x224 at bp holds snapshot `snap`; cov = pixels confirmed so far */
typedef struct Retained {
    RetSnap sn[MAX_SNAP];
    RetRb rb[MAX_RB]; uint32_t rb_next;
    RetAlias al[MAX_ALIAS];
    BkTexture dead[MAX_DEAD]; uint32_t dead_at[MAX_DEAD];
    struct { uint8_t live; BkTexture tex; uint32_t x0, x1; } pend;     /* a restore of a retained picture into the display, coalesced over the 64 pixel strips of the game's local copies */
    uint32_t warned;
} Retained;

static struct {
    Ctx c[2];
    uint64_t texa, pabe, prmode, prmodecont, texclut, fogcol;
    uint32_t prim;
    uint32_t dispfb[MAX_DISPFB], ndispfb;
    uint32_t fld;                   /* task 8.8: FRAME_1 base of the field buffer drawn into (the last one written that was a field), also while FRAME_1 holds a work buffer */

    GfxVertex q[3];
    BkVertex qc[3];                 /* task 6.61: x, y, z, u, v of q[] converted by put_xyz / put_uv (rgba not set); valid while qg[i] == cvgen */
    uint32_t qg[3], cvgen;          /* cvgen: new value at every build_state (all inputs of the conversion are written there); 0 = never valid */
    uint32_t cmp_need;              /* build_state ran since ensure_state last compared R.next with R.cur */
    uint32_t zmask_m;               /* mask / 1 / scale of the Z value, from zmask_bits (build_state) */
    float zrs, fst_ru, fst_rv;      /* 1 / 2^zmask_bits; (1/16) / tex_w, (1/16) / tex_h: powers of two, so the product equals the quotient bit for bit */
    uint32_t nq;
    uint32_t strip_odd;

    uint32_t tick, field, draw_field, drawing, frame_open;
    int cfg_done;

    BkFrameBuf fb;
    uint32_t nv, ni, batch_first;

    BkState cur, next;              /* cur: state of the open batch; next: state of the primitive being added */
    int cur_valid, state_dirty, cur_sent;
    float tex_w, tex_h;             /* of the bound texture */
    float uv_su, uv_ou, uv_sv, uv_ov;   /* task 2.3: u' = u*su + ou for the bound texture (baked region window, render target of another size) */
    uint32_t zmask_bits;            /* 24, 32 or 16: depth buffer format of `next` */
    uint32_t disp;                  /* `next` draws into the display target */
    uint32_t wc_depth;              /* task 8.8: `next` is the depth-only strip of a work buffer copy (the display's Z, colour untouched) */
    uint32_t ofx, ofy;              /* 12.4, half-line offset removed */

    Target tg[MAX_TARGETS];
    uint32_t ntg;
    Retained ret;

    RenderStats st;
    uint32_t frame_mscal;
    int buf_warned;
    int init_done, keep_unp, vtxskip, gifskip;
    FILE *stats_file;               /* ZERO_RENDER_STATS: one line per tick interval */
    uint32_t prims_at_start;
} R;

/* ------------------------------------------------------------ unsupported-state log (once per distinct case) */
enum { U_ALPHA = 1, U_AFAIL, U_DATE, U_FBMSK, U_TFX, U_FOG, U_CSM2, U_PABE, U_PSM, U_BUF, U_PRIM, U_BOTHCTX, U_ALPHA_APPROX, U_AFAIL_PARTIAL };
static void unsupported(uint32_t what, uint32_t detail, const char *fmt)
{
    static uint32_t seen[128];
    static uint32_t nseen;
    uint32_t key = what << 24 ^ detail, i;

    for (i = 0; i < nseen; i++)
        if (seen[i] == key)
            return;
    if (nseen < 128)
        seen[nseen++] = key;
    R.st.unsupported++;
    if (what == U_ALPHA_APPROX || what == U_AFAIL_PARTIAL)       /* task 8.3: a documented approximation, not a missing feature */
        plat_log("render: approximated %s (0x%x)\n", fmt, (unsigned)detail);
    else
        plat_log("render: unsupported %s (0x%x), falling back\n", fmt, (unsigned)detail);
}

/* ------------------------------------------------------------ ALPHA table (decision 11) */
/* GS: Cv = (A - B) * C + D, A,B,D in {Cs, Cd, 0}, C in {As, Ad, FIX}. Write it as  cs_coef * Cs + cd_coef * Cd with
 * coef = k*C + m (k in -1..1, m in 0..1), then map each coefficient to one factor and choose the equation by the signs. */
static int factor_of(int k, int m, uint32_t c, uint32_t *bf, int *neg, int *approx)
{
    static const uint8_t pos[3] = { BK_BF_SRC_ALPHA, BK_BF_DST_ALPHA, BK_BF_CONST_ALPHA };
    static const uint8_t inv[3] = { BK_BF_ONE_MINUS_SRC_ALPHA, BK_BF_ONE_MINUS_DST_ALPHA, BK_BF_ONE_MINUS_CONST_ALPHA };

    *neg = 0;
    if (k == 0) { *bf = m ? BK_BF_ONE : BK_BF_ZERO; return 1; }
    if (k == 1 && m == 0) { *bf = pos[c]; return 1; }
    if (k == -1 && m == 1) { *bf = inv[c]; return 1; }
    if (k == -1 && m == 0) { *bf = pos[c]; *neg = 1; return 1; }
    if (k == 1 && m == 1) { *bf = BK_BF_ONE; *approx = 1; return 1; }   /* 1 + C: a factor above 1 has no PICA equivalent; the "+ C" part is dropped (task 8.3, docs/phase4/8.3-readbacks-and-gs-modes.md section 5) */
    return 0;
}

/* returns 1 exact, 2 approximated (a coefficient 1 + C became 1: ALPHA 0x41 = Cd + As (Cd - Cs) is drawn as Cd - As Cs, 0x49 = Cd (1 + As) as Cd), 0 not expressible (state = source alpha blend) */
int render_map_alpha(uint64_t alpha, BkState *s)
{
    uint32_t A = (uint32_t)(alpha & 3), B = (uint32_t)((alpha >> 2) & 3), C = (uint32_t)((alpha >> 4) & 3), D = (uint32_t)((alpha >> 6) & 3);
    uint32_t fix = (uint32_t)((alpha >> 32) & 0xff), sf = 0, df = 0;
    int ks = 0, kd = 0, ms = 0, md = 0, sneg = 0, dneg = 0, ok = 1, approx = 0;

    if (A == 3 || B == 3 || C == 3 || D == 3)
        ok = 0;                                       /* reserved encodings */
    else {
        if (A == 0) ks++; else if (A == 1) kd++;
        if (B == 0) ks--; else if (B == 1) kd--;
        if (D == 0) ms = 1; else if (D == 1) md = 1;
        ok = factor_of(ks, ms, C, &sf, &sneg, &approx) && factor_of(kd, md, C, &df, &dneg, &approx);
        if (ok && sneg && dneg)
            ok = 0;                                   /* cannot happen: B names one source only */
    }
    s->blend = BK_BLEND_ON;
    s->blend_const = 0;
    if (!ok) {
        s->blend_op = BK_OP_ADD; s->blend_src = BK_BF_SRC_ALPHA; s->blend_dst = BK_BF_ONE_MINUS_SRC_ALPHA;
        return 0;
    }
    s->blend_src = (uint8_t)sf; s->blend_dst = (uint8_t)df;
    if (sf == BK_BF_CONST_ALPHA || sf == BK_BF_ONE_MINUS_CONST_ALPHA || df == BK_BF_CONST_ALPHA || df == BK_BF_ONE_MINUS_CONST_ALPHA)
        s->blend_const = (uint8_t)(fix > 127 ? 255 : fix * 2);        /* kept 0 otherwise so an unused FIX does not split batches */
    s->blend_op = sneg ? BK_OP_REV_SUB : dneg ? BK_OP_SUB : BK_OP_ADD;
    return approx ? 2 : 1;
}

/* TEST.AFAIL (task 8.3). The game uses it with ATST = NEVER only (ClearZBuffer, mirror.c): every pixel fails the alpha test, so AFAIL alone decides what is written.
 *   KEEP: nothing; FB_ONLY: colour (RGBA), no Z; ZB_ONLY: Z only; RGB_ONLY: RGB, no A, no Z. Expressed as "test always passes" plus write masks: exact.
 * ATST = ALWAYS: nothing fails, AFAIL has no effect: exact. Any other ATST fails some pixels only: the failing ones would need a second pass with the complementary test
 * and the reduced masks; not done, drawn as KEEP (returns 0). `s` has the depth_write / color_mask / atest_func of the normal pass already. */
int render_map_afail(uint32_t atst, uint32_t afail, BkState *s)
{
    if (afail == 0 || atst == BK_ATEST_ALWAYS)
        return 1;
    if (atst != BK_ATEST_NEVER)
        return 0;
    s->atest_func = BK_ATEST_ALWAYS;
    if (afail == 1) s->depth_write = 0;
    else if (afail == 2) s->color_mask = 0;
    else { s->depth_write = 0; s->color_mask &= 7; }
    return 1;
}

/* ------------------------------------------------------------ targets (decision 10) */
/* Task 8.8: a FRAME that is a display field buffer. Once both DISPFB bases are known only those are fields; before that any full-width 640 CT32/CT24 buffer is (the old rule). A
 * full-width buffer that is NOT a field (0x1a40: the game's work buffer of its screen effects) is a work buffer: never the display target. */
static int is_display(uint32_t fbp, uint32_t fbw, uint32_t psm)
{
    uint32_t i;
    for (i = 0; i < R.ndispfb; i++)
        if (R.dispfb[i] == fbp)
            return 1;
    return R.ndispfb < 2 && fbw == 10 && (psm == 0 || psm == 1);
}

static BkTarget target_for(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t need_h)
{
    uint32_t i;
    Target *t;
    for (i = 0; i < R.ntg; i++)
        if (R.tg[i].fbp == fbp && R.tg[i].fbw == fbw && R.tg[i].psm == psm) {
            R.tg[i].valid = 1;
            if (need_h <= R.tg[i].h)
                return R.tg[i].id;
            bk_target_destroy(R.tg[i].id);
            R.tg[i].id = bk_target_create(fbw * 64, need_h, psm == 2 || psm == 10 ? BK_FMT_RGBA5551 : BK_FMT_RGBA8);
            R.tg[i].h = need_h;
            return R.tg[i].id;
        }
    if (R.ntg == MAX_TARGETS)
        return 0;
    t = &R.tg[R.ntg++];
    t->fbp = fbp; t->fbw = fbw; t->psm = psm; t->w = fbw * 64; t->h = need_h; t->valid = 1;
    t->id = bk_target_create(t->w, t->h, psm == 2 || psm == 10 ? BK_FMT_RGBA5551 : BK_FMT_RGBA8);
    return t->id;
}

/* ------------------------------------------------------------ state mapping */
static uint32_t F(uint64_t v, int lo, int n) { return (uint32_t)((v >> lo) & ((1ull << n) - 1)); }

static uint32_t attrs(void)
{
    return (R.prmodecont & 1) ? R.prim : (uint32_t)(R.prmode & 0x7ff);
}

static uint16_t clamp16(float v, float hi)
{
    if (v < 0) v = 0;
    if (v > hi) v = hi;
    return (uint16_t)v;
}

/* Task 8.7 (smear diagnosis): the c3d backend sets render_diag_on while it writes a draw-list dump; the core then reports its own view (tick decision, GS registers of the
 * display-sampling draws) through bk_diag_note. Both are absent / zero with every other backend and while no dump runs. */
volatile uint32_t render_diag_on;
extern void bk_diag_note(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));
extern void port_dskip_stats(uint32_t *out) __attribute__((weak));
static int diag_ss;                                 /* the last texture lookup was a display-sampling draw (screen_sample) */

static int rp_sample(const TexKey *k, TexInfo *ti);
static void rp_blit_flush(void);
static void rp_free_dead(void);
static int wcopy_sprite(const GfxVertex *p0, const GfxVertex *p1);

/* Task 3.4: a draw into the display that samples a full width field buffer (CT32, TBW 10, the 1024x256 window the game uses for its screen effects). The game
 * double buffers by count & 1 (effect_scr.c): TBP0 equal to the FRAME base of the draw = the picture drawn so far (bloom), the other base = the previous picture (soft focus
 * ghost, SubBlur). The port draws only every second tick, so the other buffer is never drawn in the GS model and a model read would give stale memory: the backend keeps the
 * previous presented picture instead (BK_TARGET_PREV). */
static int screen_sample(const TexKey *k, uint32_t fbp, TexInfo *ti)
{
    BkTexture tex;
    if (k->tbw != 10 || k->psm != 0 || k->tw != 10 || k->th != 8 || (k->tbp0 & 31u))
        return 0;
    if (!R.disp && !is_display(k->tbp0 >> 5, 10, 0))     /* task 8.8: a draw into a work buffer samples a display field only */
        return 0;
    tex = bk_target_texture(k->tbp0 == fbp * 32 ? 0 : BK_TARGET_PREV);
    if (!tex)
        return 0;
    memset(ti, 0, sizeof *ti);
    ti->tex = tex; ti->su = 1024.0f / 640.0f; ti->sv = 256.0f / 224.0f; ti->wrap_s = ti->wrap_t = 0xff; ti->from_target = 1;
    texcache_note_target(1);
    diag_ss = 1;
    return 1;
}

static void build_state(void)
{
    BkState *s = &R.next;
    uint32_t a = attrs(), ctx = (R.prim >> 9) & 1;
    const Ctx *c = &R.c[ctx];
    uint32_t fbp = F(c->frame, 0, 9), fbw = F(c->frame, 16, 6), fpsm = F(c->frame, 24, 6);
    uint32_t sx0 = F(c->scissor, 0, 11), sx1 = F(c->scissor, 16, 11), sy0 = F(c->scissor, 32, 11), sy1 = F(c->scissor, 48, 11);
    uint32_t ztst, zpsm, afail = 0;
    uint64_t test = c->test;

    memset(s, 0, sizeof *s);
    if (++R.cvgen == 0) R.cvgen = 1;
    R.cmp_need = 1;
    R.disp = R.wc_depth || is_display(fbp, fbw, fpsm);
    /* target and scissor */
    if (R.disp) {
        uint32_t x0 = sx0 / 2, x1 = (sx1 + 2) / 2;                       /* 640 -> 320 */
        uint32_t y0 = (uint32_t)((float)sy0 * (SCR_H / 224.0f)), y1 = (uint32_t)ceilf((float)(sy1 + 1) * (SCR_H / 224.0f));
        s->target = 0;
        s->scissor[0] = clamp16((float)x0, SCR_W); s->scissor[1] = clamp16((float)y0, SCR_H);
        s->scissor[2] = clamp16((float)x1, SCR_W); s->scissor[3] = clamp16((float)y1, SCR_H);
    } else {
        s->target = target_for(fbp, fbw ? fbw : 1, fpsm, sy1 + 1);
        if (fbw == 10 && fpsm == 0)
            R.st.woffscreen++;                      /* task 8.8: a full-width work buffer drawn into for real */
        s->scissor[0] = (uint16_t)sx0; s->scissor[1] = (uint16_t)sy0; s->scissor[2] = (uint16_t)(sx1 + 1); s->scissor[3] = (uint16_t)(sy1 + 1);
    }
    /* depth */
    zpsm = F(c->zbuf, 24, 4);
    R.zmask_bits = zpsm == 0 ? 32 : zpsm == 1 ? 24 : 16;
    R.zmask_m = R.zmask_bits == 32 ? 0xffffffffu : (1u << R.zmask_bits) - 1u;
    R.zrs = R.zmask_bits == 32 ? 1.0f / 4294967296.0f : 1.0f / (float)(1u << R.zmask_bits);
    ztst = F(test, 17, 2);
    s->depth_func = F(test, 16, 1) ? (uint8_t)(ztst == 0 ? BK_DEPTH_NEVER : ztst == 1 ? BK_DEPTH_ALWAYS : ztst == 2 ? BK_DEPTH_GEQUAL : BK_DEPTH_GREATER)
                                  : (uint8_t)BK_DEPTH_ALWAYS;
    s->depth_write = F(c->zbuf, 32, 1) ? 0 : 1;
    /* alpha test */
    if (F(test, 0, 1)) {
        uint32_t aref = F(test, 4, 8);
        s->atest_func = (uint8_t)F(test, 1, 3);
        s->atest_ref = (uint8_t)(aref > 127 ? 255 : aref * 2);
        afail = F(test, 12, 2);
    } else
        s->atest_func = BK_ATEST_ALWAYS;
    if (F(test, 14, 1))
        unsupported(U_DATE, 1, "TEST.DATE destination alpha test");
    /* blend */
    if ((a >> 6) & 1) {
        int am = render_map_alpha(c->alpha, s);
        if (am == 0)
            unsupported(U_ALPHA, (uint32_t)(c->alpha & 0xff), "ALPHA combination");
        else if (am == 2)
            unsupported(U_ALPHA_APPROX, (uint32_t)(c->alpha & 0xff), "ALPHA combination (a factor 1 + C above 1 became 1)");
        if (R.pabe & 1)
            unsupported(U_PABE, 1, "PABE per-pixel alpha blend");
    } else
        s->blend = BK_BLEND_OFF;
    /* colour write mask from FBMSK (whole bytes only) */
    {
        uint32_t m = F(c->frame, 32, 32), i, mask = 0;
        for (i = 0; i < 4; i++) {
            uint32_t byte = (m >> (8 * i)) & 0xff;
            if (byte == 0) mask |= 1u << i;
            else if (byte != 0xff) { mask |= 1u << i; unsupported(U_FBMSK, m, "partial FRAME.FBMSK"); }
        }
        s->color_mask = (uint8_t)mask;
    }
    if (R.wc_depth)
        s->color_mask = 0;
    if (afail && !render_map_afail(F(test, 1, 3), afail, s))
        unsupported(U_AFAIL_PARTIAL, F(test, 1, 3) << 4 | afail, "TEST.AFAIL with a partial alpha test, drawn as KEEP");
    s->cull = BK_CULL_NONE;
    if ((a >> 5) & 1)
        unsupported(U_FOG, 1, "PRIM.FGE fog");
    /* texture */
    s->tev = BK_TEV_VERTEX;
    R.tex_w = R.tex_h = 1.0f;
    R.uv_su = R.uv_sv = 1.0f; R.uv_ou = R.uv_ov = 0.0f;
    if (!R.wc_depth && ((a >> 4) & 1)) {
        uint64_t t0 = c->tex0, t1 = c->tex1, cl = c->clamp;
        TexKey k;
        TexInfo ti;                                 /* task 6.5: was read uninitialised when the lookup fails (untextured draw): the unused UV scale leaked stack garbage into the vertices */
        uint32_t psm = F(t0, 20, 6), tfx = F(t0, 35, 2), tcc = F(t0, 34, 1), indexed, mmin = F(t1, 6, 3), mmag = F(t1, 5, 1);

        indexed = (psm == 0x13 || psm == 0x14 || psm == 0x1b || psm == 0x24 || psm == 0x2c);
        memset(&k, 0, sizeof k);
        memset(&ti, 0, sizeof ti); ti.su = ti.sv = 1.0f; ti.wrap_s = ti.wrap_t = 0xff;
        k.tbp0 = F(t0, 0, 14); k.tbw = F(t0, 14, 6); k.psm = psm; k.tw = F(t0, 26, 4); k.th = F(t0, 30, 4);
        if (indexed) {
            k.cbp = F(t0, 37, 14); k.cpsm = F(t0, 51, 4); k.csa = F(t0, 56, 5);
            if (F(t0, 55, 1)) {                 /* CSM2: CLUT is a row of the TEXCLUT buffer */
                k.flags |= 2;
                k.texclut = F(R.texclut, 0, 6) | F(R.texclut, 6, 6) << 6 | F(R.texclut, 12, 10) << 12;
            }
        }
        if (psm == 1 || psm == 2 || psm == 0xa || (indexed && (k.cpsm == 2 || k.cpsm == 0xa)))
            k.texa = F(R.texa, 0, 8) | F(R.texa, 15, 1) << 8 | F(R.texa, 32, 8) << 16;
        k.flags |= tcc;
        if (F(cl, 0, 2) >= 2) { k.wm |= F(cl, 0, 2); k.region[0] = F(cl, 4, 10); k.region[1] = F(cl, 14, 10); }       /* region modes: the cache bakes the window */
        if (F(cl, 2, 2) >= 2) { k.wm |= F(cl, 2, 2) << 2; k.region[2] = F(cl, 24, 10); k.region[3] = F(cl, 34, 10); }
        if (k.tw > 10) k.tw = 10;
        if (k.th > 10) k.th = 10;
        R.tex_w = (float)(1u << k.tw); R.tex_h = (float)(1u << k.th);
        diag_ss = 0;
        if (!rp_sample(&k, &ti) && !screen_sample(&k, R.disp ? fbp : R.fld, &ti) && !texcache_target_lookup(&k, R.dispfb, R.ndispfb, R.tg, R.ntg, &ti))
            texcache_lookup_ex(&k, &ti);
        if (diag_ss && render_diag_on && bk_diag_note)
            bk_diag_note("dump: gs: tick %u ctx %u display-sampling state (%s): FRAME fbp %u fbw %u psm %u fbmsk %08x | TEX0 tbp0 %u (fbp*32 = %u) tbw %u psm %u tw %u th %u tcc %u tfx %u | "
                         "ALPHA A%u B%u C%u D%u FIX %02x | TEST %016llx (ATE %u ATST %u AREF %02x ZTE %u ZTST %u) | ZBUF %016llx\n",
                         (unsigned)R.tick, (unsigned)ctx, k.tbp0 == fbp * 32 ? "TBP0 == FRAME: picture drawn so far" : "TBP0 != FRAME: previous picture", (unsigned)fbp, (unsigned)fbw, (unsigned)fpsm, (unsigned)F(c->frame, 32, 32),
                         (unsigned)k.tbp0, (unsigned)(fbp * 32), (unsigned)k.tbw, (unsigned)k.psm, (unsigned)k.tw, (unsigned)k.th, (unsigned)tcc, (unsigned)tfx,
                         (unsigned)F(c->alpha, 0, 2), (unsigned)F(c->alpha, 2, 2), (unsigned)F(c->alpha, 4, 2), (unsigned)F(c->alpha, 6, 2), (unsigned)F(c->alpha, 32, 8),
                         (unsigned long long)c->test, (unsigned)F(c->test, 0, 1), (unsigned)F(c->test, 1, 3), (unsigned)F(c->test, 4, 8), (unsigned)F(c->test, 16, 1), (unsigned)F(c->test, 17, 2), (unsigned long long)c->zbuf);
        s->texture = ti.tex;
        R.uv_su = ti.su; R.uv_ou = ti.ou; R.uv_sv = ti.sv; R.uv_ov = ti.ov;
        if (s->texture) {
            s->tev = (uint8_t)(tfx == 1 ? (tcc ? BK_TEV_DECAL : BK_TEV_DECAL_RGB) : (tcc ? BK_TEV_MODULATE : BK_TEV_MODULATE_RGB));
            if (tfx >= 2)
                unsupported(U_TFX, tfx, tfx == 2 ? "TEX0.TFX=HIGHLIGHT" : "TEX0.TFX=HIGHLIGHT2");
            s->filter_mag = mmag ? BK_FILTER_LINEAR : BK_FILTER_NEAREST;
            s->filter_min = (mmin == 1 || mmin == 4 || mmin == 5) ? BK_FILTER_LINEAR : BK_FILTER_NEAREST;
            s->wrap_s = (uint8_t)F(cl, 0, 2); s->wrap_t = (uint8_t)F(cl, 2, 2);
            if (ti.wrap_s != 0xff) s->wrap_s = ti.wrap_s;       /* a baked region window needs a plain mode */
            if (ti.wrap_t != 0xff) s->wrap_t = ti.wrap_t;
            s->wrap_region[0] = (uint16_t)F(cl, 4, 10); s->wrap_region[1] = (uint16_t)F(cl, 14, 10);
            s->wrap_region[2] = (uint16_t)F(cl, 24, 10); s->wrap_region[3] = (uint16_t)F(cl, 34, 10);
            if (s->wrap_s < 2 && s->wrap_t < 2)
                s->wrap_region[0] = s->wrap_region[1] = s->wrap_region[2] = s->wrap_region[3] = 0;
        } else
            s->texture = 0;
    }
    {   /* offsets: the field half-line (bit 3 of OFY) is removed, the picture is drawn for one field parity only */
        uint64_t xo = c->xyoffset;
        R.ofx = F(xo, 0, 16);
        R.ofy = F(xo, 32, 16) & ~15u;
    }
    R.fst_ru = (1.0f / 16.0f) / R.tex_w; R.fst_rv = (1.0f / 16.0f) / R.tex_h;
}

/* ------------------------------------------------------------ batching */
static void flush_batch(void)
{
    uint32_t n = R.ni - R.batch_first;

    if (!n)
        return;
    if (!R.cur_sent) {
        bk_set_state(&R.cur);
        R.cur_sent = 1;
    }
    bk_draw(R.batch_first, n);
    R.st.draws++;
    R.st.tris += n / 3;
    R.st.last_draws++;
    R.st.last_tris += n / 3;
    R.batch_first = R.ni;
}
#ifdef PORT_RENDER_TIMING
#define flush_batch() RT_VS(MPVS_B2D, (flush_batch)())
#endif

/* Bring `next` up to date and make it the open batch state if it differs. Returns 0 if drawing is impossible. */
static void ensure_state(void)
{
    if (R.ret.pend.live)
        rp_blit_flush();                     /* task 8.3: a restore of a retained picture comes before the primitives that follow it */
    if (vu1hle_is_open())
        vu1hle_flush();                       /* a 2D primitive follows the open 3D batch: draw order */
    if (R.state_dirty) {
        build_state();
        R.state_dirty = 0;
    }
    if (!R.cur_valid || R.cmp_need) {       /* R.next only changes in build_state: without a new one it still equals R.cur (task 6.61) */
        R.cmp_need = 0;
        if (!R.cur_valid || (fastcmp_on() ? wdiffers(&R.cur, &R.next, sizeof R.cur) : memcmp(&R.cur, &R.next, sizeof R.cur) != 0)) {
            flush_batch();
            R.cur = R.next;
            R.cur_valid = 1;
            R.cur_sent = 0;
        }
    }
}

/* ------------------------------------------------------------ primitive assembly */
static int room(uint32_t nv, uint32_t ni)
{
    if (R.nv + nv > R.fb.vtx_cap || R.ni + ni > R.fb.idx_cap) {
        R.st.dropped_prims++;
        if (!R.buf_warned) {
            R.buf_warned = 1;
            R.st.unsupported++;
            plat_log("render: unsupported frame buffer full (%u vertices, %u indices), primitives dropped\n", (unsigned)R.fb.vtx_cap, (unsigned)R.fb.idx_cap);
        }
        return 0;
    }
    return 1;
}

static uint32_t pack_rgba(uint32_t rgba)
{
    uint32_t a = rgba >> 24;
    a = a > 127 ? 255 : a * 2;
    return (rgba & 0x00ffffffu) | a << 24;
}

static void put_xyz(BkVertex *o, const GfxVertex *g)
{
    float px = (float)((int32_t)g->x - (int32_t)R.ofx), py = (float)((int32_t)g->y - (int32_t)R.ofy);

    if (R.disp) {
        o->x = px * (0.5f / 16.0f);
        o->y = py * ((SCR_H / 224.0f) / 16.0f);
    } else {
        o->x = px * (1.0f / 16.0f);
        o->y = py * (1.0f / 16.0f);
    }
    o->z = (float)(g->z & R.zmask_m) * R.zrs;     /* zs is a power of two: the product is the quotient */
}

static void put_uv(BkVertex *o, const GfxVertex *g)
{
    if ((attrs() >> 8) & 1) {                         /* FST: UV in texels (12.4) */
        o->u = (float)g->u * R.fst_ru;                /* = (u / 16) / tex_w, all three factors powers of two */
        o->v = (float)g->v * R.fst_rv;
    } else {                                          /* ST / Q */
        float iq = g->q != 0.0f ? 1.0f / g->q : 1.0f;
        o->u = g->s * iq;
        o->v = g->t * iq;
    }
    o->u = o->u * R.uv_su + R.uv_ou;
    o->v = o->v * R.uv_sv + R.uv_ov;
}

static void put_vertex(BkVertex *o, const GfxVertex *g, uint32_t rgba)
{
    put_xyz(o, g);
    put_uv(o, g);
    o->rgba = pack_rgba(rgba);
}

/* one triangle, vertices in output winding order; `prov` supplies the flat colour */
static void emit_tri(const GfxVertex *a, const GfxVertex *b, const GfxVertex *c, const GfxVertex *prov)
{
    BkVertex *o;
    uint32_t i = R.nv, gouraud = attrs() & 8;

    if (!room(3, 3))
        return;
    o = R.fb.vtx + i;
    put_vertex(&o[0], a, gouraud ? a->rgba : prov->rgba);
    put_vertex(&o[1], b, gouraud ? b->rgba : prov->rgba);
    put_vertex(&o[2], c, gouraud ? c->rgba : prov->rgba);
    R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 1); R.fb.idx[R.ni++] = (uint16_t)(i + 2);
    R.nv += 3;
}

/* the same triangle as emit_tri for the strip / fan vertices q[ia], q[ib], q[ic] (flat colour from q[ic]); each vertex is converted once while the state is the same
 * (a strip emits every vertex as the third, second and first of a triangle). Output bytes are those of emit_tri. */
static inline void qconv(int j)
{
    if (R.qg[j] != R.cvgen) {
        put_xyz(&R.qc[j], &R.q[j]);
        put_uv(&R.qc[j], &R.q[j]);
        R.qg[j] = R.cvgen;
    }
}

static inline void emit_tri_c(int ia, int ib, int ic)
{
    BkVertex *o;
    uint32_t i = R.nv;

    if (!room(3, 3))
        return;
    o = R.fb.vtx + i;
    qconv(ia); qconv(ib); qconv(ic);
    o[0] = R.qc[ia]; o[1] = R.qc[ib]; o[2] = R.qc[ic];
    if (attrs() & 8) {
        o[0].rgba = pack_rgba(R.q[ia].rgba); o[1].rgba = pack_rgba(R.q[ib].rgba); o[2].rgba = pack_rgba(R.q[ic].rgba);
    } else
        o[0].rgba = o[1].rgba = o[2].rgba = pack_rgba(R.q[ic].rgba);
    R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 1); R.fb.idx[R.ni++] = (uint16_t)(i + 2);
    R.nv += 3;
}

/* axis-aligned rectangle between two sprite vertices; colour and z from the second (provoking) vertex.
 * Corners: (x0,y0) (x1,y0) (x1,y1) (x0,y1), texture coordinates u from the vertex that supplies x, v from the one that supplies y. */
static void emit_sprite(const GfxVertex *p0, const GfxVertex *p1)
{
    BkVertex *o, a, b;
    GfxVertex g;
    uint32_t i = R.nv, rgba = pack_rgba(p1->rgba);
    float area, us[4], vs[4];
    int32_t xs[4], ys[4];
    int k;

    if (!room(4, 6))
        return;
    put_uv(&a, p0);
    put_uv(&b, p1);
    xs[0] = p0->x; ys[0] = p0->y; us[0] = a.u; vs[0] = a.v;
    xs[1] = p1->x; ys[1] = p0->y; us[1] = b.u; vs[1] = a.v;
    xs[2] = p1->x; ys[2] = p1->y; us[2] = b.u; vs[2] = b.v;
    xs[3] = p0->x; ys[3] = p1->y; us[3] = a.u; vs[3] = b.v;
    area = (float)((int32_t)p1->x - (int32_t)p0->x) * (float)((int32_t)p1->y - (int32_t)p0->y);
    o = R.fb.vtx + i;
    g = *p1;
    for (k = 0; k < 4; k++) {
        g.x = xs[k]; g.y = ys[k];
        put_xyz(&o[k], &g);
        o[k].u = us[k]; o[k].v = vs[k];
        o[k].rgba = rgba;
    }
    if (area >= 0) {                                  /* fixed winding: positive signed area in output pixels (y down) */
        R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 1); R.fb.idx[R.ni++] = (uint16_t)(i + 2);
        R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 2); R.fb.idx[R.ni++] = (uint16_t)(i + 3);
    } else {
        R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 2); R.fb.idx[R.ni++] = (uint16_t)(i + 1);
        R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 3); R.fb.idx[R.ni++] = (uint16_t)(i + 2);
    }
    R.nv += 4;
}

/* line / point as a quad, 1 output pixel wide */
static void emit_line(const GfxVertex *a, const GfxVertex *b)
{
    BkVertex *o;
    uint32_t i = R.nv;
    float dx, dy, l, nx, ny;

    if (!room(4, 6))
        return;
    o = R.fb.vtx + i;
    put_vertex(&o[0], a, a->rgba); put_vertex(&o[1], a, a->rgba);
    put_vertex(&o[2], b, b->rgba); put_vertex(&o[3], b, b->rgba);
    if ((attrs() & 8) == 0) {
        o[0].rgba = o[1].rgba = o[2].rgba = o[3].rgba = pack_rgba(b->rgba);
    }
    dx = o[2].x - o[0].x; dy = o[2].y - o[0].y;
    l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-6f) { nx = 0.5f; ny = 0.0f; } else { nx = -dy / l * 0.5f; ny = dx / l * 0.5f; }
    o[0].x += nx; o[0].y += ny; o[1].x -= nx; o[1].y -= ny;
    o[2].x -= nx; o[2].y -= ny; o[3].x += nx; o[3].y += ny;
    R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 1); R.fb.idx[R.ni++] = (uint16_t)(i + 2);
    R.fb.idx[R.ni++] = (uint16_t)i; R.fb.idx[R.ni++] = (uint16_t)(i + 2); R.fb.idx[R.ni++] = (uint16_t)(i + 3);
    R.nv += 4;
}

static void emit_point(const GfxVertex *a)
{
    GfxVertex b = *a;
    b.x += 16;                                        /* 1 GS pixel long: a degenerate-free quad */
    emit_line(a, &b);
}

static void draw_prim(uint32_t type)
{
    const GfxVertex *q = R.q;

    if (type == 6 && wcopy_sprite(&q[0], &q[1]))        /* task 8.8: a strip of the game's same-frame copy of the picture into a work buffer */
        return;
    ensure_state();
    R.st.prims++;
    switch (type) {
    case 0: emit_point(&q[R.nq - 1]); break;
    case 1: case 2: emit_line(&q[0], &q[1]); break;
    case 3: emit_tri(&q[0], &q[1], &q[2], &q[2]); break;
    case 4:
        if (R.strip_odd) emit_tri_c(1, 0, 2);          /* keep the winding of the first triangle */
        else emit_tri_c(0, 1, 2);
        R.strip_odd ^= 1;
        break;
    case 5: emit_tri_c(0, 1, 2); break;
    case 6: emit_sprite(&q[0], &q[1]); break;
    default: break;
    }
}

static void on_vertex(void *u, const GfxVertex *v)
{
    uint32_t type = R.prim & 7;

    (void)u;
    if (!R.drawing)
        return;
    switch (type) {
    case 0:
        R.q[0] = *v; R.nq = 1;
        if (v->kick) draw_prim(0);
        R.nq = 0;
        return;
    case 1: case 3: case 6: {                          /* lists */
        uint32_t need = type == 1 ? 2 : type == 3 ? 3 : 2;
        R.q[R.nq++] = *v;
        if (R.nq == need) {
            if (v->kick) draw_prim(type);
            R.nq = 0;
        }
        return;
    }
    case 2:                                            /* line strip */
        if (R.nq < 2) R.q[R.nq++] = *v; else { R.q[0] = R.q[1]; R.q[1] = *v; }
        if (R.nq == 2 && v->kick) draw_prim(2);
        return;
    case 4: case 5:                                    /* strip / fan */
        if (!v->kick)
            R.strip_odd = 0;                           /* restart */
        if (R.nq < 3) { R.qg[R.nq] = 0; R.q[R.nq++] = *v; }
        else if (type == 4) { R.q[0] = R.q[1]; R.q[1] = R.q[2]; R.q[2] = *v; R.qc[0] = R.qc[1]; R.qc[1] = R.qc[2]; R.qg[0] = R.qg[1]; R.qg[1] = R.qg[2]; R.qg[2] = 0; }
        else { R.q[1] = R.q[2]; R.q[2] = *v; R.qc[1] = R.qc[2]; R.qg[1] = R.qg[2]; R.qg[2] = 0; }
        if (R.nq == 3 && v->kick) draw_prim(type);
        return;
    default:
        unsupported(U_PRIM, type, "PRIM type 7 (reserved)");
        return;
    }
}

/* ------------------------------------------------------------ registers */
static void on_reg(void *u, uint32_t reg, uint64_t d)
{
    (void)u;
    switch (reg) {
    case R_PRIM: R.prim = (uint32_t)(d & 0x7ff); R.nq = 0; R.strip_odd = 0; R.state_dirty = 1; break;
    case R_TEX0_1: R.c[0].tex0 = d; R.state_dirty = 1; break;
    case R_TEX0_2: R.c[1].tex0 = d; R.state_dirty = 1; break;
    case R_TEX2_1: case R_TEX2_2: {                    /* TEX2 reloads PSM, CBP, CPSM, CSM, CSA, CLD of TEX0 */
        Ctx *c = &R.c[reg - R_TEX2_1];
        uint64_t m = (0x3full << 20) | (0x3fffull << 37) | (0xfull << 51) | (1ull << 55) | (0x1full << 56) | (7ull << 61);
        c->tex0 = (c->tex0 & ~m) | (d & m);
        R.state_dirty = 1;
        break;
    }
    case R_TEX1_1: R.c[0].tex1 = d; R.state_dirty = 1; break;
    case R_TEX1_2: R.c[1].tex1 = d; R.state_dirty = 1; break;
    case R_CLAMP_1: R.c[0].clamp = d; R.state_dirty = 1; break;
    case R_CLAMP_2: R.c[1].clamp = d; R.state_dirty = 1; break;
    case R_XYOFFSET_1: R.c[0].xyoffset = d; R.state_dirty = 1; break;
    case R_XYOFFSET_2: R.c[1].xyoffset = d; R.state_dirty = 1; break;
    case R_PRMODECONT: R.prmodecont = d; R.state_dirty = 1; break;
    case R_PRMODE: R.prmode = d; R.state_dirty = 1; break;
    case R_TEXCLUT: R.texclut = d; R.state_dirty = 1; break;
    case R_TEXA: R.texa = d; R.state_dirty = 1; break;
    case R_FOGCOL: R.fogcol = d; break;                /* task 3.3: reaches the 3D uniform block (VQ_FOGCOL), not BkState */
    case R_SCISSOR_1: R.c[0].scissor = d; R.state_dirty = 1; break;
    case R_SCISSOR_2: R.c[1].scissor = d; R.state_dirty = 1; break;
    case R_ALPHA_1: R.c[0].alpha = d; R.state_dirty = 1; break;
    case R_ALPHA_2: R.c[1].alpha = d; R.state_dirty = 1; break;
    case R_TEST_1: R.c[0].test = d; R.state_dirty = 1; break;
    case R_TEST_2: R.c[1].test = d; R.state_dirty = 1; break;
    case R_PABE: R.pabe = d; R.state_dirty = 1; break;
    case R_FBA_1: R.c[0].fba = d; break;               /* state only: forced alpha MSB, not applied */
    case R_FBA_2: R.c[1].fba = d; break;
    case R_FRAME_1: R.c[0].frame = d; R.state_dirty = 1; if (is_display(F(d, 0, 9), F(d, 16, 6), F(d, 24, 6))) R.fld = F(d, 0, 9); break;
    case R_FRAME_2: R.c[1].frame = d; R.state_dirty = 1; break;
    case R_ZBUF_1: R.c[0].zbuf = d; R.state_dirty = 1; break;
    case R_ZBUF_2: R.c[1].zbuf = d; R.state_dirty = 1; break;
    default: break;
    }
}

static void on_gspriv(void *u, uint32_t addr, uint64_t v)
{
    uint32_t fbp, i;
    (void)u;
    if (addr != 0x12000070u && addr != 0x12000090u)    /* DISPFB1 / DISPFB2 */
        return;
    fbp = (uint32_t)(v & 0x1ff);
    for (i = 0; i < R.ndispfb; i++)
        if (R.dispfb[i] == fbp)
            return;
    if (R.ndispfb < MAX_DISPFB) {
        R.dispfb[R.ndispfb++] = fbp;
        R.state_dirty = 1;
    }
}

/* ------------------------------------------------------------ frame handling (decision 1) */
static void frame_end(void)
{
    if (!R.frame_open)
        return;
    vu1hle_flush();
    flush_batch();
    bk_present();
    R.frame_open = 0;
    R.st.frames_drawn++;
}

#ifdef VU1_IDENT
extern uint32_t vu1_ident_tick;
#endif
/* ---- Task 6.28: the option A governor (key c3d_gov=1, env ZERO_C3D_GOV; port/render/pace_gov.h). Off: render_tick_drawn_t is exactly the field rule. ---- */
static Gov gov_g;
static int gov_on;                                /* decided once with the draw field (cfg_done) */
static uint32_t gov_asked;                        /* newest tick anyone (game thread, render thread) asked about: a new schedule entry starts after it */
static uint64_t gov_last_us;
static uint32_t gov_nlog;
static struct { uint32_t a, b, us, us20, us10; } gov_sim[8];  /* ZERO_GOV_SIM=a-b:ms[:ms20[:ms10]],...: ticks a..b-1 take ms per tick (ms20 while the governor is at 20 or 15 fps, ms10 at 10 fps (task 6.88), each default the one before) and are 3D (Linux gate: a slow stretch without a slow machine; the clock is not read then) */
static int gov_nsim;
static uint32_t evsim_a, evsim_b, gov_ev_ticks, gov_ev_prev, gov_ev_run, gov_ev_gap;                  /* ZERO_EVSYNC_SIM=a-b: ticks a..b-1 count as an event scene (Linux gate for routes without one) */
int port_event_active(void) __attribute__((weak));   /* hal/devskip.c: an in-engine event scene runs */
uint64_t plat_time_us(void) __attribute__((weak));

static void gov_cfg(uint32_t draw_field)
{
    const char *e = getenv("ZERO_C3D_GOV"), *sm = getenv("ZERO_GOV_SIM"), *ev = getenv("ZERO_EVSYNC");
    int g1 = e && atoi(e), e1 = ev && atoi(ev);     /* task 6.88: ZERO_EVSYNC=1 runs the governor for event scenes only (class 4); the backend's present spacing is left to c3d_pace */
    gov_on = (g1 || e1) && draw_field != RENDER_DRAW_ALL;
    if (!gov_on) return;
    gov_init(&gov_g, draw_field);
    gov_g.c.variant = g1 && atoi(e) == 2 ? 2u : 1u;
    gov_g.c.evonly = !g1;
    if ((ev = getenv("ZERO_EVSYNC_SIM")) && sscanf(ev, "%u-%u", &evsim_a, &evsim_b) != 2) evsim_a = evsim_b = 0;
    if ((e = getenv("ZERO_GOV_DN")) && atoi(e)) gov_g.c.dn_us = (uint32_t)atoi(e);           /* test / tuning only */
    while (sm && *sm && gov_nsim < 8) {
        unsigned a, b, ms, m2 = 0, m3 = 0; int n = 0, n2 = 0;
        if (sscanf(sm, "%u-%u:%u%n", &a, &b, &ms, &n) < 3 || !n) break;
        sm += n;
        if (*sm == ':' && sscanf(sm, ":%u%n", &m2, &n2) == 1) { sm += n2; if (*sm == ':' && sscanf(sm, ":%u%n", &m3, &n2) == 1) sm += n2; }
        gov_sim[gov_nsim].a = a; gov_sim[gov_nsim].b = b; gov_sim[gov_nsim].us = ms * 1000u; gov_sim[gov_nsim].us20 = (m2 ? m2 : ms) * 1000u; gov_sim[gov_nsim].us10 = (m3 ? m3 : m2 ? m2 : ms) * 1000u; gov_nsim++;
        if (*sm == ',') sm++;
    }
}

extern int32_t port_evlag_lag(void) __attribute__((weak));       /* hal/evlag.c (task 7.13) */
/* task 7.13: for the log of hal/evlag.c (game thread): the rate class (2..5) and the number of switches. Written by the render thread (gov_tick), read here with relaxed loads: a log value. */
void render_gov_state(uint32_t *period, uint32_t *switches)
{
    *period = gov_on ? __atomic_load_n(&gov_g.period, __ATOMIC_RELAXED) : 0u;
    *switches = gov_on ? __atomic_load_n(&gov_g.switches, __ATOMIC_RELAXED) : 0u;
}

static void gov_marker(uint32_t tick)
{
    uint64_t now = plat_time_us ? plat_time_us() : 0;
    uint32_t u = GOV_TICK_US, m = R.frame_mscal, sw, i;
    int sim = 0;
    for (i = 0; i < (uint32_t)gov_nsim; i++)
        if (tick >= gov_sim[i].a && tick < gov_sim[i].b) { u = gov_g.period == 5 ? gov_sim[i].us10 : gov_g.period >= 3 ? gov_sim[i].us20 : gov_sim[i].us; m = 1000; sim = 1; }
    if (!sim && gov_nsim == 0 && gov_last_us) u = (uint32_t)(now - gov_last_us);
    gov_last_us = now;
    if ((tick >= evsim_a && tick < evsim_b) || (port_event_active && port_event_active())) { gov_ev_run++; gov_ev_gap = 0; } else { gov_ev_run = 0; gov_ev_gap++; }
    /* a message-only event lasts a tick or a few: not a scene (begins after 12 ticks). Task 6.90: the scene ends only after 30 ticks without an event: a movie inside a scene leaves the mode
     * for ~12 ticks around it (p16: ends at 8891, begins again at 8903) and the schedule must carry on across it. */
    if (!gov_g.ev && gov_ev_run >= 12) gov_g.ev = 1; else if (gov_g.ev && gov_ev_gap >= 30) gov_g.ev = 0;
    gov_ev_ticks += gov_g.ev;
    if (gov_g.ev != gov_ev_prev && gov_nlog++ < 200) plat_log("gov: tick %u: event scene %s\n", (unsigned)tick, gov_g.ev ? "begins" : "ends");
    gov_ev_prev = gov_g.ev;
    gov_g.lag = port_evlag_lag ? port_evlag_lag() : GOV_LAG_NONE;      /* task 7.13: the game thread's measurement (hal/evlag.c; one relaxed atomic, a stale value is a tick late at most); GOV_LAG_NONE when it does not run */
    sw = gov_tick(&gov_g, tick, u, m, __atomic_load_n(&gov_asked, __ATOMIC_RELAXED));
    if (sw && gov_nlog++ < 200)
        plat_log("gov: tick %u: %s (switch %u; mean interval %.2f ms over %u ticks, %.1f ticks/s, new schedule from tick %u)\n", (unsigned)tick, sw == 5 ? "-> 10 fps (event scene)" : sw == 4 ? "-> 15 fps (event scene)" : sw == 3 ? "30 -> 20 fps" : "20 -> 30 fps",
                 (unsigned)gov_g.switches, (double)gov_g.last_mean / 1000.0, (unsigned)gov_g.c.win, (double)gov_g.last_tps10 / 10.0, (unsigned)gov_g.s.e[(gov_g.s.n - 1u) % GOV_NSCHED].from);
}

static void on_tick(void *u, uint32_t tick, uint32_t field)
{
    uint32_t drawn_before = R.frame_open;

    (void)u;
    if (gov_on) gov_marker(tick);
    rp_blit_flush();
    if (R.frame_open)
        frame_end();
    else if (R.tick)
        R.st.frames_dropped++;
    rp_free_dead();
    R.st.last_mscal = R.frame_mscal;
    if (R.stats_file && R.tick)                        /* tick, drawn, draws, triangles, assembled primitives, MSCALs of the interval that just ended */
        fprintf(R.stats_file, "%u %u %u %u %u %u\n", (unsigned)tick, (unsigned)drawn_before, (unsigned)R.st.last_draws, (unsigned)R.st.last_tris,
                (unsigned)(R.st.prims - R.prims_at_start), (unsigned)R.frame_mscal);
    R.prims_at_start = R.st.prims;
    R.frame_mscal = 0;
    R.st.last_draws = R.st.last_tris = 0;
    R.tick = tick; R.field = field;
#ifdef VU1_IDENT
    vu1_ident_tick = tick;
#endif
    R.drawing = render_tick_drawn_t(tick, field);
    gfx_sink_vertex_idle = R.vtxskip && !R.drawing && gfx_sink_vertex_only(render_sink());                              /* task 6.53 */
    gfx_sink_gifskip = R.gifskip && !R.drawing && gfx_sink_vertex_only(render_sink());                                  /* task 6.62 */
    gfx_sink_unpack_flg = R.drawing || R.keep_unp || vu1hle_oracle_force();     /* task 6.4: a tick that is not drawn needs no batch descriptors (ZERO_RENDER_KEEP_UNP=1 keeps them) */
    R.nq = 0; R.strip_odd = 0;
    if (R.drawing) {
        texcache_frame(tick + 1);
        bk_frame_begin(&R.fb, tick + 1);
        vu1hle_frame_begin();
        R.nv = R.ni = R.batch_first = 0;
        R.cur_valid = 0; R.cur_sent = 0;
        R.frame_open = 1;
        R.state_dirty = 1;
    }
    if (render_diag_on && bk_diag_note) {
        uint32_t d[5] = { 0, 0, 0, 0, 0 };
        if (port_dskip_stats) port_dskip_stats(d);
        bk_diag_note("dump: tick %u field %u: %s (draw field %u, %u frames drawn, %u dropped so far); dskip %s (builds %u, dropped-tick chains %u, lost %u, wasted %u)\n", (unsigned)tick, (unsigned)field,
                     R.drawing ? "DRAWN" : "DROPPED", (unsigned)R.draw_field, (unsigned)R.st.frames_drawn, (unsigned)R.st.frames_dropped, d[0] ? "on" : "off", (unsigned)d[1], (unsigned)d[2], (unsigned)d[3], (unsigned)d[4]);
    }
}

static void on_event(void *u, uint32_t code, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    (void)u; (void)a; (void)b; (void)c; (void)d;
    if (code == GFXT_EV_GSRESET) {
        memset(R.c, 0, sizeof R.c);
        R.prim = 0; R.nq = 0; R.state_dirty = 1;
    }
}

/* an upload / local copy into pages of an off-screen target: its rendered pixels are gone from VRAM, textures there come from the model again */
static void invalidate_targets(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t i, u0, u1, ph;

    gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &u0, &u1);
    for (i = 0; i < R.ntg; i++) {
        uint32_t e0 = R.tg[i].fbp * 32, e1;
        ph = (R.tg[i].psm == 2 || R.tg[i].psm == 10) ? 64 : 32;
        e1 = e0 + R.tg[i].fbw * ((R.tg[i].h + ph - 1) / ph + 0) * 32 - 1;
        if (u0 <= e1 && u1 >= e0)
            R.tg[i].valid = 0;
    }
}

/* ------------------------------------------------------------ retained pictures (task 8.3) */
/* task 6.97 rpfast=0|1 (ZERO_RPFAST, default 1): the row hashes of the retained pictures (a read-back's rows against the rows of a later upload) are compared with each other only, never stored
 * anywhere else, so any function of the bytes will do as long as both sides use the same one. The byte-at-a-time FNV (64 bit multiply per byte, about 9 cycles a byte on the ARM11) hashed
 * 0.5 MB per upload of a finder strip that matched (host route @kimono: 16 uploads per shown frame in ticks 12,600-12,980); two 32 bit lanes over words are 4 to 6 times cheaper and read the same bytes. */
static int rpfast_on(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_RPFAST"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}
static uint64_t row_hash(const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t i;
    if (rpfast_on()) {
        uint32_t h1 = 0x9e3779b9u, h2 = 0x7f4a7c15u, k, w[4];
#define RH_PAIR(a, c) { h1 = ((h1 >> 13 | h1 << 19) ^ (a)) * 0x85ebca6bu + (c) * 0xc2b2ae35u; h2 = (((h2 >> 19 | h2 << 13) ^ (a)) * 0x27d4eb2fu) ^ (c); }
        for (k = 0; k + 16 <= n; k += 16) {
            __builtin_prefetch(b + k + 96);
            memcpy(w, b + k, 16);
            RH_PAIR(w[0], w[1]) RH_PAIR(w[2], w[3])
        }
        for (; k < n; k++) { uint32_t a = b[k]; RH_PAIR(a, 0u) }       /* the tail (rows are whole words, so this is for odd callers only) */
#undef RH_PAIR
        h1 ^= n; h2 += n * 0x2545f491u;
        h1 ^= h1 >> 16; h1 *= 0x7feb352du; h1 ^= h1 >> 15; h1 *= 0x846ca68bu; h1 ^= h1 >> 16;
        h2 += h1; h2 ^= h2 >> 16; h2 *= 0x7feb352du; h2 ^= h2 >> 15; h2 *= 0x846ca68bu; h2 ^= h2 >> 16;
        return (uint64_t)h2 << 32 | h1;
    }
    for (i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/* 0: not a display field buffer, 1: the one drawn into (the display as drawn so far), 2: the other one (the last presented picture) */
static uint32_t rp_field(uint32_t bp)
{
    uint32_t i;
    if (bp & 31u)
        return 0;
    for (i = 0; i < R.ndispfb; i++)
        if (R.dispfb[i] * 32 == bp)
            return R.dispfb[i] == R.fld ? 1u : 2u;
    return 0;
}

static void rp_free_dead(void)
{
    uint32_t i;
    for (i = 0; i < MAX_DEAD; i++)
        if (R.ret.dead[i] && R.st.frames_drawn >= R.ret.dead_at[i] + 2) {     /* the texture rule of backend.h: destroyed two drawn frames after its last use */
            bk_texture_destroy(R.ret.dead[i]);
            R.ret.dead[i] = 0;
        }
}

static int snap_free_on(void)                       /* task 6.16 snapfree=0|1 (ZERO_SNAP_FREE, default 1): retired snapshots are destroyed at once instead of two drawn frames later */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_SNAP_FREE"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}

static void rp_retire(int i)
{
    uint32_t k, oldest = 0;
    Retained *r = &R.ret;
    if (R.frame_open) {                               /* task 6.93: a draw of the open batch may still sample this snapshot (the first of two shimmer effects in a tick): it reaches the backend before the slot is given back, else the backend draws it untextured */
        vu1hle_flush();
        flush_batch();
    }
    for (k = 0; k < MAX_ALIAS; k++)
        if (r->al[k].live && r->al[k].snap == i) r->al[k].live = 0;
    for (k = 0; k < MAX_RB; k++)
        if (r->rb[k].live && r->rb[k].snap == i) r->rb[k].live = 0;
    if (snap_free_on()) {                             /* task 6.16: a snapshot lives in a GPU slot that is rewritten in stream order, behind the draws that sampled it: the slot is free now (backend.h) */
        bk_texture_destroy(r->sn[i].tex);
        r->sn[i].tex = 0;
        return;
    }
    for (k = 0; k < MAX_DEAD; k++)
        if (!r->dead[k]) break;
    if (k == MAX_DEAD) {                              /* full: the oldest goes now (it has been waiting longest) */
        for (k = 1; k < MAX_DEAD; k++)
            if (r->dead_at[k] < r->dead_at[oldest]) oldest = k;
        bk_texture_destroy(r->dead[oldest]);
        k = oldest;
    }
    r->dead[k] = r->sn[i].tex; r->dead_at[k] = r->sn[i].last_use;      /* task 8.8: two drawn frames after the LAST USE (backend.h), not after the retirement (a picture retired late goes sooner) */
    r->sn[i].tex = 0;
}

/* A snapshot of the display source `src` (1 as drawn so far, 2 previous picture) as of this point of the stream; the one taken before is reused if nothing was drawn since. -1: the backend cannot. */
/* the snapshot taken at this very point of the stream (nothing was drawn since), or -1 */
static int rp_snap_reuse(uint32_t src)
{
    uint32_t i, gen = R.st.prims + R.st.mscal;
    for (i = 0; i < MAX_SNAP; i++)
        if (R.ret.sn[i].tex && R.ret.sn[i].src == src && R.ret.sn[i].gen == gen && R.ret.sn[i].tick == R.tick)
            return (int)i;
    return -1;
}
static int rp_snap_used(int i);
static int wc_now;                                      /* task 8.8: the snapshot being taken is for a copy made by draws (wcopy_sprite) */
static int rp_snap(uint32_t src)
{
    Retained *r = &R.ret;
    uint32_t i, gen = R.st.prims + R.st.mscal, pick = 0;
    BkTexture t;

    if ((i = (uint32_t)rp_snap_reuse(src)) != 0xffffffffu)
        return (int)i;
    for (i = 0; i < MAX_SNAP; i++)                      /* task 8.8: a snapshot of a work buffer copy that nothing refers to any more can never be used again: its slot (512 KiB of VRAM on the 3DS) goes back now */
        if (r->sn[i].tex && r->sn[i].wc && r->sn[i].tick != R.tick && !rp_snap_used((int)i))
            rp_retire((int)i);
    t = bk_target_snapshot(src == 1 ? 0 : BK_TARGET_PREV);
    if (!t)
        return -1;
    for (i = 0; i < MAX_SNAP; i++)
        if (!r->sn[i].tex) { pick = i; break; }
        else if (r->sn[i].last_use < r->sn[pick].last_use || !r->sn[pick].tex) pick = i;
    if (r->sn[pick].tex)
        rp_retire((int)pick);
    r->sn[pick].tex = t; r->sn[pick].src = src; r->sn[pick].gen = gen; r->sn[pick].tick = R.tick; r->sn[pick].last_use = R.st.frames_drawn; r->sn[pick].wc = (uint8_t)wc_now;
    return (int)pick;
}

static int rp_snap_used(int i)
{
    uint32_t k;
    for (k = 0; k < MAX_ALIAS; k++)
        if (R.ret.al[k].live && R.ret.al[k].snap == i) return 1;
    for (k = 0; k < MAX_RB; k++)
        if (R.ret.rb[k].live && R.ret.rb[k].snap == i) return 1;
    return R.ret.pend.live && R.ret.pend.tex == R.ret.sn[i].tex;
}

static RetAlias *rp_alias_find(uint32_t bp, int create)
{
    uint32_t i, free_ = MAX_ALIAS;
    for (i = 0; i < MAX_ALIAS; i++) {
        if (R.ret.al[i].live && R.ret.al[i].bp == bp)
            return &R.ret.al[i];
        if (!R.ret.al[i].live && free_ == MAX_ALIAS) free_ = i;
    }
    if (!create)
        return 0;
    if (free_ == MAX_ALIAS) free_ = R.ret.rb_next++ % MAX_ALIAS;     /* all taken: replace one */
    memset(&R.ret.al[free_], 0, sizeof R.ret.al[free_]);
    R.ret.al[free_].bp = bp; R.ret.al[free_].snap = -1;
    return &R.ret.al[free_];
}

/* `npx` more pixels of GS memory at bp now equal picture `snap` (an upload of the bytes handed out by the read-back, or a copy of a field buffer / of an alias). All of 640x224: usable as a texture. */
static void rp_alias_add(uint32_t bp, int snap, uint32_t npx)
{
    RetAlias *a = rp_alias_find(bp, 1);
    if (!a->live || a->snap != snap) {
        int old = a->live ? a->snap : -1;
        a->live = 1; a->snap = (int8_t)snap; a->cov = 0;
        if (old >= 0 && R.ret.sn[old].wc && R.ret.sn[old].tex && !rp_snap_used(old))     /* task 8.8: a work buffer is refilled every frame: the picture it held is no longer needed, its slot goes back (after the 2 frame rule) */
            rp_retire(old);
    }
    a->cov += npx;
    if (a->cov > FIELD_W * FIELD_H * 4u) a->cov = FIELD_W * FIELD_H * 4u;
}

/* GS memory overlapping this write no longer holds a retained picture */
static void rp_alias_kill(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t i, u0, u1, a0, a1;
    gsmem_rect_blocks(psm, bp, bw, x, y, w, h, &u0, &u1);
    for (i = 0; i < MAX_ALIAS; i++) {
        if (!R.ret.al[i].live)
            continue;
        gsmem_rect_blocks(0, R.ret.al[i].bp, 10, 0, 0, FIELD_W, FIELD_H, &a0, &a1);
        if (u0 <= a1 && u1 >= a0)
            R.ret.al[i].live = 0;
    }
}

static int rp_sample(const TexKey *k, TexInfo *ti)
{
    RetAlias *a;
    RetSnap *sn;
    if (k->psm != 0 || k->tbw != 10 || k->tw != 10 || k->th != 8)
        return 0;
    a = rp_alias_find(k->tbp0, 0);
    if (!a || a->snap < 0 || a->cov < FIELD_W * FIELD_H || !R.ret.sn[a->snap].tex)
        return 0;
    sn = &R.ret.sn[a->snap];
    sn->last_use = R.st.frames_drawn;
    memset(ti, 0, sizeof *ti);
    ti->tex = sn->tex; ti->su = 1024.0f / 640.0f; ti->sv = 256.0f / 224.0f; ti->wrap_s = ti->wrap_t = 0xff; ti->from_target = 1;
    texcache_note_target(1);
    return 1;
}

/* A restore of retained picture `tex` into columns x0..x1 of the display (a GS local->local copy into the field buffer drawn into). The game copies in 64 pixel strips: coalesced. */
static void rp_blit(BkTexture tex, uint32_t x0, uint32_t x1)
{
    Retained *r = &R.ret;
    if (r->pend.live && r->pend.tex == tex && r->pend.x1 == x0) { r->pend.x1 = x1; return; }
    rp_blit_flush();
    r->pend.live = 1; r->pend.tex = tex; r->pend.x0 = x0; r->pend.x1 = x1;
}

static void rp_blit_flush(void)
{
    BkState s;
    BkVertex *v;
    uint32_t first, n0;
    float xa, xb, ya = 0.0f, yb = SCR_H;
    static const uint16_t quad[6] = { 0, 1, 2, 2, 1, 3 };
    uint32_t i;

    if (!R.ret.pend.live)
        return;
    R.ret.pend.live = 0;
    if (!R.frame_open || !R.ret.pend.tex)                 /* a tick that is not drawn: the picture of the last drawn tick stays */
        return;
    vu1hle_flush();
    flush_batch();
    if (!room(4, 6))
        return;
    memset(&s, 0, sizeof s);
    s.target = 0; s.texture = R.ret.pend.tex;
    s.scissor[2] = (uint16_t)SCR_W; s.scissor[3] = (uint16_t)SCR_H;
    s.blend = BK_BLEND_OFF; s.depth_func = BK_DEPTH_ALWAYS; s.depth_write = 0; s.atest_func = BK_ATEST_ALWAYS; s.color_mask = 15;
    s.cull = BK_CULL_NONE; s.tev = BK_TEV_DECAL_RGB; s.wrap_s = s.wrap_t = BK_WRAP_CLAMP;
    xa = (float)R.ret.pend.x0 * 0.5f; xb = (float)R.ret.pend.x1 * 0.5f;
    n0 = R.nv; first = R.ni;
    v = R.fb.vtx + n0;
    for (i = 0; i < 4; i++) {                           /* u,v: the texture is the whole 320x240 picture, GS pixel (x, y) of the 640x224 field at (x/640, y/224) */
        v[i].x = (i & 1) ? xb : xa; v[i].y = (i & 2) ? yb : ya; v[i].z = 0.0f;
        v[i].u = (i & 1) ? (float)R.ret.pend.x1 / 640.0f : (float)R.ret.pend.x0 / 640.0f; v[i].v = (i & 2) ? 1.0f : 0.0f;
        v[i].rgba = 0xffffffffu;
    }
    for (i = 0; i < 6; i++)
        R.fb.idx[R.ni + i] = (uint16_t)(n0 + quad[i]);
    R.nv += 4; R.ni += 6;
    bk_set_state(&s);
    bk_draw(first, 6);
    R.batch_first = R.ni;
    R.st.draws++; R.st.tris += 2; R.st.last_draws++; R.st.last_tris += 2;
    R.cur_valid = 0; R.state_dirty = 1;
    for (i = 0; i < MAX_SNAP; i++)
        if (R.ret.sn[i].tex == R.ret.pend.tex) R.ret.sn[i].last_use = R.st.frames_drawn;
}

/* GS->EE read of a field buffer, 32 bit colour (sceGsExecStoreImage of CaptureScreen / CopyScreenToBuffer ...). Returns 1 if served. */
static int rp_readback(const GfxXfer *x, uint8_t *dst, uint32_t nbytes)
{
    uint32_t sbp = x->f[0], sbw = x->f[1], sx = x->f[3], sy = x->f[4], w = x->f[10], h = x->f[11], kind = rp_field(sbp), py, px, last = 0xffffffffu;
    uint32_t ox0, ow, row[FIELD_W / 2 + 2], *out = (uint32_t *)(void *)dst;
    int sn, real = 1;
    RetRb *rb;

    if (!kind || sbw != 10 || !w || !h || sx + w > FIELD_W || sy + h > FIELD_H || (w * h * 4) > nbytes || (uintptr_t)dst & 3u)
        return 0;
    rp_blit_flush();
    if (R.frame_open) {
        vu1hle_flush();
        flush_batch();
    }
    ox0 = sx / 2; ow = (sx + w - 1) / 2 - ox0 + 1;
    if (gfx_rb_nodata)                                 /* task 8.4: the game does not use these pixels (display-only copy): zeros, the snapshot and the alias are what matters */
        real = 0;
    for (py = 0; py < h && real; py++) {               /* the picture is 320x240: GS pixel (x, y) of the 640x224 field is output pixel (x/2, y*240/224); alpha is written as GS 1.0 */
        uint32_t oy = (sy + py) * 240 / 224;
        if (oy != last) {
            real = bk_target_read(kind == 1 ? 0 : BK_TARGET_PREV, ox0, oy, ow, 1, row);
            last = oy;
        }
        if (real)
            for (px = 0; px < w; px++)
                out[py * w + px] = (row[(sx + px) / 2 - ox0] & 0x00ffffffu) | 0x80000000u;
    }
    if (!real)
        memset(dst, 0, (size_t)w * h * 4);
    if (!real && !gfx_rb_nodata && !(R.ret.warned & 1u)) {
        R.ret.warned |= 1u;
        plat_log("render: GS colour readback of a display field buffer: the picture is retained on the GPU, this backend cannot return its pixels (the game reads zeros)\n");
    }
    sn = -1;                                           /* real pixels = data the game converts on the CPU (the photo): no snapshot (task 8.4: a snapshot slot is 512 KiB of VRAM and the alias is only for pictures that are uploaded again) */
    if (!real) {
        sn = rp_snap(kind);
        if (sn < 0)
            return 0;                                  /* the backend keeps no pictures: the GS model answers (zeros) as before */
    }
    rb = &R.ret.rb[R.ret.rb_next++ % MAX_RB];
    memset(rb, 0, sizeof *rb);
    rb->live = 1; rb->snap = (int8_t)sn; rb->dst = (uint32_t)(uintptr_t)dst; rb->x = sx; rb->y = sy; rb->w = w; rb->h = h;
    for (py = 0; py < h; py++)
        rb->rowhash[py] = row_hash(dst + (size_t)py * w * 4, w * 4);
    return 1;
}

/* host->local upload of CT32 pixels: if it is the very picture a read-back handed out (same bytes, same place), GS memory at bp holds the retained picture */
static void rp_image(const GfxXfer *x, const uint8_t *data, uint32_t n)
{
    uint32_t dbp = x->f[5], dbw = x->f[6], dpsm = x->f[7], dx = x->f[8], dy = x->f[9], w = x->f[10], h = x->f[11], i, k;
    uint32_t sa = x->src_addr;

    if (dpsm == 0 && dbw == 10 && dx == 0 && w && h && sa && n >= w * h * 4 && !(sa & 3u)) {
        for (k = 0; k < MAX_RB; k++) {
            RetRb *rb = &R.ret.rb[k];
            uint32_t off, r0;
            if (!rb->live || rb->snap < 0 || rb->w != w || rb->x != 0 || sa < rb->dst || sa + w * h * 4 > rb->dst + rb->w * rb->h * 4)
                continue;
            off = sa - rb->dst;
            if (off % (w * 4))
                continue;
            r0 = off / (w * 4);
            if (rb->y + r0 != dy)
                continue;
            for (i = 0; i < h && row_hash(data + (size_t)i * w * 4, w * 4) == rb->rowhash[r0 + i]; i++) {}
            if (i == h) {
                rp_alias_add(dbp, rb->snap, w * h);
                return;
            }
        }
    }
    rp_alias_kill(dpsm, dbp, dbw, dx, dy, w, h);
}

/* GS local->local copy (TRXDIR 2) of CT32 640 wide areas */
static void rp_xfer(const GfxXfer *x)
{
    uint32_t sbp = x->f[0], sbw = x->f[1], spsm = x->f[2], sx = x->f[3], sy = x->f[4], dbp = x->f[5], dbw = x->f[6], dpsm = x->f[7], dx = x->f[8], dy = x->f[9], w = x->f[10], h = x->f[11];
    uint32_t sf, df;
    RetAlias *sa;
    int sn;

    if (spsm != 0 || dpsm != 0 || sbw != 10 || dbw != 10 || sx != dx || sy != dy || !w || !h) {
        rp_alias_kill(dpsm, dbp, dbw, dx, dy, w, h);
        return;
    }
    sf = rp_field(sbp); df = rp_field(dbp);
    sa = rp_alias_find(sbp, 0);
    if (sa && (sa->snap < 0 || sa->cov < FIELD_W * FIELD_H || !R.ret.sn[sa->snap].tex))
        sa = 0;
    if (df) {                                           /* into a field buffer: a restore. Only the buffer drawn into is the picture the port shows */
        if (df != 1) return;
        if (sf == 2) rp_blit(bk_target_texture(BK_TARGET_PREV), dx, dx + w);
        else if (!sf && sa) { R.ret.sn[sa->snap].last_use = R.st.frames_drawn; rp_blit(R.ret.sn[sa->snap].tex, dx, dx + w); }
        return;
    }
    if (sf) {                                           /* field -> elsewhere: that address now holds the picture */
        rp_blit_flush();
        if (rp_snap_reuse(sf) < 0 && R.frame_open) { vu1hle_flush(); flush_batch(); }       /* nothing drawn since the snapshot of the strip before: no flush (the 10 strips of one copy stay one batch) */
        sn = rp_snap(sf);
        if (sn >= 0) rp_alias_add(dbp, sn, w * h);
        else rp_alias_kill(dpsm, dbp, dbw, dx, dy, w, h);
    } else if (sa)                                      /* alias -> elsewhere */
        rp_alias_add(dbp, sa->snap, w * h);
    else
        rp_alias_kill(dpsm, dbp, dbw, dx, dy, w, h);
}

/* Task 8.8 (docs/phase8/8.8-work-buffer-copies.md). The US/EU game copies the picture into its work buffer 0x1a40 with DRAWS (LocalCopyLtoLDraw: 10 sprites of 64 x 224, FRAME = the work
 * buffer, TEX0 = the field buffer, 1:1, decal, blend and alpha test off), then draws the deformed / filtered picture from 0x1a40 into the field. A work buffer is not the display: such a
 * strip is a local->local copy exactly like the TRXDIR copy of the JP game (rp_xfer: a snapshot of the picture as drawn so far, and GS memory at 0x1a40 "holds" it), not a draw.
 * Returns 1 if the sprite was taken as a copy; anything else that draws into a work buffer goes to a real off-screen target (build_state). */
static int wcopy_sprite(const GfxVertex *p0, const GfxVertex *p1)
{
    const Ctx *c = &R.c[(R.prim >> 9) & 1];
    uint32_t a = attrs(), fbp = F(c->frame, 0, 9), sbp = F(c->tex0, 0, 14), t0h = (uint32_t)(c->tex0 >> 32);
    int32_t ox = (int32_t)F(c->xyoffset, 0, 16), oy = (int32_t)(F(c->xyoffset, 32, 16) & ~15u), x0, x1, y0, y1, d;
    uint32_t dx, dy, w, h;
    GfxXfer x;

    if (F(c->frame, 16, 6) != 10 || F(c->frame, 24, 6) != 0 || F(c->frame, 32, 32) != 0 || is_display(fbp, 10, 0))
        return 0;                                          /* not CT32 640 wide, a write mask, or the field itself */
    if (!((a >> 4) & 1) || ((a >> 6) & 1) || !((a >> 8) & 1) || F(c->test, 0, 1) || F(c->test, 14, 1))
        return 0;                                          /* untextured, blended, ST coordinates, alpha test, DATE */
    if (F(c->tex0, 20, 6) != 0 || F(c->tex0, 14, 6) != 10 || F(c->tex0, 26, 4) != 10 || F(c->tex0, 30, 4) != 8 || (t0h >> 3 & 3) != 1 || (sbp & 31u) || !rp_field(sbp))
        return 0;                                          /* the source must be a field buffer (CT32, 1024 x 256 window), decal */
    x0 = (int32_t)p0->x - ox; x1 = (int32_t)p1->x - ox; y0 = (int32_t)p0->y - oy; y1 = (int32_t)p1->y - oy;
    if (x1 <= x0 || y1 <= y0 || x0 < 0 || y0 < 0 || x1 > 640 * 16 + 16 || y1 > 224 * 16 + 16)
        return 0;
    d = (int32_t)p0->u - x0; if (d < -16 || d > 16) return 0;     /* 1:1: the same pixels of the source (the game's strips are a half pixel narrower) */
    d = (int32_t)p1->u - x1; if (d < -16 || d > 16) return 0;
    d = (int32_t)p0->v - y0; if (d < -16 || d > 16) return 0;
    d = (int32_t)p1->v - y1; if (d < -16 || d > 16) return 0;
    dx = (uint32_t)x0 / 16; dy = (uint32_t)y0 / 16;
    w = ((uint32_t)(x1 - x0) + 15) / 16; h = ((uint32_t)(y1 - y0) + 15) / 16;
    if (dx + w > FIELD_W) w = FIELD_W - dx;
    if (dy + h > FIELD_H) h = FIELD_H - dy;
    memset(&x, 0, sizeof x);
    x.kind = 2;
    x.f[0] = sbp; x.f[1] = 10; x.f[2] = 0; x.f[3] = dx; x.f[4] = dy;
    x.f[5] = fbp * 32; x.f[6] = 10; x.f[7] = 0; x.f[8] = dx; x.f[9] = dy; x.f[10] = w; x.f[11] = h;
    invalidate_targets(0, x.f[5], 10, dx, dy, w, h);
    if (dx == 0 && dy == 0 && rp_snap_reuse(rp_field(sbp)) < 0) {      /* the first strip of a refill of the work buffer: the picture it held is gone, give its slot back before the new one is taken (peak of one slot less) */
        RetAlias *a = rp_alias_find(x.f[5], 0);
        if (a && a->snap >= 0 && R.ret.sn[a->snap].wc) {
            int old = a->snap;
            a->live = 0;
            if (R.ret.sn[old].tex && !rp_snap_used(old)) rp_retire(old);
        }
    }
    wc_now = 1;
    rp_xfer(&x);
    wc_now = 0;
    R.st.wcopies++;
    /* The GS draw also wrote Z = 0 (ZMSK 0, ZTST ALWAYS) over the display's Z buffer, which is what lets the draws that follow (ZTST GEQUAL) pass. Keep that: the same strip
     * into the display with the colour mask off. (Not counted as a primitive: the snapshot of the next strip must be reused.) */
    R.wc_depth = 1; R.state_dirty = 1;
    ensure_state();
    emit_sprite(p0, p1);
    R.wc_depth = 0; R.state_dirty = 1;
    return 1;
}

static int on_image(void *u, const GfxXfer *x, const uint8_t *data, uint32_t n)
{
    (void)u;
    invalidate_targets(x->f[7], x->f[5], x->f[6], x->f[8], x->f[9], x->f[10], x->f[11]);
    rp_blit_flush();
    rp_image(x, data, n);
    R.state_dirty = 1;                                 /* GS memory changes: the bound texture is validated again at the next primitive (2.3) */
    return texcache_image(x, data, n);
}

static void on_xfer(void *u, const GfxXfer *x)
{
    (void)u;
    if (x->kind == 2) {                                /* local->local copy writes the model */
        invalidate_targets(x->f[7], x->f[5], x->f[6], x->f[8], x->f[9], x->f[10], x->f[11]);
        rp_xfer(x);
        R.state_dirty = 1;
    }
}

static int on_readback(void *u, const GfxXfer *x, uint8_t *dst, uint32_t nbytes)
{
    uint32_t spsm = x->f[2], sbp = x->f[0], w = x->f[10], h = x->f[11], i, bytes;
    const Ctx *c = &R.c[0];

    (void)u;
    if (gfx_rb_nodata && spsm != 0) {                  /* task 8.4: a depth probe answered from the last frame by the game thread: nothing to fetch, no batch flush */
        memset(dst, 0, nbytes);
        return 1;
    }
    if (spsm == 0)
        return rp_readback(x, dst, nbytes);
    if (!(spsm == 0x30 || spsm == 0x31 || spsm == 0x32 || spsm == 0x3a))
        return 0;
    if (sbp != F(c->zbuf, 0, 9) * 32)
        return 0;
    bytes = spsm == 0x30 ? 4 : spsm == 0x31 ? 3 : 2;
    if (!R.frame_open || w * h * bytes > nbytes)
        return 0;
    vu1hle_flush();
    flush_batch();
    for (i = 0; i < w * h; i++) {
        uint32_t px = x->f[3] + i % w, py = x->f[4] + i / w, z = 0, k;
        if (!bk_read_depth(0, (uint32_t)((float)px * 0.5f), (uint32_t)((float)py * (SCR_H / 224.0f)), 1, 1, &z))
            return 0;
        if (spsm == 0x32 || spsm == 0x3a)
            z >>= 8;
        for (k = 0; k < bytes; k++)
            dst[i * bytes + k] = (uint8_t)(z >> (8 * k));
    }
    return 1;
}

static void on_mscal(void *u, const GfxMscal *m)
{
    (void)u;
    R.st.mscal++;
    R.frame_mscal++;
    rp_blit_flush();
    if (m->cmd == 0x17 || !(R.drawing && R.frame_open)) {       /* MSCNT only continues the draw: no work, no stage (d) clock */
        (vu1hle_mscal)(m, 0);                          /* task 6.4: bookkeeping only (program identity), called without the stage (d) clock: its time is counted in stage (b) */
        return;
    }
    vu1hle_mscal(m, 1);
}
static void on_unpack(void *u, const GfxUnpack *d) { (void)u; vu1hle_unpack(d); }
/* task 6.23: native batch records; the draw runs the same bookkeeping on_mscal does (blit flush, mscal counters) and then the HLE's cached path */
static void n2_hdr(const uint32_t *rec) { vu1hle_native_hdr(rec); }
static void n2_mat(const uint32_t *rec) { vu1hle_native_mat(rec); }
static int n2_draw(uint64_t h, uint32_t ncodes)
{
    int drawing = R.drawing && R.frame_open;
    int r;
    rp_blit_flush();                                      /* on_mscal does this for every MSCAL */
    r = vu1hle_native_draw(h, drawing, ncodes);
    if (r) { R.st.mscal += ncodes; R.frame_mscal += ncodes; }
    return r;
}
static void n2_arm(void) { vu1hle_native_arm(); }
static uint64_t n2_last(void) { return vu1hle_native_last(); }
static int n2_valid(uint64_t h) { return vu1hle_native_valid(h); }
static int n3_draw(uint64_t key, uint32_t gen, uint32_t ncodes)
{
    int drawing = R.drawing && R.frame_open;
    int r;
    rp_blit_flush();
    r = vu1hle_skin_draw(key, gen, drawing, ncodes);
    if (r) { R.st.mscal += ncodes; R.frame_mscal += ncodes; }
    return r;
}
static void n3_arm(uint64_t key, uint32_t gen, int mode) { vu1hle_skin_arm(key, gen, mode); }
static const GfxNativeOps n2_ops = { n2_hdr, n2_mat, n2_draw, n2_arm, n2_last, n2_valid, n3_draw, n3_arm };
static void on_mpg(void *u, uint32_t addr, uint32_t n) { (void)u; vu1hle_mpg(addr, n); }

/* ------------------------------------------------------------ internals for the VU1 HLE (render_int.h) */
int render_drawing(void) { return R.drawing && R.frame_open; }
uint32_t render_tick(void) { return R.tick; }
BkFrameBuf *render_fb(void) { return &R.fb; }
uint32_t *render_idx_cursor(void) { return &R.ni; }
int render_3d_state(BkState *st, RenderView *v)
{
    if (!R.drawing || !R.frame_open)
        return 0;
    flush_batch();                                      /* 2D batch first: draw order */
    if (R.state_dirty) {
        build_state();
        R.state_dirty = 0;
    }
    *st = R.next;
    v->ox = (float)R.ofx * (1.0f / 16.0f); v->oy = (float)R.ofy * (1.0f / 16.0f);
    v->kx = R.disp ? 0.5f : 1.0f; v->ky = R.disp ? SCR_H / 224.0f : 1.0f;
    v->fogcol = (uint32_t)(R.fogcol & 0xffffffu);
    v->kz = R.zmask_bits == 32 ? 1.0f / 4294967296.0f : 1.0f / (float)(1u << R.zmask_bits);
    return 1;
}
void render_inject_reg(uint32_t reg, uint64_t value)
{
    if (reg == R_PRIM && R.prim == (uint32_t)(value & 0x7ff))
        return;
    if (reg == R_TEX0_1 && R.c[0].tex0 == value)
        return;
    on_reg(0, reg, value);
}
void render_3d_issued(uint32_t draws, uint32_t tris)
{
    R.st.draws += draws; R.st.tris += tris;
    R.st.last_draws += draws; R.st.last_tris += tris;
    R.batch_first = R.ni;
    R.cur_valid = 0;                                    /* the backend state was changed behind the 2D path's back */
}

/* ------------------------------------------------------------ sink object and test hooks */
#ifdef PORT_RENDER_TIMING                              /* task 2.4a: see rtime.h */
uint64_t rt_acc[8], rt_tk[5], rt_last;
uint32_t rt_cat, rt_calls;
int rt_on = 1;
static void on_vertex_t(void *u, const GfxVertex *v)
{
    uint32_t o = 0;
    if (!R.drawing)
        return;
    if (mp_on) RT_VS(MPVS_V2D, on_vertex(u, v));     /* task 6.61: the two clock reads (SVC on the console) per vertex only while mprof measures */
    else on_vertex(u, v);
    (void)o;
}
static void on_tick_t(void *u, uint32_t tick, uint32_t field)
{
    uint64_t t0 = plat_clock(), t1, a[4];
    uint32_t c;
    for (c = 1; c < 4; c++) a[c] = rt_acc[c];
    on_tick(u, tick, field);
    t1 = plat_clock() - t0;
    for (c = 1; c < 4; c++) rt_tk[c] += rt_acc[c] - a[c];
    rt_tk[RT_TICK] += t1; rt_acc[RT_TICK] += t1;
}
#define ON_TICK on_tick_t
#define ON_VERTEX on_vertex_t
#else
#define ON_TICK on_tick
#define ON_VERTEX on_vertex
#endif
static GfxSink sink = {
    "render", GFX_WANT_REG | GFX_WANT_VERTEX | GFX_WANT_IMAGE | GFX_WANT_MSCAL | GFX_WANT_UNPACK, 0,   /* + VUMEM with ZERO_RENDER_VUMEM=1 (cost measurement, 3.2 will need it) */
    ON_TICK, 0, on_gspriv, on_xfer, on_event, on_reg, ON_VERTEX, on_image, on_readback, on_mscal, on_unpack, on_mpg, &n2_ops
};

static void summary(void)
{
    if (gov_on)
        plat_log("gov: summary: %u switches (%u to 20 or lower, %u back to 30, %u failed probes); marker ticks at 30 fps %u, at 20 fps %u, at 15 fps (event scene, task 6.88) %u, at 10 fps (event scene) %u, ticks with an event scene %u; end state %s\n", (unsigned)gov_g.switches, (unsigned)gov_g.down,
                 (unsigned)gov_g.up, (unsigned)gov_g.fails, (unsigned)gov_g.ticks_at[2], (unsigned)gov_g.ticks_at[3], (unsigned)gov_g.ticks_at[4], (unsigned)gov_g.ticks_at[5], (unsigned)gov_ev_ticks,
                 gov_g.period == 5 ? "10 fps" : gov_g.period == 4 ? "15 fps" : gov_g.period == 3 ? "20 fps" : "30 fps");
    plat_log("render: summary frames_drawn=%u frames_dropped=%u draws=%u tris=%u prims=%u mscal=%u unsupported_lines=%u dropped_prims=%u wcopy_sprites=%u offscreen_work_states=%u\n",
             (unsigned)R.st.frames_drawn, (unsigned)R.st.frames_dropped, (unsigned)R.st.draws, (unsigned)R.st.tris,
             (unsigned)R.st.prims, (unsigned)R.st.mscal, (unsigned)R.st.unsupported, (unsigned)R.st.dropped_prims, (unsigned)R.st.wcopies, (unsigned)R.st.woffscreen);
}

void render_set_draw_field(uint32_t field)
{
    R.draw_field = field;
    R.cfg_done = 1;
}

static uint32_t draw_field_cfg(void)
{
    if (!__atomic_load_n(&R.cfg_done, __ATOMIC_ACQUIRE)) {          /* first caller (the game thread, or the render thread at its first tick) resolves the environment; both compute the same value */
        const char *e = getenv("ZERO_DRAW_FIELD");
        R.draw_field = !e ? 0 : !strcmp(e, "all") ? RENDER_DRAW_ALL : (uint32_t)atoi(e) & 1;
        gov_cfg(R.draw_field);
        __atomic_store_n(&R.cfg_done, 1, __ATOMIC_RELEASE);
    }
    return R.draw_field;
}

int render_tick_drawn(uint32_t field)
{
    uint32_t f = draw_field_cfg();
    return f == RENDER_DRAW_ALL || field == f;
}

/* The decision for one tick (task 6.28). Without the governor: the field rule. With it: the schedule table, the same answer on every thread; the tick asked about is noted so the
 * next entry starts after it. */
int render_tick_drawn_t(uint32_t tick, uint32_t field)
{
    uint32_t f = draw_field_cfg(), a;
    if (!gov_on) return f == RENDER_DRAW_ALL || field == f;
    a = __atomic_load_n(&gov_asked, __ATOMIC_RELAXED);
    while ((int32_t)(tick - a) > 0 && !__atomic_compare_exchange_n(&gov_asked, &a, tick, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) ;
    return gov_drawn(&gov_g.s, tick);
}

/* Task 6.28: does the build that lands in this tick run in full (1) or may the 3D packets be skipped (0, dskip=1)? Without the governor: exactly the drawn ticks. With it: every tick of
 * the parity of the draw field too, because the game reads stale contents of the packet buffer of the same parity two ticks back: skipping a build there changes later drawn
 * frames (measured on Linux: P3 variant, 400 of 2,890 frames differ; docs 6.28 section 4). Only the other parity is never built, as with dskip=1 today. */
int render_tick_built_t(uint32_t tick, uint32_t field)
{
    uint32_t f = draw_field_cfg();
    if (render_tick_drawn_t(tick, field)) return 1;
    return gov_on && gov_g.c.variant == 1 && (tick & 1u) == (f & 1u);
}

/* present spacing in vblanks of the frame whose number (bk_frame_begin argument) is `frame` = tick + 1; 0 = governor off (the backend keeps c3d_pace). Called on the backend thread. */
int render_gov_pace(uint32_t frame)
{
    return gov_on ? (int)gov_pace_at(&gov_g.s, frame - 1u) : 0;
}

void render_reset(void)
{
    uint32_t df = R.draw_field;
    int cfg = R.cfg_done, init = R.init_done;
    FILE *sf = R.stats_file;
    memset(&R, 0, sizeof R);
    R.draw_field = df; R.cfg_done = cfg; R.init_done = init; R.stats_file = sf;
    if (gov_on) { uint32_t v = gov_g.c.variant; gov_init(&gov_g, df); gov_g.c.variant = v; gov_last_us = 0; gov_asked = 0; }
}

const RenderStats *render_stats(void)
{
    return &R.st;
}

const GfxSink *render_sink(void)
{
    if (!R.init_done) {
        R.init_done = 1;
        draw_field_cfg();
        if (bk_init(320, 240))
            plat_fatal("render: backend init failed");
        atexit(summary);
        R.keep_unp = getenv("ZERO_RENDER_KEEP_UNP") != 0;
        R.vtxskip = getenv("ZERO_VTXSKIP") && atoi(getenv("ZERO_VTXSKIP")) > 0;   /* task 6.53: off by default */
        R.gifskip = getenv("ZERO_GIFSKIP") && atoi(getenv("ZERO_GIFSKIP")) > 0;   /* task 6.62: off by default */
        if (getenv("ZERO_RENDER_VUMEM"))
            sink.want |= GFX_WANT_VUMEM;
        if (getenv("ZERO_RENDER_STATS") && *getenv("ZERO_RENDER_STATS"))
            R.stats_file = fopen(getenv("ZERO_RENDER_STATS"), "w");
    }
    return &sink;
}
