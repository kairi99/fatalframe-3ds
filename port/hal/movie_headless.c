/* Movie playback hook (task 1.9, extended by task 7.2). movie() in graphics/mov/movie.c calls port_movie_play() first;
 * a non-zero return means "handled, the movie is finished" (the original MPEG decoder thread, IPU and IOP audio are never started).
 * If the platform provides plat_movie_play (3DS, movie=sw|mvd|auto) the movie is played there, blocking; otherwise (headless Linux,
 * 3DS with movie=off, bench/test modes) it completes at once with one log line per movie name. Either way the game sees no ticks pass
 * and the result is 1, so the regression trace does not depend on the setting.
 * What the original does that is not reproduced: SceneSetVibrate during playback (pad rumble), the EU subtitles. US has no subtitles. */
#include "typedefs.h"
#include "main/glob.h"
#include "graphics/mov/movie.h"
#include "platform.h"
#include <string.h>

extern u_char mpeg_vol_rate[];  /* movie.c: per-movie volume in percent, indexed like mpegName */
extern int32_t plat_movie_play(const char *name, uint32_t flags, uint32_t volume_q8) __attribute__((weak));
void hal_evlag_movie_end(void);   /* evlag.c (task 7.13): the stream's lag has no meaning across a movie (the game was blocked, the audio ran on) */

int port_movie_play(const char *name)
{
    static char seen[16][64];
    static int n;
    char stem[32];
    const char *b = name, *p;
    size_t l;
    uint32_t vol, flags;
    int i;

    for (p = name; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;   /* "cdrom0:\MOVIE\SCN0010.PSS;1" -> "SCN0010" */
    for (l = 0; b[l] && b[l] != '.' && b[l] != ';' && l < sizeof stem - 1; l++) stem[l] = b[l];
    stem[l] = 0;

    if (plat_movie_play) {
        /* movie.c:1218 sets the IOP master volume to bgm_vol * mpeg_vol_rate[play_mov_no] / 100 (bgm_vol 0..4096) */
        vol = (uint32_t)opt_wrk.bgm_vol * 256u / 4096u;
        if (play_mov_no >= 0 && play_mov_no < 40) vol = vol * mpeg_vol_rate[play_mov_no] / 100u;
        if (vol > 256u) vol = 256u;
        flags = movie_wrk.play_event_sta != 7;   /* movie.c:524: START ends the movie after 31 frames unless play_event_sta == 7 (the logo) */
        if (plat_movie_play(stem, flags, vol)) { hal_evlag_movie_end(); return 1; }
    }
    for (i = 0; i < n; i++)
        if (!strcmp(seen[i], name)) break;
    if (i == n && n < 16) {
        strncpy(seen[n], name, 63);
        n++;
        plat_log("movie: '%s' skipped (%s, completes immediately)\n", name, plat_movie_play ? "not played by the platform" : "headless");
    }
    return 1;
}
