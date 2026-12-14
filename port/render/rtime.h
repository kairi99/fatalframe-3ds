/* Render front-end timing hooks (task 2.4a). Compile to nothing unless PORT_RENDER_TIMING is defined (the 3DS build defines it).
 * Exclusive time per category: entering a category stops the clock of the one that was running; leaving restores it.
 * rt_acc[RT_TEX/RT_VU/RT_BK] are running totals in plat_clock() ticks, rt_acc[RT_TICK] is the inclusive time of the tick callback
 * (rt_tk[] = the part of every category spent inside it). Defined in render.c, read by the 3DS platform layer. */
#ifndef PORT_RENDER_TIME_H
#define PORT_RENDER_TIME_H
#include "../hal/gfx_src.h"
#ifdef PORT_RENDER_TIMING
#include <stdint.h>
#include "../hal/mprof.h"      /* task 6.22 */
#define RT_TEX 1u    /* texture cache: lookups, conversions */
#define RT_VU  2u    /* VU1 HLE and 2D batching */
#define RT_BK  3u    /* backend calls */
#define RT_TICK 4u
extern uint64_t rt_acc[8], rt_tk[5], rt_last;
extern uint32_t rt_cat, rt_calls;
extern int rt_on;      /* task 7.31: 0 = the hooks do nothing (3DS play mode without gtprof/mprof/stall/tickclock), 1 = clock reads */
uint64_t plat_clock(void);
static inline uint32_t rt_in(uint32_t c)
{
    uint64_t n;
    uint32_t o;
    if (!rt_on) return 0;
    n = plat_clock();
    o = rt_cat;
    rt_acc[o] += n - rt_last; rt_last = n; rt_cat = c; rt_calls++;
#ifdef PORT_GFX_DIAG
    if (sp_act) sp_push(n, sp_rtmap[c & 7u]);
#endif
    return o;
}
static inline void rt_out(uint32_t o)
{
    uint64_t n;
    if (!rt_on) return;
    n = plat_clock();
    rt_acc[rt_cat] += n - rt_last; rt_last = n; rt_cat = o;
#ifdef PORT_GFX_DIAG
    if (sp_act) sp_pop(n);
#endif
}
#ifdef PORT_GFX_DIAG   /* task 6.67: the clock regions of the source profile follow the slot / command kind */
#define SP_TAG_BK(k) do { if (sp_act && (k) == MPBK_FRAME) sp_retag(SPR_BKF); } while (0)
#define SP_TAG_VS(slot) do { if (sp_act && ((slot) == MPVS_B2D || (slot) == MPVS_V2D)) sp_retag(SPR_B2D); } while (0)
#else
#define SP_TAG_BK(k) ((void)0)
#define SP_TAG_VS(slot) ((void)0)
#endif
/* task 6.22: backend enqueue time by command kind (the clock reads are the category ones); VU1 HLE time by slot, exclusive of nested slots; one batch (MSCAL) by family */
#define RT_BKV(k, call) do { uint32_t _o = rt_in(RT_BK); SP_TAG_BK(k); uint64_t _t = rt_last; call; rt_out(_o); if (mp_on) { mp_r[MPRV_BT + (k)] += rt_last - _t; mp_r[MPRV_BN + (k)]++; } } while (0)
#define RT_BKE(k, call) ({ uint32_t _o = rt_in(RT_BK); SP_TAG_BK(k); uint64_t _t = rt_last; __typeof__(call) _r = (call); rt_out(_o); if (mp_on) { mp_r[MPRV_BT + (k)] += rt_last - _t; mp_r[MPRV_BN + (k)]++; } _r; })
#define RT_VS(slot, call) do { uint32_t _o = rt_in(RT_VU); SP_TAG_VS(slot); uint64_t _b = rt_acc[RT_VU], _sv = mp_vinner; mp_vinner = 0; call; rt_out(_o); \
    if (mp_on) { uint64_t _d = rt_acc[RT_VU] - _b; mp_r[MPRV_VT + (slot)] += _d - mp_vinner; mp_r[MPRV_VN + (slot)]++; mp_vinner = _sv + _d; } else mp_vinner = 0; } while (0)
#define RT_MSCAL(call) do { uint32_t _o = rt_in(RT_VU); uint64_t _b = rt_acc[RT_VU], _sv = mp_vinner; mp_vinner = 0; mp_rbat = 0; mp_rsamp = 0; call; rt_out(_o); \
    if (mp_on) { uint64_t _d = rt_acc[RT_VU] - _b; unsigned _f = mp_rcur ? mp_fam_row(mp_rcur) : MPR_OTHER; \
        if (mp_rbat) { mp_r[MPRV_MT + _f] += _d; mp_r[MPRV_MN + _f]++; if (mp_rhit) { mp_r[MPRV_HT + _f] += _d; mp_r[MPRV_HN + _f]++; } if (mp_rsamp) { mp_r[MPRV_SMT + _f] += _d; mp_r[MPRV_SMN + _f]++; } } \
        else { mp_r[MPRV_VT + MPVS_MSOTHER] += _d - mp_vinner; mp_r[MPRV_VN + MPVS_MSOTHER]++; } \
        mp_vinner = _sv + _d; } else mp_vinner = 0; } while (0)
#define RT_V(c, call) do { uint32_t _o = rt_in(c); call; rt_out(_o); } while (0)
#define RT_E(c, call) ({ uint32_t _o = rt_in(c); __typeof__(call) _r = (call); rt_out(_o); _r; })
/* every backend call (backend.h) */
#define bk_shutdown(...) RT_BKV(MPBK_FRAME, (bk_shutdown)(__VA_ARGS__))
#define bk_texture_update(...) RT_BKV(MPBK_TEXTURE, (bk_texture_update)(__VA_ARGS__))
#define bk_texture_destroy(...) RT_BKV(MPBK_TEXTURE, (bk_texture_destroy)(__VA_ARGS__))
#define bk_texture_tag(...) RT_BKV(MPBK_TEXTURE, (bk_texture_tag)(__VA_ARGS__))
#define bk_target_destroy(...) RT_BKV(MPBK_FRAME, (bk_target_destroy)(__VA_ARGS__))
#define bk_frame_begin(...) RT_BKV(MPBK_FRAME, (bk_frame_begin)(__VA_ARGS__))
#define bk_set_state(...) RT_BKV(MPBK_STATE, (bk_set_state)(__VA_ARGS__))
#define bk_set_uniforms(...) RT_BKV(MPBK_UNIFORM, (bk_set_uniforms)(__VA_ARGS__))
#define bk_draw(...) RT_BKV(MPBK_DRAW, (bk_draw)(__VA_ARGS__))
#define bk_draw3d(...) RT_BKV(MPBK_DRAW3D, (bk_draw3d)(__VA_ARGS__))
#define bk_draw3d_mesh(...) RT_BKV(MPBK_MESHDRAW, (bk_draw3d_mesh)(__VA_ARGS__))
#define bk_mesh_destroy(...) RT_BKV(MPBK_MESH, (bk_mesh_destroy)(__VA_ARGS__))
#define bk_mesh_create(...) RT_BKE(MPBK_MESH, (bk_mesh_create)(__VA_ARGS__))
#define bk_present(...) RT_BKV(MPBK_FRAME, (bk_present)(__VA_ARGS__))
#define bk_texture_create(...) RT_BKE(MPBK_TEXTURE, (bk_texture_create)(__VA_ARGS__))
#define bk_target_create(...) RT_BKE(MPBK_FRAME, (bk_target_create)(__VA_ARGS__))
#define bk_target_texture(...) RT_BKE(MPBK_TEXTURE, (bk_target_texture)(__VA_ARGS__))
#define bk_read_depth(...) RT_BKE(MPBK_FRAME, (bk_read_depth)(__VA_ARGS__))
#ifdef RT_RENDER_C   /* only render.c calls these (texcache.c / vu1hle.c define them) */
#define texcache_lookup_ex(...)      RT_E(RT_TEX, (texcache_lookup_ex)(__VA_ARGS__))
#define texcache_target_lookup(...)  RT_E(RT_TEX, (texcache_target_lookup)(__VA_ARGS__))
#define texcache_image(...)          RT_E(RT_TEX, (texcache_image)(__VA_ARGS__))
#define texcache_frame(...)          RT_V(RT_TEX, (texcache_frame)(__VA_ARGS__))
#define vu1hle_flush(...)            RT_VS(MPVS_FLUSH, (vu1hle_flush)(__VA_ARGS__))
#define vu1hle_frame_begin(...)      RT_VS(MPVS_FRAME, (vu1hle_frame_begin)(__VA_ARGS__))
#define vu1hle_mscal(...)            RT_MSCAL((vu1hle_mscal)(__VA_ARGS__))
#define vu1hle_unpack(...)           RT_VS(MPVS_UNPACK, (vu1hle_unpack)(__VA_ARGS__))
#define vu1hle_mpg(...)              RT_VS(MPVS_MPG, (vu1hle_mpg)(__VA_ARGS__))
#endif
#endif
#endif
