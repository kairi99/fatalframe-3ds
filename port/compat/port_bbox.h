#ifndef PORT_BBOX_H
#define PORT_BBOX_H
/* Task 6.23 (deliverable A): CheckBoundingBox without the software-VU0 register file in the loop.
 *
 * The old path (sgcam.c) is: _PrepareBoundingBoxMatrices (site sgcam_3: vf4-vf11 = m0*lw, m1*lw), eight BoundClipQ sites (sgcam_1: corner
 * transform, clip flags, perspective divide), the bounding-box scissor flags, and two ClipCheck sites (sgcam_2); each site is generated C with
 * guards (inputs zero or >= 2^-24 resp. 2^-63, intermediates not tiny, finite) that falls back to the exact VU model when a guard fails.
 * This function runs exactly that arithmetic (same operations, same order, same guards, taken from tools/port/asm2c output, see
 * port/compat/asm_sites.gen.h sgcam_1 / sgcam_2 / sgcam_3) on local variables and writes the architectural state (VU0 vf4-vf19, ACC, Q, CLIP,
 * scratchpad 0x620-0x71f) once at the end. Where any guard of the old path would fail it returns -1 BEFORE touching anything and the caller runs the old
 * path, so the result and every byte written are those of the old path by construction; the proof is the cross-check build (PORT_BBOX_XCHECK in sgcam.c). */
#include "port_vu0_fast.h"
/* Guard of the prep products. The old site (sgcam_3) takes inputs >= 2^-24 only and leaves the camera matrices of a mirror room (words down to 2^-64) to the generic model. Here m0, m1 may be
 * as small as 2^-BBOX_AM when lw words are >= 2^-24: every product is then >= 2^-(BBOX_AM+24) and every partial sum is a multiple of 2^-(BBOX_AM+24+23) = 2^-117 > 2^-126, so no
 * intermediate is subnormal (the VU flushes those, plain float does not) and the rounded result equals the generic model's; the cross-check build compares it with that model. */
#define BBOX_AM 70
/* Corner stage (the sites sgcam_0 / sgcam_1 guard registers at 2^-24 / 2^-63 and, for sgcam_1, every product and sum at 2^-60, and fall back to the generic model otherwise): here the products with the
 * matrices (vf4-vf11) may be as small as 2^-BBOX_AP and the corner words must be zero or >= 2^-24. Every product is then >= 2^-(BBOX_AP+24) and every partial sum of products (and the row 3 term) is a multiple of
 * 2^-(BBOX_AP+24+23) = 2^-119, so no intermediate is subnormal; overflow, infinity and NaN are caught by the sum test at the end of each corner. The quotient stage keeps the old tests (1/w not tiny, clip x y z not tiny). */
#define BBOX_AP 72
extern unsigned port_bbox_why[16];
extern unsigned port_bbox_force, port_bbox_force_n;
extern unsigned port_bbox_hist[3][256];
#ifdef PORT_BBOX_WHY
#define BBR(n) do { port_bbox_why[n]++; return -1; } while (0)
#else
#define BBR(n) return -1
#endif

/* The two matrix products of the prep (vf4-vf7 = m0 * lw, vf8-vf11 = m1 * lw) and what the guards say about them: a pure function of 48 words, so the last result is kept
 * (a unit's boxes are tested one after the other with the same camera and the same local-world matrix: about 3 of 4 calls repeat). Keyed by the words, so it cannot be stale. */
typedef struct { unsigned long long key[24]; float p0[16], p1[16]; unsigned ok_p, valid; } BBoxMemo;
static BBoxMemo bb_memo;

/* OR of the xor of the 48 words m0, m1, lw with the stored key (any difference gives non-zero) */
static inline unsigned long long bb_diff48(const float *m0, const float *m1, const float *lw, const unsigned long long *key)
{
#if defined(__arm__) && !defined(__thumb__)
    /* fixed registers: LDM loads the lowest register from the lowest address, so the two lists must be ascending and pair up word for word */
    unsigned d = 0;
    const unsigned *s[3], *kp = (const unsigned *)key;
    unsigned j;
    s[0] = (const unsigned *)m0; s[1] = (const unsigned *)m1; s[2] = (const unsigned *)lw;
    for (j = 0; j < 3; j++) {
        const unsigned *sp = s[j];
        __asm__ volatile(
            "ldmia %0!, {r4, r5, r6, r7}\n\tldmia %1!, {r1, r2, r3, r12}\n\teor r4, r4, r1\n\teor r5, r5, r2\n\teor r6, r6, r3\n\teor r7, r7, r12\n\torr r4, r4, r5\n\torr r6, r6, r7\n\torr r4, r4, r6\n\torr %2, %2, r4\n\t"
            "ldmia %0!, {r4, r5, r6, r7}\n\tldmia %1!, {r1, r2, r3, r12}\n\teor r4, r4, r1\n\teor r5, r5, r2\n\teor r6, r6, r3\n\teor r7, r7, r12\n\torr r4, r4, r5\n\torr r6, r6, r7\n\torr r4, r4, r6\n\torr %2, %2, r4\n\t"
            "ldmia %0!, {r4, r5, r6, r7}\n\tldmia %1!, {r1, r2, r3, r12}\n\teor r4, r4, r1\n\teor r5, r5, r2\n\teor r6, r6, r3\n\teor r7, r7, r12\n\torr r4, r4, r5\n\torr r6, r6, r7\n\torr r4, r4, r6\n\torr %2, %2, r4\n\t"
            "ldmia %0!, {r4, r5, r6, r7}\n\tldmia %1!, {r1, r2, r3, r12}\n\teor r4, r4, r1\n\teor r5, r5, r2\n\teor r6, r6, r3\n\teor r7, r7, r12\n\torr r4, r4, r5\n\torr r6, r6, r7\n\torr r4, r4, r6\n\torr %2, %2, r4"
            : "+r"(sp), "+r"(kp), "+r"(d) : : "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r12", "memory");
    }
    return d;
#else
    const unsigned long long *x0 = (const unsigned long long *)m0, *x1 = (const unsigned long long *)m1, *xl = (const unsigned long long *)lw;
    unsigned long long d = 0;
    unsigned i;
    for (i = 0; i < 8; i++)
        d |= (x0[i] ^ key[i]) | (x1[i] ^ key[8 + i]) | (xl[i] ^ key[16 + i]);
    return d;
#endif
}

/* the 6 clip flags of vclipw.xyz: bit 2k + sign(v_k) = |v_k| > |w| in the VU's integer comparison (w with a zero exponent compares as 0x7FFFFF), same as pvf_clipw */
static inline unsigned bb_clip6(unsigned x, unsigned y, unsigned z, unsigned w)
{
    unsigned val = (w & 0x7F800000u) ? (w & 0x7FFFFFFFu) : 0x007FFFFFu;
    return ((unsigned)((x & 0x7FFFFFFFu) > val) << (x >> 31)) | ((unsigned)((y & 0x7FFFFFFFu) > val) << (2u + (y >> 31))) | ((unsigned)((z & 0x7FFFFFFFu) > val) << (4u + (z >> 31)));
}

/* tiny (nonzero, magnitude < 2^-a) or huge (>= 2^BBOX_HI, infinity, NaN): zero is fine. With every word of the corner stage below 2^BBOX_HI nothing can overflow (products < 2^(2*BBOX_HI), sums < 2^(2*BBOX_HI+3)) */
#define BBOX_HI 31
#define BB_BAD(w, a) ((((unsigned)(w) << 1) + 0xFFFFFFFFu) < PVF_THA(a) || ((unsigned)(w) << 1) >= ((unsigned)(127 + BBOX_HI) << 24))
#define BB_TQ(f) (((pvu0_fb(f) << 1) - 1u) < PVF_THQ)

/* returns -1: not handled; the vector state (vf, ACC, Q, CLIP) is untouched and the scratchpad words ed / tmpvec (0x620-0x71f) may hold partial results, which the old path that runs next overwrites completely
 * (BoundClipQ writes all eight ed and tmpvec entries, BoundClip all eight ed entries, and tmpvec is only written by the qmode 1 path, which is the only one that writes it here); 0: culled; 1: visible (the caller sets camin). *edge: the new edge_check, written only when 1 is returned.
 * qmode 1 (clip_value_check != 0): BoundClipQ sites, tmpv written, Q updated, scissor flags tested; qmode 0: BoundClip sites (sgcam_0): ed only, no Q, no flags.
 * The eight corners of a bounding box are (x[i & 1], y[(i >> 1) & 1], z[i >> 2]) with x[] = {c0.x, c1.x}, y[] = {c0.y, c2.y}, z[] = {c0.z, c4.z} (checked, else refused): the products with the matrix rows and
 * the sums of two of them are formed once for the two values of an axis, in the order of the sites, ((x*r0 + y*r1) + z*r2) + r3; every value the sites test is tested (a shared value once). */
#pragma GCC push_options
#pragma GCC optimize ("unroll-loops")
static int port_bbox_fast(const float *m0, const float *m1, const float *lw, const float *box, float *tmpv, float *edv, const float *clip_value, int qmode, int *edge)
{
    BBoxMemo *M = &bb_memo;
    float clipv[4];
    float *tv = tmpv, *ev = edv;
    unsigned q7 = 0, clip1 = 0x3f, i, c, k, code[8];
    unsigned _m1, bad = 0;
    const float *a, *b;
    const unsigned *bw = (const unsigned *)box;

    PVF_M1(_m1);
    if (((unsigned long)m0 | (unsigned long)m1 | (unsigned long)lw | (unsigned long)box | (unsigned long)tmpv | (unsigned long)edv) & 15u)
        BBR(1);
    {                                                                 /* prep products: from the memo when the 48 words are the same as last time */
        const unsigned long long *x0 = (const unsigned long long *)m0, *x1 = (const unsigned long long *)m1, *xl = (const unsigned long long *)lw;
        unsigned long long d = bb_diff48(m0, m1, lw, M->key);
        if (d != 0 || !M->valid) {
            const unsigned *w0 = (const unsigned *)m0, *w1 = (const unsigned *)m1, *wl = (const unsigned *)lw;
            unsigned r;
            M->valid = 0;
            for (i = 0; i < 16; i++)                                  /* site sgcam_3 guard (m0, m1 as small as 2^-BBOX_AM, see above) */
                bad |= BB_BAD(w0[i], BBOX_AM) | BB_BAD(w1[i], BBOX_AM) | BB_BAD(wl[i], 24);
            if (bad) {
#ifdef PORT_BBOX_WHY
                for (i = 0; i < 16; i++) {
                    const unsigned *ws[3] = { w0, w1, wl };
                    for (k = 0; k < 3; k++)
                        if (k < 2 ? PVF_TINYA(ws[k][i], BBOX_AM) : PVF_TINY(ws[k][i])) port_bbox_hist[k][(ws[k][i] >> 23) & 255]++;
                }
#endif
                BBR(2);
            }
            /* vf4-vf7 = m0 * lw, vf8-vf11 = m1 * lw: row r = ((m[0]*lw[r][0] + m[1]*lw[r][1]) + m[2]*lw[r][2]) + m[3]*lw[r][3] per lane */
            for (r = 0; r < 4; r++) {
                const float *l = lw + r * 4;
                for (c = 0; c < 4; c++) {
                    float s0 = m0[c] * l[0];
                    float s1 = m1[c] * l[0];
                    s0 = s0 + m0[4 + c] * l[1];
                    s1 = s1 + m1[4 + c] * l[1];
                    s0 = s0 + m0[8 + c] * l[2];
                    s1 = s1 + m1[8 + c] * l[2];
                    M->p0[r * 4 + c] = s0 + m0[12 + c] * l[3];
                    M->p1[r * 4 + c] = s1 + m1[12 + c] * l[3];
                }
            }
            {
                unsigned bp = 0;                                      /* products as the corner stage sees them: zero or >= 2^-BBOX_AP (see below) */
                for (i = 0; i < 16; i++)
                    bp |= BB_BAD(pvu0_fb(M->p0[i]), BBOX_AP) | BB_BAD(pvu0_fb(M->p1[i]), BBOX_AP);
                M->ok_p = !bp;
            }
            for (i = 0; i < 8; i++) { M->key[i] = x0[i]; M->key[8 + i] = x1[i]; M->key[16 + i] = xl[i]; }
            M->valid = 1;
        }
        if (!M->ok_p)
            BBR(3);
    }
    a = M->p0; b = M->p1;
    {                                                                 /* corner structure */
        unsigned bd = 0;
        for (i = 1; i < 8; i++) {
            bd |= bw[i * 4] ^ bw[(i & 1) * 4];
            bd |= bw[i * 4 + 1] ^ bw[((i >> 1) & 1) * 8 + 1];
            bd |= bw[i * 4 + 2] ^ bw[(i >> 2) * 16 + 2];
        }
        if (bd)
            BBR(11);
    }
    {
        float Xa[4][2], Xb[4][2], Ya[4][2], Yb[4][2], Za[4][2], Zb[4][2];   /* [lane][two values of the axis] */
        float xy_a[4][4], xy_b[4][4];                                 /* [lane][ix + 2*iy] */
        float vx[2], vy[2], vz[2];
        vx[0] = box[0]; vx[1] = box[4]; vy[0] = box[1]; vy[1] = box[9]; vz[0] = box[2]; vz[1] = box[18];
        for (k = 0; k < 2; k++) {
            bad |= BB_BAD(pvu0_fb(vx[k]), 24) | BB_BAD(pvu0_fb(vy[k]), 24) | BB_BAD(pvu0_fb(vz[k]), 24);
        }
        if (bad)
            BBR(4);
        for (c = 0; c < 4; c++)
            for (k = 0; k < 2; k++) {
                Xa[c][k] = a[c] * vx[k];      Xb[c][k] = b[c] * vx[k];
                Ya[c][k] = a[4 + c] * vy[k];  Yb[c][k] = b[4 + c] * vy[k];
                Za[c][k] = a[8 + c] * vz[k];  Zb[c][k] = b[8 + c] * vz[k];
            }
        for (c = 0; c < 4; c++)
            for (k = 0; k < 4; k++) {
                xy_a[c][k] = Xa[c][k & 1] + Ya[c][k >> 1];
                xy_b[c][k] = Xb[c][k & 1] + Yb[c][k >> 1];
            }
        for (i = 0; i < 8; i++) {
            float t22[4], t53[4], t42[4], t60[3], t49 = 0.0f;
            for (c = 0; c < 4; c++) {
                t42[c] = xy_b[c][i & 3] + Zb[c][i >> 2];                /* the accumulator after vmaddaz */
                t22[c] = (xy_a[c][i & 3] + Za[c][i >> 2]) + a[12 + c];
                t53[c] = t42[c] + b[12 + c];
            }
            if (qmode) {
                unsigned t50;
                t49 = 1.0f / t22[3];
                t50 = pvu0_fb(t49) << 1;
                if ((t50 - 1u) < PVF_THQ || t50 == 0)
                    BBR(6);
                if (BB_TQ(t22[0]) || BB_TQ(t22[1]) || BB_TQ(t22[2]) || BB_TQ(t22[3]) || (pvu0_fb(t22[3]) << 1) == 0)
                    BBR(7);                                          /* w: not zero, not tiny: |1/w| <= 2^60, so |clip * 1/w| < 2^(2*BBOX_HI+3+60) < 2^127 */
                t60[0] = t22[0] * t49; t60[1] = t22[1] * t49; t60[2] = t22[2] * t49;
                tv[i * 4] = t60[0]; tv[i * 4 + 1] = t60[1]; tv[i * 4 + 2] = t60[2]; tv[i * 4 + 3] = t22[3];       /* tv, ev are the scratchpad itself: see the note at the top */
            }                                                         /* qmode 0: no quotient, every word below 2^BBOX_HI: finite by construction, no sum test */
            code[i] = bb_clip6(pvu0_fb(t22[0]), pvu0_fb(t22[1]), pvu0_fb(t22[2]), pvu0_fb(t22[3]));
            clip1 &= code[i];
            ev[i * 4] = t53[0]; ev[i * 4 + 1] = t53[1]; ev[i * 4 + 2] = t53[2]; ev[i * 4 + 3] = t53[3];
#ifdef PORT_BBOX_XCHECK                                           /* test hook: refuse after all eight corners have written their results (ZERO_BBOX_TESTREFUSE=n: every n-th call) */
            if (i == 7 && port_bbox_force && ++port_bbox_force_n % port_bbox_force == 0)
                BBR(12);
#endif
            if (i == 7) {                                             /* the state the last corner leaves in the register file */
                port_vu0.acc.f[0] = t42[0]; port_vu0.acc.f[1] = t42[1]; port_vu0.acc.f[2] = t42[2]; port_vu0.acc.f[3] = t42[3];
                q7 = pvu0_fb(t49);
                clipv[0] = t22[0]; clipv[1] = t22[1]; clipv[2] = t22[2]; clipv[3] = t22[3];
            }
        }
    }
    /* ---- committed from here: nothing below can fail (the accumulator was written above, after the last guard of the last corner) ---- */
    {
        PortVf *vf = port_vu0.vf;
        memcpy(&vf[4], a, 64);
        memcpy(&vf[8], b, 64);
        memcpy(&vf[12], &m1[0], 64);                                  /* the second block of the prep leaves vf12-vf15 = m1, vf16-vf19 = lw */
        memcpy(&vf[16], lw, 64);
        memcpy(&vf[12], &box[28], 16);                                /* the eighth corner: vf12 = corner, vf13 = ed, vf14 = clip vertex (qmode 1: after the perspective divide) */
        memcpy(&vf[13], &ev[28], 16);
        if (qmode) {
            memcpy(&vf[14], &tv[28], 16);
            port_vu0.vi[22] = q7;
        } else
            memcpy(&vf[14], clipv, 16);
        port_vu0.vi[18] = (code[4] << 18) | (code[5] << 12) | (code[6] << 6) | code[7];      /* the register holds the last four sets: older ones are shifted out */
        port_vu0.clean &= ~0xFFFF0u;
    }
    if (clip1 != 0)
        return 0;
    if (qmode) {
        unsigned xmax = 1, xmin = 1, ymin = 1, ymax = 1;
        for (i = 0; i < 8; i++) {
            if (clip_value[0] < tv[i * 4]) xmin = 0;
            if (tv[i * 4] < clip_value[1]) xmax = 0;
            if (clip_value[2] < tv[i * 4 + 1]) ymin = 0;
            if (tv[i * 4 + 1] < clip_value[3]) ymax = 0;
            if (!(xmin | xmax | ymin | ymax))
                break;                                                /* every flag is clear: the box is not outside any of the four planes */
        }
        if (xmin | xmax | ymin | ymax)
            return 0;
    }
    {                                                                 /* ClipCheck(ed), ClipCheck(ed + 4): sgcam_2; each leaves the last four sets in the register */
        const unsigned *e = (const unsigned *)ev;
        unsigned cA = 0, cB = 0;
        for (i = 0; i < 4; i++)
            cA = (cA << 6) | bb_clip6(e[i * 4], e[i * 4 + 1], e[i * 4 + 2], e[i * 4 + 3]);
        for (i = 4; i < 8; i++)
            cB = (cB << 6) | bb_clip6(e[i * 4], e[i * 4 + 1], e[i * 4 + 2], e[i * 4 + 3]);
        memcpy(&port_vu0.vf[12], &ev[16], 64);
        port_vu0.vi[18] = cB;
        *edge = ((cA | cB) & 0xffffffu) != 0;
    }
    return 1;
}
#pragma GCC pop_options
#endif
