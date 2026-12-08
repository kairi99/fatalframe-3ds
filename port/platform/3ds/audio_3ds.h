/* Task 5.3: the one owner of ndsp on the 3DS (audio_3ds.c). Platform-internal: used by plat_3ds.c and movie_3ds.c only. */
#ifndef AUDIO_3DS_H
#define AUDIO_3DS_H
#include <stdint.h>

#define A3DS_MOVIE_CH 0   /* the movie player's channel (movie_3ds.c); the game's own channel is 1 */

/* run setting, before plat_audio_start: out = write the mixer's output to ndsp, lat = target latency in 60 Hz ticks (2..5) */
void a3ds_config(int out, int lat);
/* ndspInit once (first caller); returns 0 if ndsp is up. Never calls ndspExit: the owner does it in a3ds_shutdown. */
int a3ds_ndsp_up(void);
/* movie takes ndsp: the game channel is cleared and paused until a3ds_movie_end. Returns 0 if ndsp is up for the movie. */
int a3ds_movie_begin(void);
void a3ds_movie_end(void);
/* counters (aout=1 only, else NULL): one text line for the exit log and the bench report */
const char *a3ds_report(void);
/* log the counters, stop the channel, ndspExit */
void a3ds_shutdown(void);

#endif
