/* Uniform packing of the citro3d backend (task 3.3). Pure C (no libctru), so it is unit-tested on Linux (port/tests/render/c3d_room_test.c).
 * Input: the block of the VU1 HLE (port/render/vu1hle.h, qword = VU qword) and the projection P of the bound render target (rows, P[r][c]).
 * Output: the float uniform array of the vertex shader (same qword numbering) with q[8..11] replaced by the rows of the clip matrix
 *   C = P * K * WS * L,  K = [[kx,0,0,-kx*ox],[0,ky,0,-ky*oy],[0,0,kz,0],[0,0,0,1]]
 * (K and the view qwords: GS window pixels -> backend output pixels, P: output pixels -> PICA clip space, so clip = C * (pos, 1) and clip.w = s.w),
 * and the bool uniforms the shader branches on. docs/phase3/3.3-pica-shaders.md 1 and 2. */
#ifndef BK_C3D_UNI_H
#define BK_C3D_UNI_H
#include "backend.h"

/* bool uniforms of bk_c3d_main.v.pica */
#define BKU_BAKED  1u
#define BKU_EXTRA  2u
#define BKU_SPOT   4u
#define BKU_POINT  8u
#define BKU_NOLW   16u
/* bool uniform of bk_c3d_shadow.v.pica */
#define BKU_RECV   1u

extern int bk_c3d_mrfix;   /* task 6.32: 0 off, 1 / 2 rescale the clip rows of draws with a tiny w (set by bk_c3d.c from ZERO_C3D_MRFIX) */
void bk_c3d_pack_main(float out[BK_UNI_MAIN_QW][4], unsigned *bools, const BkUniMain *u, const float P[4][4], int baked);
void bk_c3d_pack_shadow(float out[BK_UNI_SHADOW_QW][4], unsigned *bools, const BkUniShadow *u, const float P[4][4], int receiver);
/* task 6.16: the clip rows (out[VQ_WS..VQ_WS+3] of the pack functions), and the bool uniforms of the main shader, on their own */
void bk_c3d_clip_main(float rows[4][4], const BkUniMain *u, const float P[4][4]);
void bk_c3d_clip_shadow(float rows[4][4], const BkUniShadow *u, const float P[4][4]);
unsigned bk_c3d_bools_main(const BkUniMain *u, int baked);
#endif
