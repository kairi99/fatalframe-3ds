/* Graphics sink interface (task 2.2). FROZEN: tasks 2.3, 2.4 and 3.2 are written against this header.
 *
 * gfx_stream.c / gfx_capture.c parse everything the game sends to the PS2 graphics hardware. Each parsed
 * event is offered to every registered sink. Sinks:
 *   "trace"   the packet trace writer of task 1.4b (gfx_sink.c adapter around gfx_trace.c). Always registered,
 *             first in the list; its bytes and hashes are what they were before this header existed.
 *   "render"  the render core (port/render/render.c). Registered only when selected (ZERO_SINKS=render, or
 *             gfx_sink_add() from platform code).
 *
 * Rules
 *  - Fixed-width integer types, float and pointers only (the header is included by the HAL, which uses game
 *    flags, and by the render core). No libctru, no game headers.
 *  - Callbacks run on the game thread, synchronously, in stream order. A callback must not call back into
 *    the HAL graphics functions.
 *  - Pointers handed to a callback are valid only during the call (zero-copy views into HAL buffers).
 *  - A NULL callback is skipped. A sink declares what it needs in `want`; the stream parser does the extra
 *    work (drawing-register decode, VIF1 double-buffer tracking, VU1 UNPACK into a VU memory model) only if some registered sink asks. With only
 *    the trace sink registered the parser does exactly what it did before.
 *  - GS register values are the 64-bit "general form" (the value of A+D data), so a sink sees the same
 *    numbers whether the game used PACKED, REGLIST or A+D.
 */
#ifndef GFX_SINK_H
#define GFX_SINK_H

#include <stdint.h>

/* ---- what a sink wants (GfxSink.want) ---- */
#define GFX_WANT_REG     1u   /* reg() */
#define GFX_WANT_VERTEX  2u   /* vertex() */
#define GFX_WANT_IMAGE   4u   /* image(), readback() */
#define GFX_WANT_MSCAL   8u   /* mscal(): VIF1 MSCAL/MSCALF/MSCNT with the double-buffer registers (cheap: a few stores per VIF code) */
#define GFX_WANT_VUMEM   16u  /* with MSCAL: the parser also unpacks every VIF1 UNPACK into a 16 KB VU1 data memory model and
                               * mscal() gets a zero-copy view of it. Costs a pass over all UNPACK data (about 1.8 MB per tick in the room). */
#define GFX_WANT_UNPACK  32u  /* task 3.2: unpack()/mpg() and GfxMscal.unp (zero-copy UNPACK descriptors) */

/* Vertex kick: delivered when XYZ2/XYZF2 (drawing kick) or XYZ3/XYZF3 (no kick, ADC) is written, by any path.
 * The latched RGBAQ/ST/UV/FOG values are the ones in effect at the write. */
typedef struct GfxVertex {
    uint32_t prim;     /* PRIM register in effect (bits 0..10) */
    int32_t  x, y;     /* 12.4 fixed point, window coordinates before XYOFFSET is subtracted */
    uint32_t z;        /* 24 bit for XYZF, 32 bit for XYZ */
    uint32_t rgba;     /* R | G<<8 | B<<16 | A<<24 */
    float    q, s, t;  /* ST / Q (Q is RGBAQ.Q) */
    uint16_t u, v;     /* UV, 12.4 fixed point (14 significant bits) */
    uint8_t  fog;      /* FOG (XYZF2 form: the F field of the write itself) */
    uint8_t  kick;     /* 1 drawing kick (XYZ2/XYZF2, ADC=0), 0 queue only (XYZ3/XYZF3 or ADC=1) */
    uint8_t  has_f;    /* 1 XYZF form (z is 24 bit and `fog` was written with the vertex) */
    uint8_t  pad;
} GfxVertex;

/* Image transfer description: TRXDIR time register state. f[] has the layout of the trace XFER record. */
typedef struct GfxXfer {
    uint32_t kind;     /* 0 host->local, 1 local->host, 2 local->local */
    uint32_t flags;    /* kind 1: bit0 = every word read had been written by an earlier transfer */
    uint32_t f[12];    /* sbp sbw spsm ssax ssay dbp dbw dpsm dsax dsay rrw rrh (BITBLTBUF, TRXPOS, TRXREG) */
    uint32_t nbytes;   /* kind 0: expected data bytes, kind 1: bytes returned, kind 2: bytes copied */
    uint32_t dir;      /* TRXPOS.DIR */
    uint64_t hash;     /* kind 1: FNV-1a 64 of the returned bytes, else 0 */
    uint32_t src_addr; /* kind 0, image() only: EE address of the first data byte (0 = unknown, e.g. data that straddled a DMA entry). Task 2.3 */
    uint32_t pad;
} GfxXfer;

/* One VIF1 UNPACK, zero copy (GFX_WANT_UNPACK). The VIF state that shapes the write is snapshotted: STCYCL, STMOD, STMASK, STROW, STCOL. */
typedef struct GfxUnpack {
    const uint8_t *data;   /* source data in the packet (little endian, as sent); nbytes long, rounded up to whole words */
    uint32_t nbytes;
    uint32_t addr;         /* destination quadword address in VU1 data memory, TOPS already added when FLG was set (not masked to 1024) */
    uint8_t  vn, vl;       /* format: vn 0..3 = S,V2,V3,V4 ; vl 0..2 = 32,16,8 bit, vl 3 (vn 3) = V4-5 */
    uint8_t  usn;          /* unsigned (zero extend) */
    uint8_t  masked;       /* UNPACK m bit: STMASK applies */
    uint8_t  flg;          /* FLG bit as sent */
    uint8_t  mode;         /* STMOD 0 normal, 1 offset, 2 difference, 3 (unused by the game, row update only) */
    uint16_t num;          /* NUM as sent (0 = 256 already expanded: 1..256) */
    uint16_t nsrc;         /* source vectors present in `data` (differs from num when CL < WL: fill write) */
    uint16_t cl, wl;       /* STCYCL (wl == 0 expanded to 256 like the VIF) */
    uint32_t mask;         /* STMASK */
    uint32_t row[4], col[4];
    uint32_t src;          /* task 6.5: EE address of data[0] (identity of the source; `data` may point into a copy the render thread owns). 0 = not set: use the pointer */
} GfxUnpack;

/* VIF1 MSCAL / MSCALF / MSCNT. The VU1 program is not run by the HAL; this is only the hook. */
typedef struct GfxMscal {
    uint32_t cmd;      /* 0x14 MSCAL, 0x15 MSCALF, 0x17 MSCNT */
    uint32_t addr;     /* start address in bytes (VIF IMMEDIATE * 8); 0 for MSCNT (continue) */
    uint32_t base, offset, itop;  /* VIF1 BASE, OFFSET, ITOP as seen by the program (ITOP = ITOPS latched now) */
    uint32_t tops;     /* TOPS: quadword address of the buffer the NEXT FLG unpack writes to (before the buffer flip) */
    uint32_t dbf;      /* double buffer flag before the flip done by this call */
    const uint8_t *vumem;   /* unpacked VU1 data memory, 1024 quadwords (16 bytes each), little endian. Zero-copy view.
                             * NULL (and vumem_bytes 0) unless some sink asked for GFX_WANT_VUMEM */
    uint32_t vumem_bytes;   /* 16384 or 0 */
    const GfxUnpack *unp;   /* GFX_WANT_UNPACK: FLG unpacks since the previous MSCAL/MSCALF/MSCNT, in stream order; valid during the call */
    uint32_t nunp;          /* count; unp_lost: descriptors dropped because the HAL list was full (0 normally) */
    uint32_t unp_lost;
} GfxMscal;

/* Task 6.23: native batch records (native=2). A sink that draws from them provides these (the render sink); the HAL calls them in stream order. */
typedef struct GfxNativeOps {
    void (*hdr)(const uint32_t *rec);                                  /* a header record (port_native2.h N2_HDR) */
    void (*mat)(const uint32_t *rec);                                  /* a material record (N2_MAT) */
    int (*draw)(uint64_t handle, uint32_t ncodes);                     /* draw from the cached conversion: 1 = done, 0 = the HAL must parse the packets */
    void (*arm)(void);                                                 /* the packets of the next draw are parsed for a miss ... */
    uint64_t (*last)(void);                                            /* ... and this returns the handle of the entry its batch used (0 = none) */
    int (*valid)(uint64_t handle);                                     /* the handle still names a live entry (verify mode) */
    /* task 6.25 (native=3): skin records. key = vertex generation << 32 | mesh packet address. */
    int (*skin_draw)(uint64_t key, uint32_t gen, uint32_t ncodes);     /* draw the entry of this generation if the sink holds it (1), or do the bookkeeping only when the tick is not drawn (1); 0 = supply the batch */
    void (*skin_arm)(uint64_t key, uint32_t gen, int mode);            /* the next MSCAL is that batch: convert it into the entry of the key (mode 1), also compare with the entry (mode 2); mode 0 disarms */
} GfxNativeOps;
const GfxNativeOps *gfx_sink_native_ops(void);

typedef struct GfxSink {
    const char *name;
    uint32_t want;                    /* GFX_WANT_* */
    void *user;                       /* first argument of every callback */

    /* ---- stream events every sink may take (the trace sink uses exactly these) ---- */
    /* sceGsSyncV: once per 60 Hz tick (tick counts from 1) = frame end / vsync. field is the interlace field
     * parity returned to the game. Primitives that follow belong to the next tick. */
    void (*tick)(void *user, uint32_t tick, uint32_t field);
    /* one DMA transfer toward VIF1 / GIF as the peripheral receives it; layout as in gfx_trace.h GFXT_DMA */
    void (*dma)(void *user, uint32_t channel, uint32_t mode, uint32_t flags, uint32_t nseg, const uint32_t *seg,
                const uint8_t *data, uint32_t nbytes);
    /* write to a GS privileged register (0x12000000 + off): PMODE, SMODE*, DISPFB1/2 (0x70/0x90), DISPLAY*, BGCOLOR, CSR, IMR */
    void (*gspriv)(void *user, uint32_t addr, uint64_t value);
    /* TRXDIR processed (kind 0/2) or a readback completed (kind 1); same call points as the trace XFER record */
    void (*xfer)(void *user, const GfxXfer *x);
    /* GFXT_EV_* event (GS reset, GIF/VIF/VU reset, DMA reset, bad VIF code ...) */
    void (*event)(void *user, uint32_t code, uint32_t a, uint32_t b, uint32_t c, uint32_t d);

    /* ---- decoded events (only if `want` says so) ---- */
    /* GFX_WANT_REG: write to a GS general register through A+D, REGLIST, GIF-tag PRE (PRIM) or a PACKED
     * descriptor whose register is not a vertex register. Not delivered: RGBAQ, ST, UV, FOG, XYZF2, XYZ2,
     * XYZF3, XYZ3 (their values arrive inside GfxVertex). BITBLTBUF/TRXPOS/TRXREG/TRXDIR, FINISH are delivered.
     * `reg` is the register address (0x00 PRIM, 0x06 TEX0_1, ..., 0x40 SCISSOR_1, 0x42 ALPHA_1, 0x47 TEST_1,
     * 0x4c FRAME_1, 0x4e ZBUF_1, 0x3f TEXFLUSH ...). */
    void (*reg)(void *user, uint32_t reg, uint64_t data);
    /* GFX_WANT_VERTEX */
    void (*vertex)(void *user, const GfxVertex *v);
    /* GFX_WANT_IMAGE: a host->local transfer finished arriving (or was cut short: nbytes < x->nbytes). `data` is the
     * pixel data in transfer (host) layout, a zero-copy view of the HAL's upload buffer (`x->src_addr` is its EE source address,
     * 0 if unknown; the DMA chain was flattened). Called before the HAL writes the data into its GS memory model.
     * Return 1 to tell the HAL the content is already in the model and the model write may be skipped (design decision 8,
     * upload skipping); 0 = write as usual. The trace sink's XFER record is emitted either way. */
    int (*image)(void *user, const GfxXfer *x, const uint8_t *data, uint32_t nbytes);
    /* GFX_WANT_IMAGE: local->host readback armed by TRXDIR=1 is being served. The sink may fill dst (nbytes
     * bytes, host layout of the armed region, x->f[0..11] describe it) and return 1; the HAL then skips its own
     * GS-memory-model read. Return 0 to let the HAL fill it. Only the first sink returning 1 is used. */
    int (*readback)(void *user, const GfxXfer *x, uint8_t *dst, uint32_t nbytes);
    /* GFX_WANT_MSCAL */
    void (*mscal)(void *user, const GfxMscal *m);
    /* GFX_WANT_UNPACK: a persistent UNPACK (FLG clear: addr is absolute, the data stays in VU memory until overwritten); data valid during the call */
    void (*unpack)(void *user, const GfxUnpack *u);
    /* GFX_WANT_UNPACK: VIF1 MPG command (microprogram upload): `addr` byte address in micro memory, `ninstr` 64-bit instructions that follow */
    void (*mpg)(void *user, uint32_t addr, uint32_t ninstr);
    const GfxNativeOps *native;       /* task 6.23, NULL for sinks that do not draw native records */
} GfxSink;

/* Task 6.4: a sink that uses GFX_WANT_UNPACK may clear this (default 1) while it does not need the FLG-set (TOPS relative) descriptors, e.g. in a tick it does not
 * draw. The parser then consumes those UNPACKs without building a descriptor and GfxMscal.nunp is 0 (unp_lost is not touched). FLG-clear UNPACKs (persistent
 * VU data) and MPG are delivered as before. Changing it between UNPACK and MSCAL of one batch gives a batch without descriptors: change it at tick boundaries. */
extern uint32_t gfx_native_now;      /* task 6.21: 1 while the HAL runs a native draw record (statistics of the render core only) */
extern uint32_t gfx_sink_unpack_flg;
/* Task 6.53 (key vtxskip=1, env ZERO_VTXSKIP, default 0): the render sink sets this at a tick boundary when the tick is not drawn (its on_vertex returns at once then) and it is the only sink that wants
 * vertices (gfx_sink_vertex_only). The parser then does not build or deliver GfxVertex (the latched vertex registers are still maintained); gfx_cnt.s_vertex still counts. */
extern uint32_t gfx_sink_vertex_idle;
/* Task 6.62 (key gifskip=1, env ZERO_GIFSKIP, default 0): the render sink sets this at a tick boundary when the tick is not drawn (on_vertex returns at once, R.drawing is 0) and it is the only sink that wants
 * vertices. The GIF parser then skips a whole PACKED / REGLIST tag that holds only vertex kicks and latch registers (gif_skip_tag, gfx_stream.c): no kick has an effect, only the last write of each latch does. */
extern uint32_t gfx_sink_gifskip;
int gfx_sink_vertex_only(const GfxSink *s);          /* 1 when s is registered and no other registered sink has GFX_WANT_VERTEX */
extern uint32_t gfx_rb_nodata;       /* task 8.4: set by the render thread / the HAL while a read-back is executed whose data the game does not use (display-only copy, depth answered from the last frame): the sink must not fetch pixels */

/* ---- registry (gfx_sink.c) ---- */
#define GFX_SINK_MAX 4
extern uint32_t gfx_sink_want;               /* OR of `want` of all registered sinks */
/* Register a sink (up to GFX_SINK_MAX including the trace sink). Returns 0 on success. Registration order = call order. */
int  gfx_sink_add(const GfxSink *s);
int  gfx_sink_remove(const GfxSink *s);
/* "trace", "render", comma separated. Replaces the current list; "trace" is kept first whether listed or not. */
int  gfx_sink_select(const char *list);
/* Called by the HAL on first use: applies ZERO_SINKS (default "trace") if gfx_sink_select was not called before. */
void gfx_sink_init(void);

/* The render core's sink, provided by port/render/render.c (weak reference in the HAL, absent in builds without it). */
const GfxSink *render_sink(void);

#endif
