/* Task 7.15: the 64x20 PSMCT16 album thumbnail computed on the CPU from the 384x128 photo work area, instead of the GS sprite draw + screen read-back of
 * MakeSPhotoFromWorkArea (pht_make.c).  What the GS does (derivation with file:line in docs/phase7/7.15-album-thumbnails.md, "Implementation"):
 *   sprite 66x42 (field: 66x21 lines), UV (0,0)..(384,128), field offset (-1, -0.5 or -1.0), read-back x 1..64, field rows 0..19, bilinear, modulate 0x80
 *   and blend Cs*As (As = 0x80) are both the identity, 32 bit frame (no dithering), alpha bit forced to 1 by CopyScreenToBuffer.
 * Output pixel (t, y) samples the texture at u = (t + 2.5) * 384 / 66, v = (y + 1.25) * 128 / 21 (texel centres at +0.5).  The y offset 1.25 is the middle of the
 * two values the PS2 uses (1.0 or 1.5, by the field parity of the draw environment, sceGsSetHalfOffset in os/system.c:268): at most 0.25 output row of difference.
 * UV is kept in 1/16 texel (the GS UV register format), bilinear weights in 1/16.
 * Test: cc -I port/compat port/tests/photo_thumb_test.c -o /path/photo_thumb_test && /path/photo_thumb_test */
#ifndef PORT_PHOTO_THUMB_H
#define PORT_PHOTO_THUMB_H

#include <stdint.h>

/* src: 384x128 PSMCT16 (R bits 0..4, G 5..9, B 10..14, A 15), 384 pixels per row; dst: 64x20 PSMCT16, 64 pixels per row. Writes exactly 64*20 values. */
static inline void port_photo_thumb(const uint16_t *src, uint16_t *dst)
{
    int t, y, c;

    for (y = 0; y < 20; y++) {
        int pv = ((4 * y + 5) * 512) / 21 - 8;                  /* v in 1/16 texel, minus the half texel of the texel centre */
        int iy = pv >> 4, fy = pv & 15, iy1 = iy + 1;
        if (iy < 0) iy = 0;
        if (iy1 > 127) iy1 = 127;
        for (t = 0; t < 64; t++) {
            int pu = ((2 * t + 5) * 3072) / 66 - 8;
            int ix = pu >> 4, fx = pu & 15, ix1 = ix + 1;
            const uint16_t *r0, *r1;
            unsigned out = 0x8000u;
            if (ix < 0) ix = 0;
            if (ix1 > 383) ix1 = 383;
            r0 = src + iy * 384; r1 = src + iy1 * 384;
            for (c = 0; c < 15; c += 5) {
                unsigned a = (r0[ix] >> c) & 31u, b = (r0[ix1] >> c) & 31u, d = (r1[ix] >> c) & 31u, e = (r1[ix1] >> c) & 31u;
                unsigned v = (a * (16 - fx) * (16 - fy) + b * fx * (16 - fy) + d * (16 - fx) * fy + e * fx * fy) >> 8;
                out |= v << c;
            }
            dst[y * 64 + t] = (uint16_t)out;
        }
    }
}

#endif
