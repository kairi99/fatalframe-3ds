/* Graphics trace format, version 1. Shared by the HAL writer (gfx_trace.c) and the
 * Python tools (tools/trace/gfxtrace.py). Documented in docs/phase1/1.4b-gfx-capture.md.
 *
 * Little endian throughout. Deterministic: no host pointers, no timestamps.
 *
 *   file   := header chunk*
 *   header := magic[8] "ZGFXTRC\0", u32 version (=1), u32 reserved (=0)          (16 bytes)
 *   chunk  := u32 type, u32 size (payload bytes, multiple of 4), payload[size]
 *
 * Unknown chunk types must be skipped using `size`.
 */
#ifndef GFX_TRACE_H
#define GFX_TRACE_H

#define GFXT_MAGIC     "ZGFXTRC"      /* 7 chars + NUL = 8 bytes */
#define GFXT_VERSION   1u

/* chunk types */
#define GFXT_TICK      1u   /* u32 tick, u32 field                                       (8)  */
#define GFXT_DMA       2u   /* see below                                                 */
#define GFXT_GSPRIV    3u   /* u32 addr, u32 pad, u64 value                              (16) */
#define GFXT_XFER      4u   /* see below                                                 */
#define GFXT_EVENT     5u   /* u32 code, u32 a, u32 b, u32 c, u32 d                      (20) */

/* GFXT_TICK: emitted once per sceGsSyncV (one per 60 Hz tick). `tick` counts from 1.
 * `field` is the interlace field parity returned to the game (0 or 1). */

/* GFXT_DMA: one DMA transfer toward a peripheral.
 *   u32 channel   DMAC channel number (1 = VIF1, 2 = GIF; 0x1f = direct VIF1_FIFO write)
 *   u32 mode      0 normal, 1 source chain, 2 FIFO register write
 *   u32 flags     bit0: CHCR.TTE was set (tag bits 64..127 were transferred before each tag's data)
 *   u32 nseg      number of segments (chain: one per tag executed, normal/FIFO: 1)
 *   u32 nbytes    length of data[]
 *   u32 seg[nseg] chain: low 32 bits of the DMA tag (QWC 0..15, PCE 26..27, ID 28..30, IRQ 31);
 *                 normal / FIFO: QWC
 *   u8  data[nbytes], padded with zeros to a multiple of 4
 * data[] is the exact byte stream the peripheral receives: for each segment, (TTE ? 8 bytes of tag
 * upper half : 0) followed by QWC*16 bytes of payload. For channel 1 this is the VIF code stream
 * (including MPG / UNPACK / DIRECT payloads), for channel 2 the GIF packets. */
#define GFXT_CH_VIF1   1u
#define GFXT_CH_GIF    2u
#define GFXT_CH_FIFO1  0x1fu
#define GFXT_MODE_NORMAL 0u
#define GFXT_MODE_CHAIN  1u
#define GFXT_MODE_FIFO   2u

/* GFXT_GSPRIV: write to a GS privileged register (0x12000000 + offset: PMODE 0x00, SMODE1 0x10,
 * SMODE2 0x20, DISPFB1 0x70, DISPLAY1 0x80, DISPFB2 0x90, DISPLAY2 0xa0, BGCOLOR 0xe0,
 * CSR 0x1000, IMR 0x1010, BUSDIR 0x1040). `value` is the 64-bit value written. */

/* GFXT_XFER: GS image transfer, recorded when TRXDIR is written (the GS-visible request).
 *   u32 kind      0 host->local (upload; pixel data follows on the same path as GIF IMAGE data)
 *                 1 local->host (readback)   2 local->local (LocalCopy)
 *   u32 flags     bit0: (kind 1) every word read had been written by an earlier transfer
 *                 (i.e. not rendered content, which the model does not hold)
 *   u32 sbp, sbw, spsm, ssax, ssay      BITBLTBUF source fields, TRXPOS source (kinds 1,2)
 *   u32 dbp, dbw, dpsm, dsax, dsay      BITBLTBUF destination fields, TRXPOS destination
 *   u32 rrw, rrh                        TRXREG
 *   u32 nbytes    bytes of pixel data moved (kind 0: expected; kind 1: returned)
 *   u32 dir       TRXPOS.DIR
 *   u64 hash      FNV-1a 64 of the bytes returned (kind 1), else 0
 * (total 16 u32 + u64 = 72 bytes) */

/* GFXT_EVENT codes */
#define GFXT_EV_RESETGRAPH 1u  /* a=mode b=inter c=omode d=ffmode */
#define GFXT_EV_SETGSCRT   2u  /* a=interlace b=omode c=ffmode (BIOS SetGsCrt: SMODE1/SYNC writes not emitted) */
#define GFXT_EV_RESETPATH  3u  /* VIF1 + VU1 + GIF reset (sceGsResetPath) */
#define GFXT_EV_VIF1RESET  4u  /* sceDevVif1Reset */
#define GFXT_EV_VIF0RESET  5u  /* sceDevVif0Reset */
#define GFXT_EV_VU0RESET   6u  /* sceDevVu0Reset */
#define GFXT_EV_BADVIF     7u  /* a = offending VIF code (unknown command), stream skipped one word */
#define GFXT_EV_SYNCPATH   8u  /* sceGsSyncPath(a=mode) */
#define GFXT_EV_DMARESET   9u  /* sceDmaReset(a=mode) */
#define GFXT_EV_GIFCTRL    10u /* GIF_CTRL reset */
#define GFXT_EV_GSRESET    11u /* CSR.RESET written: GS registers back to power-on (local memory kept) */

#endif
