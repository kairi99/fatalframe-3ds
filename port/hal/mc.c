/* libmc over plat_save_* (task 1.5), with the asynchronous model of the real library.
 *
 * Covers the 11 sceMc* functions the game calls (src/mc/mc_acs.c, system.c).
 *
 * How verified
 *  - EE library machine code in SLUS_203.88 (symbol_addrs.txt addresses):
 *      every request function: PollSema fails (an earlier request not yet reported by
 *      sceMcSync) -> -200; library not initialised -> -100; empty name -> -210; else the
 *      RPC is sent and 0 is returned. The semaphore is released only by sceMcSync when it
 *      reports "finished". (sceMcOpen 0x22ec30, sceMcGetInfo 0x22f408.)
 *      sceMcSync 0x22f2d0: no request pending -> -1 (cmd untouched); mode 0 waits for the
 *      request; *cmd is written whenever a request is pending, *result only when finished;
 *      finished -> 1 and the request is forgotten (the next call returns -1); running -> 0.
 *      sceMcGetInfo outputs (type, free, format) are written when the request finishes.
 *  - Game callers (mcSyncNB / mcSyncErrWork): command numbers in the sync output are
 *      1 GetInfo, 2 Open, 3 Close, 5 Read, 6 Write, 11 Mkdir, 13 GetDir, 15 Delete,
 *      16 Format; result codes -2 unformatted, -3 device full, -4 no entry (GetDir: path
 *      missing), -5 permission denied, -6 not empty, -7 handle limit. GetInfo type 2 = PS2
 *      card, format 1 = formatted; "no card" is type 0 (the game itself maps result 0 with
 *      type != 2 to its marker -11). The free value is in 1 KB clusters (game compares it
 *      with 0x6fd). Open flags: 1 RDONLY, 2 WRONLY, 3 RDWR, 0x200 CREAT, 0x400 TRUNC.
 *  - NOT verified from the binary (the IOP modules mcman/mcserv were not disassembled):
 *      first GetInfo after sceMcInit returning -1 (changed card); -1 for every request on
 *      an empty port; -5 for mkdir on an existing directory; the exact free-space base
 *      (8094 clusters: PCSX2's default card geometry, alloc 41..8135, one of which is the
 *      root directory); "." size = entry count and ".." size = 0 in listings; fixed
 *      timestamps (determinism). None of these is read by the game beyond what is above.
 *
 * Storage (all through plat_save_*, names are flat):
 *   "mc0.index"      directory structure + per-entry metadata (format below)
 *   "mc0_<path>"     contents of the card file <path> ('/' replaced by '~', no leading '/')
 *   "mc0.s_<path>"   staging copy of a file open for writing; committed to "mc0_<path>" + index at sceMcClose
 *   "mc0.index.bad"  copy of an index that failed validation (kept before the next store replaces it)
 * File contents are stored verbatim, so a PCSX2 folder card / .psu export of the same
 * game directory holds the same bytes (see tools/saves/psu_import.py).
 * Index format (little endian): "FFMC" u32 version=1, u32 count, then count records of
 * 120 bytes: char path[96] (NUL padded, no leading '/'), u32 attr, u32 size,
 * u8 created[8], u8 modified[8] (sceMcStDateTime layout: Resv2,Sec,Min,Hour,Day,Month,
 * Year lo, Year hi). A missing index blob = freshly formatted empty card.
 *
 * Timing: a request finishes on the 2nd sceMcSync(1) poll after it was issued (format:
 * 30th); sceMcSync(0) completes it at once. No clock involved. Effects (buffer fills,
 * outputs, blob writes) happen at completion, like on the IOP. Only port 0 slot 0 has a
 * card; port 1 is empty.
 */
#include <stddef.h>
#include <string.h>
#include "sce/libmc.h"
#include "platform.h"
#include "hal.h"

/* not <stdlib.h>: with the game flags glibc/newlib <sys/types.h> clashes with the EE u_long in port_types.h */
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);

#define MC_ALLOC_CLUSTERS 8094
#define MC_MAXREC   256
#define MC_PATHLEN  96
#define MC_NAMELEN  31
#define MC_MAXFD    3
#define MC_NAMEBUF  1024

#define ATTR_DIR  0x8427
#define ATTR_FILE 0x8497

#define O_RD    1
#define O_WR    2
#define O_CREAT 0x200
#define O_TRUNC 0x400

enum { CMD_INFO = 1, CMD_OPEN = 2, CMD_CLOSE = 3, CMD_READ = 5, CMD_WRITE = 6,
       CMD_MKDIR = 11, CMD_GETDIR = 13, CMD_DELETE = 15, CMD_FORMAT = 16 };
enum { ST_IDLE, ST_RUN, ST_DONE };

typedef struct {
    char path[MC_PATHLEN];
    unsigned attr, size;
    unsigned char ctime[8], mtime[8];
} rec_t;

typedef struct {
    int used, rd, wr;
    char path[MC_PATHLEN];
    unsigned char *buf;
    unsigned cap, pos;
    int dirty;
} fd_t;

typedef struct {
    int state, cmd, polls, need, result;
    int port, slot, fd, size, maxent;
    unsigned mode;
    char name[MC_NAMEBUF];
    const void *wbuf;
    void *rbuf;
    int *ptype, *pfree, *pformat;
    sceMcTblGetDir *table;
} op_t;

static rec_t g_rec[MC_MAXREC];
static int g_nrec, g_loaded, g_inited;
static int g_changed[2];
static int g_dirpos[2];
static fd_t g_fd[MC_MAXFD];
static op_t g_op;

static const unsigned char k_time[8] = {0, 0, 0, 0, 1, 1, 0xd4, 0x07}; /* 2004-01-01 00:00:00 */

/* ---------- index persistence ---------- */

static void put32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}
static unsigned get32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
}

#define REC_BYTES 120
#define IDX_MAX (12 + MC_MAXREC * REC_BYTES)

/* the next mc_store() overwrites a bad index: keep a copy first (an earlier .bad is not replaced) */
static void keep_bad(const unsigned char *buf, int n)
{
    unsigned char one;
    if (plat_save_read("mc0.index.bad", &one, 1) >= 0)
        return;
    plat_log("mc: bad index kept as mc0.index.bad: %s\n", plat_save_write("mc0.index.bad", buf, (uint32_t)n) < 0 ? "FAILED" : "ok");
}

static void mc_load(void)
{
    static unsigned char buf[IDX_MAX];
    int n, i;
    unsigned cnt;

    if (g_loaded)
        return;
    g_loaded = 1;
    g_nrec = 0;
    n = plat_save_read("mc0.index", buf, sizeof buf);
    if (n < 0)
        return; /* no index: empty formatted card */
    if (n < 12 || memcmp(buf, "FFMC", 4) != 0 || get32(buf + 4) != 1) {
        plat_log("mc: mc0.index is not a valid index, card treated as empty\n");
        keep_bad(buf, n);
        return;
    }
    cnt = get32(buf + 8);
    if (cnt > MC_MAXREC || (unsigned)n < 12 + cnt * REC_BYTES) {
        plat_log("mc: mc0.index truncated, card treated as empty\n");
        keep_bad(buf, n);
        return;
    }
    for (i = 0; i < (int)cnt; i++) {
        const unsigned char *r = buf + 12 + i * REC_BYTES;
        memcpy(g_rec[i].path, r, MC_PATHLEN);
        g_rec[i].path[MC_PATHLEN - 1] = 0;
        g_rec[i].attr = get32(r + 96);
        g_rec[i].size = get32(r + 100);
        memcpy(g_rec[i].ctime, r + 104, 8);
        memcpy(g_rec[i].mtime, r + 112, 8);
    }
    g_nrec = (int)cnt;
}

static int mc_store(void)
{
    static unsigned char buf[IDX_MAX];
    int i;

    memset(buf, 0, sizeof buf);
    memcpy(buf, "FFMC", 4);
    put32(buf + 4, 1);
    put32(buf + 8, (unsigned)g_nrec);
    for (i = 0; i < g_nrec; i++) {
        unsigned char *r = buf + 12 + i * REC_BYTES;
        memcpy(r, g_rec[i].path, MC_PATHLEN);
        put32(r + 96, g_rec[i].attr);
        put32(r + 100, g_rec[i].size);
        memcpy(r + 104, g_rec[i].ctime, 8);
        memcpy(r + 112, g_rec[i].mtime, 8);
    }
    return plat_save_write("mc0.index", buf, 12 + g_nrec * REC_BYTES) < 0 ? -1 : 0;
}

static void blob_name(const char *path, char *out, size_t n)
{
    size_t i = 4;
    memcpy(out, "mc0_", 4);
    for (; *path && i + 1 < n; path++)
        out[i++] = *path == '/' ? '~' : *path;
    out[i] = 0;
}

/* staging key of an open-for-write file: "mc0.s_<path>", never a blob_name result (those start "mc0_") */
static void stage_name(const char *path, char *out, size_t n)
{
    blob_name(path, out, n - 2); /* "mc0_<path>" -> "mc0.s_<path>" */
    memmove(out + 5, out + 3, strlen(out + 3) + 1);
    out[3] = '.';
    out[4] = 's';
}

/* ---------- path and directory model ---------- */

/* Normalise to "a/b" form without leading or trailing '/'. Returns -1 for a bad name. */
static int norm_path(const char *in, char *out)
{
    size_t n = 0, comp = 0;

    while (*in == '/')
        in++;
    for (; *in; in++) {
        if (*in == '/') {
            if (comp == 0 || n + 1 >= MC_PATHLEN)
                return -1; /* empty component */
            out[n++] = '/';
            comp = 0;
            continue;
        }
        if (++comp > MC_NAMELEN || n + 1 >= MC_PATHLEN)
            return -1;
        out[n++] = *in;
    }
    if (n && out[n - 1] == '/')
        n--;
    out[n] = 0;
    return 0;
}

static int rec_find(const char *path)
{
    int i;
    for (i = 0; i < g_nrec; i++)
        if (strcmp(g_rec[i].path, path) == 0)
            return i;
    return -1;
}

static int dir_exists(const char *path)
{
    int i;
    if (!*path)
        return 1;
    i = rec_find(path);
    return i >= 0 && (g_rec[i].attr & 0x20);
}

/* parent path of rec path p into out; returns pointer to the leaf name */
static const char *split_parent(const char *p, char *parent)
{
    const char *slash = strrchr(p, '/');
    if (!slash) {
        parent[0] = 0;
        return p;
    }
    memcpy(parent, p, (size_t)(slash - p));
    parent[slash - p] = 0;
    return slash + 1;
}

static int is_child(const rec_t *r, const char *dir)
{
    char parent[MC_PATHLEN];
    split_parent(r->path, parent);
    return strcmp(parent, dir) == 0;
}

static int nchild(const char *dir)
{
    int i, n = 0;
    for (i = 0; i < g_nrec; i++)
        n += is_child(&g_rec[i], dir);
    return n;
}

/* Free clusters (1 KB): a directory holds 2 entries per cluster (. and .. count);
 * a file takes ceil(size/1024). The root directory is always present. */
static long mc_free(void)
{
    long used = (2 + nchild("") + 1) / 2;
    int i;
    for (i = 0; i < g_nrec; i++) {
        if (g_rec[i].attr & 0x20)
            used += (2 + nchild(g_rec[i].path) + 1) / 2;
        else
            used += (g_rec[i].size + 1023) / 1024;
    }
    return MC_ALLOC_CLUSTERS - used;
}

static int rec_add(const char *path, unsigned attr)
{
    rec_t *r;
    if (g_nrec >= MC_MAXREC)
        return -1;
    r = &g_rec[g_nrec];
    memset(r, 0, sizeof *r);
    strcpy(r->path, path);
    r->attr = attr;
    memcpy(r->ctime, k_time, 8);
    memcpy(r->mtime, k_time, 8);
    g_nrec++;
    if (mc_free() < 0) {
        g_nrec--;
        return -3;
    }
    return g_nrec - 1;
}

static void rec_remove(int i)
{
    memmove(&g_rec[i], &g_rec[i + 1], (size_t)(g_nrec - i - 1) * sizeof g_rec[0]);
    g_nrec--;
}

static int glob_match(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (p[1] == '*')
                p++;
            if (!p[1])
                return 1;
            for (; *s; s++)
                if (glob_match(p + 1, s))
                    return 1;
            return glob_match(p + 1, s);
        }
        if (!*s || (*p != '?' && *p != *s))
            return 0;
    }
    return !*s;
}

/* ---------- request execution (runs at completion) ---------- */

static int has_card(int port, int slot)
{
    return port == 0 && slot == 0;
}

static int ex_info(op_t *o)
{
    int r = 0;
    if (has_card(o->port, o->slot)) {
        mc_load();
        if (o->ptype) *o->ptype = 2;
        if (o->pformat) *o->pformat = 1;
        if (o->pfree) *o->pfree = (int)mc_free();
        if (g_changed[0]) { g_changed[0] = 0; r = -1; }
    } else {
        if (o->ptype) *o->ptype = 0;
        if (o->pformat) *o->pformat = 0;
        if (o->pfree) *o->pfree = 0;
    }
    return r;
}

static int ex_open(op_t *o)
{
    char path[MC_PATHLEN], parent[MC_PATHLEN];
    int i, fd, idx, trunc;
    fd_t *f;

    if (!has_card(o->port, o->slot)) return -1;
    mc_load();
    if (norm_path(o->name, path) < 0 || !*path) return -4;
    split_parent(path, parent);
    if (!dir_exists(parent)) return -4;
    for (fd = 0; fd < MC_MAXFD && g_fd[fd].used; fd++) {}
    if (fd == MC_MAXFD) return -7;
    idx = rec_find(path);
    if (idx < 0) {
        if (!(o->mode & O_CREAT)) return -4;
        idx = rec_add(path, ATTR_FILE);
        if (idx < 0) return idx == -3 ? -3 : -7;
        if (mc_store() < 0) return -5;
    } else if (g_rec[idx].attr & 0x20) {
        return -5;
    }
    for (i = 0; i < MC_MAXFD; i++)
        if (g_fd[i].used && strcmp(g_fd[i].path, path) == 0 && (o->mode & O_WR))
            return -5;
    f = &g_fd[fd];
    memset(f, 0, sizeof *f);
    trunc = (o->mode & O_TRUNC) && g_rec[idx].size;
    f->cap = !trunc && g_rec[idx].size ? g_rec[idx].size : 1;
    f->buf = (unsigned char *)(ALLOC_INJ("mc.file_buf") ? 0 : calloc(f->cap, 1));
    if (!f->buf) { ALLOC_FAIL("mc.file_buf", f->cap); return -7; }
    if (!trunc && g_rec[idx].size) {
        char key[MC_NAMEBUF];
        blob_name(path, key, sizeof key);
        if (plat_save_read(key, f->buf, g_rec[idx].size) < (int)g_rec[idx].size) {
            plat_log("mc: blob for %s missing or short\n", path);
            free(f->buf);
            memset(f, 0, sizeof *f);
            return -4;
        }
    }
    if (trunc) { g_rec[idx].size = 0; f->dirty = 1; } /* in memory only: the old blob and index stay until close */
    f->used = 1;
    f->rd = (o->mode & O_RD) != 0;
    f->wr = (o->mode & O_WR) != 0;
    strcpy(f->path, path);
    return fd;
}

static int ex_close(op_t *o)
{
    fd_t *f;
    int r = 0;
    if (o->fd < 0 || o->fd >= MC_MAXFD || !g_fd[o->fd].used) return -5;
    f = &g_fd[o->fd];
    if (f->dirty) {
        /* commit: final blob, then the index, then the staging copy goes */
        char key[MC_NAMEBUF], stg[MC_NAMEBUF];
        int idx = rec_find(f->path);
        blob_name(f->path, key, sizeof key);
        stage_name(f->path, stg, sizeof stg);
        if (idx >= 0)
            r = (plat_save_write(key, f->buf, g_rec[idx].size) < 0 || mc_store() < 0) ? -5 : 0;
        if (!r)
            plat_save_delete(stg);
    }
    free(f->buf);
    memset(f, 0, sizeof *f);
    return r;
}

static int ex_read(op_t *o)
{
    fd_t *f;
    int idx;
    unsigned n;
    if (o->fd < 0 || o->fd >= MC_MAXFD || !g_fd[o->fd].used || !g_fd[o->fd].rd) return -5;
    f = &g_fd[o->fd];
    idx = rec_find(f->path);
    if (idx < 0 || o->size < 0) return -4;
    n = f->pos >= g_rec[idx].size ? 0 : g_rec[idx].size - f->pos;
    if (n > (unsigned)o->size) n = (unsigned)o->size;
    if (n) { HAL_DRAIN_GFX(); memcpy(o->rbuf, f->buf + f->pos, n); }
    f->pos += n;
    return (int)n;
}

static int ex_write(op_t *o)
{
    fd_t *f;
    int idx;
    unsigned end, old;
    char key[MC_NAMEBUF];

    if (o->fd < 0 || o->fd >= MC_MAXFD || !g_fd[o->fd].used || !g_fd[o->fd].wr) return -5;
    f = &g_fd[o->fd];
    idx = rec_find(f->path);
    if (idx < 0 || o->size < 0) return -4;
    if (o->size == 0) return 0;
    end = f->pos + (unsigned)o->size;
    old = g_rec[idx].size;
    if (end > old) {
        g_rec[idx].size = end;
        if (mc_free() < 0) { g_rec[idx].size = old; return -3; }
    }
    if (end > f->cap) {
        unsigned char *nb = (unsigned char *)(ALLOC_INJ("mc.file_grow") ? 0 : realloc(f->buf, end));
        if (!nb) { ALLOC_FAIL("mc.file_grow", end); g_rec[idx].size = old; return -3; }
        memset(nb + f->cap, 0, end - f->cap);
        f->buf = nb;
        f->cap = end;
    }
    memcpy(f->buf + f->pos, o->wbuf, (size_t)o->size);
    f->pos = end;
    /* staged write-through: the data lands on the SD card per write, but the old blob and the index stay valid until sceMcClose;
     * a host dying before the close keeps the old save (the safer outcome) and leaves the staging file behind */
    stage_name(f->path, key, sizeof key);
    f->dirty = 1;
    if (plat_save_write(key, f->buf, g_rec[idx].size) < 0) return -5;
    return o->size;
}

static int ex_mkdir(op_t *o)
{
    char path[MC_PATHLEN], parent[MC_PATHLEN];
    int idx;
    if (!has_card(o->port, o->slot)) return -1;
    mc_load();
    if (norm_path(o->name, path) < 0 || !*path) return -4;
    split_parent(path, parent);
    if (!dir_exists(parent)) return -4;
    if (rec_find(path) >= 0) return -5;
    idx = rec_add(path, ATTR_DIR);
    if (idx < 0) return idx == -3 ? -3 : -7;
    return mc_store() < 0 ? -5 : 0;
}

static int ex_delete(op_t *o)
{
    char path[MC_PATHLEN], key[MC_NAMEBUF];
    int i, idx;
    if (!has_card(o->port, o->slot)) return -1;
    mc_load();
    if (norm_path(o->name, path) < 0 || !*path) return -4;
    idx = rec_find(path);
    if (idx < 0) return -4;
    for (i = 0; i < MC_MAXFD; i++)
        if (g_fd[i].used && strcmp(g_fd[i].path, path) == 0) return -5;
    if ((g_rec[idx].attr & 0x20) && nchild(path)) return -6;
    blob_name(path, key, sizeof key);
    i = !(g_rec[idx].attr & 0x20);
    rec_remove(idx);
    if (mc_store() < 0) return -5;
    if (i)
        plat_save_delete(key); /* index first: a cut in between leaves an orphan blob, not a dangling entry */
    return 0;
}

static int ex_format(op_t *o)
{
    int i, n;
    char key[MC_NAMEBUF];
    if (!has_card(o->port, o->slot)) return -1;
    mc_load();
    n = g_nrec;
    g_nrec = 0;
    if (mc_store() < 0) { g_nrec = n; return -5; }
    for (i = 0; i < n; i++) /* the records stay in g_rec: index first, then the blobs */
        if (!(g_rec[i].attr & 0x20)) {
            blob_name(g_rec[i].path, key, sizeof key);
            plat_save_delete(key);
        }
    return 0;
}

static void fill_entry(sceMcTblGetDir *e, const char *name, unsigned attr, unsigned size,
                       const unsigned char *ct, const unsigned char *mt)
{
    memset(e, 0, sizeof *e);
    memcpy(&e->_Create, ct, 8);
    memcpy(&e->_Modify, mt, 8);
    e->FileSizeByte = size;
    e->AttrFile = (unsigned short)attr;
    strncpy((char *)e->EntryName, name, sizeof e->EntryName - 1);
}

static int ex_getdir(op_t *o)
{
    char path[MC_PATHLEN], dir[MC_PATHLEN];
    const char *pat;
    int total = 0, start, n = 0, i;

    if (!has_card(o->port, o->slot)) return -1;
    mc_load();
    if (norm_path(o->name, path) < 0) return -4;
    pat = split_parent(path, dir);
    if (!*pat || !dir_exists(dir)) return -4;
    start = o->mode ? g_dirpos[o->port] : 0;
    if (o->maxent < 0 || !o->table) return -4;

    /* entries in order: ".", "..", then children in creation order */
    for (i = -2; i < g_nrec; i++) {
        const char *name;
        unsigned attr, size;
        const unsigned char *ct = k_time, *mt = k_time;
        if (i == -2) { name = "."; attr = ATTR_DIR; size = (unsigned)nchild(dir) + 2; }
        else if (i == -1) { name = ".."; attr = ATTR_DIR; size = 0; }
        else {
            const rec_t *r = &g_rec[i];
            if (!is_child(r, dir)) continue;
            name = strrchr(r->path, '/') ? strrchr(r->path, '/') + 1 : r->path;
            attr = r->attr;
            size = (r->attr & 0x20) ? (unsigned)nchild(r->path) + 2 : r->size;
            ct = r->ctime; mt = r->mtime;
        }
        if (!glob_match(pat, name)) continue;
        if (total++ < start) continue;
        if (n >= o->maxent) continue;
        fill_entry(&o->table[n++], name, attr, size, ct, mt);
    }
    g_dirpos[o->port] = start + n;
    return n;
}

static void op_complete(op_t *o)
{
    switch (o->cmd) {
    case CMD_INFO:   o->result = ex_info(o); break;
    case CMD_OPEN:   o->result = ex_open(o); break;
    case CMD_CLOSE:  o->result = ex_close(o); break;
    case CMD_READ:   o->result = ex_read(o); break;
    case CMD_WRITE:  o->result = ex_write(o); break;
    case CMD_MKDIR:  o->result = ex_mkdir(o); break;
    case CMD_GETDIR: o->result = ex_getdir(o); break;
    case CMD_DELETE: o->result = ex_delete(o); break;
    case CMD_FORMAT: o->result = ex_format(o); break;
    default:         o->result = -1; break;
    }
    o->state = ST_DONE;
}

/* ---------- request entry points ---------- */

/* Returns the op to fill in, or NULL with *err set (codes from the library's own prologue). */
static op_t *op_begin(int cmd, int need, const char *name, int *err)
{
    if (!g_inited) { *err = -100; return 0; }
    if (g_op.state != ST_IDLE) { *err = -200; return 0; }
    if (name && !*name) { *err = -210; return 0; }
    memset(&g_op, 0, sizeof g_op);
    g_op.cmd = cmd;
    g_op.need = need;
    g_op.state = ST_RUN;
    if (name) {
        strncpy(g_op.name, name, MC_NAMEBUF - 1);
        g_op.name[MC_NAMEBUF - 1] = 0;
    }
    return &g_op;
}

int sceMcInit()
{
    int i;
    for (i = 0; i < MC_MAXFD; i++) {
        free(g_fd[i].buf);
        memset(&g_fd[i], 0, sizeof g_fd[i]);
    }
    memset(&g_op, 0, sizeof g_op);
    g_loaded = 0;
    g_changed[0] = g_changed[1] = 1;
    g_dirpos[0] = g_dirpos[1] = 0;
    g_inited = 1;
    return 0;
}

int sceMcSync(int mode, int *cmd, int *result)
{
    if (!g_inited || g_op.state == ST_IDLE)
        return -1;
    if (cmd)
        *cmd = g_op.cmd;
    if (g_op.state == ST_RUN && (mode == 0 || ++g_op.polls >= g_op.need))
        op_complete(&g_op);
    if (g_op.state == ST_RUN)
        return 0;
    if (result)
        *result = g_op.result;
    g_op.state = ST_IDLE;
    return 1;
}

int sceMcGetInfo(int port, int slot, int *type, int *freeclusters, int *format)
{
    int err;
    op_t *o = op_begin(CMD_INFO, 2, 0, &err);
    if (!o) return err;
    o->port = port; o->slot = slot;
    o->ptype = type; o->pfree = freeclusters; o->pformat = format;
    return 0;
}

int sceMcOpen(int port, int slot, const char *name, int mode)
{
    int err;
    op_t *o = op_begin(CMD_OPEN, 2, name ? name : "", &err);
    if (!o) return err;
    o->port = port; o->slot = slot; o->mode = (unsigned)mode;
    return 0;
}

int sceMcClose(int fd)
{
    int err;
    op_t *o = op_begin(CMD_CLOSE, 2, 0, &err);
    if (!o) return err;
    o->fd = fd;
    return 0;
}

int sceMcRead(int fd, void *buffer, int size)
{
    int err;
    op_t *o = op_begin(CMD_READ, 2, 0, &err);
    if (!o) return err;
    o->fd = fd; o->rbuf = buffer; o->size = size;
    return 0;
}

int sceMcWrite(int fd, const void *buffer, int size)
{
    int err;
    op_t *o = op_begin(CMD_WRITE, 2, 0, &err);
    if (!o) return err;
    o->fd = fd; o->wbuf = buffer; o->size = size;
    return 0;
}

int sceMcMkdir(int port, int slot, const char *name)
{
    int err;
    op_t *o = op_begin(CMD_MKDIR, 2, name ? name : "", &err);
    if (!o) return err;
    o->port = port; o->slot = slot;
    return 0;
}

int sceMcGetDir(int port, int slot, const char *name, unsigned mode, int maxent, sceMcTblGetDir *table)
{
    int err;
    op_t *o = op_begin(CMD_GETDIR, 2, name ? name : "", &err);
    if (!o) return err;
    o->port = port; o->slot = slot; o->mode = mode; o->maxent = maxent; o->table = table;
    return 0;
}

int sceMcDelete(int port, int slot, const char *name)
{
    int err;
    op_t *o = op_begin(CMD_DELETE, 2, name ? name : "", &err);
    if (!o) return err;
    o->port = port; o->slot = slot;
    return 0;
}

int sceMcFormat(int port, int slot)
{
    int err;
    op_t *o = op_begin(CMD_FORMAT, 30, 0, &err);
    if (!o) return err;
    o->port = port; o->slot = slot;
    return 0;
}

/* task 6.76: test hook (ingame.c, TARGET_NATIVE). ZERO_SAVETEST=<tick>: bit 0 once, at the first in-game control tick >= <tick> (the caller opens the save point menu);
 * ZERO_SAVETEST_REPORT=<tick>: bit 1 once likewise (the caller prints / dumps the saved game variables). Without the env: 0. */
extern char *getenv(const char *);
extern unsigned long strtoul(const char *, char **, int);
int port_savetest_hook(void)
{
    static int init, armed[2];
    static uint32_t at[2];
    const char *e;
    int i, r = 0;
    if (!init) {
        init = 1;
        if ((e = getenv("ZERO_SAVETEST"))) { armed[0] = 1; at[0] = (uint32_t)strtoul(e, NULL, 0); }
        if ((e = getenv("ZERO_SAVETEST_REPORT"))) { armed[1] = 1; at[1] = (uint32_t)strtoul(e, NULL, 0); }
    }
    for (i = 0; i < 2; i++)
        if (armed[i] && hal_vblank_count() >= at[i]) { armed[i] = 0; r |= 1 << i; }
    return r;
}
