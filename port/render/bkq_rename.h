/* Task 6.15: force-included (-include) into the backend sources only (backend_drawlist.c, bk_c3d.c). The backend's entry points get the prefix bkr_ ("real"); the
 * queue layer (bkq.c) defines the bk_ names the render core calls and forwards to them, on the backend thread or directly (split off). */
#ifndef PORT_BKQ_RENAME_H
#define PORT_BKQ_RENAME_H
#define bk_init            bkr_init
#define bk_shutdown        bkr_shutdown
#define bk_texture_create  bkr_texture_create
#define bk_texture_update  bkr_texture_update
#define bk_texture_destroy bkr_texture_destroy
#define bk_texture_tag     bkr_texture_tag
#define bk_target_create   bkr_target_create
#define bk_target_texture  bkr_target_texture
#define bk_target_destroy  bkr_target_destroy
#define bk_frame_begin     bkr_frame_begin
#define bk_frame_begin_set bkr_frame_begin_set
#define bk_frame_sets      bkr_frame_sets
#define bk_frames_done     bkr_frames_done
#define bk_gpu_idle        bkr_gpu_idle
#define bk_suspend_flush   bkr_suspend_flush
#define bk_set_state       bkr_set_state
#define bk_draw            bkr_draw
#define bk_set_uniforms    bkr_set_uniforms
#define bk_draw3d          bkr_draw3d
#define bk_mesh_create     bkr_mesh_create
#define bk_mesh_destroy    bkr_mesh_destroy
#define bk_draw3d_mesh     bkr_draw3d_mesh
#define bk_read_depth      bkr_read_depth
#define bk_target_snapshot bkr_target_snapshot
#define bk_snap_caps       bkr_snap_caps
#define bk_target_read     bkr_target_read
#define bk_present         bkr_present
#endif
