/* Texture conversion (task 2.3): GS memory model -> plain row-major RGBA, no cache, no backend. See render.h (texconv_convert) and
 * docs/phase2/2.3-texture-cache.md for the rules. */
#ifndef PORT_RENDER_TEXCONV_H
#define PORT_RENDER_TEXCONV_H

#include "render.h"

typedef struct TexConv {
    uint32_t w, h, fmt, bytes;     /* size of the produced texture (power of two), BK_FMT_*, byte count */
    const void *pixels;            /* scratch buffer, valid until the next conversion */
    float su, ou, sv, ov;          /* u' = u*su + ou (see TexInfo): identity unless a region window was baked */
    uint8_t wrap_s, wrap_t;        /* BK_WRAP_* the baked texture needs on that axis, 0xff = the core's own CLAMP mode applies */
    uint8_t region_fallback;       /* a region mode could not be baked (log once, plain wrap used) */
    uint8_t two_level;             /* alpha of the texels is two-level {0, 0x80} (always 1 when TCC = 0) */
    uint8_t pad;
} TexConv;

int texconv_run(const TexKey *k, TexConv *o);
int texconv_supported(const TexKey *k);               /* 0: texconv_run fails for this key whatever the model holds (task 6.10) */
void texconv_set_policy(uint32_t policy);
uint32_t texconv_get_policy(void);
void texconv_release_scratch(void);

#endif
