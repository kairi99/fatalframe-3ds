/* sceCd* (libcdvd), fileio (sceOpen/sceRead/sceLseek/sceClose/sceWrite/sceFsReset) and the
 * disc-file table, over plat_disc_*. Task 1.3.
 *
 * What the game really opens (grep of src/, EE side):
 *   - sceCdSearchFile "\IMG_HD.BIN;1" / "\IMG_BD.BIN;1": only the IOP model (sif.c), to
 *     load the file table into EE RAM and to read game files by LSN.
 *   - sceCdSearchFile "\MOVIE\SCNxxxx.PSS;1" (movie.c:1975) then sceCdStStart/StRead:
 *     movie streaming by LSN. Also sceCdDiskReady(0) once, before the first one.
 *   - sceOpen("cdrom0:..."): same names, via the generic fileio path (movie.c:1990) for
 *     non-CD devices only; the game never opens a cdrom0: file with sceOpen in the US build.
 *   - sceOpen("host0:../bin/data/..."): debug / tool builds only (backup.c, camera.c,
 *     scn_test.c, leditor.c, gra3d.c model loaders). There is no host on this port:
 *     they fail with -1 and log once.
 *   - memory card paths are libmc (mc.c, another task), not here.
 * Semantics checked against the call sites only (no original SDK binary here); sceCdDiskReady
 * returns SCECdComplete (2) as the IOP code expects (iopcdvd.c: `sceCdDiskReady(1) == 2`). */
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>

#include "typedefs.h"
#include "sce/libcdvd.h"
#include "sce/sifdev.h"
#include "hal.h"

#define SECTOR 2048u
#define LSN_BASE 0x4000u
#define LSN_SLOT 0x200000u
#define MAX_FILES 64

typedef struct {
    char path[96];
    int32_t h;
    uint64_t size;
} cdfile_t;

static cdfile_t g_files[MAX_FILES];
static int g_nfiles;

/* Task 6.75: with asnd=1 the IOP module's sceCdRead (audio thread) and the game thread's own loads share the disc handles and the platform's read cursor
 * (3DS: one lseek position per handle): every plat_disc_read of this file takes this lock (own lock, not the sound lock: a 200 KB game-thread read must
 * not stop the mixer). Lock order: sound lock, then this one. The audio thread never touches game memory here: its destinations are IOP RAM
 * (hal_cd_read skips the render-queue drain for it and checks that). NULL = asnd off. */
static plat_sem_t g_cdl;
/* Task 6.77: a game-thread read is cut into chunks of g_cd_chunk bytes with the disc lock released between them, and the game thread steps aside while the audio thread waits
 * for the lock, so a sound-stream read waits for at most one chunk instead of a whole load (a room load is several MB: 230 ms audio ticks in the p4 log). ZERO_CD_CHUNK=<bytes>
 * overrides (0 = one read as before; test knob). 128 KB is about 14 ms at the 9-10 MB/s the console's SD card gives (bench.log: 200 KB reads 10.2 MB/s, 32 KB 6.6 MB/s). */
static uint32_t g_cd_chunk = 131072u;
static int g_cd_await;                                        /* audio threads waiting for the disc lock */
static uint64_t g_cd_aw_us, g_cd_ar_us, g_cd_aw_max, g_cd_ar_max;   /* audio thread only: disc-lock wait, own read time; sum and max */
static uint32_t g_cd_g_n, g_cd_g_max;                          /* game thread: reads and the largest one (the game thread is the only writer) */
static uint64_t g_cd_g_bytes;
void hal_cd_game_counts(uint32_t *n, uint32_t *maxlen, uint64_t *bytes) { *n = g_cd_g_n; *maxlen = g_cd_g_max; *bytes = g_cd_g_bytes; }
void hal_cd_lock_enable(void)
{
    const char *e = getenv("ZERO_CD_CHUNK");
    if (e && *e) g_cd_chunk = (uint32_t)strtoul(e, NULL, 0);
    if (!g_cdl) g_cdl = plat_sem_create(1);
}
void hal_cd_audio_counts(uint64_t *wait_us, uint64_t *read_us, uint64_t *wait_max, uint64_t *read_max)
{
    *wait_us = g_cd_aw_us; *read_us = g_cd_ar_us; *wait_max = g_cd_aw_max; *read_max = g_cd_ar_max;
}
static int32_t cd_pread(int32_t h, uint64_t off, void *dst, uint32_t len)
{
    int32_t r;
    uint32_t done = 0;
    if (!g_cdl) return plat_disc_read(h, off, dst, len);
    if (hal_snd_on_audio_thread()) {
        uint64_t t0 = plat_time_us(), t1, t2;
        __atomic_add_fetch(&g_cd_await, 1, __ATOMIC_SEQ_CST);
        plat_sem_wait(g_cdl);
        __atomic_sub_fetch(&g_cd_await, 1, __ATOMIC_SEQ_CST);
        t1 = plat_time_us();
        r = plat_disc_read(h, off, dst, len);
        plat_sem_post(g_cdl);
        t2 = plat_time_us();
        g_cd_aw_us += t1 - t0; g_cd_ar_us += t2 - t1;
        if (t1 - t0 > g_cd_aw_max) g_cd_aw_max = t1 - t0;
        if (t2 - t1 > g_cd_ar_max) g_cd_ar_max = t2 - t1;
        return r;
    }
    g_cd_g_n++; g_cd_g_bytes += len;
    if (len > g_cd_g_max) g_cd_g_max = len;
    for (;;) {
        uint32_t n = len - done;
        int spin;
        if (g_cd_chunk && n > g_cd_chunk) n = g_cd_chunk;
        plat_sem_wait(g_cdl);
        r = plat_disc_read(h, off + done, (char *)dst + done, n);
        plat_sem_post(g_cdl);
        if (r < 0) return r;
        done += (uint32_t)r;
        if ((uint32_t)r < n || done >= len) return (int32_t)done;
        /* semaphores are not fair: let a waiting audio thread take the lock before the next chunk (bounded: 5 ms) */
        for (spin = 0; spin < 50 && __atomic_load_n(&g_cd_await, __ATOMIC_SEQ_CST) > 0; spin++) plat_sleep_us(100);
    }
}

void hal_cd_init(void) {}

/* "cdrom0:\MOVIE\X.PSS;1" -> "MOVIE/X.PSS" */
static int norm_path(char *out, uint32_t n, const char *in)
{
    uint32_t o = 0;
    if (!strncmp(in, "cdrom0:", 7)) in += 7;
    while (*in == '\\' || *in == '/') in++;
    for (; *in && *in != ';'; in++) {
        if (o + 1 >= n) return -1;
        out[o++] = (*in == '\\') ? '/' : *in;
    }
    out[o] = 0;
    return o ? 0 : -1;
}

static cdfile_t *slot_for(const char *path, int *idx)
{
    int i;
    for (i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i].path, path)) { *idx = i; return &g_files[i]; }
    if (g_nfiles >= MAX_FILES) plat_fatal("hal: too many distinct disc files");
    {
        int32_t h = plat_disc_open(path);
        if (h < 0) return NULL;
        strcpy(g_files[g_nfiles].path, path);
        g_files[g_nfiles].h = h;
        g_files[g_nfiles].size = (uint64_t)plat_disc_size(h);
        *idx = g_nfiles;
        return &g_files[g_nfiles++];
    }
}

int hal_cd_search(const char *name, uint32_t *lsn, uint32_t *size)
{
    char p[96];
    int idx;
    cdfile_t *f;
    if (norm_path(p, sizeof p, name)) return 0;
    f = slot_for(p, &idx);
    if (!f) return 0;
    *lsn = LSN_BASE + (uint32_t)idx * LSN_SLOT;
    *size = (uint32_t)f->size;
    return 1;
}

int32_t hal_cd_read(uint32_t lsn, uint32_t nsec, void *dst)
{
    uint32_t idx, sec;
    uint64_t off, want, avail;
    int32_t got;
    cdfile_t *f;
    if (hal_snd_on_audio_thread()) { if (!hal_iop_ptr_ok(dst, nsec * SECTOR)) plat_fatal("asnd: sceCdRead from the audio thread into %p (not IOP RAM)", dst); }
    else HAL_DRAIN_GFX();
    if (lsn < LSN_BASE) return -1;
    idx = (lsn - LSN_BASE) / LSN_SLOT;
    sec = (lsn - LSN_BASE) % LSN_SLOT;
    if (idx >= (uint32_t)g_nfiles) return -1;
    f = &g_files[idx];
    off = (uint64_t)sec * SECTOR;
    want = (uint64_t)nsec * SECTOR;
    avail = off < f->size ? f->size - off : 0;
    if (avail > want) avail = want;
    got = avail ? cd_pread(f->h, off, dst, (uint32_t)avail) : 0;
    if (got < 0) got = 0;
    if ((uint64_t)got < want) memset((char *)dst + got, 0, (size_t)(want - (uint64_t)got));   /* past the file end: zeros, as the drive's last sector */
    if ((uint64_t)got < avail) { plat_log("hal: short disc read, file %u lsn %u: %u of %u bytes\n", (unsigned)idx, (unsigned)lsn, (unsigned)got, (unsigned)avail); return -1; }   /* SD error inside the file */
    return got;
}

static uint32_t g_img_hd[0x4000]; /* 64 KB: the shipped table is 14.8 KB */
static int g_img_hd_n = -1;

static int img_hd_load(void)
{
    uint32_t lsn, size;
    if (g_img_hd_n >= 0) return g_img_hd_n;
    g_img_hd_n = 0;
    if (!hal_cd_search("\\IMG_HD.BIN;1", &lsn, &size)) return 0;
    if (size > sizeof g_img_hd) plat_fatal("hal: IMG_HD.BIN larger than %u bytes", (unsigned)sizeof g_img_hd);
    {
        int idx;
        cdfile_t *f = slot_for("IMG_HD.BIN", &idx);
        if (cd_pread(f->h, 0, g_img_hd, size) != (int32_t)size) plat_fatal("hal: short read of IMG_HD.BIN");
    }
    g_img_hd_n = (int)(size / 8);
    return g_img_hd_n;
}

int hal_img_entry(uint32_t file_no, uint32_t *start, uint32_t *size)
{
    if ((int)file_no >= img_hd_load()) return -1;
    *start = g_img_hd[file_no * 2];
    *size = g_img_hd[file_no * 2 + 1];
    return 0;
}

/* exactly `len` bytes starting at LSN (whole sectors straight into dst, partial tail via a bounce buffer) */
int32_t hal_cd_read_bytes(uint32_t lsn, uint32_t len, void *dst)
{
    uint32_t sec = len / SECTOR, n = len - sec * SECTOR, done = 0;
    if (sec) {
        int32_t g = hal_cd_read(lsn, sec, dst);
        if (g < 0) return -1;
        done = (uint32_t)g;
        if (done < sec * SECTOR) return (int32_t)done; /* EOF */
    }
    if (n) {
        unsigned char tmp[SECTOR];
        int32_t g = hal_cd_read(lsn + sec, 1, tmp);
        if (g < 0) return -1;
        if ((uint32_t)g < n) n = (uint32_t)g;
        memcpy((char *)dst + done, tmp, n);
        done += n;
    }
    return (int32_t)done;
}

int32_t hal_img_load(uint32_t file_no, void *dst)
{
    uint32_t start, size, lsn, bd_size;
    if (hal_img_entry(file_no, &start, &size)) return -1;
    if (!hal_cd_search("\\IMG_BD.BIN;1", &lsn, &bd_size)) return -1;
    return hal_cd_read_bytes(lsn + start, size, dst);
}

/* ------------------------------------------------------------------ libcdvd */

int sceCdInit(int init_mode)
{
    HAL_CALL();
    return 1;
}

int sceCdMmode(int media)
{
    HAL_CALL();
    return 1;
}

int sceCdDiskReady(int mode)
{
    HAL_CALL();
    return 2; /* SCECdComplete */
}

/* Fixed 2004-01-01 00:00:00 (BCD, stat 0): game logic must not see the host clock. */
int sceCdReadClock(sceCdCLOCK *rtc)
{
    HAL_CALL();
    memset(rtc, 0, sizeof *rtc);
    rtc->day = 0x01;
    rtc->month = 0x01;
    rtc->year = 0x04;
    return 1;
}

int sceCdSearchFile(sceCdlFILE *fp, const char *name)
{
    uint32_t lsn, size;
    char p[96];
    HAL_CALL();
    if (!hal_cd_search(name, &lsn, &size)) return 0;
    memset(fp, 0, sizeof *fp);
    fp->lsn = lsn;
    fp->size = size;
    if (!norm_path(p, sizeof p, name)) {
        const char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        memcpy(fp->name, base, strnlen(base, sizeof fp->name - 1));
    }
    return 1;
}

/* streaming: one stream at a time (movie.c), blocking reads from the LSN cursor */
static uint32_t g_st_lsn;
static int g_st_on;

int sceCdStInit(u_int bufmax, u_int bankmax, u_int iop_bufaddr)
{
    HAL_CALL();
    return 1;
}

int sceCdStStart(u_int lbn, sceCdRMode *mode)
{
    HAL_CALL();
    g_st_lsn = lbn;
    g_st_on = 1;
    return 1;
}

int sceCdStRead(u_int size, u_int *buf, u_int mode, u_int *err)
{
    int32_t got;
    HAL_CALL();
    if (err) *err = 0;
    if (!g_st_on) return 0;
    if (!hal_ee_ptr_ok(buf, size * SECTOR)) plat_fatal("sceCdStRead: destination %p (%u sectors) outside EE memory", (void *)buf, size);
    got = hal_cd_read(g_st_lsn, size, buf);
    if (got <= 0) return 0;
    g_st_lsn += size;
    return (int)((got + SECTOR - 1) / SECTOR);
}

int sceCdStStop()
{
    HAL_CALL();
    g_st_on = 0;
    return 1;
}

/* ------------------------------------------------------------------ fileio */

#define MAX_FD 16
static struct { int used; int32_t h; int64_t pos, size; } g_fd[MAX_FD];

static int host_unsupported(const char *what, const char *path)
{
    static int logged;
    if (!logged) { logged = 1; plat_log("fileio: %s(\"%s\") on a non-cdrom device: no host on this port, failing (logged once)\n", what, path); }
    return -1;
}

int sceOpen(const char *filename, int flag, ...)
{
    char p[96];
    int i;
    HAL_CALL();
    if (strncmp(filename, "cdrom0:", 7)) return host_unsupported("sceOpen", filename);
    if (flag & (SCE_WRONLY | SCE_CREAT | SCE_TRUNC)) return host_unsupported("sceOpen(write)", filename);
    if (norm_path(p, sizeof p, filename)) return -1;
    for (i = 0; i < MAX_FD; i++) {
        if (!g_fd[i].used) {
            int32_t h = plat_disc_open(p);
            if (h < 0) return -1;
            g_fd[i].used = 1; g_fd[i].h = h; g_fd[i].pos = 0; g_fd[i].size = plat_disc_size(h);
            return i + 3;
        }
    }
    return -1;
}

static int fd_ok(int fd) { return fd >= 3 && fd < 3 + MAX_FD && g_fd[fd - 3].used; }

int sceClose(int fd)
{
    HAL_CALL();
    if (!fd_ok(fd)) return -1;
    plat_disc_close(g_fd[fd - 3].h);
    g_fd[fd - 3].used = 0;
    return 0;
}

int sceRead(int fd, void *buf, int nbyte)
{
    int64_t n;
    int32_t got;
    HAL_CALL();
    if (!fd_ok(fd) || nbyte < 0) return -1;
    n = g_fd[fd - 3].size - g_fd[fd - 3].pos;
    if (n > nbyte) n = nbyte;
    if (n <= 0) return 0;
    if (!hal_ee_ptr_ok(buf, (uint32_t)n)) plat_fatal("sceRead: destination %p outside EE memory", buf);
    HAL_DRAIN_GFX();
    got = cd_pread(g_fd[fd - 3].h, (uint64_t)g_fd[fd - 3].pos, buf, (uint32_t)n);
    if (got < 0) return -1;
    g_fd[fd - 3].pos += got;
    return got;
}

int sceWrite(int fd, const void *buf, int nbyte)
{
    HAL_CALL();
    return host_unsupported("sceWrite", "<fd>");
}

int sceLseek(int fd, int offset, int where)
{
    int64_t np;
    HAL_CALL();
    if (!fd_ok(fd)) return -1;
    switch (where) {
    case SCE_SEEK_SET: np = offset; break;
    case SCE_SEEK_CUR: np = g_fd[fd - 3].pos + offset; break;
    case SCE_SEEK_END: np = g_fd[fd - 3].size + offset; break;
    default: return -1;
    }
    if (np < 0) return -1;
    g_fd[fd - 3].pos = np;
    return (int)np;
}

int sceFsReset()
{
    HAL_CALL();
    return 0;
}

/* Test only (task 6.77): ZERO_CD_GAMEREAD=<KB> makes the game thread read that much of IMG_BD.BIN every 300 ticks (a room load's disc traffic), to measure what the audio thread waits for. */
void hal_cd_test_gameread(uint32_t tick)
{
    static uint32_t kb = 0xffffffffu;
    static void *buf;
    uint32_t lsn, size;
    if (kb == 0xffffffffu) { const char *e = getenv("ZERO_CD_GAMEREAD"); kb = e ? (uint32_t)atoi(e) : 0; }
    if (!kb || tick % 300u != 299u || !hal_cd_search("\\IMG_BD.BIN;1", &lsn, &size)) return;
    if (!buf) buf = malloc((size_t)kb * 1024u);
    if (buf && hal_cd_read(lsn + (tick / 300u % 8u) * 4096u, (kb * 1024u + SECTOR - 1) / SECTOR, buf) < 0) plat_log("cd test: game read failed\n");
}
