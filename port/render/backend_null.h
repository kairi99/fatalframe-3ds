/* Counters of the null backend (task 2.4a). Read by the platform glue for the BENCH report. */
#ifndef PORT_BACKEND_NULL_H
#define PORT_BACKEND_NULL_H
#include <stdint.h>
typedef struct BkNullStats {
    uint32_t frames;                    /* bk_present calls */
    uint32_t draws, verts, tris;        /* totals; verts = indices of 2D draws + vertices of 3D draws */
    uint32_t tex_creates, tex_updates;
    uint64_t tex_bytes;                 /* bytes handed to bk_texture_create (cumulative; nothing is stored) */
    uint32_t max_frame_draws, max_frame_verts;
    uint32_t frame_draws, frame_verts;  /* the frame in progress */
} BkNullStats;
extern BkNullStats bk_null_stats;
#endif
