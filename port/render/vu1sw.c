/* Reference transform ("software vertex shader", task 3.2): what each VU1 program kicks for one vertex, computed from exactly the vertex
 * attributes and the uniform block the shaders of task 3.3 get. Host float arithmetic (the test oracle compares it to tools/vu1ref, which
 * models VU arithmetic: same equations, different rounding). Not on the shipping path. Equations: docs/phase0/0.6-vu1-inventory.md 4.x with
 * the corrections of docs/phase3/3.0-vu1-reference.md section 6 (third point light quirk, spot clamp order, baked colour before the clamp). */
#include <math.h>
#include <string.h>
#include "vu1hle.h"

static int32_t ftoi(float x, float scale)
{
    float v = x * scale;
    if (!(v == v)) return 0;
    if (v >= 2147483647.0f) return 0x7fffffff;
    if (v <= -2147483648.0f) return (int32_t)0x80000000u;
    return (int32_t)v;                                  /* truncates toward zero like FTOI */
}

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* out = c0*x + c1*y + c2*z + c3 (columns q[b..b+3]) */
static void xform(const float (*q)[4], int b, const float p[3], float o[4])
{
    int k;
    for (k = 0; k < 4; k++)
        o[k] = q[b][k] * p[0] + q[b + 1][k] * p[1] + q[b + 2][k] * p[2] + q[b + 3][k];
}

static void project(const float (*q)[4], const float pw[3], int ws, int view, Vu1SwOut *o)
{
    float s[4];
    xform(q, ws, pw, s);
    o->sx = s[0]; o->sy = s[1]; o->sz = s[2]; o->sw = s[3];
    o->q = 1.0f / s[3];
    o->gx = s[0] * o->q; o->gy = s[1] * o->q; o->gz = s[2] * o->q;
    o->xi = ftoi(o->gx, 16.0f); o->yi = ftoi(o->gy, 16.0f);
    o->zi = (int32_t)(((uint32_t)ftoi(o->gz, 16.0f) >> 4) & 0xffffffu);      /* XYZF2 z field: bits 4..27 of FTOI4(z), saturation shows up as 0xFFFFFF */
    o->ox = (o->gx - q[view][0]) * q[view + 1][0];
    o->oy = (o->gy - q[view][1]) * q[view + 1][1];
    o->oz = o->gz * q[view + 1][2];
}

static int fogof(const float (*q)[4], float Q)
{
    float f = q[VQ_FOG][2] + q[VQ_FOG][3] * Q;
    if (f < q[VQ_FOG][0]) f = q[VQ_FOG][0];
    if (f > q[VQ_FOG][1]) f = q[VQ_FOG][1];
    return ftoi(f, 1.0f);
}

static float pow8(float x) { x *= x; x *= x; return x * x; }

void vu1sw_main(const BkUniMain *u, uint32_t family, const float *pos, const float *nrm, const float *st, const float *baked, const float *cm, Vu1SwOut *o)
{
    const float (*q)[4] = u->q;
    float pw[3], pp[3], c4[4], rgb[3], a, base[3];
    int no_lw = q[VQ_INFO][0] != 0.0f, ws_model = q[VQ_INFO][2] != 0.0f, i, k;

    (void)family;
    if (no_lw) { pw[0] = pos[0]; pw[1] = pos[1]; pw[2] = pos[2]; }
    else { float t[4]; xform(q, VQ_LW, pos, t); pw[0] = t[0]; pw[1] = t[1]; pw[2] = t[2]; }
    /* presets: WS and CM were concatenated with LW on the CPU and take the model space position; the light terms use the world position */
    for (k = 0; k < 3; k++)
        pp[k] = ws_model ? pos[k] : pw[k];
    project(q, pp, VQ_WS, VQ_VIEW0, o);
    o->outside = 0;
    if (cm) {                                           /* oracle only: guard band test with the clip matrix (uniform block has it cleared) */
        float cq[4][4];
        memcpy(cq, cm, sizeof cq);
        xform((const float (*)[4])cq, 0, pp, c4);
        {
            float w = fabsf(c4[3]);
            o->outside = (fabsf(c4[0]) > w) | (fabsf(c4[1]) > w) | (fabsf(c4[2]) > w);
        }
    }
    o->fog = fogof(q, o->q);
    o->s = st ? st[0] * o->q : 0.0f; o->t = st ? st[1] * o->q : 0.0f;

    /* parallel lights */
    {
        float dif[3], spc[3];
        for (i = 0; i < 3; i++) {
            float l[3] = { q[VQ_LDIR][i], q[VQ_LDIR + 1][i], q[VQ_LDIR + 2][i] };
            float h[3] = { q[VQ_LHALF][i], q[VQ_LHALF + 1][i], q[VQ_LHALF + 2][i] };
            float d = dot3(nrm, l), s = dot3(nrm, h);
            dif[i] = d > 0.0f ? d : 0.0f;
            spc[i] = s > 0.0f ? pow8(s) : 0.0f;
        }
        for (k = 0; k < 3; k++) {
            rgb[k] = q[VQ_AMB][k];
            for (i = 0; i < 3; i++)
                rgb[k] += q[VQ_PDIF + i][k] * dif[i] + q[VQ_PSPC + i][k] * spc[i];
            if (baked)
                rgb[k] += baked[k];
        }
    }
    a = q[VQ_PDIF][3];
    for (k = 0; k < 3; k++) {
        if (rgb[k] > q[VQ_AMB][3]) rgb[k] = q[VQ_AMB][3];
        if (rgb[k] < 0.0f) rgb[k] = 0.0f;
        base[k] = (float)ftoi(rgb[k], 1.0f);
        o->rgb[k] = rgb[k];
    }
    /* extra lights (sgexlit): added to the packed integer colour */
    if (q[VQ_EXTRA][1] > 0.0f || q[VQ_EXTRA][2] > 0.0f) {
        float nw[3], add[3] = { 0, 0, 0 };
        for (k = 0; k < 3; k++)
            nw[k] = q[VQ_ROT][k] * nrm[0] + q[VQ_ROT + 1][k] * nrm[1] + q[VQ_ROT + 2][k] * nrm[2];
        if (q[VQ_EXTRA][2] > 0.0f) {                    /* point lights: x_i = min(max(b*N.d,0)/|d|^2, 1), light 2 reproduces the microcode quirk */
            float d[3][3], x[3], dn[3], dd[3], any = 0.0f;
            for (i = 0; i < 3; i++)
                for (k = 0; k < 3; k++)
                    d[i][k] = q[VQ_PPOS + i][k] - pw[k];
            for (i = 0; i < 3; i++) {
                dd[i] = dot3(d[i], d[i]);
                dn[i] = dot3(nw, d[i]);
            }
            dn[2] = d[2][0] * nw[0] + d[1][2] * nw[1] + d[2][2] * nw[2];     /* CalcPoint leaves vf15.z = d1.z (third light bug) */
            for (i = 0; i < 3; i++) {
                float b = q[VQ_PB][i] * dn[i];
                if (b - 0.01f >= 0.0f) any = 1.0f;
                x[i] = (b > 0.0f && dd[i] > 0.0f) ? b / dd[i] : 0.0f;
                if (x[i] > 1.0f) x[i] = 1.0f;
            }
            if (any != 0.0f)
                for (k = 0; k < 3; k++)
                    for (i = 0; i < 3; i++) {
                        float x2 = x[i] * x[i];
                        add[k] += q[VQ_PTDIF + i][k] * x[i] + q[VQ_PTSPC + i][k] * x2 * x2;
                    }
        }
        if (q[VQ_EXTRA][1] > 0.0f) {                    /* spot lights */
            float x[3], sc[3], dn[3], cc[3], anyn = 0.0f, anyc = 0.0f;
            for (i = 0; i < 3; i++) {
                float d[3], dd, ad;
                for (k = 0; k < 3; k++)
                    d[k] = q[VQ_SPOS + i][k] - pw[k];
                dd = dot3(d, d);
                ad = q[VQ_SAXIS + i][0] * d[0] + q[VQ_SAXIS + i][1] * d[1] + q[VQ_SAXIS + i][2] * d[2];
                if (ad < 0.0f) ad = 0.0f;
                cc[i] = (dd > 0.0f ? ad * ad / dd : 0.0f) - q[VQ_SI][i];
                sc[i] = cc[i] > 0.0f ? cc[i] * q[VQ_SJ][i] : 0.0f;
                if (sc[i] > 1.0f) sc[i] = 1.0f;
                dn[i] = dot3(nw, d);
                if (dn[i] >= 0.001f) anyn = 1.0f;
                if (cc[i] >= 0.0f) anyc = 1.0f;
                {
                    float m = dn[i] > 0.0f ? dn[i] : 0.0f;
                    x[i] = dd > 0.0f ? q[VQ_SB][i] * m / dd : 0.0f;
                    if (x[i] > 1.0f) x[i] = 1.0f;
                }
            }
            if (anyn != 0.0f && anyc != 0.0f)
                for (k = 0; k < 3; k++)
                    for (i = 0; i < 3; i++)
                        add[k] += q[VQ_SDIF + i][k] * x[i] * sc[i] + q[VQ_SSPC + i][k] * sc[i] * pow8(x[i]);
        }
        for (k = 0; k < 3; k++) {
            float v = base[k] + add[k];
            if (v > q[VQ_AMB][3]) v = q[VQ_AMB][3];
            o->col[k] = ftoi(v, 1.0f);
            o->rgb[k] = v;
        }
    } else
        for (k = 0; k < 3; k++)
            o->col[k] = (int32_t)base[k];
    o->col[3] = ftoi(a, 1.0f);
}

void vu1sw_caster(const BkUniShadow *u, const float *pos, const float *st, Vu1SwOut *o)
{
    const float (*q)[4] = u->q;
    int k;
    project(q, pos, VQ_WS, VQ_SVIEW0, o);
    o->outside = 0;
    o->fog = 255;                                       /* XYZF F word 0xFF0 */
    o->s = st ? st[0] : 0.0f; o->t = st ? st[1] : 0.0f;
    for (k = 0; k < 4; k++)
        o->col[k] = ftoi(q[VQ_CASTCOL][k], 1.0f);
    for (k = 0; k < 3; k++)
        o->rgb[k] = q[VQ_CASTCOL][k];
}

void vu1sw_receiver(const BkUniShadow *u, const float *pos, Vu1SwOut *o)
{
    const float (*q)[4] = u->q;
    float l[4];
    int k;
    project(q, pos, VQ_WS, VQ_SVIEW0, o);
    o->outside = 0;
    o->fog = fogof(q, o->q);
    xform(q, VQ_LIP, pos, l);
    o->s = l[0] * o->q; o->t = l[1] * o->q;
    for (k = 0; k < 4; k++)
        o->col[k] = ftoi(q[VQ_SHCOL][k], 1.0f);
    for (k = 0; k < 3; k++)
        o->rgb[k] = q[VQ_SHCOL][k];
}

int vu1sw_keep(int sense, float cull, int k, const Vu1SwOut *a, const Vu1SwOut *b, const Vu1SwOut *c)
{
    float cr = (b->gx - a->gx) * (c->gy - a->gy) - (c->gx - a->gx) * (b->gy - a->gy);
    float v = cull * ((k & 1) ? -cr : cr);
    return sense > 0 ? v <= 0.0f : v >= 0.0f;
}
