/* Uniform packing of the citro3d backend (task 3.3), see bk_c3d_uni.h. */
#include <string.h>
#include <math.h>
#include "bk_c3d_uni.h"
#include "vu1hle.h"
#include "wcopy.h"

static void mul4(double o[4][4], const double a[4][4], const double b[4][4])
{
    int i, j, k;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double s = 0.0;
            for (k = 0; k < 4; k++)
                s += a[i][k] * b[k][j];
            o[i][j] = s;
        }
}

/* rows 8..11 of out := P * K * WS * (LW if lw) ; WS and LW are stored as VU columns.
 * Task 6.9: a pure function of P, the view vectors, WS and LW, so its last result is kept (per caller slot) and the P * K product (frame constant) separately; compared bit for
 * bit, so a hit returns exactly the floats the arithmetic below would. 146 of the 207 blocks of a room frame are new, most of them differ in lights or colours, not in the matrices. */
typedef struct ClipMemo {
    unsigned valid;
    float P[16], v0[2], v1[3], W[16], L[16];
    int lw;
    float out[16];
} ClipMemo;
static ClipMemo cmemo[3];
static struct { unsigned valid; float P[16], v0[2], v1[3]; double t[4][4]; } pkmemo;

static int eqw(const void *a, const void *b, unsigned nwords)
{
    const uint32_t *x = a, *y = b;
    unsigned i;
    for (i = 0; i < nwords; i++)
        if (x[i] != y[i])
            return 0;
    return 1;
}

/* rows: the four rows rows[0..3] = out[VQ_WS + 0..3] */
static void clip_rows(float (*rows)[4], const float (*q)[4], const float P[4][4], const float *view0, const float *view1, int lw, unsigned slot)
{
    double Pd[4][4], K[4][4], W[4][4], L[4][4], t[4][4], u[4][4], C[4][4];
    int r, c;
    ClipMemo *m = &cmemo[slot];
    if (m->valid && m->lw == lw && eqw(m->P, P, 16) && eqw(m->v0, view0, 2) && eqw(m->v1, view1, 3) && eqw(m->W, q[VQ_WS], 16) && (!lw || eqw(m->L, q[VQ_LW], 16))) {
        memcpy(rows, m->out, sizeof m->out);
        return;
    }
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++) {
            Pd[r][c] = P[r][c];
            K[r][c] = 0.0;
            W[r][c] = q[VQ_WS + c][r];
            L[r][c] = r == c ? 1.0 : 0.0;
        }
    K[0][0] = view1[0]; K[0][3] = -(double)view1[0] * view0[0];
    K[1][1] = view1[1]; K[1][3] = -(double)view1[1] * view0[1];
    K[2][2] = view1[2]; K[3][3] = 1.0;
    if (lw)                                                     /* vu1sw xform: only rows 0..2 of LW are used (pw = LW*(pos,1)) */
        for (r = 0; r < 3; r++)
            for (c = 0; c < 4; c++)
                L[r][c] = q[VQ_LW + c][r];
    if (pkmemo.valid && eqw(pkmemo.P, P, 16) && eqw(pkmemo.v0, view0, 2) && eqw(pkmemo.v1, view1, 3))
        memcpy(t, pkmemo.t, sizeof t);
    else {
        mul4(t, Pd, K);
        memcpy(pkmemo.P, P, sizeof pkmemo.P); memcpy(pkmemo.v0, view0, sizeof pkmemo.v0); memcpy(pkmemo.v1, view1, sizeof pkmemo.v1); memcpy(pkmemo.t, t, sizeof t);
        pkmemo.valid = 1;
    }
    mul4(u, t, W);
    if (lw)
        mul4(C, u, L);
    else                                                        /* times the identity: u + 0.0 is what mul4 gives for finite u (-0 becomes +0), one pass instead of 64 multiply adds */
        for (r = 0; r < 4; r++)
            for (c = 0; c < 4; c++)
                C[r][c] = u[r][c] + 0.0;
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
            rows[r][c] = (float)C[r][c];
    memcpy(m->P, P, sizeof m->P); memcpy(m->v0, view0, sizeof m->v0); memcpy(m->v1, view1, sizeof m->v1); memcpy(m->W, q[VQ_WS], sizeof m->W);
    if (lw) memcpy(m->L, q[VQ_LW], sizeof m->L);
    m->lw = lw; memcpy(m->out, rows, sizeof m->out); m->valid = 1;
}

/* Task 6.32 mrfix: the mirror pass gives w of 3e-12 .. 9e-12 (the room: 1e3 .. 4e3). Scaling all four clip rows by a power of two leaves x/w, y/w, z/w unchanged and
 * brings w into the range of the draws that work on the console. n = 1: w about 2^11, n = 2: w about 1. Returns the factor (1 = untouched). Only draws whose w row is below 1e-3. */
int bk_c3d_mrfix;
static float mrfix_scale(float rows[4][4])
{
    float m = 0.0f, f;
    int j, ex;
    if (!bk_c3d_mrfix)
        return 1.0f;
    for (j = 0; j < 4; j++)
        if ((f = rows[3][j] < 0.0f ? -rows[3][j] : rows[3][j]) > m)
            m = f;
    if (!(m > 0.0f) || m >= 1e-3f)
        return 1.0f;
    frexpf(m, &ex);                                     /* m = f * 2^ex, f in [0.5, 1) */
    f = ldexpf(1.0f, (bk_c3d_mrfix == 2 ? 0 : 11) - ex);
    for (j = 0; j < 16; j++)
        rows[j >> 2][j & 3] *= f;
    return f;
}

void bk_c3d_pack_main(float out[BK_UNI_MAIN_QW][4], unsigned *bools, const BkUniMain *u, const float P[4][4], int baked)
{
    const float (*q)[4] = u->q;
    int no_lw = q[VQ_INFO][0] != 0.0f, ws_model = q[VQ_INFO][2] != 0.0f;
    unsigned b = 0;
    wcopy(out, u->q, sizeof u->q);
    clip_rows(out + VQ_WS, q, P, q[VQ_VIEW0], q[VQ_VIEW1], !no_lw && !ws_model, !no_lw && !ws_model);
    if (bk_c3d_mrfix) {
        float f = mrfix_scale(out + VQ_WS);
        if (f != 1.0f) {                                /* fog F = A + B/w: B follows w; if it would leave the float24 range the reflection's F is saturated anyway (shortcut: assumes |pos| < 1e4) */
            float *fg = out[VQ_FOG], wb = 4e4f * (out[VQ_WS + 3][0] < 0 ? -out[VQ_WS + 3][0] : out[VQ_WS + 3][0]) / f;
            float mx = out[VQ_WS + 3][3] < 0 ? -out[VQ_WS + 3][3] : out[VQ_WS + 3][3];
            wb = (wb > 4e4f * mx / f ? wb : 4e4f * mx / f);
            if (fg[3] > 0.0f && wb > 0.0f && fg[2] + fg[3] / wb >= fg[1]) { fg[2] = fg[1]; fg[3] = 0.0f; }
            else if (fg[3] * f < 1e18f) fg[3] *= f;
        }
    }
    if (baked) b |= BKU_BAKED;
    if (q[VQ_EXTRA][1] > 0.0f) b |= BKU_SPOT | BKU_EXTRA;
    if (q[VQ_EXTRA][2] > 0.0f) b |= BKU_POINT | BKU_EXTRA;
    if (no_lw) b |= BKU_NOLW;
    *bools = b;
}

void bk_c3d_pack_shadow(float out[BK_UNI_SHADOW_QW][4], unsigned *bools, const BkUniShadow *u, const float P[4][4], int receiver)
{
    wcopy(out, u->q, sizeof u->q);
    clip_rows(out + VQ_WS, u->q, P, u->q[VQ_SVIEW0], u->q[VQ_SVIEW1], 0, 2);
    *bools = receiver ? BKU_RECV : 0u;
}

/* Task 6.16 (c3d_unifast): the parts of bk_c3d_pack_* that depend on a subset of the block, so a draw whose block differs from the uploaded one in a few qwords packs only those. */
void bk_c3d_clip_main(float rows[4][4], const BkUniMain *u, const float P[4][4])
{
    const float (*q)[4] = u->q;
    int no_lw = q[VQ_INFO][0] != 0.0f, ws_model = q[VQ_INFO][2] != 0.0f;
    clip_rows(rows, q, P, q[VQ_VIEW0], q[VQ_VIEW1], !no_lw && !ws_model, !no_lw && !ws_model);
    mrfix_scale(rows);
}

void bk_c3d_clip_shadow(float rows[4][4], const BkUniShadow *u, const float P[4][4])
{
    clip_rows(rows, u->q, P, u->q[VQ_SVIEW0], u->q[VQ_SVIEW1], 0, 2);
}

unsigned bk_c3d_bools_main(const BkUniMain *u, int baked)
{
    const float (*q)[4] = u->q;
    unsigned b = baked ? BKU_BAKED : 0u;
    if (q[VQ_EXTRA][1] > 0.0f) b |= BKU_SPOT | BKU_EXTRA;
    if (q[VQ_EXTRA][2] > 0.0f) b |= BKU_POINT | BKU_EXTRA;
    if (q[VQ_INFO][0] != 0.0f) b |= BKU_NOLW;
    return b;
}
