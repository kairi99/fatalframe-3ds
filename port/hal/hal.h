/* HAL-internal declarations shared by the HAL core files (task 1.3):
 * boot.c, kernel.c, sif.c, fileio_cdvd.c, stubs_weak.c.
 * Other HAL files (gfx_capture.c, pad.c, mc.c ...) may include this for HAL_UNIMPL
 * and the hooks below. */
#ifndef PORT_HAL_H
#define PORT_HAL_H

#include "../platform/platform.h"

/* ---- logging / unimplemented ---- */

/* Logs "HAL_UNIMPL: <function>" once per call site. Rule 2 of the HAL contract: follow it
 * with either a documented benign return value or plat_fatal(). */
#define HAL_UNIMPL() \
    do { static int hal_once_; if (!hal_once_) { hal_once_ = 1; plat_log("HAL_UNIMPL: %s\n", __func__); } } while (0)

/* Every HAL-implemented SDK entry point calls HAL_CALL() first; with HAL_SDK_LOG=1 in the
 * environment each call is printed in order ("sdk: name"), otherwise it costs one branch. */
void hal_sdk_log(const char *name);
#define HAL_CALL() hal_sdk_log(__func__)

/* ---- boot / exit ---- */
void hal_boot(void);          /* boot.c: replaces crt0, calls game_main(); driver's main calls this */
void hal_vu1_progs_load(void); /* vu1_progs.c: load the VU1 upload chains from SLUS_203.88 */
void hal_exit(int code);      /* exits the process; plat_shutdown() runs from atexit */

/* ---- time ---- */

/* One vertical blank. THE clock of the port: advances plat_vsync(), the IOP model, runs the
 * sceGsSyncVCallback handler (honouring DIntr/EIntr), and exits when plat_should_quit().
 * sceGsSyncV (graphics task) must call it exactly once per call and return the field parity.
 * Until then stubs_weak.c provides a weak sceGsSyncV that does exactly that. */
void hal_vblank_tick(void);
uint32_t hal_vblank_count(void);          /* number of ticks so far */

/* sceGsSyncVCallback backend: installs the vblank handler, returns the previous one. */
void *hal_vblank_set_handler(void *func);

/* Raise a DMAC interrupt for channel `ch` (DMAC_GIF = 2 ...): runs handlers added with
 * AddDmacHandler if the channel is enabled (EnableDmac) and interrupts are enabled.
 * The graphics task calls this when its emulated DMA transfer on `ch` completes. */
void hal_dmac_raise(int ch);

/* ---- threads (kernel.c) ---- */
void hal_kernel_init(void);

/* ---- IOP / SIF (sif.c) ---- */
void hal_sif_init(void);
/* one IOP "timer step", called from hal_vblank_tick */
void hal_iop_tick(void);
void hal_sif_deliver_all(void);   /* deliver replies of in-flight async RPCs */
void hal_sif_report(void);        /* log the sound-RPC commands seen (called at exit) */
/* IOP RAM model: true if [p, p+len) lies inside the fake IOP heap */
int hal_iop_ptr_ok(const void *p, uint32_t len);
/* is [p, p+len) inside EE RAM / far block / scratchpad (valid SIF DMA / load target)? */
int hal_ee_ptr_ok(const void *p, uint32_t len);

/* ---- CD / file I/O (fileio_cdvd.c) ---- */
void hal_cd_init(void);
/* The disc is a directory, so LSNs are virtual: each file gets a fixed slot of 0x200000 sectors
 * (4 GiB) from LSN 0x4000, in order of first lookup. Name syntax as sceCdSearchFile accepts:
 * "\IMG_BD.BIN;1", "\MOVIE\SCN0010.PSS;1", optional "cdrom0:" prefix. Returns 1 if found. */
int hal_cd_search(const char *name, uint32_t *lsn, uint32_t *size_bytes);
/* read `nsec` 2048-byte sectors starting at virtual LSN into dst (zero-padded past EOF);
 * returns bytes produced (clipped at EOF, so <= nsec*2048) or <0 on a bad LSN */
int32_t hal_cd_read(uint32_t lsn, uint32_t nsec, void *dst);
/* entry `file_no` of the IMG_HD.BIN table ({start sector, byte size} pairs, 8 bytes each);
 * returns 0 on success, -1 if out of range */
int hal_img_entry(uint32_t file_no, uint32_t *start_sector, uint32_t *size);
/* exactly `len` bytes starting at virtual LSN (no write past dst+len); returns bytes (short at EOF) or <0 */
int32_t hal_cd_read_bytes(uint32_t lsn, uint32_t len, void *dst);
/* load file `file_no` from IMG_BD.BIN into dst; returns bytes or <0 */
int32_t hal_img_load(uint32_t file_no, void *dst);

/* ---- sound (task 5.1: sound_iop.c, sound_libsd.c, spu2.c) ---- */
/* Advance the sound system by `frames` sample frames at 48 kHz (IOP module stepped every 200 frames, SPU2 mixed),
 * writing interleaved stereo int16. Called with 800 frames per tick by hal_iop_tick, or by a platform audio thread. */
void hal_audio_render(int16_t *stereo, uint32_t frames);
const char *hal_mixcore_report(void);       /* task 6.36: one line (worker mix time, wait at join), "" when mixcore is off */
const char *hal_asnd_report(void);          /* task 6.75: one line, "" when asnd never ran */
void hal_audio_set_external_pull(int on);   /* 1: the platform pulls; hal_iop_tick no longer renders */
int hal_audio_log_on(void);                 /* HAL_AUDIO_LOG=1: log sound commands, key-ons, per-100-tick cost */
/* Task 2.1b: HAL_AUDIO_RENDER=0 (3DS: audio=off) skips sample generation; the IOP module and the SPU2 bookkeeping still run. */
void hal_audio_set_render(int on);
void hal_audio_hash_tick(const int16_t *stereo, uint32_t frames, uint32_t tick);   /* audio_hash.c: per-tick hash file, if the platform asks */
extern uint64_t hal_prof_audio_us;          /* wall us inside the IOP module + mixer (hal_sound_tick, hal_sound_rpc), cumulative */
extern int hal_prof_audio_depth;            /* >0 while inside the above: platforms use it to attribute nested disc reads */
/* Task 6.75 (asnd=1): the sound side runs on its own thread. Lock = recursive, a no-op when asnd is off. */
void hal_snd_lock(void);
void hal_snd_unlock(void);
/* task 6.78: lock with a call-site id, for the per-site hold statistics (sound_iop.c g_gh_name) */
const char *hal_sif_cmd_name(int n);
void hal_snd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* task 6.79 */   /* task 6.79 */
enum { HAL_SL_OTHER, HAL_SL_INITHEAP, HAL_SL_ALLOC, HAL_SL_FREE, HAL_SL_SETDMA, HAL_SL_RENDER, HAL_SL_RESET, HAL_SL_RPC, HAL_SL_REPORT, HAL_SL_JOINFLUSH, HAL_SL_TICKFLUSH,
       HAL_SL_PARTS, HAL_SL_RPC_DQ = HAL_SL_PARTS, HAL_SL_RPC_MOD, HAL_SL_SETDMA_COPY, HAL_SL_DRAIN, HAL_SL_RDWAIT, HAL_SL_N };
void hal_snd_drain(void);
void hal_snd_prep_drain(void);
void hal_snd_lock_at(int site);
void hal_snd_hold_part(int site, uint64_t us);
void hal_cd_lock_enable(void);              /* fileio_cdvd.c: serialise the HAL's disc reads (asnd) */
void hal_cd_audio_counts(uint64_t *wait_us, uint64_t *read_us, uint64_t *wait_max, uint64_t *read_max);   /* task 6.77: audio thread's disc-lock wait / own read time (sum, max) */
void hal_cd_game_counts(uint32_t *n, uint32_t *maxlen, uint64_t *bytes);                                  /* task 6.77: game-thread disc reads (count, largest, bytes) while asnd is on */
int hal_snd_on_audio_thread(void);        /* 1 on the audio thread: never gt_enter / drain the render queue / write game memory there */
int hal_snd_defer_dma(void *dst, const void *src, uint32_t n);   /* audio thread only: queue an IOP-to-EE copy for the game thread (returns 1 if queued) */
void *hal_iop_alloc(uint32_t size);         /* sif.c: IOP heap */
int hal_iop_free(void *p);

/* Task 6.11: before the HAL writes into game memory on its own (disc and memory card reads), the render thread finishes everything handed over so far: it may still read
 * a texture upload in place (gfx_rthread.inc, the copy rule). No-op without a render thread and in test programs that do not link the gfx stream. */
extern void gfxq_drain(void) __attribute__((weak));
#define HAL_DRAIN_GFX() do { if (gfxq_drain) gfxq_drain(); } while (0)

#endif
