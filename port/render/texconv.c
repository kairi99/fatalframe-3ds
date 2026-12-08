/* Texture conversion (task 2.3), design decision 9: unswizzle from the GS memory model (gsmem_read_rect, bulk), CLUT expansion
 * (CSM1: entry n of the 256-entry CLUT lives at raster position swap34(n), i.e. index bits 3 and 4 exchanged; CSM2: a row of the
 * TEXCLUT buffer), TEXA / AEM for 24- and 16-bit texels, then RGBA5551 when the alpha is two-level ({0, 0x80}, or TCC = 0) else RGBA8.
 * No per-pixel function calls; scratch buffers are reused. Rules and references: docs/phase2/2.3-texture-cache.md. */
#include <stdlib.h>
#include <string.h>
#include "texconv.h"
#include "../platform/platform.h"
#include "../hal/gfx_gsmem.h"

static void *raw_buf, *rgba_buf, *out_buf;
static size_t raw_cap, rgba_cap, out_cap;
static uint32_t policy;

void texconv_set_policy(uint32_t p) { policy = p; }
uint32_t texconv_get_policy(void) { return policy; }

static void *need(void **p, size_t *cap, size_t n)
{
    if (n > *cap) {
        n = (n + 0x3ffffu) & ~(size_t)0x3ffffu;   /* task 6.82: 256 KiB steps, so growing leaves few abandoned blocks in the console's heap (each growth step frees the old block as a hole) */
        void *q = ALLOC_INJ("texconv.scratch") ? 0 : realloc(*p, n);
        if (!q) {
            ALLOC_FAIL("texconv.scratch", n);
            return 0;
        }
        *p = q;
        *cap = n;
    }
    return *p;
}

void texconv_release_scratch(void)
{
    free(raw_buf); free(rgba_buf); free(out_buf);
    raw_buf = rgba_buf = out_buf = 0;
    raw_cap = rgba_cap = out_cap = 0;
}

static uint32_t swap34(uint32_t i)
{
    return (i & ~0x18u) | ((i & 8) << 1) | ((i & 0x10) >> 1);
}

static uint32_t pot_ge(uint32_t n)
{
    uint32_t p = 1;
    while (p < n)
        p <<= 1;
    return p;
}

/* GS 16-bit texel -> RGBA8 word, alpha from TEXA (PCSX2 GSLocalMemory::Expand16: bit 15 set = TA1; else TA0, or 0 when AEM and rgb = 0). */
#define EXP16(v, ta0, ta1, aem) \
    ((((uint32_t)(v) & 31u) << 3) | ((((uint32_t)(v) >> 5) & 31u) << 11) | ((((uint32_t)(v) >> 10) & 31u) << 19) | \
     ((((v) & 0x8000u) ? (uint32_t)(ta1) : ((!(aem) || ((v) & 0x7fffu)) ? (uint32_t)(ta0) : 0u)) << 24))
#define EXP24(v, ta0, aem) \
    (((uint32_t)(v) & 0xffffffu) | (((!(aem) || ((uint32_t)(v) & 0xffffffu)) ? (uint32_t)(ta0) : 0u) << 24))

static int two(uint32_t a)
{
    return a == 0 || a == 0x80;
}

/* Region axis: returns 1 if a window was baked into [*start, *start + *len) of an axis of N texels. */
static int axis(uint32_t mode, uint32_t lo, uint32_t hi, uint32_t N, uint32_t *start, uint32_t *len, float *s, float *o, uint8_t *wrap, uint8_t *fb)
{
    *start = 0; *len = N; *s = 1.0f; *o = 0.0f; *wrap = 0xff;
    if (mode == 2) {                                   /* REGION_CLAMP: texel coordinate clamped to [MIN, MAX] */
        uint32_t n, p;
        if (hi >= N) hi = N - 1;
        if (lo > hi) lo = hi;
        if (lo == 0 && hi == N - 1)
            return 0;
        n = hi - lo + 1;
        p = pot_ge(n);
        *start = lo; *len = n;
        *s = (float)N / (float)p;
        *o = -(float)lo / (float)p;
        *wrap = BK_WRAP_CLAMP;
        return 1;
    }
    if (mode == 3) {                                   /* REGION_REPEAT: u' = (u & MINU) | MAXU */
        uint32_t width = lo + 1;
        if ((lo & width) == 0 && (hi & lo) == 0 && hi + width <= N) {
            if (width == N && hi == 0)
                return 0;                               /* the whole texture: plain repeat */
            *start = hi; *len = width;
            *s = (float)N / (float)width;
            *o = 0.0f;
            *wrap = BK_WRAP_REPEAT;
            return 1;
        }
        *fb = 1;
        return 0;
    }
    return 0;
}

static int build_palette(const TexKey *k, uint32_t ncol, uint32_t *pal)
{
    uint32_t cpsm = k->cpsm, n, ta0 = k->texa & 0xff, aem = (k->texa >> 8) & 1, ta1 = (k->texa >> 16) & 0xff;
    uint32_t raster32[256];
    uint16_t raster16[512];

    if (cpsm != 0 && cpsm != 2 && cpsm != 10)
        return 0;
    if (k->flags & 2u) {                               /* CSM2: entries n = 0..ncol-1 of row COV starting at pixel COU*16 of a buffer of width CBW */
        uint32_t cbw = k->texclut & 63, cou = (k->texclut >> 6) & 63, cov = (k->texclut >> 12) & 1023;
        if (cpsm == 0) {
            gsmem_read_rect(0, k->cbp, cbw ? cbw : 1, cou * 16, cov, ncol, 1, raster32);
            memcpy(pal, raster32, ncol * 4);
        } else {
            gsmem_read_rect(cpsm, k->cbp, cbw ? cbw : 1, cou * 16, cov, ncol, 1, raster16);
            for (n = 0; n < ncol; n++) {
                uint32_t v = raster16[n];
                pal[n] = EXP16(v, ta0, ta1, aem);
            }
        }
        return 1;
    }
    if (cpsm == 0) {                                   /* CSM1, CT32: 16x16 raster, entry m at raster[swap34(m)], m = CSA*16 + n */
        gsmem_read_rect(0, k->cbp, 1, 0, 0, 16, 16, raster32);
        for (n = 0; n < ncol; n++)
            pal[n] = raster32[swap34((k->csa * 16 + n) & 255)];
    } else {                                           /* CSM1, CT16: 16 x 32 halfwords, 512 entries */
        gsmem_read_rect(cpsm, k->cbp, 1, 0, 0, 16, 32, raster16);
        for (n = 0; n < ncol; n++) {
            uint32_t m = k->csa * 16 + n, v;
            v = raster16[swap34(m & 255) | (m & 256)];
            pal[n] = EXP16(v, ta0, ta1, aem);
        }
    }
    return 1;
}

/* 0 when texconv_run must fail whatever the GS memory holds (a function of the key only): a pixel format it has no case for, or a CLUT format build_palette refuses.
 * Task 6.10: such a key used to cost a full read of the texture (room entry: 2 Mpx per tick) and a materialisation of the deferred uploads before failing. */
int texconv_supported(const TexKey *k)
{
    switch (k->psm) {
    case 0: case 48: case 1: case 49: case 2: case 10: case 50: case 58: return 1;
    case 19: case 27: case 20: case 36: case 44: return k->cpsm == 0 || k->cpsm == 2 || k->cpsm == 10;
    default: return 0;
    }
}

int texconv_run(const TexKey *k, TexConv *o)
{
    uint32_t psm = k->psm, tcc = k->flags & 1, W, H, rx, ry, rw, rh, ow, oh, i, j, n, fmt, esz, indexed = 0, ncol = 0;
    uint32_t ta0 = k->texa & 0xff, aem = (k->texa >> 8) & 1, ta1 = (k->texa >> 16) & 0xff;
    uint32_t amask = tcc ? 0xff000000u : 0u, aforce = tcc ? 0u : 0x80000000u, odd = 0, pal[256];
    uint8_t fb = 0, wr_s, wr_t;
    uint32_t *rgba;
    float su, ou, sv, ov;

    memset(o, 0, sizeof *o);
    switch (psm) {
    case 0: case 48: case 1: case 49: esz = 4; break;
    case 2: case 10: case 50: case 58: esz = 2; break;
    case 19: case 27: esz = 1; indexed = 1; ncol = 256; break;
    case 20: case 36: case 44: esz = 1; indexed = 1; ncol = 16; break;
    default: return 0;
    }
    if (!texconv_supported(k))
        return 0;
    W = 1u << (k->tw > 10 ? 10 : k->tw);
    H = 1u << (k->th > 10 ? 10 : k->th);
    axis((k->wm & 3), k->region[0], k->region[1], W, &rx, &rw, &su, &ou, &wr_s, &fb);
    axis(((k->wm >> 2) & 3), k->region[2], k->region[3], H, &ry, &rh, &sv, &ov, &wr_t, &fb);
    ow = wr_s == BK_WRAP_CLAMP ? pot_ge(rw) : rw;      /* region clamp windows are padded to a power of two by edge replication */
    oh = wr_t == BK_WRAP_CLAMP ? pot_ge(rh) : rh;
    n = rw * rh;
    if (!need(&raw_buf, &raw_cap, (size_t)n * esz) || !need(&rgba_buf, &rgba_cap, (size_t)n * 4))
        return 0;
    gsmem_read_rect(psm, k->tbp0, k->tbw, rx, ry, rw, rh, raw_buf);
    rgba = (uint32_t *)rgba_buf;

    if (indexed) {
        const uint8_t *ix = (const uint8_t *)raw_buf;
        uint32_t bad[256];
        if (!build_palette(k, ncol, pal))
            return 0;
        for (i = 0; i < ncol; i++) {
            pal[i] = (pal[i] & (0x00ffffffu | amask)) | aforce;
            bad[i] = !two(pal[i] >> 24);
        }
        for (; i < 256; i++)
            bad[i] = 0;
        if (ncol == 16) {
            for (i = 0; i < n; i++) { rgba[i] = pal[ix[i]]; odd |= bad[ix[i]]; }    /* 4-bit values are 0..15 already */
        } else {
            for (i = 0; i < n; i++) { rgba[i] = pal[ix[i]]; odd |= bad[ix[i]]; }
        }
    } else if (esz == 4) {
        const uint32_t *src = (const uint32_t *)raw_buf;
        if (psm == 0 || psm == 48) {
            for (i = 0; i < n; i++) {
                uint32_t px = (src[i] & (0x00ffffffu | amask)) | aforce, a = px >> 24;
                rgba[i] = px;
                odd |= (a != 0) & (a != 0x80);
            }
        } else {
            for (i = 0; i < n; i++) {
                uint32_t v = src[i], px = EXP24(v, ta0, aem);
                rgba[i] = (px & (0x00ffffffu | amask)) | aforce;
            }
            odd = tcc && !two(ta0);
        }
    } else {
        const uint16_t *src = (const uint16_t *)raw_buf;
        for (i = 0; i < n; i++) {
            uint32_t v = src[i], px = EXP16(v, ta0, ta1, aem);
            rgba[i] = (px & (0x00ffffffu | amask)) | aforce;
        }
        odd = tcc && (!two(ta0) || !two(ta1));
    }

    fmt = (odd || policy) ? BK_FMT_RGBA8 : BK_FMT_RGBA5551;
    esz = fmt == BK_FMT_RGBA8 ? 4 : 2;
    if (!need(&out_buf, &out_cap, (size_t)ow * oh * esz))
        return 0;
    if (fmt == BK_FMT_RGBA8) {
        uint32_t *d = (uint32_t *)out_buf;
        for (j = 0; j < rh; j++) {
            memcpy(d + (size_t)j * ow, rgba + (size_t)j * rw, rw * 4);
            for (i = rw; i < ow; i++)
                d[(size_t)j * ow + i] = d[(size_t)j * ow + rw - 1];
        }
    } else {
        uint16_t *d = (uint16_t *)out_buf;
        for (j = 0; j < rh; j++) {
            const uint32_t *s = rgba + (size_t)j * rw;
            uint16_t *dr = d + (size_t)j * ow;
            for (i = 0; i < rw; i++) {
                uint32_t px = s[i];
                dr[i] = (uint16_t)((((px & 0xff) >> 3) << 11) | ((((px >> 8) & 0xff) >> 3) << 6) | ((((px >> 16) & 0xff) >> 3) << 1) | ((px >> 24) != 0));
            }
            for (i = rw; i < ow; i++)
                dr[i] = dr[rw - 1];
        }
    }
    for (j = rh; j < oh; j++)
        memcpy((uint8_t *)out_buf + (size_t)j * ow * esz, (uint8_t *)out_buf + (size_t)(rh - 1) * ow * esz, (size_t)ow * esz);
    o->w = ow; o->h = oh; o->fmt = fmt; o->bytes = ow * oh * esz; o->pixels = out_buf;
    o->su = su; o->ou = ou; o->sv = sv; o->ov = ov; o->wrap_s = wr_s; o->wrap_t = wr_t;
    o->region_fallback = fb; o->two_level = !odd;
    return 1;
}

int texconv_convert(const TexKey *k, uint32_t *w, uint32_t *h, uint32_t *fmt, const void **pixels, uint32_t *bytes)
{
    TexConv c;
    if (!texconv_run(k, &c))
        return 0;
    *w = c.w; *h = c.h; *fmt = c.fmt; *pixels = c.pixels; *bytes = c.bytes;
    return 1;
}
