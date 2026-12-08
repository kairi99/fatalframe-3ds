/* Task 5.3: game audio on the 3DS through ndsp (docs/phase5/5.3-ndsp-output.md), and the single owner of ndsp.
 * Format: the HAL's 48 kHz stereo int16 as is (800 frames per 60 Hz tick); ndsp resamples to its 32728 Hz itself, no resampling here.
 * One game channel (1) with NB wave buffers of one tick each in linear memory. The movie player has channel 0.
 * Policy (never blocks, never changes game state; the per-tick hash is computed by the HAL before plat_audio_write):
 *   - the queue is empty at a tick: ndsp played silence (underrun); the queue is primed again to `lat` ticks with silence, then the new tick follows;
 *   - the queue holds lat+2 ticks or more (game faster than the audio clock): this tick's samples are dropped. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio_3ds.h"
#include "platform.h"

#define GCH 1
#define NB 8
#define FR 800                       /* frames per tick */
#define BYTES (FR * 4)

static int g_out, g_lat = 3, g_up, g_started, g_in_movie, g_need_reset, g_ndsp_rc = -1;
static ndspWaveBuf wb[NB];
static int16_t *lin;                 /* NB * BYTES, linear memory */
static int g_last;
static unsigned g_rate_pm = 1000;     /* task 7.26: output rate of the game channel, per mille of PLAT_AUDIO_RATE (evstretch) */
static aptHookCookie g_cookie;
static char g_line[400];
/* task 6.75 (asnd=1): plat_audio_write / plat_audio_wants run on the audio thread, the movie begin/end and the report on the game thread; one lock around every
 * touch of wb[], the counters and the channel state (uncontended it is one ldrex/strex pair per call). */
static LightLock g_al;
static int g_al_init;
#define AL_LOCK() LightLock_Lock(&g_al)
#define AL_UNLOCK() LightLock_Unlock(&g_al)
static struct { unsigned queued, silence, underruns, dropped, recovers, writes, maxlat; uint64_t lat_sum, cpu_sum_us, cpu_max_us, pad_streak; } S;

void a3ds_config(int out, int lat) { if (!g_al_init) { LightLock_Init(&g_al); g_al_init = 1; } g_out = out; g_lat = lat < 2 ? 2 : lat > 5 ? 5 : lat; }

int a3ds_ndsp_up(void)
{
    if (g_ndsp_rc < 0) {
        Result rc = ndspInit();
        g_ndsp_rc = R_SUCCEEDED(rc) ? 0 : 1;
        plat_log("audio: ndspInit = 0x%08lx (%s)\n", (unsigned long)rc, g_ndsp_rc ? "NO AUDIO (dspfirm.cdc missing?)" : "ndsp up");
        if (!g_ndsp_rc) ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    }
    return g_ndsp_rc;
}

static void chan_setup(void)
{
    float mix[12] = {0};
    ndspChnReset(GCH);
    ndspChnWaveBufClear(GCH);
    ndspChnSetInterp(GCH, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(GCH, (float)PLAT_AUDIO_RATE * (float)g_rate_pm / 1000.0f);
    ndspChnSetFormat(GCH, NDSP_FORMAT_STEREO_PCM16);
    mix[0] = mix[1] = 1.0f;
    ndspChnSetMix(GCH, mix);
    ndspChnSetPaused(GCH, false);
    g_started = 0;
}

/* sleep / HOME: libctru's own ndsp hook takes the DSP down and up; the game channel is set up again afterwards (on the game thread, at the next write) */
static void apt_cb(APT_HookType h, void *p)
{
    (void)p;
    if (h == APTHOOK_ONRESTORE || h == APTHOOK_ONWAKEUP) g_need_reset = 1;
}

int32_t plat_audio_start(uint32_t rate_hz)
{
    (void)rate_hz;
    if (!g_out) return 0;
    if (a3ds_ndsp_up()) { g_out = 0; return 0; }
    lin = linearAlloc(NB * BYTES);
    if (!lin) { plat_log("audio: linearAlloc failed, output off\n"); g_out = 0; return 0; }
    memset(lin, 0, NB * BYTES);
    chan_setup();
    aptHook(&g_cookie, apt_cb, NULL);
    g_up = 1;
    plat_log("audio: output on: channel %d, %u Hz stereo s16, %d frames per tick, %d buffers, target latency %d ticks (%d ms), drop above %d\n",
             GCH, PLAT_AUDIO_RATE, FR, NB, g_lat, g_lat * 1000 / 60, g_lat + 2);
    return 0;
}

static int inflight(void)
{
    int i, n = 0;
    for (i = 0; i < NB; i++) if (wb[i].status == NDSP_WBUF_QUEUED || wb[i].status == NDSP_WBUF_PLAYING) n++;
    return n;
}

/* queue one tick (src NULL = silence) into a free slot; 0 if none is free */
static int queue_one(const int16_t *src)
{
    int k, i;
    for (k = 1; k <= NB; k++) {
        i = (g_last + k) % NB;
        if (wb[i].status == NDSP_WBUF_FREE || wb[i].status == NDSP_WBUF_DONE) break;
    }
    if (k > NB) return 0;
    if (src) memcpy(lin + i * FR * 2, src, BYTES); else memset(lin + i * FR * 2, 0, BYTES);
    DSP_FlushDataCache(lin + i * FR * 2, BYTES);
    memset(&wb[i], 0, sizeof wb[i]);
    wb[i].data_vaddr = lin + i * FR * 2;
    wb[i].nsamples = FR;
    ndspChnWaveBufAdd(GCH, &wb[i]);
    g_last = i;
    return 1;
}

void plat_audio_write(const int16_t *stereo, uint32_t frames)
{
    uint64_t t0, us;
    int n;
    AL_LOCK();
    if (!g_up || g_in_movie || frames != FR) { AL_UNLOCK(); return; }
    t0 = plat_time_us();
    S.writes++;
    if (g_need_reset) {
        chan_setup();
        S.recovers++;
        g_need_reset = 0;
        plat_log("audio: channel set up again after sleep / HOME menu\n");
    }
    n = inflight();
    if (g_started && n == 0) S.underruns++;
    if (!g_started || n == 0) {          /* first tick, after an underrun, after a movie: prime with silence up to the target latency */
        for (; n < g_lat - 1 && queue_one(NULL); n++) S.silence++;
        g_started = 1;
    }
    if (n >= g_lat + 2) { S.dropped++; S.pad_streak = 0; }
    else if (queue_one(stereo)) { S.queued++; n++; S.pad_streak = 0; if ((unsigned)n > S.maxlat) S.maxlat = (unsigned)n; S.lat_sum += (uint64_t)n; }
    else {
        S.dropped++;
        if (++S.pad_streak >= 120) {     /* no slot became free for 2 s (DSP restarted by sleep?): forget the channel and start over */
            memset(wb, 0, sizeof wb);
            chan_setup();
            S.recovers++;
            S.pad_streak = 0;
            plat_log("audio: no free buffer for 120 ticks, channel reset\n");
        }
    }
    us = plat_time_us() - t0;
    S.cpu_sum_us += us;
    if (us > S.cpu_max_us) S.cpu_max_us = us;
    AL_UNLOCK();
}

/* task 7.26: play the game channel at pm per mille of 48 kHz (800 <= pm <= 1000): the queue then drains slower, so the audio thread makes fewer ticks per second (the sound clock follows the picture). Game thread. */
void plat_audio_speed(uint32_t pm)
{
    if (pm < 800u) pm = 800u; else if (pm > 1000u) pm = 1000u;
    AL_LOCK();
    g_rate_pm = pm;
    if (g_up) ndspChnSetRate(GCH, (float)PLAT_AUDIO_RATE * (float)pm / 1000.0f);
    AL_UNLOCK();
}

/* task 6.75: how many 800-frame ticks the audio thread should make right now: the queue is kept at the target latency (g_lat ticks).
 * -1 = no output (audio off, ndsp down, movie): the HAL paces by the wall clock instead. */
int plat_audio_wants(void)
{
    int n, w;
    AL_LOCK();
    if (!g_up || g_in_movie) { AL_UNLOCK(); return -1; }
    n = g_started ? inflight() : 0;
    w = n < g_lat ? g_lat - n : 0;
    AL_UNLOCK();
    return w;
}

void plat_audio_stop(void) {}

int a3ds_movie_begin(void)
{
    if (a3ds_ndsp_up()) return 1;
    AL_LOCK();
    if (g_up) {
        ndspChnSetPaused(GCH, true);
        ndspChnWaveBufClear(GCH);
        g_in_movie = 1;
    }
    AL_UNLOCK();
    return 0;
}

void a3ds_movie_end(void)
{
    AL_LOCK();
    if (!g_in_movie) { AL_UNLOCK(); return; }
    g_in_movie = 0;
    chan_setup();                        /* queue empty: the next tick primes it again (not counted as an underrun) */
    AL_UNLOCK();
}

const char *a3ds_report(void)
{
    if (!g_up) return NULL;
    snprintf(g_line, sizeof g_line,
             "audio out: buffers queued %u (+%u silence pad), underruns %u, dropped ticks %u, resets %u, latency avg %.2f max %u ticks (%.1f ms), "
             "plat_audio cpu avg %.1f us max %u us per tick (%u ticks)",
             S.queued, S.silence, S.underruns, S.dropped, S.recovers, S.queued ? (double)S.lat_sum / S.queued : 0.0, S.maxlat, S.maxlat * 1000.0 / 60.0,
             S.writes ? (double)S.cpu_sum_us / S.writes : 0.0, (unsigned)S.cpu_max_us, S.writes);
    return g_line;
}

void a3ds_shutdown(void)
{
    const char *r = a3ds_report();
    if (r) plat_log("%s\n", r);
    /* plat_fatal can run this while the audio thread is inside plat_audio_write (queue_one reads lin): take the lock so g_up=0 and the frees cannot overlap it.
     * Bounded try (100 ms), not a blocking lock: the caller may itself be that thread, or the lock holder may be wedged; then lin and ndsp are left alone (the process is ending). */
    int i, got = 0;
    for (i = 0; i < 100 && !got; i++) { if (!LightLock_TryLock(&g_al)) got = 1; else svcSleepThread(1000000LL); }
    if (!got) { plat_log("audio: shutdown could not take the audio lock, buffers left allocated\n"); return; }
    if (g_up) { ndspChnReset(GCH); aptUnhook(&g_cookie); g_up = 0; }
    g_in_movie = 0;
    if (g_ndsp_rc == 0) { ndspExit(); g_ndsp_rc = -1; }
    if (lin) { linearFree(lin); lin = NULL; }
    AL_UNLOCK();
}
