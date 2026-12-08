/* Platform interface: the only thing the HAL may call to reach the host.
 * Implemented once per target in port/platform/<target>/.
 *
 * ABI rule: game and HAL translation units are built with -fno-short-enums,
 * platform code is built with the toolchain default (libctru's ABI). So this
 * header uses fixed-width integers only: no enums, no bool, no game types.
 * Platform code must never include game or Sony SDK headers, and HAL code
 * must never include libctru or OS headers. */
#ifndef PORT_PLATFORM_H
#define PORT_PLATFORM_H

#include <stdint.h>

void plat_init(int argc, char **argv);
void plat_shutdown(void);
void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void plat_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/* Task 6.58: allocation sites (docs/phase6/6.58-allocation-sites.md). hal/allocfail.c; weak, so the render test programs that link render code without the HAL still link.
 * ALLOC_INJ(site): host fault injection (ZERO_ALLOCFAIL=site:n), always 0 on the console. ALLOC_FAIL: count a failure that the code survives (one set of counters, one summary line).
 * ALLOC_DIE: a failure the code cannot survive: one fatal message naming the site and the size. */
#include <stddef.h>
int hal_alloc_inject(const char *site) __attribute__((weak));
void hal_alloc_fail(const char *site, size_t bytes) __attribute__((weak));
int hal_alloc_line(char *b, unsigned cap);
#define ALLOC_INJ(site) (hal_alloc_inject && hal_alloc_inject(site))
#define ALLOC_FAIL(site, n) do { if (hal_alloc_fail) hal_alloc_fail(site, (size_t)(n)); } while (0)
#define ALLOC_DIE(site, n) plat_fatal("out of memory: %s (%u bytes)", site, (unsigned)(n))

/* Blocks until the next 60 Hz tick and returns the tick count since start.
 * Headless builds do not sleep: every call is exactly one tick, so runs are
 * reproducible. Game logic must not read any other clock. */
uint32_t plat_vsync(void);
/* Wall clock for profiling and audio only. Never feed it into game logic. */
uint64_t plat_time_us(void);
/* Returns non-zero when the host wants the game to stop (frame limit reached,
 * window closed, HOME pressed). */
int32_t plat_should_quit(void);

/* Read-only game data, addressed by the path it has on the disc
 * ("IMG_BD.BIN", "IMG_HD.BIN", "MOVIE/SCN0010.PSS"). Returns a handle >= 0,
 * or a negative value if the file does not exist. */
int32_t plat_disc_open(const char *disc_path);
int64_t plat_disc_size(int32_t handle);
/* Returns bytes read, or negative on error. */
int32_t plat_disc_read(int32_t handle, uint64_t offset, void *dst, uint32_t len);
void    plat_disc_close(int32_t handle);

/* Save storage: flat namespace of small named blobs (memory card backing).
 * read returns bytes read or negative if absent; write replaces atomically. */
int32_t plat_save_read(const char *name, void *dst, uint32_t max_len);
int32_t plat_save_write(const char *name, const void *src, uint32_t len);
int32_t plat_save_delete(const char *name);

/* Controller state in DualShock 2 terms. buttons uses the PS2 pad bit layout,
 * active low (0 = pressed), exactly as scePadRead returns it in bytes 2..3
 * (byte 2 in the low 8 bits). Sticks are 0..255 with 0x80 centred. */
typedef struct {
    uint16_t buttons;
    uint8_t  rx, ry, lx, ly;
} plat_pad_t;
/* Returns non-zero if a pad is connected on that port. */
int32_t plat_pad_read(int32_t port, plat_pad_t *out);

/* ---- Additions by task 1.3 (not in the original interface) ---- */

/* Path given with --trace (headless) or NULL. Handed to the graphics capture. */
const char *plat_trace_path(void);
/* Added by task 2.1: path for the per-tick trace hash file (gfx_trace.c hash mode), or NULL. */
const char *plat_trace_hash_path(void);

/* Cooperative coroutines: the HAL's EE thread emulation (movie decoder thread)
 * runs on these. The platform owns stacks and context switching; nothing runs
 * concurrently. Handles are opaque. */
typedef void *plat_coro_t;
/* Handle of the calling (initial) context. */
plat_coro_t plat_coro_main(void);
/* New suspended coroutine; entry(arg) runs on first switch and must never return
 * (the HAL parks it with a final plat_coro_switch). */
plat_coro_t plat_coro_create(void (*entry)(void *), void *arg, uint32_t stack_bytes);
/* Suspend the caller and resume `to`. */
void plat_coro_switch(plat_coro_t to);
/* Free a coroutine that is not running (it never resumes). */
void plat_coro_destroy(plat_coro_t co);

/* ---- Additions by task 5.1 (audio) ----
 * The HAL owns the SPU2 model and the IOP sound module and produces 48 kHz stereo 16-bit.
 *   hal_audio_render() is exported by the HAL (hal.h): it advances the sound system by `frames` sample
 *   frames (the IOP module is stepped every 200 frames = 240 Hz) and writes interleaved L,R int16.
 * Headless / simple platforms: the HAL calls plat_audio_write() with exactly 800 frames once per tick.
 * A threaded platform (3DS, later) instead calls hal_audio_render() from its own audio thread
 * (hal_audio_set_external_pull(1) turns the per-tick write off). */
#define PLAT_AUDIO_RATE 48000
/* Called once before the first plat_audio_write. Returns 0 on success. */
int32_t plat_audio_start(uint32_t rate_hz);
/* Interleaved stereo int16, `frames` sample frames. Headless: appends to the --wav file. */
void plat_audio_write(const int16_t *stereo, uint32_t frames);
void plat_audio_stop(void);
/* Task 6.75 (asnd=1, optional: weak in the HAL): how many 800-frame ticks the output wants right now (>0 = make that many), 0 = none yet, -1 = no output to pace by
 * (the HAL then paces the audio thread by the wall clock). Called from the audio thread. */
int plat_audio_wants(void);
/* Task 2.1b: path of the per-tick audio hash file or NULL (weak in the HAL, like plat_trace_hash_path). */
const char *plat_audio_hash_path(void);

/* ---- Additions by task 6.5 (render thread) ----
 * Threads are not used by anything else; the HAL's render thread (hal/gfx_rthread.c) is the only client. Fixed-width ints only.
 *   plat_thread_create: starts entry(arg) on a second CPU context. 3DS: libctru thread on an application core other than the game's
 *   (core 2 by default, see plat_3ds.c); Linux: pthread. Returns NULL if no thread could be created (the HAL then stays single-thread).
 *   The new thread starts with the platform's default FP state: the entry function must call hal_fp_init() itself.
 *   plat_thread_join: waits for entry to return. plat_sem_*: counting semaphore (create returns NULL on failure).
 *   plat_sleep_us: stress tests only. */
typedef void *plat_thread_t;
typedef void *plat_sem_t;
plat_thread_t plat_thread_create(void (*entry)(void *), void *arg, uint32_t stack_bytes);
/* Task 6.15: like plat_thread_create on a chosen core (3DS: 0..3, the caller must tolerate NULL when the core is not available to the application; Linux: the core is ignored). */
plat_thread_t plat_thread_create_on(void (*entry)(void *), void *arg, uint32_t stack_bytes, int core);
/* Task 6.71: like plat_thread_create_on with the priority prio_up steps more urgent than the caller's (3DS: lower number, not below 0x18; a negative prio_up is less urgent, not above 0x3f; Linux: ignored). For a worker that shares a core with a thread it must not wait behind. */
plat_thread_t plat_thread_create_on_prio(void (*entry)(void *), void *arg, uint32_t stack_bytes, int core, int prio_up);
void plat_thread_join(plat_thread_t t);
plat_sem_t plat_sem_create(uint32_t initial);
void plat_sem_wait(plat_sem_t s);
void plat_sem_post(plat_sem_t s);
void plat_sleep_us(uint32_t us);
/* Task 6.17: the core the calling thread runs on right now (3DS svcGetProcessorID, Linux sched_getcpu); optional (weak in bkq.c), for the backend thread's log lines. */
int plat_cpu_core(void);
/* Task 8.6 (bounded shutdown): the HAL's shutdown waits use these; both optional (weak in the HAL: absent = the plain wait).
 *   plat_sem_wait_ms: 0 = acquired, -1 = not acquired within ms.
 *   plat_thread_join_ms: 0 = the thread ended and its resources are freed, -1 = still running after ms (the handle stays valid, nothing is freed). */
int plat_sem_wait_ms(plat_sem_t s, uint32_t ms);
int plat_thread_join_ms(plat_thread_t t, uint32_t ms);

/* ---- Additions by task 7.2 (movies) ----
 * Optional: a platform that cannot play movies does not define it (the HAL declares it weak) and every movie completes at once.
 *   name: file stem of the movie the game asked for ("SCN0010", from "cdrom0:\MOVIE\SCN0010.PSS;1").
 *   flags bit 0: the player may skip it on the pad's START (the game's own rule: not for the logo movie). The platform applies the
 *     game's other skip condition itself (START held and at least 31 frames shown).
 *   volume_q8: 256 = full; the game's movie volume rate times the BGM volume option.
 * Blocks until the movie has ended or was skipped. The game's tick counter does not advance meanwhile (plat_vsync is not called).
 * Returns non-zero if the movie was handled (played, skipped or aborted); 0 = not played (disabled, file missing, decoder failed;
 * the platform has logged why): the HAL then completes it at once. */
int32_t plat_movie_play(const char *name, uint32_t flags, uint32_t volume_q8);

#endif
