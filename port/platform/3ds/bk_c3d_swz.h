/* PICA texture tiling for the citro3d backend (task 2.4b). Pure C, no libctru: the host test port/tests/render/c3d_swz_test.c
 * compiles this file on Linux.
 *
 * Source: plain row-major, top row first, w x h texels (RGBA8 bytes R,G,B,A or little-endian u16 RGBA5551).
 * Destination: PICA layout for a pw x ph texture (pw, ph multiples of 8, pw >= w, ph >= h): 8x8 tiles in row-major tile order,
 * Morton order inside a tile (x bit 0, y bit 0, x bit 1, y bit 1, ...), image row y stored as memory row ph-1-y (the PICA reads t = 0 at
 * the LAST memory row, found by the title capture: stored top-down the picture came out upside down), so v is used unflipped. RGBA8 texels are written as u32 0xRRGGBBAA, which is what the PICA reads (bytes A,B,G,R in
 * memory). When pw > w or ph > h the image is replicated (x % w, y % h), so REPEAT and CLAMP of a padded texture behave as the
 * unpadded one (w and h are powers of two). */
#ifndef BK_C3D_SWZ_H
#define BK_C3D_SWZ_H
#include <stdint.h>

void c3d_swz_rgba8(uint32_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph);
void c3d_swz_5551(uint16_t *dst, const uint16_t *src, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph);
#endif
