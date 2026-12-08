/* Internal declarations shared by the gfx_*.c files (task 1.4b). Not a public HAL header. */
#ifndef GFX_INTERNAL_H
#define GFX_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include "gfx_trace.h"
#include "gfx_gsmem.h"

typedef uint8_t  gu8;
typedef uint16_t gu16;
typedef uint32_t gu32;
typedef uint64_t gu64;

/* ---- task 6.3: work counters (always on, a few adds per event) and coarse exclusive timers (3DS timing build only) ----
 * Counters are cumulative; plat_3ds.c prints per-tick averages over the in-game ticks, ZERO_GFX_CNT=1 prints the totals at exit on Linux. */
/* Test hook (task 6.3): port/tests/gfx/gfx_rec.c sets these to record the inputs of the graphics path for the ARM instruction-count replay
 * (tools/port/arm_icount_gfx.py). All NULL in a normal build. */
typedef struct GfxRec {
    void (*dma)(uint32_t ch);                         /* before gfx_dma_start looks at the chain (registers and memory are as the game left them) */
    void (*priv)(uint32_t off, uint64_t value);
    void (*fifo)(const void *qwords, uint32_t nqw);
    void (*readback)(uint32_t nbytes);
    void (*tick)(uint32_t tick, uint32_t field);
} GfxRec;
extern GfxRec gfx_rec;

typedef struct GfxCnt {
    gu64 dma_calls, dma_tags, dma_segs, dma_bytes;        /* gfx_dma_start calls, chain tags, data segments, bytes the chains reference */
    gu64 flat_bytes, flat_realloc_bytes;                  /* bytes memcpy'd into the flat buffer; bytes moved by its realloc growth */
    gu64 trace_bytes;                                     /* bytes folded into the trace hash / written to a trace file (all records) */
    gu64 vif_codes, vif_unpacks, vif_mscals, vif_mpg, vif_direct_bytes;
    gu64 gif_tags, gif_qw_regs, gif_regs, gif_img_qw;     /* tags, qwords through PACKED/REGLIST/A+D, gs_reg_write calls, IMAGE qwords */
    gu64 up_n, up_bytes, up_copy_bytes, up_malloc_bytes;  /* host->local uploads, their bytes, bytes memcpy'd into the upload buffer, bytes malloc'd for it */
    gu64 up_sample_bytes, up_full_cmp_bytes, up_write_bytes; /* sparse-sample compare, full compares (rotation, mode 2, <=4 KiB), bytes written into the model */
    gu64 s_dma, s_xfer, s_event, s_reg, s_vertex, s_image, s_mscal, s_unpack, s_mpg, s_tick, s_gspriv;   /* sink dispatches by kind */
    gu64 tex_hash_bytes, tex_read_px;                     /* texture sampling of the model: page hashes, unswizzled pixels */
} GfxCnt;
extern GfxCnt gfx_cnt;

#include "gfx_src.h"
#ifdef PORT_RENDER_TIMING
#define GP_REST 0u      /* gfx_dma_start: chain walk, flatten, free */
#define GP_TRACE 1u     /* trace sink dma record (hash fold) */
#define GP_VIF 2u       /* VIF1 code decode, UNPACK collection */
#define GP_GIF 3u       /* GIF tag/register state machine, includes the reg / vertex sink callbacks */
#define GP_IMG 4u       /* IMAGE data: copy into the upload buffer, offer / compare / write / log */
#define GP_SINK 5u      /* sink callbacks other than reg / vertex / trace dma (image, mscal, unpack, mpg, xfer, event) */
#define GP_TICK 6u      /* gfx_sink_tick: rotation compare, trace tick line */
#define GP_OUT 7u       /* outside the HAL graphics path (not reported) */
#define GP_N 8u
extern uint64_t gp_acc[GP_N], gp_last;
extern uint32_t gp_cat, gp_calls, gp_en;     /* gp_en: set by the platform for gfx=render runs; off = the hooks do nothing */
uint64_t plat_clock(void);
static inline uint32_t gp_in(uint32_t c)
{
    uint64_t n;
    uint32_t o;
    if (!gp_en)
        return 0;
    n = plat_clock();
    o = gp_cat;
    gp_acc[o] += n - gp_last; gp_last = n; gp_cat = c; gp_calls++;
#ifdef PORT_GFX_DIAG
    if (sp_act) sp_push(n, sp_gpmap[c & 7u]);
#endif
    return o;
}
static inline void gp_out(uint32_t o)
{
    uint64_t n;
    if (!gp_en)
        return;
    n = plat_clock();
    gp_acc[gp_cat] += n - gp_last; gp_last = n; gp_cat = o;
#ifdef PORT_GFX_DIAG
    if (sp_act) sp_pop(n);
#endif
}
#define GP_V(c, call) do { uint32_t _o = gp_in(c); call; gp_out(_o); } while (0)
#define GP_ENTER(o, c) ((o) = gp_in(c))
#define GP_LEAVE(o) gp_out(o)
#else
#define GP_V(c, call) call
#define GP_ENTER(o, c) ((void)((o) = 0))
#define GP_LEAVE(o) ((void)(o))
#endif

/* One piece of a DMA transfer: bytes in EE memory, not copied (task 6.3). addr = EE address of the first byte (0 for the TTE half of a tag). */
typedef struct GfxPart { const gu8 *p; gu32 n, addr, tte; } GfxPart;

/* ---- task 6.5: render thread hand-off (gfx_rthread.inc, part of gfx_stream.c) ----
 * A walked DMA transfer: segment words (QWC for mode 0, the tag word 0 of every tag for chains), parts in EE memory, EE address of the chain start. */
typedef struct GfxDma { gu32 ch, mod, tte, nseg, nparts, total, start; const gu32 *segs; const GfxPart *parts; gu32 nnative, ntex, ident; } GfxDma;   /* nnative: parts flagged GFXP_NATIVE (task 6.21); ntex: parts flagged GFXP_TEX (task 6.24); ident: the identity epoch of the upload data of this transfer (0 = none) */

/* ---- task 6.21: native model draw records (docs/phase6/6.21-native-room-draws.md) ----
 * The game (native build, run setting native=1) replaces the three chain tags of a preset mesh (mesh packet, vertex list, VIF words of the program start) by ONE CNT tag whose flag
 * GFX_TAG_NATIVE is set and whose inline data is a body of 8 words in the tag array (game memory): [0] kind, [1] EE address of the 4 VIF words (still in the packet buffer), [2] mesh packet
 * address, [3] its quadwords, [4] vertex list address, [5] its quadwords. The walker turns it into a part flagged GFXP_NATIVE; the hand-off cuts the transfer there and makes an op of its own
 * (OP_NATIVE, payload: 12 words, see gfx_native_parts), so the render thread runs it in the order the packets would have been. */
#define GFX_TAG_NATIVE 0x00100000u        /* bit 20 of DMA tag word 0 (unused by the DMAC for CNT/REF tags): the data is a native record */
#define GFXP_NATIVE 0x80u                 /* GfxPart.tte bit 7 */
/* task 6.24 (texid): a REF tag of the game whose word 0 has GFX_TAG_TEXID set points at a texture upload packet (a TRI2 block of a model file: static data of a load area). The walker flags its data part GFXP_TEX and does
 * not add the TTE half of the tag (the game writes two NOPs there: the hand-off synthesises it where it needs it). */
#define GFX_TAG_TEXID 0x00200000u         /* bit 21 of DMA tag word 0 */
#define GFXP_TEX 0x20000u                 /* GfxPart.tte bit 17 (bits 8..16 hold the packet kind byte of mprof) */
extern gu32 gfx_up_ident;                 /* identity epoch of the upload data being parsed (set around a transfer by the render side); 0 = unknown */
extern gu64 gfx_texid_cnt[8];             /* [0] texture tags, [1] sent as identity records, [2] expanded: first sight or other epoch, [3] not eligible, [4] bytes of identity records, [5] identity records executed, [6] data bytes of expanded ones */
int port_texid(void);                     /* run setting texid (ZERO_TEXID): 0 off, 1 identity skip, 2 verify (the old work is done and every identity claim is checked) */
#define GFX_NATIVE_BODY_BYTES 32u
#define GFX_NATIVE_MESH_FIRST 1u          /* kind: stream order mesh, vertex list, code (SetVUMeshDataP type 16) */
#define GFX_NATIVE_VN_FIRST 2u            /* vertex list, mesh, code (types 18 and 50) */
/* OP_NATIVE payload (12 words): [0] kind, [1] epoch (stamped by the hand-off), [2] [3] shadow pointers of the mesh and the vertex list (lifetime verification only), [4] mesh address, [5] its qwords,
 * [6] vertex list address, [7] its qwords, [8..11] the 4 VIF words, copied from the packet buffer when the transfer is handed over */
#define GFX_NATIVE_REC_WORDS 12u
void gfx_native_parts(const gu32 *w, GfxPart out[3]);   /* the three parts of the stream the record stands for, in stream order (mesh and vertex list read in place, code in the record) */
void gfx_native_exec(const GfxPart *parts, gu32 epoch, gu32 kind);   /* render side: feed them to the VIF1 parser (epoch 0: never use a remembered descriptor list) */
void gfx_native_prealloc(void);                          /* the descriptor-list table and arena, once, at start-up when native is on */
int gfx_native_neg(void);                                /* test hook, see gfx_stream.c */
extern gu32 gfx_native_epoch;                            /* bumped by every HAL writer drain (gfxq_drain): static data may have been rewritten */
extern gu64 gfx_native_cnt[12];                           /* records, expanded (fallback), vertex bytes, mesh bytes ... see gfx_rthread.inc */

/* what the render front end reads in EE memory (lifetime measurement, ZERO_LT_MEASURE=1; see gfx_rthread.inc) */
enum { LT_IMG_BORROWED, LT_IMG_COPIED, LT_GIF, LT_UNP_FLG, LT_UNP_PERSIST, LT_UNP_COPIED, LT_UNP_SKIP, LT_SKIPW, LT_NCAT };
typedef struct GfxQStats {
    uint32_t *g_wait_us, *g_copy_us, *g_rb_us;            /* game thread, per tick: waiting for a free record, copying parts */
    uint32_t *r_exec_us, *r_idle_us, *r_present_us;        /* render thread, per tick: executing, waiting for work (indexed by the tick marker's tick) */
    gu64 g_wait_total, g_copy_total, rb_wait_total, r_exec_total, r_idle_total, copied_bytes, dma_ops, dma_parts, readbacks, readbacks_async, arena_flushes;
    gu32 copied_max;                                      /* largest bytes copied in one tick */
    gu64 inplace_bytes;                                   /* task 6.11: image payload left in the game's memory (not copied) */
    gu64 drains;                                          /* task 6.11: HAL writes into game memory that waited for the render thread */
    gu64 static_bytes;                                    /* task 6.14: bytes of non-image parts read in place (static model data in the game's load areas) */
    gu64 ring_waits, oversize;                            /* task 6.14: times the game waited for hand-off memory / transfers bigger than the whole ring (read in place, game waits) */
    gu32 ring_hw, ring_size;                              /* high-water mark of the hand-off ring in bytes, its size */
    gu64 class_lost, class_bad;                           /* image classifier lost sync in a transfer / parts flagged in place that the parser did not consume as image data in full */
} GfxQStats;
extern GfxQStats gfxq_stats;
extern gu64 gfxq_ho_cnt[3];                              /* task 6.38, game thread, cumulative: [0] ring copy runs (one memcpy each), [1] record ops written, [2] bytes of those records' bodies */
extern int gfxq_mode;                                    /* 0 inline (single thread), 1 render thread, 2 lag simulation */
extern int gfxq_lt;
extern void (*gfxq_exit_hook)(void);                     /* render thread, just before it ends */
extern uint64_t gfxq_pre_exec_us;                         /* valid inside the tick hook: us of render work since the previous tick marker */
extern void (*gfxq_tick_hook)(uint32_t tick, int when);  /* render thread, before (0) / after (1) each tick marker; the platform samples its counters here */
void gfxq_setup(void);
int  gfxq_defer_select(const char *list);                /* thread mode: remember the sink list for the render thread, return 1 */
void gfxq_lt_note(const gu8 *p, gu32 n, gu32 cat);
#define LT_NOTE(p, n, c) do { if (gfxq_lt) gfxq_lt_note((p), (n), (c)); } while (0)
void gfxq_dma(const GfxDma *d);
void gfxq_fifo(const void *qwords, gu32 nqw);
void gfxq_vif1_reset(void);
void gfxq_gif_reset(void);
void gfxq_gspriv(gu32 addr, gu64 value);
void gfxq_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d);
void gfxq_tick(gu32 tick, gu32 field);
int  gfxq_readback(gu8 *dst, gu32 nbytes, const void *site);
extern int gfxq_readback_zero_ok;                        /* readbacks of never-written Z memory may be answered at once (default 1, ZERO_RTHREAD_RBSYNC=1 turns it off) */
int  gfxq_readback_zero(gu8 *dst, gu32 nbytes, const void *site);
/* task 8.4: the read-back armed by the last TRXDIR=1 is consumed in stream order on the render side with gfx_rb_nodata set (the sink fetches no pixels); the game thread has answered itself (zeros for a
 * display-only copy, the last frame's depth for a probe) and does not wait. */
void gfxq_readback_nodata(gu32 nbytes, const void *site);
extern int (*gfx_depth_hook)(gu32 gx, gu32 gy, gu32 *z24);   /* platform: GS Z (24 bit) at a GS field pixel from the last frame the GPU finished, 0 = no data */
extern gu32 gfx_rb_defer;                                    /* 1: display-field colour reads that the game does not use as data are answered at once (run setting rb_defer / ZERO_RB_DEFER) */
int  gfx_gs_readback_rect(gu8 *dst, gu32 nbytes, const void *site, gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h);
void gfx_gs_pages_mark(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h);
int  gfx_gs_pages_clear(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 w, gu32 h);
void gfxq_reset(void);
void gfx_rthread_shutdown(void);
extern int gfxq_dead;                                        /* task 8.6: a bounded wait on the render thread expired: it is abandoned, the platform must not touch the backend */
int gfxq_quiesce(uint32_t ms);                               /* task 8.6: run everything handed over, leave the render thread idle (before HOME / sleep takes the GPU); -1 = it did not answer */
/* render-side executors (gfx_stream.c) */
void gfx_dma_exec(const GfxDma *d);
int gfx_texid_fast(const gu32 *w);        /* task 6.98: an identity record without reading the packet header; 1 = executed */
int port_idfast(void);                     /* run setting idfast (ZERO_IDFAST), default 1; 0 off, 2 verify */
extern gu64 gfx_idfast_cnt[6];
int gfx_sink_dma_any(void);                /* a sink that takes the transfer as bytes (dma hook, trace sink) is registered */
void gfx_fifo_exec(const void *qwords, gu32 nqw, gu32 addr);
void gfx_vif1_reset_exec(void);
void gfx_gif_reset_exec(void);
int  gfx_readback_exec(gu8 *dst, gu32 nbytes, const void *site);
void gfx_stream_reset_render(const char *sink_list);
int  gfx_sink_select_exec(const char *list);      /* gfx_sink.c: the real selection (gfx_sink_select defers it in thread mode) */
void gfx_sink_init(void);

/* ---- gfx_trace.c ---- */
void gfx_trace_open(const char *path);   /* NULL: getenv("ZERO_TRACE"); no path = tracing off */
void gfx_trace_close(void);
int  gfx_trace_on(void);
void gfx_trace_tick(gu32 tick, gu32 field);
void gfx_trace_dma(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const gu8 *data, gu32 nbytes);
struct GfxPart;
void gfx_trace_dma_parts(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const struct GfxPart *parts, gu32 nparts, gu32 nbytes);
void gfx_trace_gspriv(gu32 addr, gu64 value);
void gfx_trace_xfer(gu32 kind, gu32 flags, const gu32 *f /* 14 gu32: sbp..rrh, see gfx_trace.h */, gu32 nbytes, gu32 dir, gu64 hash);
void gfx_trace_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d);
gu64  gfx_fnv1a(const gu8 *p, gu32 n);

/* ---- gfx_sink.c : dispatch to the registered sinks (task 2.2, interface in gfx_sink.h) ---- */
#include "gfx_sink.h"
void gfx_sink_tick(gu32 tick, gu32 field);
void gfx_sink_dma(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const gu8 *data, gu32 nbytes);
/* same, the transfer given as parts in EE memory (no flat copy): the trace sink folds them in place, other sinks with a dma() callback get a flat copy made here */
void gfx_sink_dma_parts(gu32 channel, gu32 mode, gu32 flags, gu32 nseg, const gu32 *seg, const struct GfxPart *parts, gu32 nparts, gu32 nbytes);
void gfx_sink_gspriv(gu32 addr, gu64 value);
void gfx_sink_xfer(gu32 kind, gu32 flags, const gu32 *f, gu32 nbytes, gu32 dir, gu64 hash);
void gfx_sink_event(gu32 code, gu32 a, gu32 b, gu32 c, gu32 d);
void gfx_sink_reg(gu32 reg, gu64 data);                 /* callers test gfx_sink_want first */
void gfx_sink_vertex(const GfxVertex *v);
int  gfx_sink_image(const GfxXfer *x, const gu8 *data, gu32 n);   /* 1: skip the GS memory model write */
int  gfx_sink_readback(const GfxXfer *x, gu8 *dst, gu32 n);
void gfx_sink_mscal(const GfxMscal *m);
void gfx_sink_unpack(const GfxUnpack *u);               /* task 3.2 */
void gfx_sink_mpg(gu32 addr, gu32 ninstr);

/* ---- gfx_gsmem.c : 4 MB GS local memory model ---- */
#define GS_WORDS (1u << 20)
void gsmem_reset(void);
int  gsmem_psm_ok(gu32 psm);
/* bits per pixel as transferred (32,24,16,8,4); 0 for unsupported psm */
gu32  gsmem_psm_bits(gu32 psm);
/* known=0: store the value but do not mark the word as transfer-written */
void gsmem_put(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, gu32 v, int known);
gu64 gsmem_bitaddr(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y);   /* test hook */
gu32  gsmem_get(gu32 psm, gu32 bp, gu32 bw, gu32 x, gu32 y, int *known);

/* ---- gfx_stream.c : DMA channels, VIF1 / GIF parsers, GS transfer state ---- */
void gfx_stream_reset(void);
void gfx_hw_poll(void);                  /* lazy side effects of register-file accesses */
void *gfx_hw_ptr(gu32 addr);              /* register file pointer (no poll, no side effect) */
/* run a DMA channel from its register block contents (CHCR.STR must be set). Clears STR. */
void gfx_dma_start(gu32 ch);
/* direct 128-bit writes to the VIF1_FIFO register */
void gfx_vif1_fifo_write(const void *qwords, gu32 nqw);
void gfx_vif1_reset(void);
void gfx_gif_reset(void);
/* GS->EE readback armed by the last TRXDIR=1; fills dst with `nbytes` bytes, emits the XFER record,
 * logs once per `site` when it reads memory no transfer ever wrote. returns the known flag */
int  gfx_gs_readback(gu8 *dst, gu32 nbytes, const void *site);
void gfx_set_csr_bits(gu32 set, gu32 clear);
gu64  gfx_get_csr(void);
void gfx_gs_priv_write(gu32 off, gu64 value);  /* store in regfile + trace */
gu64  gfx_gs_priv_read(gu32 off);
extern gu32 gfx_walk_limit_tags;          /* tests may lower it */

#endif
