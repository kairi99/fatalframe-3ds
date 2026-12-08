/* Render core internals shared with the VU1 HLE (task 3.2). Not a public interface: render.c <-> vu1hle.c only. */
#ifndef PORT_RENDER_INT_H
#define PORT_RENDER_INT_H

#include <stdint.h>
#include "backend.h"

/* Output mapping of the current GS state (what put_xyz in render.c does for 2D): out_x = (gs_x_px - ox) * kx, out_y = (gs_y_px - oy) * ky,
 * out_z = gs_z * kz, where gs_x_px = XYZ x / 16 (window pixels). Display target: kx = 0.5, ky = 240/224, ox/oy = XYOFFSET with the half line removed. */
typedef struct RenderView {
    float ox, oy, kx, ky, kz;
    uint32_t fogcol;                    /* GS FOGCOL, 0xBBGGRR (task 3.3: the fog blend colour travels in the uniform block, qword VQ_FOGCOL) */
} RenderView;

/* 1 if primitives of this tick are drawn (frame open). */
int  render_drawing(void);
/* Tick number of the frame being collected (tests and statistics). */
uint32_t render_tick(void);
/* Current pipeline state for a 3D draw (texture resolved through texcache_lookup, blend/depth/alpha/target/scissor from the GS registers).
 * The open 2D batch is flushed first (draw order). Returns 0 if the tick is dropped. st->family/cull are left for the caller. */
int  render_3d_state(BkState *st, RenderView *v);
/* GS register write coming from a VU1 batch (the PRIM and TEX0_1 values the microprogram would kick); no-op if unchanged. */
void render_inject_reg(uint32_t reg, uint64_t value);
/* Frame buffers and the shared index cursor (2D and 3D draws append to the same idx[]). */
BkFrameBuf *render_fb(void);
uint32_t   *render_idx_cursor(void);
/* 3D draws were issued directly to the backend: update statistics and make the 2D path resend its state before the next 2D draw. */
void render_3d_issued(uint32_t draws, uint32_t tris);

/* vu1hle.c hooks called by render.c */
int  vu1hle_is_open(void);
int  vu1hle_oracle_force(void);       /* a test oracle wants every batch, also on dropped ticks (task 6.4: then the HAL must deliver the descriptors there too) */
void vu1hle_flush(void);
void vu1hle_frame_begin(void);
#endif
