/* libgraph / libdma / libgifpk / libdev(VIF) for the headless build (task 1.4b).
 *
 * Verification: every function below was read from the machine code of SLUS_203.88 (addresses in
 * third_party/Himuro/config/us/symbol_addrs.txt, 0x2215c0..0x2465b0). The pure buffer builders
 * (sceGsSetDefLoadImage/StoreImage/DrawEnv/DBuff, sceGifPk*, sceDmaAddRef/End are inline headers) are
 * additionally checked byte for byte against the original code run in a MIPS interpreter
 * (port/tests/gfx/gen_vectors.py -> vectors.h, see docs/phase1/1.4b-gfx-capture.md).
 * Deviations from the originals:
 *  - no hardware: DMA channels complete instantly, status registers read idle;
 *  - GsPutIMR/GsGetIMR/SetGsCrt are BIOS syscalls: IMR goes through kernel.c's sceGsPutIMR, SetGsCrt is a
 *    trace event only (its SMODE1/SYNC register values are BIOS internals);
 *  - the uncached-alias bit the original ORs into ExecStoreImage's TRXREG write is not needed;
 *  - the vblank handler (sceGsSyncVCallback) lives in kernel.c (hal_vblank_set_handler);
 *  - `sceGsSyncPath` timeouts cannot happen.
 * All structures are written through 64-bit stores at fixed offsets, like the original, so they do not
 * depend on bit-field layout. */
#include <string.h>
#include "hal.h"
#include "gfx_internal.h"
#include "sce/libgraph.h"
#include "sce/libdma.h"
#include "sce/libgifpk.h"

extern unsigned int sceGsPutIMR(unsigned int imr);        /* kernel.c */
typedef int (*gfx_vbl_fn)(int);

#define Q(p, off)    (*(gu64 *)((gu8 *)(p) + (off)))
#define W32(p, off)  (*(gu32 *)((gu8 *)(p) + (off)))

/* the library's static GParam: initialised data at 0x3482e0 in the ELF (InterMode 1, OutMode 2, FFMode 1, Version 3) */
static sceGsGParam gparam = { 1, 2, 1, 3, 0, 0 };
static sceDmaEnv dma_env_saved;                             /* sceDmaPutEnv's cache, returned by GetEnv */

static const gu32 ch_base[10] = {
    0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
    0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400
};

static gu32 *regs32(gu32 a)
{
    return (gu32 *)gfx_hw_ptr(a);
}

/* ------------------------------------------------------------------ GS CSR / GS privileged helpers */
static void csr_write(gu32 v)
{
    gfxq_gspriv(0x12001000u, v);
    if (v & 0x100) {                       /* RESET: GS registers back to power-on state; local memory stays */
        gfx_set_csr_bits(0, 0xffffffffu);
        gfx_set_csr_bits(0x55u << 16, 0);
        gfxq_event(GFXT_EV_GSRESET, 0, 0, 0, 0);
    }
    gfx_set_csr_bits(0, v & 0xf);          /* SIGNAL/FINISH/HSINT/VSINT: write 1 to clear */
}

/* ------------------------------------------------------------------ libgraph */
sceGsGParam *sceGsGetGParam(void)
{
    HAL_CALL();
    gfx_hw_poll();
    return &gparam;
}

void sceGsResetGraph(short mode, short inter, short omode, short ffmode)
{
    HAL_CALL();
    gfx_hw_poll();
    gfxq_event(GFXT_EV_RESETGRAPH, (gu32)(int)mode, (gu32)(int)inter, (gu32)(int)omode, (gu32)(int)ffmode);
    if (mode == 0) {
        gu32 imr = 0xff00;
        csr_write(0x200);                                       /* FLUSH */
        gparam.sceGsInterMode = inter;
        gparam.sceGsOutMode = omode;
        gparam.sceGsVersion = (short)((gfx_get_csr() >> 16) & 0xff);
        sceGsPutIMR(imr);
        gfxq_gspriv(0x12001010u, imr);
        gparam.sceGsFFMode = (ffmode != 0);
        if (gparam.sceGsVSCfunc) {                              /* DisableIntc/RemoveIntcHandler */
            hal_vblank_set_handler(0);
            gparam.sceGsVSCid = 0;
            gparam.sceGsVSCfunc = 0;
        }
        gfxq_event(GFXT_EV_SETGSCRT, (gu32)(inter & 1), (gu32)(omode & 0xff), (gu32)(ffmode & 1), 0);
    } else if (mode == 1) {
        csr_write(0x100);                                       /* GS reset */
    }
}

void sceGsResetPath(void)
{
    /* the two quadwords the original pushes into VIF1_FIFO, initialised data at 0x3482f0 in the ELF:
     * STCYCL 4/4, STMASK 0 (+ data word 0), STMODE 0 | MSKPATH3 0, BASE 0, OFFSET 0, ITOP 0 */
    static const gu32 vifq[8] = { 0x01000404, 0x20000000, 0x00000000, 0x05000000,
                                  0x06000000, 0x03000000, 0x02000000, 0x04000000 };
    HAL_CALL();
    gfx_hw_poll();
    *regs32(0x10003c10) = 1;            /* VIF1_FBRST = RST */
    *regs32(0x10003c20) = 2;            /* VIF1_ERR */
    gfx_vif1_reset();
    gfxq_event(GFXT_EV_RESETPATH, 0, 0, 0, 0);   /* includes the VU1 reset (FBRST |= 0x200) */
    gfx_vif1_fifo_write(vifq, 2);
    *regs32(0x10003000) = 1;            /* GIF_CTRL = RST */
    gfx_gif_reset();
}

void sceGsPutDispEnv(sceGsDispEnv *disp)
{
    HAL_CALL();
    gfx_hw_poll();
    if (gparam.sceGsVersion == 1) {
        gfx_gs_priv_write(0x00, Q(disp, 0));
        gfx_gs_priv_write(0x70, Q(disp, 16));
        gfx_gs_priv_write(0x80, Q(disp, 24));
        gfx_gs_priv_write(0xc0, Q(disp, 32));
    } else {
        gfx_gs_priv_write(0x00, Q(disp, 0));
        gfx_gs_priv_write(0x20, Q(disp, 8));
        gfx_gs_priv_write(0x90, Q(disp, 16));
        gfx_gs_priv_write(0xa0, Q(disp, 24));
        gfx_gs_priv_write(0xe0, Q(disp, 32));
    }
}

int sceGsPutDrawEnv(sceGifTag *giftag)
{
    gu32 *r;
    HAL_CALL();
    gfx_hw_poll();
    r = regs32(ch_base[2]);
    r[8] = (gu32)((Q(giftag, 0) & 0x7fff) + 1);
    r[4] = (gu32)(uintptr_t)giftag;
    r[0] = 0x101;
    gfx_dma_start(2);
    return 0;
}

void sceGsSetHalfOffset(sceGsDrawEnv1 *draw, short centerx, short centery, short halfoff)
{
    gu64 sc = Q(draw, 48), a1, a2, v0;
    gu32 scax1 = (gu32)((sc >> 16) & 0x7ff), scay1 = (gu32)((sc >> 48) & 0x7ff);

    HAL_CALL();
    a1 = (gu64)((long long)centerx - (long long)((scax1 + 1) >> 1));
    a2 = (gu64)((long long)centery - (long long)((scay1 + 1) >> 1));
    a1 <<= 4;
    v0 = a2 << 4;
    if ((gu32)((gu32)halfoff << 16))
        v0 = (v0 + 8) << 32;
    else
        v0 = a2 << 36;
    Q(draw, 32) = a1 | v0;
}

int sceGsSyncV(int mode)
{
    gu32 tick, field;
    HAL_CALL();
    gfx_hw_poll();
    hal_vblank_tick();
    tick = hal_vblank_count();
    field = tick & 1;
    gfx_set_csr_bits(8u | (field << 13), 1u << 13);   /* VSINT, FIELD */
    gfxq_tick(tick, field);
    return gparam.sceGsInterMode == 1 ? (int)field : 1;
}

int sceGsSyncPath(int mode, u_short timeout)
{
    int v = 0;
    HAL_CALL();
    gfx_hw_poll();
    if (mode == 0)
        return 0;
    /* status bits from the (always idle) registers, as the original composes them */
    if (*regs32(ch_base[1]) & 0x100) v |= 1;
    if (*regs32(ch_base[2]) & 0x100) v |= 2;
    if (*regs32(0x10003c00) & 0x1f000003u) v |= 4;
    if (*regs32(0x10003020) & 0xc00) v |= 0x10;
    return v;
}

static int zbufaddr(int psm, int w, int h)
{
    int pw = (w + 63) / 64, ph, r;
    gu64 g;
    if (psm & 2) ph = (h + 63) / 64;
    else ph = (h + 31) / 32;
    g = Q(&gparam, 0) & 0x0000ffff0000ffffull;
    r = (int)(((gu32)(pw * ph)) << (g == 1 ? 16 : 17));
    return r >> 16;
}

int sceGsSetDefDrawEnv(sceGsDrawEnv1 *draw, short psm, short w, short h, short ztest, short zpsm)
{
    gu64 zb, v;
    int pw;
    HAL_CALL();
    pw = (w + 63) >> 6;
    Q(draw, 8) = 76;
    Q(draw, 0) = ((gu64)(pw & 0x3f) << 16) | ((gu64)(psm & 0xf) << 24);
    Q(draw, 24) = 78;
    zb = (gu64)(long long)(short)zbufaddr(psm, w, h);
    zb |= (gu64)(zpsm & 0xf) << 24;
    if (ztest == 0)
        zb |= 1ull << 32;
    Q(draw, 16) = zb;
    Q(draw, 40) = 24;
    Q(draw, 32) = ((gu64)(2048 - (long long)(short)(w >> 1)) << 4) | ((gu64)(2048 - (long long)(short)(h >> 1)) << 36);
    Q(draw, 48) = ((gu64)(long long)(w - 1) << 16) | ((gu64)(gu32)(h - 1) << 48);
    Q(draw, 56) = 64;
    Q(draw, 64) |= 1;                    /* PRMODECONT.AC (existing contents kept, as the original) */
    Q(draw, 72) = 26;
    Q(draw, 80) |= 1;                    /* COLCLAMP.CLAMP */
    Q(draw, 88) = 70;
    v = Q(draw, 96);
    v = (psm & 2) ? (v | 1) : (v & ~1ull);   /* DTHE follows the 16-bit modes */
    Q(draw, 96) = v;
    Q(draw, 104) = 69;
    Q(draw, 120) = 71;
    Q(draw, 112) = ztest ? ((gu64)(ztest & 3) << 17) | 0x10000 : 0x30000;
    return 8;
}

static int set_def_dispenv(sceGsDispEnv *disp, short psm, short w, short h, short dx, short dy)
{
    gu64 *d = (gu64 *)disp, disp_reg;
    int mag, dh, dwm1, dxv, dyv;
    short im = gparam.sceGsInterMode, om = gparam.sceGsOutMode;

    d[0] = 0x66;                                                   /* PMODE: EN2, CRTMD=1, MMOD, AMOD */
    d[1] = im ? (gparam.sceGsFFMode ? 3 : 1) : 2;                  /* SMODE2 */
    d[2] = ((gu64)(psm & 0xf) << 15) | ((gu64)(((w + 63) >> 6) & 0x3f) << 9);   /* DISPFB: FBP=0 */
    if (om != 2 && om != 3) {
        plat_log("sceGsSetDefDispEnv: bad output mode %d\n", om);   /* original printf, DISPLAY untouched */
        d[4] = 0;
        return 0;
    }
    mag = (w + 2559) / w;
    dxv = (int)((gu32)(dx * mag) + (om == 2 ? 636 : 656));
    dyv = dy + (om == 2 ? (im == 1 ? 50 : 25) : (im == 1 ? 72 : 36));
    dh = (im == 1 && gparam.sceGsFFMode) ? h * 2 - 1 : h - 1;
    dwm1 = mag * w - 1;
    disp_reg = (gu64)(dxv & 0xfff) | ((gu64)(dyv & 0xfff) << 12) | ((gu64)(mag - 1) << 23) |
               ((gu64)(gu32)dwm1 << 32) | ((gu64)(gu32)dh << 44);
    d[3] = disp_reg;
    d[4] = 0;                                                      /* BGCOLOR */
    return 0;
}

static int set_def_clear(sceGsClear *clear, short zmsk, short x, short y, short w, short h,
                         gu32 r, gu32 g, gu32 b, gu32 a, gu32 z)
{
    gu32 x0 = (gu32)x << 4, y0 = (gu32)y << 4, x1 = (gu32)(x + w) << 4, y1 = (gu32)(y + h) << 4;
    gu64 rgbaq = (r & 0xff) | ((gu64)(g & 0xff) << 8) | ((gu64)(b & 0xff) << 16) | ((gu64)(a & 0xff) << 24) |
                 (0x3f800000ull << 32);
    Q(clear, 16) = 6;
    Q(clear, 40) = 1;
    Q(clear, 32) = rgbaq;
    Q(clear, 48) = (gu64)x0 | ((gu64)y0 << 16) | ((gu64)z << 32);
    Q(clear, 72) = 5;
    Q(clear, 64) = (gu64)x1 | ((gu64)y1 << 16) | ((gu64)z << 32);
    Q(clear, 88) = 71;
    Q(clear, 8) = 71;
    Q(clear, 0) = 0x30000;
    Q(clear, 24) = 0;
    Q(clear, 56) = 5;
    Q(clear, 80) = zmsk ? ((gu64)(zmsk & 3) << 17) | 0x10000 : 0x30000;
    return 6;
}

void sceGsSetDefDBuff(sceGsDBuff *dp, short psm, short w, short h, short ztest, short zpsm, short clear)
{
    gu64 tag_lo, tag_hi, v;
    int n;
    HAL_CALL();
    set_def_dispenv(&dp->disp[0], psm, w, h, 0, 0);
    set_def_dispenv(&dp->disp[1], psm, w, h, 0, 0);
    sceGsSetDefDrawEnv(&dp->draw0, psm, w, h, ztest, zpsm);
    sceGsSetDefDrawEnv(&dp->draw1, psm, w, h, ztest, zpsm);
    if (clear) {
        short cx = (short)(2048 - (w >> 1)), cy = (short)(2048 - (h >> 1));
        set_def_clear(&dp->clear0, ztest, cx, cy, w, h, 0, 0, 0, 0, 0);
        set_def_clear(&dp->clear1, ztest, cx, cy, w, h, 0, 0, 0, 0, 0);
    }
    n = clear ? 14 : 8;
    tag_lo = (gu64)n | 0x8000 | (1ull << 60);     /* NLOOP=n, EOP, NREG=1 */
    tag_hi = 0xe;                                  /* REGS0 = A+D */
    Q(dp, 80) = tag_lo;  Q(dp, 88) = tag_hi;
    Q(dp, 320) = tag_lo; Q(dp, 328) = tag_hi;
    v = Q(&gparam, 0) & 0x0000ffff0000ffffull;
    if (v == 0x0000000100000001ull || gparam.sceGsInterMode == 0) {
        int half = zbufaddr(psm, w, h) >> 1;
        Q(dp, 96) = (Q(dp, 96) & ~511ull) | (gu64)(half & 0x1ff);       /* draw0.frame1.FBP */
        Q(dp, 56) = (Q(dp, 56) & ~511ull) | (gu64)(half & 0x1ff);       /* disp[1].dispfb.FBP */
    }
}

int sceGsSwapDBuff(sceGsDBuff *db, int id)
{
    int s = id & 1;
    HAL_CALL();
    sceGsPutDispEnv(&db->disp[s]);
    return sceGsPutDrawEnv(s ? &db->giftag1 : &db->giftag0);
}

int sceGsSetDefLoadImage(sceGsLoadImage *lp, short dbp, short dbw, short dpsm, short x, short y, short w, short h)
{
    int qwc;
    HAL_CALL();
    switch (dpsm) {
    case 0: case 48: qwc = (w * h) >> 2; break;
    case 1: case 49: qwc = (w * h * 3) >> 4; break;
    case 2: case 10: case 50: case 58: qwc = (w * h) >> 3; break;
    case 19: case 27: qwc = (w * h) >> 4; break;
    case 20: case 36: case 44: qwc = (w * h) >> 5; break;
    default: qwc = 0; break;
    }
    if (qwc > 32767) {
        plat_log("sceGsSetDefLoadImage: image too large (%d qwords)\n", qwc);
        return 0;
    }
    Q(lp, 0) = 0;  Q(lp, 8) = 0;
    Q(lp, 80) = 0; Q(lp, 88) = 0;
    /* giftag1: IMAGE, NLOOP = qwc, EOP */
    Q(lp, 80) = ((gu64)(qwc & 0x7fff) | 0x8000) | (2ull << 58);
    /* giftag0: PACKED A+D x4 */
    Q(lp, 0) = 4ull | (1ull << 60);
    Q(lp, 8) = 0xe;
    Q(lp, 16) = ((gu64)(long long)(short)dbp << 32) | ((gu64)(long long)(short)dbw << 48) | ((gu64)(long long)(int)(short)dpsm << 56);
    Q(lp, 24) = 0x50;
    Q(lp, 32) = ((gu64)(long long)(short)x << 32) | ((gu64)(long long)(short)y << 48);
    Q(lp, 40) = 0x51;
    Q(lp, 48) = (gu64)(long long)(short)w | ((gu64)(long long)(short)h << 32);
    Q(lp, 56) = 0x52;
    Q(lp, 72) = 0x53;
    Q(lp, 64) = 0;
    return 6;
}

int sceGsSetDefStoreImage(sceGsStoreImage *sp, short sbp, short sbw, short spsm, short x, short y, short w, short h)
{
    HAL_CALL();
    Q(sp, 16) = 0; Q(sp, 24) = 0;
    Q(sp, 16) = 5ull | 0x8000 | (1ull << 60);
    Q(sp, 24) = 0xe;
    W32(sp, 4) = 0x06008000;                      /* MSKPATH3 (mask) */
    W32(sp, 8) = 0x13000000;                      /* FLUSHA */
    W32(sp, 12) = 0x50000006;                     /* DIRECT 6 qwords */
    Q(sp, 32) = (gu64)(long long)(short)sbp | ((gu64)(long long)(int)((gu32)(short)sbw << 16)) | ((gu64)(long long)(short)spsm << 24);
    Q(sp, 40) = 0x50;
    Q(sp, 48) = (gu64)(long long)(short)x | ((gu64)(long long)(int)((gu32)(short)y << 16));
    Q(sp, 56) = 0x51;
    Q(sp, 64) = (gu64)(long long)(short)w | ((gu64)(long long)(short)h << 32);
    Q(sp, 72) = 0x52;
    Q(sp, 88) = 0x61;
    Q(sp, 104) = 0x53;
    Q(sp, 96) = 1;
    W32(sp, 0) = 0;
    Q(sp, 80) = 0;
    return 7;
}

int sceGsExecLoadImage(sceGsLoadImage *lp, u_long128 *srcaddr)
{
    gu32 *r;
    HAL_CALL();
    gfx_hw_poll();
    r = regs32(ch_base[2]);
    r[8] = 6;
    r[4] = (gu32)(uintptr_t)lp;
    r[0] = 0x101;
    gfx_dma_start(2);
    r[8] = (gu32)(Q(lp, 80) & 0x7fff);
    r[4] = (gu32)(uintptr_t)srcaddr;
    r[0] = 0x101;
    gfx_dma_start(2);
    return 0;
}

int sceGsExecStoreImage(sceGsStoreImage *sp, u_long128 *dstaddr)
{
    gu64 trxreg = Q(sp, 64);
    gu32 psm = (gu32)((Q(sp, 32) >> 24) & 0x3f);
    gu32 w = (gu32)(trxreg & 0xfff), h = (gu32)((trxreg >> 32) & 0xfff);
    gu32 bytes = 0, adj = 0;
    gu32 old;
    gu32 *r;
    /* quadword at 0x348310 pushed into VIF1_FIFO at the end: MSKPATH3 (unmask), then NOPs */
    static const gu32 zq[4] = { 0x06000000, 0, 0, 0 };

    HAL_CALL();
    gfx_hw_poll();
    /* size of the readback and the RRH the original patches into the struct (see class table in the doc) */
    switch (psm) {
    case 0: case 48: bytes = w * h * 4; adj = (h + 3) & 0x1ffc; break;
    case 1: case 49: bytes = w * h * 3; adj = (h + 15) & 0x1ff0; break;
    case 2: case 10: case 50: case 58: bytes = w * h * 2; adj = (h + 7) & ~7u; break;
    case 19: case 27: bytes = w * h; adj = (h + 7) & ~7u; break;
    case 20: case 36: case 44: bytes = (w * h) >> 1; adj = (h + 7) & ~7u; break;
    default: break;
    }
    if (bytes & 15)
        Q(sp, 64) = (gu64)(long long)(int)(trxreg & 0xfff) | ((gu64)adj << 32);

    old = sceGsPutIMR(0);
    sceGsPutIMR(old | 0x200);
    gfxq_gspriv(0x12001010u, old | 0x200);
    csr_write(2);                                  /* clear FINISH */
    r = regs32(ch_base[1]);
    r[8] = 7;                                      /* header: VIF codes + GIF tag + 5 A+D */
    r[4] = (gu32)(uintptr_t)sp;
    r[0] = 0x101;
    gfx_dma_start(1);                              /* parser sees TRXDIR=1 and FINISH */
    *regs32(0x10003c00) = 0x800000;                /* VIF1_STAT.FDR */
    gfx_gs_priv_write(0x1040, 1);                  /* BUSDIR: GS -> EE */
    gfx_gs_readback_rect((gu8 *)dstaddr, bytes, __builtin_return_address(0), psm, (gu32)(Q(sp, 32) & 0x3fff), (gu32)((Q(sp, 32) >> 16) & 0x3f),
                         (gu32)(Q(sp, 48) & 0x7ff), (gu32)((Q(sp, 48) >> 16) & 0x7ff), w, h);
    *regs32(0x10003c00) = 0;
    gfx_gs_priv_write(0x1040, 0);
    sceGsPutIMR(old);
    gfxq_gspriv(0x12001010u, old);
    gfx_vif1_fifo_write(zq, 1);
    csr_write(2);
    return 0;
}

/* sceGsSyncVCallback: the handler lives in kernel.c (runs inside hal_vblank_tick); GParam keeps a copy. */
gfx_vbl_fn sceGsSyncVCallback(gfx_vbl_fn func)
{
    gfx_vbl_fn old;
    HAL_CALL();
    old = (gfx_vbl_fn)hal_vblank_set_handler((void *)func);
    gparam.sceGsVSCfunc = (int (*)(int))func;
    gparam.sceGsVSCid = 1;
    return old;
}

/* ------------------------------------------------------------------ libdev */
void sceDevVif0Reset(void)
{
    HAL_CALL();
    *regs32(0x10003810) = 1;
    *regs32(0x10003820) = 6;
    gfxq_event(GFXT_EV_VIF0RESET, 0, 0, 0, 0);
}

void sceDevVif1Reset(void)
{
    HAL_CALL();
    gfx_hw_poll();
    *regs32(0x10003c10) = 1;
    *regs32(0x10003c20) = 6;
    gfx_vif1_reset();
    gfxq_event(GFXT_EV_VIF1RESET, 0, 0, 0, 0);
}

void sceDevVu0Reset(void)
{
    /* original: COP2 control register $vi28 (VU0 FBRST) |= 2. VU0 is C code (libvu0.c), nothing to reset. */
    HAL_CALL();
    gfxq_event(GFXT_EV_VU0RESET, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ libdma */
sceDmaChan *sceDmaGetChan(int id)
{
    HAL_CALL();
    gfx_hw_poll();
    if ((unsigned)id >= 10)
        return 0;
    return (sceDmaChan *)gfx_hw_ptr(ch_base[id]);
}

int sceDmaPutEnv(sceDmaEnv *env)
{
    static const gu8 ta[10] = {0, 0, 0, 3, 0, 1, 0, 0, 2, 0};     /* STS code, from the table at 0x347960 */
    static const gu8 tb[10] = {0, 1, 2, 0, 0, 0, 3, 0, 0, 0};     /* STD code, 0x347970 */
    static const gu8 tc[10] = {0, 2, 3, 0, 0, 0, 0, 0, 0, 0};     /* MFD code, 0x347980 */
    gu32 ctrl;
    HAL_CALL();
    gfx_hw_poll();
    ctrl = *regs32(0x1000e000);
    if (env->sts >= 10) return -1;
    if (env->std >= 10) return -2;
    if (env->mfd >= 10) return -3;
    if (env->rcycle >= 7) return -4;
    ctrl = (ctrl & 0xffffffcfu) | ((gu32)ta[env->sts] << 4);
    ctrl = (ctrl & 0xffffff3fu) | ((gu32)tb[env->std] << 6);
    ctrl = (ctrl & 0xfffffff3u) | ((gu32)tc[env->mfd] << 2);
    if (env->rcycle) {
        ctrl |= 2;
        ctrl = (ctrl & 0xfffffcffu) | ((gu32)(env->rcycle - 1) << 8);
    } else {
        ctrl &= 0xfffffffdu;
    }
    *regs32(0x1000e000) = ctrl;
    *regs32(0x1000e020) = ((gu32)env->express << 16) | env->notify;   /* D_PCR */
    *regs32(0x1000e030) = ((gu32)env->tqwc << 16) | env->sqwc;        /* D_SQWC */
    *regs32(0x1000e050) = (gu32)(uintptr_t)env->rbadr;                /* D_RBOR */
    *regs32(0x1000e040) = env->rbmsk;                                 /* D_RBSR */
    dma_env_saved = *env;
    return 0;
}

sceDmaEnv *sceDmaGetEnv(sceDmaEnv *env)
{
    HAL_CALL();
    *env = dma_env_saved;
    return env;
}

int sceDmaReset(int mode)
{
    static const gu8 enabled[10] = {1, 1, 1, 1, 1, 0, 0, 0, 1, 1};
    sceDmaEnv zero;
    gu32 old;
    int ch;
    HAL_CALL();
    gfx_hw_poll();
    old = *regs32(0x1000e000) & 1;
    for (ch = 9; ch >= 0; ch--)
        if (enabled[ch]) {
            gu32 *r = regs32(ch_base[ch]);
            r[32] = 0; r[0] = 0; r[12] = 0; r[4] = 0; r[20] = 0; r[16] = 0;   /* SADR CHCR TADR MADR ASR1 ASR0 */
        }
    *regs32(0x1000e010) &= ~(0xff1fu | 0xff1f0000u);   /* D_STAT: clear status, then clear the mask bits */
    memset(&zero, 0, sizeof zero);
    sceDmaPutEnv(&zero);
    if (mode == 1)
        *regs32(0x1000e000) |= 1;
    gfxq_event(GFXT_EV_DMARESET, (gu32)mode, 0, 0, 0);
    return (int)old;
}

void sceDmaSend(sceDmaChan *d, void *tag)
{
    gu32 *r = (gu32 *)d;
    int ch = -1, i;
    HAL_CALL();
    gfx_hw_poll();
    for (i = 0; i < 10; i++)
        if (r == regs32(ch_base[i]))
            ch = i;
    if (ch < 0)
        plat_fatal("sceDmaSend: %p is not a channel returned by sceDmaGetChan", (void *)d);
    if (r[12] != 0xffffffffu)
        r[12] = (gu32)(uintptr_t)tag;
    r[8] = 0;
    r[0] = (r[0] & ~0xcu) | 0x105;
    gfx_dma_start((gu32)ch);
}

int sceDmaSync(sceDmaChan *d, int mode, int timeout)
{
    gu32 *r = (gu32 *)d;
    HAL_CALL();
    gfx_hw_poll();
    if (mode == 1)
        return (int)((r[0] >> 8) & 1);
    return 0;                                      /* transfers complete instantly */
}

/* ------------------------------------------------------------------ libgifpk */
void sceGifPkInit(sceGifPacket *p, u_long128 *pBase)
{
    HAL_CALL();
    p->pCurrent = (u_int *)pBase;
    p->pDmaTag = 0;
    p->pBase = pBase;
}

void sceGifPkReset(sceGifPacket *p)
{
    HAL_CALL();
    p->pCurrent = (u_int *)p->pBase;
    p->pDmaTag = 0;
}

u_long128 *sceGifPkTerminate(sceGifPacket *p)
{
    u_int *cur;
    HAL_CALL();
    cur = p->pCurrent;
    while ((uintptr_t)cur & 0xc)
        *cur++ = 0;
    if (p->pDmaTag) {
        gu32 *t = (gu32 *)p->pDmaTag;
        *t += (gu32)(((int)((uintptr_t)cur - (uintptr_t)p->pDmaTag)) >> 4) - 1;
    }
    p->pDmaTag = 0;
    p->pCurrent = cur;
    return (u_long128 *)cur;
}

static void pk_tag(sceGifPacket *p, u_int opt1, u_int opt2, u_int flag, gu32 id)
{
    gu32 *t;
    sceGifPkTerminate(p);
    t = (gu32 *)p->pCurrent;
    p->pDmaTag = (u_long128 *)t;
    t[0] = flag | id;
    t[1] = 0;
    t[2] = opt1;
    t[3] = opt2;
    p->pCurrent = (u_int *)(t + 4);
}

void sceGifPkCnt(sceGifPacket *p, u_int opt1, u_int opt2, u_int flag)
{
    HAL_CALL();
    pk_tag(p, opt1, opt2, flag, 0x10000000);
}

void sceGifPkEnd(sceGifPacket *p, u_int opt1, u_int opt2, u_int flag)
{
    HAL_CALL();
    pk_tag(p, opt1, opt2, flag, 0x70000000);
}

void sceGifPkRef(sceGifPacket *p, u_long128 *pRef, u_int size, u_int opt1, u_int opt2, u_int flag)
{
    gu32 *t;
    HAL_CALL();
    sceGifPkTerminate(p);
    t = (gu32 *)p->pCurrent;
    t[0] = flag | size | 0x30000000;
    /* original: & 0x9fffffff (strip the uncached/accelerated alias bits of a PS2 address); host
     * pointers have no alias bits (EE_UNCACHED_OR/EE_ACCEL_OR are 0), so the pointer is stored as is */
    t[1] = (gu32)(uintptr_t)pRef;
    t[2] = opt1;
    t[3] = opt2;
    p->pCurrent = (u_int *)(t + 4);
}

u_int *sceGifPkReserve(sceGifPacket *p, u_int count)
{
    u_int *old;
    HAL_CALL();
    old = p->pCurrent;
    p->pCurrent = old + count;
    return old;
}

void sceGifPkOpenGifTag(sceGifPacket *p, u_long128 gifTag)
{
    gu64 *t;
    HAL_CALL();
    t = (gu64 *)p->pCurrent;
    t[0] = gifTag.lo;
    t[1] = gifTag.hi;
    p->pCurrent = (u_int *)(t + 2);
    p->pGifTag = (u_long *)t;
}

void sceGifPkCloseGifTag(sceGifPacket *p)
{
    gu64 *tag = (gu64 *)p->pGifTag, a3;
    u_int *cur = p->pCurrent;
    gu32 dw, flg, nreg, nloop;
    HAL_CALL();
    if (!tag)
        plat_fatal("sceGifPkCloseGifTag: no open GIF tag");
    a3 = tag[0];
    dw = (gu32)(((int)((uintptr_t)cur - (uintptr_t)tag)) >> 3) - 2;   /* 64-bit words of data */
    flg = (gu32)((a3 >> 58) & 3);
    if (flg != 1)
        dw >>= 1;                                                      /* qwords */
    if (flg == 2) {
        nloop = dw;
    } else {
        nreg = (gu32)(a3 >> 60);
        if (!nreg) nreg = 16;
        nloop = (dw + nreg - 1) / nreg;
    }
    p->pGifTag = 0;
    tag[0] = a3 + (gu64)nloop;
    while ((uintptr_t)cur & 0xc)
        *cur++ = 0;
    p->pCurrent = cur;
}

void sceGifPkAddGsAD(sceGifPacket *p, u_int addr, u_long data)
{
    gu64 *t;
    HAL_CALL();
    t = (gu64 *)p->pCurrent;
    t[0] = data;
    t[1] = (gu64)addr;
    p->pCurrent = (u_int *)(t + 2);
}
