/* Movie player for the 3DS port (task 7.2), ported from spikes/3ds-movie (task 0.7, proven on hardware).
 * Plays sdmc:/zero/movie/<NAME>.zmv (container: tools/movie/transcode.py, docs/phase7/7.2-movies.md) on the top screen with ndsp audio.
 *   vcodec 1 = H.264 Constrained Baseline through the New 3DS MVD hardware decoder (movie=mvd), 240x320 pre-rotated
 *   vcodec 2 = MPEG-1 through pl_mpeg, software (movie=sw), 320x240
 * Audio is the master clock; late video frames are dropped. Never includes game headers; called through platform.h
 * (plat_movie_play, from hal/movie_headless.c) and from plat_3ds.c (settings, movietest). Missing or unusable file = loud log
 * line and return 0 (the HAL completes the movie at once); nothing here can wait for the game. */
#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"

#define PL_MPEG_IMPLEMENTATION
#define PLM_NO_STDIO
#include "pl_mpeg.h"
#include "ima.h"
#include "audio_3ds.h"
#include "../../render/render.h"   /* texcache_purge */
#include "../../render/vu1hle.h"    /* vu1hle_mesh_purge */
#define MVD_NEED_LINEAR (MVD_DEFAULT_WORKBUF_SIZE + (256u << 10))   /* task 6.84: ONE free block this big (the work buffer is one linearMemAlign; 13 MiB free in pieces failed on the console) */
static u32 lin_largest(void)   /* KiB: the largest linear block that can be allocated now (binary search, 4 KiB steps; the probe is freed at once) */
{
    u32 lo = 0, hi = (u32)(linearSpaceFree() >> 12) + 1;
    while (hi - lo > 1) {
        u32 m = (lo + hi) / 2;
        void *p = linearMemAlign((size_t)m << 12, 0x80);
        if (p) { linearFree(p); lo = m; } else hi = m;
    }
    return lo * 4;
}

#define MOVIE_DIR "sdmc:/zero/movie/"
#define NBUF 16
#define TOPW 400
#define TOPH 240
#define AU_MAX (1 << 20)
#define SKIP_MIN_FRAMES 31   /* movie.c:524 */

enum { MV_OFF, MV_MVD, MV_SW, MV_AUTO };
static int g_cfg = -1;                    /* run setting movie=; -1 unset */

/* provided by plat_3ds.c */
extern int32_t plat3ds_movie_poll(void);   /* bit0: START held (skip, honoured in play mode / movietest only), bit1: the system wants us to quit */
extern void bk_gpu_idle(void);                       /* port/render/bkq.c */
extern void lincensus_dump(const char *) __attribute__((weak));   /* task 6.89: port/hal/stall.c (not in a PORT_HEAPCENSUS build) */
extern void bkq_drain(void) __attribute__((weak));    /* port/render/bkq.c */
extern void gfxq_drain(void) __attribute__((weak));   /* HAL (task 8.4): the render thread has finished every record handed over so far */
extern int32_t plat3ds_movie_env(void);    /* bit0: citro3d owns the top screen, bit1: render thread live (movies refused) */

typedef struct {
    char magic[4];
    u32 ver, vcodec, acodec, w, h, fpsn, fpsd, nframes, rate, ch, ablock, aspb, nablocks, flags, pad;
} Hdr;

typedef struct {
    u32 decoded, dropped, shown;
    double sum_ms, worst_ms, late_sum_ms, late_worst_ms, io_ms;
} Stats;

static u64 now_us(void) { return plat_time_us(); }

/* ---------------- audio ---------------- */
static int audio_ok, audio_started;
static ndspWaveBuf wb[NBUF];
static s16 *abuf[NBUF];
static int a_next, a_head, a_inflight, a_latched;
static u64 a_played, a_fed_blocks;
static u32 a_rate = 32000, a_nblocks_total, underruns;
static u64 t_start;

static void audio_reap(void)
{
    while (a_inflight > 0 && wb[a_head].status == NDSP_WBUF_DONE) {
        a_played += wb[a_head].nsamples;
        a_head = (a_head + 1) % NBUF;
        a_inflight--;
    }
    if (audio_started && a_inflight == 0 && a_fed_blocks < a_nblocks_total) {
        if (!a_latched) { underruns++; a_latched = 1; }
    } else a_latched = 0;
}

static u64 clock_us(void)
{
    u64 s;
    if (!audio_ok) return now_us() - t_start;
    audio_reap();
    s = a_played;
    if (a_inflight > 0 && wb[a_head].status == NDSP_WBUF_PLAYING) s += ndspChnGetSamplePos(0);
    return s * 1000000ULL / a_rate;
}

static void audio_feed(const u8 *blk, u32 bytes, u32 ch)
{
    int tries, i, n;
    a_fed_blocks++;
    if (!audio_ok) return;
    for (tries = 0;; tries++) {
        audio_reap();
        if (a_inflight < NBUF) break;
        if (tries > 3000) return;        /* ring stuck for 3 s: give up on this block */
        svcSleepThread(1000000);
    }
    i = a_next;
    n = ima_decode_block(blk, bytes, ch, abuf[i]);
    DSP_FlushDataCache(abuf[i], n * 4);
    memset(&wb[i], 0, sizeof wb[i]);
    wb[i].data_vaddr = abuf[i];
    wb[i].nsamples = n;
    ndspChnWaveBufAdd(0, &wb[i]);
    audio_started = 1;
    a_next = (a_next + 1) % NBUF;
    a_inflight++;
}

/* ---------------- screen ----------------
 * The top framebuffer is column-major, 240 pixels per column, 400 columns, pixel (x,y) at x*240 + 239-y, bottom row first.
 * Format: RGB565 (console build, null backend) or BGR8 (citro3d backend). Not changed here: citro3d sized its target for BGR8. */
static int fb_bpp;
static u8 *fbw;

static u8 *fb_begin(void) { return fbw = (u8 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL); }
static void fb_end(void) { gfxFlushBuffers(); gfxScreenSwapBuffers(GFX_TOP, false); }

static inline void put_px(u8 *fb, int idx, int r, int g, int b)
{
    if (fb_bpp == 2) *(u16 *)(fb + idx * 2) = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    else { u8 *p = fb + idx * 3; p[0] = (u8)b; p[1] = (u8)g; p[2] = (u8)r; }
}

static void fb_black(void)
{
    int i;
    for (i = 0; i < 2; i++) {
        memset(fb_begin(), 0, TOPW * TOPH * fb_bpp);
        fb_end();
    }
}

static void dump_ppm(u32 idx, const u8 *fb)
{
    char path[64];
    FILE *f;
    int x, y;
    snprintf(path, sizeof path, "sdmc:/zero/frame_%04lu.ppm", (unsigned long)idx);
    f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", TOPW, TOPH);
    for (y = 0; y < TOPH; y++)
        for (x = 0; x < TOPW; x++) {
            int i = x * TOPH + (TOPH - 1 - y);
            if (fb_bpp == 2) {
                u16 p = ((const u16 *)fb)[i];
                fputc(((p >> 11) & 31) * 255 / 31, f); fputc(((p >> 5) & 63) * 255 / 63, f); fputc((p & 31) * 255 / 31, f);
            } else { fputc(fb[i * 3 + 2], f); fputc(fb[i * 3 + 1], f); fputc(fb[i * 3], f); }
        }
    fclose(f);
    plat_log("movie: dumped %s\n", path);
}

/* ---------------- software path: pl_mpeg + YUV -> RGB ---------------- */
static u8 clp[1024];
static int ytab[256], rv[256], gu[256], gv[256], bu[256];
static void yuv_init(void)
{
    int i;
    for (i = 0; i < 1024; i++) { int v = i - 256; clp[i] = v < 0 ? 0 : v > 255 ? 255 : v; }
    for (i = 0; i < 256; i++) {
        ytab[i] = 298 * (i - 16) + 128; rv[i] = 409 * (i - 128); gu[i] = -100 * (i - 128); gv[i] = -208 * (i - 128); bu[i] = 516 * (i - 128);
    }
}

/* 320x240 frame -> columns 40..359 (rotated into the column-major framebuffer) */
static void yuv_to_fb(const plm_frame_t *fr, u8 *fb)
{
    const int sy = fr->y.width, sc = fr->cb.width;
    int xp, yp;
    for (xp = 0; xp < 160; xp++)
        for (yp = 0; yp < 120; yp++) {
            int cb = fr->cb.data[yp * sc + xp], cr = fr->cr.data[yp * sc + xp];
            int r_ = rv[cr], g_ = gu[cb] + gv[cr], b_ = bu[cb];
            const u8 *ya = fr->y.data + 2 * yp * sy + 2 * xp, *yb = ya + sy;
            int i0 = (40 + 2 * xp) * TOPH + (TOPH - 1 - 2 * yp), t;
            t = ytab[ya[0]]; put_px(fb, i0,           clp[((t + r_) >> 8) + 256], clp[((t + g_) >> 8) + 256], clp[((t + b_) >> 8) + 256]);
            t = ytab[ya[1]]; put_px(fb, i0 + TOPH,    clp[((t + r_) >> 8) + 256], clp[((t + g_) >> 8) + 256], clp[((t + b_) >> 8) + 256]);
            t = ytab[yb[0]]; put_px(fb, i0 - 1,       clp[((t + r_) >> 8) + 256], clp[((t + g_) >> 8) + 256], clp[((t + b_) >> 8) + 256]);
            t = ytab[yb[1]]; put_px(fb, i0 + TOPH - 1, clp[((t + r_) >> 8) + 256], clp[((t + g_) >> 8) + 256], clp[((t + b_) >> 8) + 256]);
        }
}

/* MVD output: 240x320 u16 (already rotated: row r of the video = framebuffer column 40+r) */
static void mvd_to_fb(const u16 *src, u8 *fb)
{
    int i;
    if (fb_bpp == 2) { memcpy(fb + 40 * TOPH * 2, src, 240 * 320 * 2); return; }
    for (i = 0; i < 240 * 320; i++) {
        u16 p = src[i];
        int r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
        put_px(fb, 40 * TOPH + i, (r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
    }
}

/* ---------------- input ---------------- */
static int g_quit_seen;
static int want_skip, want_quit;
static u64 last_poll;
static void poll_input(void)
{
    u64 t = now_us();
    int32_t r;
    if (last_poll && t - last_poll < 8000) return;
    last_poll = t;
    r = plat3ds_movie_poll();
    want_skip = r & 1;
    if (r & 2) want_quit = g_quit_seen = 1;
}

/* ---------------- play ---------------- */
/* returns 0 completed, 1 ended early (skipped, quit or decode error after start), -1 not played (nothing was shown) */
static int play(const char *name, uint32_t flags, uint32_t vol_q8, Stats *st)
{
    char full[128];
    FILE *f = NULL;
    Hdr h;
    int mvd, ok = 1, eof = 0, rc_play = 0, started = 0, i;
    u8 *au = NULL, *ablk = NULL, *lin_in = NULL, *lin_out = NULL;
    plm_buffer_t *pb = NULL;
    plm_video_t *pv = NULL;
    u32 pts_q[8], vframes_read = 0, cap_frames[16], cap_n = 0, cap_next = 0;
    int pq_n = 0, mvd_up = 0, ndsp_up = 0;
    u64 frame_us, last_pts = 0, wall, aclk;
    MVDSTD_Config cfg;
    Result rc;
    const char *e;

    memset(st, 0, sizeof *st);
    if (g_cfg == MV_OFF) return -1;
    if (plat3ds_movie_env() & 2) {   /* task 8.4: hand-over. The game thread is the caller, so no new records are produced while the movie plays; draining makes the render thread finish everything it holds and then wait */
        const char *e84 = getenv("ZERO_MOVIE_RT");
        if (e84 && !atoi(e84)) { plat_log("movie: '%s' NOT PLAYED: the render thread (rthread=1) owns the screens (movie_rt=0)\n", name); return -1; }
        if (gfxq_drain) gfxq_drain();
        if (bkq_drain) bkq_drain();                 /* task 6.15: and the backend thread has executed its queue (it is parked on an empty queue, the screens are free) */
        plat_log("movie: render thread drained and parked, the player takes the top screen for '%s'\n", name);
    }
    snprintf(full, sizeof full, MOVIE_DIR "%s.zmv", name);
    f = fopen(full, "rb");
    if (!f) { plat_log("movie: '%s' NOT PLAYED: cannot open %s (copy the .zmv files to sdmc:/zero/movie/)\n", name, full); return -1; }
    setvbuf(f, NULL, _IOFBF, 128 * 1024);
    if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, "ZMV1", 4) || h.ver != 1) { plat_log("movie: '%s' NOT PLAYED: bad ZMV header in %s\n", name, full); fclose(f); return -1; }
    plat_log("movie: %s vcodec=%lu %lux%lu fps=%lu/%lu nframes=%lu audio %luHz %luch block=%lu(%lu spl) nblocks=%lu\n", full, h.vcodec, h.w, h.h, h.fpsn, h.fpsd,
             h.nframes, h.rate, h.ch, h.ablock, h.aspb, h.nablocks);
    mvd = h.vcodec == 1;
    if ((h.vcodec != 1 && h.vcodec != 2) || h.acodec != 1 || !h.fpsn || !h.fpsd || h.ch < 1 || h.ch > 2 || !h.ablock || h.ablock > 4096 || h.aspb > 4096 || !h.rate ||
        (mvd ? (h.w != 240 || h.h != 320) : (h.w != 320 || h.h != 240))) {
        plat_log("movie: '%s' NOT PLAYED: unsupported stream parameters in %s\n", name, full); fclose(f); return -1;
    }
    if ((mvd && g_cfg == MV_SW) || (!mvd && g_cfg == MV_MVD)) {
        plat_log("movie: '%s' NOT PLAYED: %s is %s but the run setting is movie=%s (prepare the other variant, or change the setting)\n", name, full, mvd ? "H.264" : "MPEG-1", g_cfg == MV_SW ? "sw" : "mvd");
        fclose(f); return -1;
    }
    { GSPGPU_FramebufferFormat fm = gfxGetScreenFormat(GFX_TOP); fb_bpp = fm == GSP_BGR8_OES ? 3 : fm == GSP_RGB565_OES ? 2 : 0; }
    if (!fb_bpp) { plat_log("movie: '%s' NOT PLAYED: top screen format not supported\n", name); fclose(f); return -1; }

    a_rate = h.rate; a_nblocks_total = h.nablocks;
    a_next = a_head = a_inflight = 0; a_played = a_fed_blocks = 0; underruns = 0; audio_started = 0; a_latched = 0;
    au = malloc(AU_MAX);
    ablk = malloc(h.ablock);
    if (!au || !ablk) { plat_log("movie: '%s' NOT PLAYED: out of memory\n", name); free(au); free(ablk); fclose(f); return -1; }
    if (mvd) {
        plat_log("movie: largest free linear block %u KiB of %u KiB free, the decoder needs %u KiB in one piece\n", (unsigned)lin_largest(), (unsigned)(linearSpaceFree() / 1024), (unsigned)(MVD_NEED_LINEAR / 1024));
        if ((lin_largest() << 10) < MVD_NEED_LINEAR) {   /* task 6.82: the texture cache holds the linear heap (p11: 5408 KiB free, mvdstdInit = 0xffffffff): drop it, the render thread is parked */
            u32 before, n, nm, mb;
            bk_gpu_idle();                       /* task 6.83c: the GPU is done with the last frame (its textures and meshes pending destroy are free to go) */
            before = (u32)(linearSpaceFree() / 1024); n = texcache_purge();
            nm = vu1hle_mesh_purge(&mb);         /* task 6.86: the meshes too (p14: 1647 fell out of the arena and cut the hole in pieces; they are made again on demand) */
            if (bkq_drain) bkq_drain();
            bk_gpu_idle();                       /* their frees wait two frames in the backend: reap them now */
            plat_log("movie: %u meshes (%u KiB) dropped, %u cached textures dropped\n", (unsigned)nm, (unsigned)(mb / 1024), (unsigned)n);
            plat_log("movie: purge for the decoder: linear free %u -> %u KiB, largest block %u KiB\n", (unsigned)before, (unsigned)(linearSpaceFree() / 1024), (unsigned)lin_largest());
            if (lincensus_dump && (lin_largest() << 10) < MVD_NEED_LINEAR) lincensus_dump("after the purge");   /* task 6.89: name what still holds the hole */
        }
        plat_log("movie: linear free %u KiB, largest block %u KiB before mvdstdInit\n", (unsigned)(linearSpaceFree() / 1024), (unsigned)lin_largest());
        rc = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, NULL);   /* task 6.84: first, before the in / out buffers cut into the free block */
        plat_log("movie: mvdstdInit = 0x%08lx\n", rc);
        if (rc == 0) {
            lin_in = linearMemAlign(AU_MAX, 0x40);
            lin_out = linearMemAlign(h.w * h.h * 2, 0x80);
            if (lin_in && lin_out) { mvd_up = 1; mvdstdGenerateDefaultConfig(&cfg, h.w, h.h, h.w, h.h, NULL, (u32 *)lin_out, (u32 *)lin_out); }
            else { plat_log("movie: no linear memory for the decoder in / out buffers (largest block %u KiB)\n", (unsigned)lin_largest()); mvdstdExit(); }
        }
        if (!mvd_up) {
            plat_log("movie: '%s' NOT PLAYED: MVD decoder unavailable\n", name);
            if (lin_in) linearFree(lin_in);
            if (lin_out) linearFree(lin_out);
            free(au); free(ablk); fclose(f);
            return -1;
        }
    } else {
        pb = plm_buffer_create_with_capacity(1 << 20);
        pv = plm_video_create_with_buffer(pb, TRUE);
        if (!pb || !pv) { plat_log("movie: '%s' NOT PLAYED: out of memory (pl_mpeg)\n", name); free(au); free(ablk); if (pb) plm_buffer_destroy(pb); fclose(f); return -1; }
        plm_video_set_no_delay(pv, TRUE);
        yuv_init();
    }
    audio_ok = a3ds_movie_begin() == 0;   /* task 5.3: ndsp is owned by audio_3ds.c (init once); the game channel is paused meanwhile */
    plat_log("movie: ndsp %s\n", audio_ok ? "audio on" : "NO AUDIO: wall clock used (dspfirm.cdc missing?)");
    if (audio_ok) {
        float mix[12] = {0};
        ndsp_up = 1;
        for (i = 0; i < NBUF; i++) abuf[i] = linearAlloc(4096 * 4);
        for (i = 0; i < NBUF && abuf[i]; i++) {}
        if (i < NBUF) { ALLOC_FAIL("movie_3ds.audio_buf", 4096 * 4); plat_log("movie: '%s': no linear memory for the audio buffers (%u bytes each): wall clock used, no audio\n", name, 4096u * 4u); audio_ok = 0; }
        ndspChnReset(0);
        ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
        ndspChnSetRate(0, (float)h.rate);
        ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
        mix[0] = mix[1] = (float)vol_q8 / 256.0f;
        ndspChnSetMix(0, mix);
    }
    if ((e = getenv("ZERO_C3D_CAPTURE")) && *e) {   /* capture=N,M: save presented frame N as sdmc:/zero/frame_NNNN.ppm (same key as the c3d backend) */
        char b[96], *p, *sv = NULL;
        snprintf(b, sizeof b, "%s", e);
        for (p = strtok_r(b, ",", &sv); p && cap_n < 16; p = strtok_r(NULL, ",", &sv)) cap_frames[cap_n++] = (u32)strtoul(p, NULL, 10);
    }

    if (!(plat3ds_movie_env() & 1)) consoleInit(GFX_BOTTOM, NULL);   /* null backend: the log console leaves the top screen to the movie (citro3d's backend did this already) */
    /* the backend's last frame may still be in flight to the framebuffer: let it land before the first movie frame */
    if (plat3ds_movie_env() & 1) for (i = 0; i < 4; i++) gspWaitForVBlank();
    fb_black();
    started = 1;
    frame_us = 1000000ULL * h.fpsd / h.fpsn;
    want_skip = want_quit = 0; last_poll = 0;
    t_start = now_us();
    while (ok && !eof) {
        u32 ch[3], type, size, pts, fpts;
        u64 tio = now_us(), t0, t2;
        double dec_ms, tot, lt;
        int have = 0;
        s64 late;
        const plm_frame_t *fr = NULL;
        u8 *dst;
        if (fread(ch, 12, 1, f) != 1) { eof = 1; break; }
        type = ch[0]; size = ch[1]; pts = ch[2];
        dst = type == 2 ? ablk : au;
        if ((type != 1 && type != 2) || size > (type == 2 ? h.ablock : AU_MAX) || fread(dst, 1, size, f) != size) { plat_log("movie: truncated or corrupt chunk, stopping\n"); rc_play = 1; break; }
        st->io_ms += (now_us() - tio) / 1000.0;
        if (type == 2) { audio_feed(ablk, size, h.ch); continue; }

        vframes_read++;
        t0 = now_us();
        fpts = pts;
        if (mvd) {
            size_t p = 0;
            while (p + 4 < size) {   /* AU = [00 00 00 01 NAL]...; the decoder wants "00 00 01 NAL" (libctru example) */
                size_t s = p + 1, en = p + 4, end, n;
                u8 nt;
                MVDSTD_ProcessNALUnitOut out;
                while (en + 3 < size && !(au[en] == 0 && au[en + 1] == 0 && au[en + 2] == 1)) en++;
                end = (en + 3 < size) ? en - 1 : size;
                nt = au[p + 4] & 31;
                n = end - s;
                memcpy(lin_in, au + s, n);
                GSPGPU_FlushDataCache(lin_in, n);
                rc = mvdstdProcessVideoFrame(lin_in, n, 0, &out);
                if (!MVD_CHECKNALUPROC_SUCCESS(rc)) { plat_log("movie: mvdstdProcessVideoFrame nal=%u rc=0x%08lx at frame %lu\n", nt, rc, (unsigned long)vframes_read); ok = 0; rc_play = 1; break; }
                if (rc != MVD_STATUS_PARAMSET && rc != MVD_STATUS_INCOMPLETEPROCESSING && (nt == 1 || nt == 5)) have = 1;
                p = end;
            }
        } else {
            if (pq_n < 8) pts_q[pq_n++] = pts;
            plm_buffer_write(pb, au, size);
            fr = plm_video_decode(pv);
            if (fr) { have = 1; fpts = pts_q[0]; memmove(pts_q, pts_q + 1, 4 * (--pq_n)); }
        }
        if (!ok) break;
        dec_ms = (now_us() - t0) / 1000.0;
        if (!have) continue;
        last_pts = fpts;

        for (;;) {   /* wait for the audio clock */
            if (clock_us() >= fpts) break;
            poll_input();
            if (want_quit || (want_skip && (flags & 1) && st->shown >= SKIP_MIN_FRAMES)) { ok = 0; rc_play = 1; break; }
            svcSleepThread(500000);
        }
        if (!ok) break;
        poll_input();
        if (want_quit || (want_skip && (flags & 1) && st->shown >= SKIP_MIN_FRAMES)) { rc_play = 1; break; }
        late = (s64)clock_us() - (s64)fpts;
        st->decoded++;
        if (late > (s64)frame_us) { st->dropped++; st->sum_ms += dec_ms; if (dec_ms > st->worst_ms) st->worst_ms = dec_ms; continue; }
        t2 = now_us();
        fb_begin();
        if (mvd) {
            rc = mvdstdRenderVideoFrame(&cfg, true);
            if (rc != MVD_STATUS_OK) { plat_log("movie: mvdstdRenderVideoFrame rc=0x%08lx at frame %lu\n", rc, (unsigned long)vframes_read); rc_play = 1; break; }
            GSPGPU_InvalidateDataCache(lin_out, h.w * h.h * 2);
            mvd_to_fb((const u16 *)lin_out, fbw);
        } else yuv_to_fb(fr, fbw);
        while (cap_next < cap_n && st->shown >= cap_frames[cap_next]) { dump_ppm(st->shown, fbw); cap_next++; }
        st->shown++;
        fb_end();
        tot = dec_ms + (now_us() - t2) / 1000.0;
        st->sum_ms += tot; if (tot > st->worst_ms) st->worst_ms = tot;
        lt = late / 1000.0; st->late_sum_ms += lt; if (lt > st->late_worst_ms) st->late_worst_ms = lt;
    }
    if (!mvd && ok && !rc_play && pv) {   /* flush the one-picture delay of the software decoder */
        const plm_frame_t *fr;
        plm_buffer_signal_end(pb);
        while ((fr = plm_video_decode(pv)) != NULL && pq_n > 0) {
            u32 fpts = pts_q[0];
            memmove(pts_q, pts_q + 1, 4 * (--pq_n));
            while (clock_us() < fpts && !want_quit) { poll_input(); svcSleepThread(500000); }
            if (want_quit) break;
            fb_begin(); yuv_to_fb(fr, fbw); fb_end(); st->decoded++; st->shown++;
        }
    }
    if (audio_ok && eof && !want_quit) {   /* let queued audio finish (bounded) */
        u64 end_wait = now_us() + 3000000ULL + (u64)NBUF * h.aspb * 1000000ULL / h.rate;
        while (clock_us(), a_inflight > 0 && now_us() < end_wait) {
            poll_input();
            if (want_quit || (want_skip && (flags & 1) && st->shown >= SKIP_MIN_FRAMES)) { rc_play = 1; break; }
            svcSleepThread(5000000);
        }
    }
    wall = now_us() - t_start; aclk = clock_us();
    plat_log("movie: -- results (%s) --\n", name);
    plat_log("movie: ended=%s eof=%d%s\n", rc_play ? "EARLY (skip, quit or error)" : "at end of file", eof, g_quit_seen ? " quit-requested" : "");
    plat_log("movie: frames_in_file=%lu frames_read=%lu frames_decoded=%lu frames_dropped=%lu frames_shown=%lu\n", (unsigned long)h.nframes, (unsigned long)vframes_read,
             (unsigned long)st->decoded, (unsigned long)st->dropped, (unsigned long)st->shown);
    plat_log("movie: decode+present_ms avg=%.2f worst=%.2f (budget %.2f)  file_io_ms_total=%.1f\n", st->decoded ? st->sum_ms / st->decoded : 0.0, st->worst_ms, 1000.0 * h.fpsd / h.fpsn, st->io_ms);
    plat_log("movie: audio_underruns=%lu audio_blocks_fed=%llu/%lu audio_ok=%d volume=%.2f\n", (unsigned long)underruns, (unsigned long long)a_fed_blocks, (unsigned long)h.nablocks, audio_ok, vol_q8 / 256.0);
    plat_log("movie: video_lateness_ms avg=%.2f worst=%.2f (clock-pts at present)\n", st->shown ? st->late_sum_ms / st->shown : 0.0, st->late_worst_ms);
    plat_log("movie: end: wall_ms=%.1f audio_clock_ms=%.1f drift_ms(audio-wall)=%.1f last_video_pts_ms=%.1f\n", wall / 1000.0, aclk / 1000.0, ((s64)aclk - (s64)wall) / 1000.0, last_pts / 1000.0);

    if (ndsp_up) {
        ndspChnReset(0);
        for (i = 0; i < NBUF; i++) if (abuf[i]) linearFree(abuf[i]);
        a3ds_movie_end();
        audio_ok = 0;
    }
    if (mvd_up) { mvdstdExit(); linearFree(lin_in); linearFree(lin_out); }
    if (pv) plm_video_destroy(pv);
    free(au); free(ablk); fclose(f);
    if (started) fb_black();
    return rc_play;
}

/* ---------------- interface ---------------- */
void plat3ds_movie_setting(const char *v) { g_cfg = !strcmp(v, "mvd") ? MV_MVD : !strcmp(v, "sw") ? MV_SW : MV_OFF; }

/* once, after the settings are parsed. Unset: on in play mode (either codec, by the file's header), off otherwise (bench/test must stay instant). */
void plat3ds_movie_init(int play_mode)
{
    if (g_cfg < 0) g_cfg = play_mode ? MV_AUTO : MV_OFF;
    plat_log("movie: %s\n", g_cfg == MV_OFF ? "off (movies complete at once)" : g_cfg == MV_MVD ? "mvd (H.264 files only)" : g_cfg == MV_SW ? "sw (MPEG-1 files only)" : "auto (either codec, by file header)");
}

int32_t plat_movie_play(const char *name, uint32_t flags, uint32_t volume_q8)
{
    Stats st;
    if (g_cfg == MV_OFF) return 0;
    return play(name, flags, volume_q8, &st) >= 0;
}

/* movietest=NAME: plays one movie at start-up and returns 0 if it ran to the end of the file */
int plat3ds_movietest(const char *name)
{
    Stats st;
    int r;
    if (g_cfg == MV_OFF || g_cfg < 0) g_cfg = MV_AUTO;
    r = play(name, 1, 256, &st);
    plat_log("movietest: %s result=%d (0 = played to the end, 1 = ended early, -1 = not played)\n", name, r);
    return r;
}
