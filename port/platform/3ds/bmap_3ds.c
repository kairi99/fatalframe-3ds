/* Task 7.28: the bottom screen map, console side. plat3ds_bmap_poll() is called on the thread that presents the top screen (the backend thread with bksplit, in bk_present after the frame is
 * counted); it returns at the first test unless key bmap is on. The picture comes from hal/bmap.c (hal_bmap_render: a 320x240 RGB565 frame, only when the game state changed, sampled
 * every 6th tick by the game thread). Here: the touch tap that switches between the map and the log console, the copy into the bottom framebuffer (rotated), and its flush.
 *
 * The log console: consoleInit(GFX_BOTTOM) made one PrintConsole that writes into the bottom framebuffer (single buffered). While the map is shown, that console's PrintChar callback
 * swallows every character (the log still goes to the log file), so log lines never scribble over the map; a tap clears the console and lets characters through again.
 * Console fix after play713 (crash at boot, heap corrupted with console pixels 0xC618): the first version redirected stdout to a shadow copy of consoleGetDefault() (the libctru template,
 * not the live console) with a malloc'd framebuffer, while other threads were printing; no shadow console and no console framebuffer copy any more, only one pointer store.
 * A movie that calls consoleInit(GFX_BOTTOM) again resets the callback: the next poll sets it again and redraws the whole map. Nothing here runs on the game thread. */
#include <3ds.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"

extern int hal_bmap_on(void);                  /* hal/bmap.c */
extern int hal_bmap_render(uint16_t *dst);

#define FBBYTES (240 * 320 * 2)
static uint16_t *img;
static PrintConsole *live;                     /* the console consoleInit(GFX_BOTTOM) set up */
static volatile int state;                     /* 0 not started, 1 running, -1 stopped (the console stays as it is) */
static int view_map = 1, touch_prev;
static int dark = 1, tap_log = -1;             /* owner, 7.30 review: a tap switches the map between a dark (default) and a bright theme; the log console only with key bmaplog=1 (developer runs) */
static uint64_t next_us;
static uint32_t n_draw;
static uint64_t us_draw, us_max;

static bool swallow(void *con, int c) { (void)con; (void)c; return true; }

static uint16_t *bottom_fb(void) { return (uint16_t *)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL); }
static void present(void) { GSPGPU_FlushDataCache(bottom_fb(), FBBYTES); gfxScreenSwapBuffers(GFX_BOTTOM, false); }

static void show_log(void)
{
    if (!live) return;
    live->PrintChar = NULL;
    memset(bottom_fb(), 0, FBBYTES);
    live->cursorX = 0; live->cursorY = 0;
    present();
}

/* Any thread (plat_fatal, wait_start): stop the map for good and give the screen back to the log console, so the message that follows is seen. */
void plat3ds_bmap_release(void)
{
    int was = state;
    state = -1;                                   /* the poll returns from now on (a draw in flight on the backend thread may still finish: the log is printed over it) */
    if (was == 1) show_log();
}

static void poll_body(void);
void plat3ds_bmap_poll(void)                   /* play714 freezes (B stuck in present): log any poll that takes long, and every tap */
{
    uint64_t t0;
    if (!hal_bmap_on() || state < 0) return;
    t0 = plat_time_us();
    poll_body();
    t0 = plat_time_us() - t0;
    if (t0 > 50000u) plat_log("bmap: slow poll %u us (view %d)\n", (unsigned)t0, view_map);
}

static void poll_body(void)
{
    int tap, force = 0;
    uint64_t now;
    if (!state) {
        static PrintConsole probe;                /* only to read the current console pointer: it swallows anything printed in the instant it is selected */
        probe = *consoleGetDefault();
        probe.PrintChar = swallow;
        live = consoleSelect(&probe);
        consoleSelect(live);
        img = malloc(320 * 240 * 2);
        if (!live || !img) { free(img); img = NULL; state = -1; plat_log("bmap: no console or out of memory (150 KiB), the log console stays\n"); return; }
        memset(img, 0, 320 * 240 * 2); state = 1; force = 1;
        plat_log("bmap: bottom screen map: a tap on the bottom screen switches between the dark and the bright theme (bmaplog=1: between the map and the log console)\n");
    }
    tap = (hidKeysHeld() & KEY_TOUCH) != 0;
    if (tap_log < 0) { const char *e = getenv("ZERO_BMAPLOG"); tap_log = e && e[0] == '1'; }
    if (tap && !touch_prev) {
        force = 1;
        if (tap_log) { view_map ^= 1; plat_log("bmap: tap, now showing the %s\n", view_map ? "map" : "log"); if (!view_map) { touch_prev = tap; show_log(); return; } }
        else { dark ^= 1; plat_log("bmap: tap, %s theme\n", dark ? "dark" : "bright"); }
    }
    touch_prev = tap;
    if (!view_map) return;
    if (live->PrintChar != swallow) { live->PrintChar = swallow; force = 1; }   /* first time, back from the log, or a movie re-initialised the console */
    now = plat_time_us();
    if (!force && now < next_us) return;
    next_us = now + 100000u;                     /* 10 Hz */
    {
        uint16_t *fb = bottom_fb();
        int x, y, changed = hal_bmap_render(img);
        if (!changed && !force) return;
        {
            uint64_t t0 = plat_time_us(), dt;
            if (dark)                                 /* dark theme: 3/8 of the brightness (1/4 + 1/8 per RGB565 channel) */
                for (x = 0; x < 320; x++) { uint16_t *col = fb + x * 240 + 239; for (y = 0; y < 240; y++) { uint16_t p = img[y * 320 + x]; col[-y] = (uint16_t)(((p >> 2) & 0x39E7) + ((p >> 3) & 0x18E3)); } }
            else
                for (x = 0; x < 320; x++) { uint16_t *col = fb + x * 240 + 239; for (y = 0; y < 240; y++) col[-y] = img[y * 320 + x]; }
            present();
            dt = plat_time_us() - t0; n_draw++; us_draw += dt; if (dt > us_max) us_max = dt;
            if (n_draw == 1 || n_draw % 200 == 0) plat_log("bmap: copy + flush %u us mean, %u us max over %u draws\n", (unsigned)(us_draw / n_draw), (unsigned)us_max, (unsigned)n_draw);
        }
    }
}
